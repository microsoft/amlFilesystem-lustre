#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Build native client packages in a disposable target builder."""

import argparse
import hashlib
import json
import platform
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

from native_archive import (APT_TRACKERS, build_deb, build_rpm,
			    install_dnf_filter, valid_field)

RECIPES = Path(__file__).resolve().parent
CLIENT = "amlfs-lustre-client"
UTILS = CLIENT + "-utils"
POLICY = CLIENT + "-kernel-policy"
DKMS = CLIENT + "-dkms"
DEB_KMOD = "linux-modules-amlfs-lustre-"
MODULES = {
	"libcfs": "libcfs/libcfs", "lnet": "lnet/lnet",
	"lnet_selftest": "lnet/selftest", "ksocklnd": "lnet/klnds/socklnd",
	"ko2iblnd": "lnet/klnds/in-kernel-o2iblnd",
	**{m: "lustre/" + m for m in (
		"fid", "fld", "lmv", "lov", "mdc", "mgc", "obdclass",
		"obdecho", "osc", "ptlrpc", "ec")},
	"lustre": "lustre/llite",
}


def query(*args, cwd=None):
	return subprocess.check_output(args, cwd=cwd, text=True).strip()


def check_target(manifest, policy_only=False):
	os = platform.freedesktop_os_release()
	deb = os["ID"] == "ubuntu"
	version = os["VERSION_ID"]
	distro = os["ID"] + (version if deb else version.split(".")[0])
	arch = query("dpkg", "--print-architecture") if deb else platform.machine()
	if (distro, arch) != (manifest["distro"], manifest["architecture"]):
		raise ValueError(f"wrong build platform: {distro} {arch}")
	if distro not in ("ubuntu24.04", "azurelinux3", "rhel10") and not (
		policy_only and distro in ("rhel8", "rhel9")
	):
		raise ValueError("unsupported build platform")
	for kernel in manifest["kernels"]:
		k = kernel["release"]
		if not re.fullmatch(r"[0-9][A-Za-z0-9+_.-]*", k):
			raise ValueError("invalid kernel release")
		image = Path("/boot") / ("vmlinuz-" + k)
		if deb:
			owner = query("dpkg-query", "-S", image).split(":")[0]
			if owner != kernel["package"]:
				raise ValueError(f"wrong image package for {k}")
		else:
			provides = query("rpm", "-qf", "--provides", image)
			evr = kernel["evr"].removeprefix("0:")
			if f"{kernel['package']} = {evr}" not in provides.splitlines():
				raise ValueError(f"wrong kernel RPM for {k}")
	return deb


def compile_client(source, kernel, dest, utils=None):
	"""Use the same source profile for prebuilt modules and DKMS."""
	shutil.copytree(source, dest, symlinks=True)
	cmd = ["bash", RECIPES / "compile-client.sh", kernel]
	if utils:
		cmd.append(utils)
	subprocess.run(cmd, cwd=dest, check=True)
	if utils:
		shutil.rmtree(utils / "lib/modules")
		for pattern in ("*.la", "*.a"):
			for path in utils.rglob(pattern):
				path.unlink()
		for path in ("usr/bin/lfs", "usr/sbin/lctl", "usr/sbin/lnetctl",
			     "sbin/mount.lustre", "etc/lnet.conf"):
			if not (utils / path).is_file():
				raise ValueError(f"missing {path}")


def stage_lnet(source, root, distro):
	"""Ship the userspace unit without installing upstream server units."""
	scripts = source / "lustre/scripts/systemd"
	subprocess.run(["make", "lnet.service"], cwd=scripts, check=True)
	unit = scripts / "lnet.service"
	if re.search(r"@\w+@", unit.read_text()):
		raise ValueError("unresolved substitution in lnet.service")
	for helper in ("lnetctl", "lustre_rmmod"):
		path = root / "usr/sbin" / helper
		if not path.is_file() or not path.stat().st_mode & 0o111:
			raise ValueError(f"missing executable {helper}")
	# RHEL stages a SysV alternative when systemd installation is disabled.
	(root / "etc/init.d/lnet").unlink(missing_ok=True)
	lib = "lib" if distro == "ubuntu22.04" else "usr/lib"
	dest = root / lib / "systemd/system/lnet.service"
	dest.parent.mkdir(parents=True, exist_ok=True)
	shutil.copyfile(unit, dest)
	dest.chmod(0o644)


def stage_modules(source, kernel, root):
	dest = root / "lib/modules" / kernel / "updates/amlfs-lustre"
	dest.mkdir(parents=True)
	for name, directory in MODULES.items():
		path = dest / (name + ".ko")
		shutil.copyfile(source / directory / path.name, path)
		if query("modinfo", "-F", "vermagic", path).split()[0] != kernel:
			raise ValueError(f"{path} has the wrong kernel ABI")
		if query("modinfo", "-F", "signer", path):
			raise ValueError(f"will not strip signed module {path}")
		subprocess.run(["strip", "--strip-debug", path], check=True)
	expected = (source / "LUSTRE-VERSION-FILE").read_text().split()[-1]
	if query("modinfo", "-F", "version", dest / "lustre.ko") != expected:
		raise ValueError("unexpected Lustre module version")
	return dest


def stage_dkms(source, root, version):
	dest = root / "usr/share/amlfs-lustre/dkms"
	shutil.copytree(source, dest, symlinks=True)
	shutil.copyfile(RECIPES / "compile-client.sh", dest / "amlfs-compile.sh")
	lines = [f'PACKAGE_NAME="{CLIENT}"', f'PACKAGE_VERSION="{version}"',
		 'AUTOINSTALL="yes"', 'NO_WEAK_MODULES="yes"',
		 'MAKE[0]="bash ./amlfs-compile.sh $kernelver"']
	for i, (name, directory) in enumerate(MODULES.items()):
		lines.extend([f'BUILT_MODULE_NAME[{i}]="{name}"',
			      f'BUILT_MODULE_LOCATION[{i}]="{directory}/"',
			      f'DEST_MODULE_LOCATION[{i}]="/updates/amlfs-lustre"'])
	(dest / "dkms.conf").write_text("\n".join(lines) + "\n")
	lib = root / "usr/lib/amlfs-lustre"
	lib.mkdir(parents=True)
	for script in ("dkms-client.sh", "refresh-kernel"):
		shutil.copyfile(RECIPES / script, lib / script)
		(lib / script).chmod(0o755)


def shared_libraries(root, fields):
	"""Resolve ELF dependencies, excluding the package's own libraries."""
	work = root.parent
	(work / "debian").mkdir()
	(work / "debian/control").write_text(
		f"Source: {UTILS}\n\nPackage: {UTILS}\n"
		f"Architecture: {fields['Architecture']}\n")
	(root / "DEBIAN").mkdir()
	query("dpkg-gensymbols", "-p" + UTILS, f"-P{root}",
	      "-v" + fields["Version"], cwd=work)
	elf = []
	for path in root.rglob("*"):
		if path.is_symlink() or not path.is_file():
			continue
		with path.open("rb") as f:
			if f.read(4) == b"\x7fELF":
				elf.append(path)
	deps = query("dpkg-shlibdeps", "-O", f"-S{root}", "-x" + UTILS,
		     f"-l{root}/usr/lib", *elf, cwd=work)
	if not deps.startswith("shlibs:Depends=") or not elf:
		raise ValueError("no native utility dependencies")
	return deps.split("=", 1)[1]


def lifecycle(name, version, kernel, deb):
	post, remove, after = (("postinst", "prerm", "postrm") if deb else
			       ("post", "preun", "postun"))
	last = "remove" if deb else "0"
	if name == UTILS:
		return ["kmod", "bash", "perl", "python3",
			"mount" if deb else "util-linux"], {
				post: "ldconfig", after: "ldconfig"}
	if not kernel and name != DKMS:
		return [], {}
	deps = ["kmod", "initramfs-tools" if deb else "dracut", "bash"]
	if kernel:
		refresh = (RECIPES / "refresh-kernel").read_text()
		body = f"set -- '{kernel}'\n"
		if not deb and version.endswith(".azl3"):
			# An orphaned kmod keeps the directory, not the kernel files.
			body += '[[ -f /lib/modules/$1/modules.builtin ]] || exit 0\n'
		body += refresh
		return deps, {post: body,
			      after: f'[[ $1 == {last} ]] || exit 0\n' + body}
	deps.extend("autoconf automake gcc make bison flex libtool perl bc".split())
	if deb:
		deps.extend("pkg-config python3-dev libssl-dev libelf-dev "
			    "libmount-dev libkeyutils-dev libyaml-dev "
			    "libnl-genl-3-dev zlib1g-dev libselinux-dev".split())
	else:
		deps.extend("pkgconfig python3-devel openssl-devel "
			    "elfutils-libelf-devel libmount-devel libyaml-devel "
			    "libnl3-devel zlib-devel libselinux-devel".split())
		deps.append("keyutils-devel" if version.endswith(".azl3")
			    else "keyutils-libs-devel")
	script = "/usr/lib/amlfs-lustre/dkms-client.sh"
	scripts = {post: f"{script} '{version}'",
		   remove: f'[[ $1 == {last} ]] || exit 0\n{script} remove'}
	if not deb and version.endswith(".azl3"):
		# AL3 does not invoke DKMS from its kernel RPM. The transaction
		# trigger also sees existing kernels on DKMS install or upgrade.
		deps.append("diffutils")
		scripts["transfiletriggerin"] = scripts.pop(post) + " kernel"
	if not deb:
		# tdnf can exit zero after a failed %post. Check the actual
		# registrations when an administrator runs rpm -V.
		scripts["verifyscript"] = f"{script} '{version}' verify"
	return deps, scripts


def package(name, fields, root, output, deb, kernel=None, source=None):
	if name != fields["Package" if deb else "Name"]:
		raise ValueError("package name does not match metadata")
	for key, value in fields.items():
		if not valid_field(name, key, value, deb):
			raise ValueError(f"invalid native field: {key}")
	version = fields["Version"] + ("" if deb else "-" + fields["Release"])
	deps, scripts = lifecycle(name, version, kernel, deb)
	if name == DKMS:
		stage_dkms(source, root, version)
	elif name == POLICY and not deb:
		install_dnf_filter(root, fields)
	elif name == UTILS and deb:
		deps.append(shared_libraries(root, fields))
	elif name == UTILS and version.endswith(".azl3"):
		# A targeted kernel request can downgrade the entire client.
		# Keep packaging revisions eligible and retire old config edits
		# with their source build instead of leaving a stale minimum.
		build = fields["Release"].split(".", 1)[0]
		minimum = f"{fields['Version']}-{build}"
		directory = root / "etc/tdnf/minversions.d"
		directory.mkdir(parents=True, exist_ok=True)
		(directory / f"{UTILS}-{minimum}.conf").write_text(
			f"{UTILS}={minimum}\n")
	requires = "Depends" if deb else "Requires"
	if deps:
		fields[requires] = ", ".join(filter(None, [fields.get(requires), *deps]))
	header = "".join(f"{k}: {v}\n" for k, v in fields.items())
	if deb:
		artifact = output / f"{name}_{version}_{fields['Architecture']}.deb"
		build_deb(root, header, artifact, name == POLICY, scripts)
	else:
		artifact = output / f"{name}-{version}.{fields['BuildArch']}.rpm"
		build_rpm(root, header, artifact, scripts,
			  azure_kmod=bool(kernel and version.endswith(".azl3")))


def digest(path):
	return hashlib.sha256(path.read_bytes()).hexdigest()


def build_inputs(plan, debs):
	return {
		"plan": {p: digest(plan / p) for p in ("manifest.json", "packages.json")},
		"debs": {p.name: digest(p) for p in debs.glob("*.deb")},
	}


def verified_module(path, expected, cert, work, *, onebranch=False):
	"""Verify the Linux PKCS#7 trailer over exactly the staged, stripped ELF."""
	data = path.read_bytes()
	magic = b"~Module signature appended~\n"
	end = len(data) - len(magic) - 12
	# struct module_signature: PKEY_ID_PKCS7, zero padding, big-endian length.
	if (end <= 0 or not data.endswith(magic) or
	    data[end:end + 8] != b"\0\0\2\0\0\0\0\0"):
		raise ValueError(f"missing or invalid module signature: {path}")
	size = int.from_bytes(data[end + 8:end + 12], "big")
	if not 0 < size < end:
		raise ValueError(f"invalid module signature size: {path}")
	body = data[:end - size]
	if hashlib.sha256(body).hexdigest() != expected:
		raise ValueError(f"module changed during signing: {path}")
	content = work / "unsigned.ko"
	content.write_bytes(body)
	if onebranch:
		# The Official job controls signing in-place. Match its Azure issuer
		# and verify the CMS signature, without a second local PKI store.
		signed = work / "signed.ko"
		signed.write_bytes(data)
		if query("modinfo", "-F", "signer", signed) != "Azure Services Linux Kmod PCA":
			raise ValueError(f"unexpected OneBranch module signer: {path}")
		trust = ["-noverify"]
	else:
		# Offline verification must use the independently supplied leaf.
		trust = ["-nointern", "-certfile", cert, "-CAfile", cert,
			 "-no-CApath", "-no-CAstore", "-partial_chain", "-purpose", "any"]
	subprocess.run(["openssl", "cms", "-verify", "-binary", "-inform", "DER",
			"-content", content, *trust, "-out", "/dev/null"],
		       input=data[end - size:end], check=True)
	return data


def finish_signing(plan, stage, output, cert, *, onebranch=False):
	if bool(cert) == onebranch:
		raise ValueError("select exactly one signing verification method")
	manifest = json.loads((plan / "manifest.json").read_text())
	fields = json.loads((plan / "packages.json").read_text())
	record = json.loads((stage / "inventory.json").read_text())
	kernels = [k["release"] for k in manifest["kernels"]]
	if not check_target(manifest) or not kernels:
		raise ValueError("module signing requires Ubuntu kernel targets")
	expected = {f"{k}/{name}.ko" for k in kernels for name in MODULES}
	sign = stage / "sign"
	if any(p.is_symlink() for p in sign.rglob("*")) or sign.is_symlink():
		raise ValueError("symlink in signing inputs")
	files = {str(p.relative_to(sign)) for p in sign.rglob("*") if p.is_file()}
	if files != expected or record["modules"].keys() != expected:
		raise ValueError("unexpected or missing signing inputs")
	if output.exists():
		raise FileExistsError(output)
	with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
		work = Path(tmp)
		debs = work / "debs"
		debs.mkdir()
		for path in (stage / "debs").glob("*.deb"):
			shutil.copyfile(path, debs / path.name)
		if build_inputs(plan, debs) != record["inputs"]:
			raise ValueError("plan or packages changed during signing")
		for kernel in kernels:
			root = work / kernel
			dest = root / "lib/modules" / kernel / "updates/amlfs-lustre"
			dest.mkdir(parents=True)
			for name in MODULES:
				key = f"{kernel}/{name}.ko"
				data = verified_module(sign / key, record["modules"][key],
						       cert, work, onebranch=onebranch)
				(dest / (name + ".ko")).write_bytes(data)
			name = DEB_KMOD + kernel
			package(name, fields[name], root, debs, True, kernel)
		expected_debs = {f"{n}_{f['Version']}_{f['Architecture']}.deb"
				 for n, f in fields.items()}
		if {p.name for p in debs.iterdir()} != expected_debs:
			raise ValueError("incomplete package set after signing")
		debs.rename(output)


def build(plan, output, dkms_only=False, prebuilt_only=False, stage_signing=False):
	manifest = json.loads((plan / "manifest.json").read_text())
	fields = json.loads((plan / "packages.json").read_text())
	deb = check_target(manifest, policy_only=prebuilt_only and not manifest["kernels"])
	if stage_signing:
		if not deb or not manifest["kernels"] or dkms_only or prebuilt_only:
			raise ValueError("module signing requires a full Ubuntu build")
		stage = output
		stage.mkdir()
		(stage / "sign").mkdir()
		output = stage / "debs"
	if dkms_only:
		if not manifest["include_dkms"]:
			raise ValueError("DKMS is not selected in this manifest")
		output.mkdir()
		with tempfile.TemporaryDirectory() as tmp:
			root = Path(tmp) / "root"
			package(DKMS, fields[DKMS], root, output, deb,
				source=plan / "modules")
		return
	kernels = [k["release"] for k in manifest["kernels"]]
	if manifest["distro"] == "azurelinux3":
		if not manifest.get("kernel_coverage") or not all(
			fields[POLICY].get(key) for key in
			("Requires", "Provides", "Conflicts")
		):
			raise ValueError("missing AL3 kernel coverage policy")
	elif manifest["distro"].startswith("rhel"):
		if not manifest.get("kernel_coverage") or not all(
			fields[POLICY].get(key) for key in ("Requires", "Provides")
		):
			raise ValueError("missing RHEL kernel coverage policy")
	elif prebuilt_only:
		raise ValueError("--prebuilt-only requires AL3 or RHEL")
	if not kernels and not prebuilt_only:
		raise ValueError("utilities require at least one build kernel")
	prefix = DEB_KMOD if deb else "kmod-amlfs-lustre-client-"
	sources = manifest["sources"]
	shared = sources["userspace"]["commit"] == sources["modules"]["commit"]
	output.mkdir()
	with tempfile.TemporaryDirectory() as tmp:
		work = Path(tmp)
		if not prebuilt_only:
			utils = work / UTILS / "root"
			utils.mkdir(parents=True)
			compile_client(plan / "userspace", kernels[0],
				       work / "utils", utils)
			stage_lnet(work / "utils", utils, manifest["distro"])
			package(UTILS, fields.pop(UTILS), utils, output, deb)
		for i, kernel in enumerate(kernels):
			name = prefix + kernel
			root = work / name / "root"
			src = work / "utils"
			if prebuilt_only or i or not shared:
				src = work / kernel
				compile_client(plan / "modules", kernel, src)
			modules = stage_modules(src, kernel, root)
			metadata = fields.pop(name)
			if stage_signing:
				shutil.copytree(modules, stage / "sign" / kernel)
			else:
				package(name, metadata, root, output, deb, kernel)
		roles = [POLICY]
		if prebuilt_only:
			fields.pop(UTILS)
			fields.pop(CLIENT)
			fields.pop(DKMS, None)
		else:
			roles.append(CLIENT)
			for family in manifest.get("ubuntu_trackers", {}):
				name = CLIENT + "-track-" + family
				if not deb or name not in APT_TRACKERS:
					raise ValueError("invalid Ubuntu tracker")
				roles.append(name)
			if manifest["include_dkms"]:
				roles.append(DKMS)
		for name in roles:
			root = work / name / "root"
			root.mkdir(parents=True)
			package(name, fields.pop(name), root, output, deb,
				source=plan / "modules")
		if fields:
			raise ValueError(f"unexpected packages: {list(fields)}")
	if stage_signing:
		sign = stage / "sign"
		record = {"inputs": build_inputs(plan, output),
			  "modules": {str(p.relative_to(sign)): digest(p)
				      for p in sign.glob("*/*.ko")}}
		(stage / "inventory.json").write_text(json.dumps(record, indent=2) + "\n")


if __name__ == "__main__":
	parser = argparse.ArgumentParser(description=__doc__)
	parser.add_argument("output", type=Path, help="new output directory")
	mode = parser.add_mutually_exclusive_group()
	mode.add_argument("--dkms-only", action="store_true",
			  help="build just a DKMS source package revision")
	mode.add_argument("--prebuilt-only", action="store_true",
			  help="build the RPM policy and requested kmods")
	mode.add_argument("--stage-for-signing", action="store_true",
			  help="prepare Ubuntu modules in OUTPUT/sign before packaging")
	mode.add_argument("--finish-signing", type=Path, metavar="STAGE",
			  help="verify and package externally signed Ubuntu modules")
	trust = parser.add_mutually_exclusive_group()
	trust.add_argument("--signer-cert", type=Path,
			   help="trusted signing leaf certificate (PEM) for --finish-signing")
	trust.add_argument("--onebranch", action="store_true",
			   help="only for the same Official job that just signed the modules")
	args = parser.parse_args()
	if bool(args.finish_signing) != bool(args.signer_cert or args.onebranch):
		parser.error("--finish-signing requires --signer-cert or --onebranch")
	if args.finish_signing:
		finish_signing(RECIPES.parent, args.finish_signing, args.output.resolve(),
			       args.signer_cert, onebranch=args.onebranch)
	else:
		build(RECIPES.parent, args.output.resolve(), args.dkms_only,
		      args.prebuilt_only, args.stage_for_signing)
