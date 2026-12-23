# SPDX-License-Identifier: GPL-2.0
"""Exercise source package generation without installing anything."""

import json
import runpy
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

from native_archive import valid_field


builder = runpy.run_path(str(Path(__file__).with_name("build-source.py")))


@unittest.skipUnless(shutil.which("dpkg-deb") and shutil.which("openssl"),
		     "needs DEB tools and OpenSSL")
class ModuleSigningTest(unittest.TestCase):
	def setUp(self):
		tmp = tempfile.TemporaryDirectory()
		self.addCleanup(tmp.cleanup)
		self.plan = Path(tmp.name)
		self.stage = self.plan / "stage"
		self.output = self.plan / "out"
		self.cert = self.plan / "leaf.pem"
		self.key = self.plan / "key.pem"
		self.kernel = "6.8.0-1077-azure"
		self.name = builder["DEB_KMOD"] + self.kernel
		self.manifest = self.plan / "manifest.json"
		self.manifest.write_text(json.dumps({"kernels": [{"release": self.kernel}]}))
		fields = {"Package": self.name, "Architecture": "amd64", "Version": "1"}
		(self.plan / "packages.json").write_text(json.dumps({self.name: fields}))
		finish = builder["finish_signing"]
		target = patch.dict(finish.__globals__, MODULES={"lustre": "lustre/llite"},
				    check_target=Mock(return_value=True))
		target.start()
		self.addCleanup(target.stop)
		self.module = self.stage / "sign" / self.kernel / "lustre.ko"
		self.module.parent.mkdir(parents=True)
		self.module.write_bytes(b"stripped fixture")
		debs = self.stage / "debs"
		debs.mkdir()
		record = {"inputs": builder["build_inputs"](self.plan, debs),
			  "modules": {self.kernel + "/lustre.ko": builder["digest"](self.module)}}
		(self.stage / "inventory.json").write_text(json.dumps(record))

	def finish(self):
		builder["finish_signing"](self.plan, self.stage, self.output, self.cert)

	def certificate(self):
		subprocess.run(["openssl", "req", "-new", "-x509", "-newkey", "rsa:2048",
				"-nodes", "-days", "1", "-subj", "/CN=Test signer",
				"-keyout", self.key, "-out", self.cert],
			       check=True, capture_output=True)

	def sign(self):
		self.certificate()
		body = self.module.read_bytes()
		sig = subprocess.check_output(
			["openssl", "cms", "-sign", "-binary", "-noattr", "-outform", "DER",
			 "-signer", self.cert, "-inkey", self.key], input=body)
		self.module.write_bytes(body + sig + b"\0\0\2\0\0\0\0\0" +
					len(sig).to_bytes(4, "big") + b"~Module signature appended~\n")

	def test_archive_preserves_signed_bytes(self):
		self.sign()
		self.finish()
		archive, = self.output.glob("*.deb")
		dest = self.plan / "extract"
		subprocess.run(["dpkg-deb", "-x", archive, dest], check=True)
		payload, = dest.rglob("*.ko")
		self.assertEqual(payload.read_bytes(), self.module.read_bytes())

	def test_embedded_certificate_with_same_subject_is_not_trusted(self):
		self.sign()
		self.certificate()
		with self.assertRaises(subprocess.CalledProcessError):
			self.finish()
		self.assertFalse(self.output.exists())

	def test_onebranch_checks_issuer_and_signature_without_a_local_leaf(self):
		self.sign()
		finish = builder["finish_signing"]
		args = self.plan, self.stage, self.output, None
		with self.assertRaisesRegex(ValueError, "exactly one"):
			finish(*args)
		issuer = Mock(return_value="Other issuer")
		with patch.dict(finish.__globals__, query=issuer):
			with self.assertRaisesRegex(ValueError, "unexpected OneBranch"):
				finish(*args, onebranch=True)
			issuer.return_value = "Azure Services Linux Kmod PCA"
			original = self.module.read_bytes()
			changed = bytearray(original)
			changed[-41] ^= 1  # Last CMS byte, leaving the trailer intact.
			self.module.write_bytes(changed)
			with self.assertRaises(subprocess.CalledProcessError):
				finish(*args, onebranch=True)
			self.assertFalse(self.output.exists())
			self.module.write_bytes(original)
			finish(*args, onebranch=True)
		self.assertEqual(len(list(self.output.glob("*.deb"))), 1)

	def test_valid_signature_over_replacement_is_not_enough(self):
		self.module.write_bytes(b"replacement")
		self.sign()
		with self.assertRaisesRegex(ValueError, "changed during signing"):
			self.finish()
		self.assertFalse(self.output.exists())

	def test_unsigned_missing_and_extra_modules_fail_closed(self):
		with self.assertRaisesRegex(ValueError, "signature"):
			self.finish()
		self.module.with_name("extra.ko").touch()
		with self.assertRaisesRegex(ValueError, "signing inputs"):
			self.finish()
		self.module.with_name("extra.ko").unlink()
		self.module.unlink()
		with self.assertRaisesRegex(ValueError, "signing inputs"):
			self.finish()
		self.assertFalse(self.output.exists())

	def test_changed_plan_or_package_fails_before_packaging(self):
		extra = self.stage / "debs/extra.deb"
		extra.touch()
		with self.assertRaisesRegex(ValueError, "plan or packages"):
			self.finish()
		extra.unlink()
		self.manifest.write_text(self.manifest.read_text() + "\n")
		with self.assertRaisesRegex(ValueError, "plan or packages"):
			self.finish()
		self.assertFalse(self.output.exists())


class DkmsCleanupTest(unittest.TestCase):
	def setUp(self):
		tmp = tempfile.TemporaryDirectory()
		self.addCleanup(tmp.cleanup)
		self.root = Path(tmp.name)
		self.kernel = "6.6.150.1-1.azl3"
		module = "amlfs-lustre-client"
		version = "2.17.0-24.9.gf517bc4c8335.azl3"
		tree = self.root / "var/lib/dkms" / module
		self.source = self.root / "usr/src" / f"{module}-{version}"
		self.source.mkdir(parents=True)
		(self.source / "amlfs-compile.sh").touch()
		build = tree / version / self.kernel / "x86_64"
		(build / "module").mkdir(parents=True)
		(tree / version / "source").symlink_to(self.source)
		(tree / f"kernel-{self.kernel}-x86_64").symlink_to(build)
		self.dest = (self.root / "lib/modules" / self.kernel /
			     "updates/amlfs-lustre/lustre.ko.xz")
		self.dest.parent.mkdir(parents=True)
		self.dest.write_bytes(b"original")
		self.cached = build / "module" / self.dest.name
		self.cached.write_bytes(b"original")

	def invoke(self, version, running="other", dkms='echo "$@"'):
		# Redirect package paths into the fixture, not the host DKMS tree.
		script = Path(__file__).with_name("dkms-client.sh").read_text()
		for prefix in ("/var/lib/dkms", "/lib/modules", "/boot", "/usr"):
			script = script.replace(prefix, f"$PWD{prefix}")
		stubs = 'uname() { echo "$running"; }\ndkms() { ' + dkms + '; }\n'
		return subprocess.run(["bash", "-c", stubs + script, "test", version],
				      env={"running": running}, cwd=self.root,
				      text=True, capture_output=True)

	def remove(self, running="other"):
		return self.invoke("remove", running)

	def test_retired_running_kernel_is_not_removed(self):
		result = self.remove(self.kernel)
		self.assertNotEqual(result.returncode, 0)
		self.assertIn("boot a retained kernel", result.stderr)
		self.assertFalse(result.stdout)
		self.assertTrue(self.source.exists())

	def register_retained(self, revision):
		module = "amlfs-lustre-client"
		tree = self.root / "var/lib/dkms" / module
		retained = "6.6.157.1-1.azl3"
		image = self.root / "lib/modules" / retained / "modules.builtin"
		image.parent.mkdir(parents=True, exist_ok=True)
		image.touch()
		version = f"2.17.0-24.{revision}.gf517bc4c8335.azl3"
		source = self.source.parent / f"{module}-{version}"
		source.mkdir()
		(source / "amlfs-compile.sh").touch()
		build = tree / version / retained / "x86_64"
		(build / "module").mkdir(parents=True)
		link = tree / version / "source"
		link.symlink_to(source)
		return retained, link

	def test_running_kernel_blocks_erase_before_any_registration_changes(self):
		# Revision 10 sorts before 9; 99 sorts after it.
		for revision in (10, 99):
			with self.subTest(revision=revision):
				_, link = self.register_retained(revision)
				result = self.remove(self.kernel)
				self.assertTrue(link.exists())
				link.unlink()
				self.assertNotEqual(result.returncode, 0)
				self.assertIn("boot a retained kernel", result.stderr)
				self.assertFalse(result.stdout)
				self.assertTrue(self.source.exists())

	def test_retired_file_refusal_precedes_retained_unregister_after_reboot(self):
		retained, link = self.register_retained(10)
		self.dest.write_bytes(b"replacement")
		result = self.invoke("remove", retained, 'echo "$@"; unlink "$tree/$5/source"')
		self.assertNotEqual(result.returncode, 0)
		self.assertIn("modified retired module", result.stderr)
		self.assertFalse(result.stdout)
		self.assertTrue(link.exists())
		self.assertTrue(self.source.exists())
		self.assertEqual(self.dest.read_bytes(), b"replacement")

	def test_missing_cached_module_blocks_erase_before_any_unregister(self):
		retained, link = self.register_retained(10)
		for path in (self.cached, self.dest):
			path.with_name("lnet.ko.xz").write_bytes(b"matching")
		self.cached.unlink()
		result = self.invoke("remove", retained, 'echo "$@"; unlink "$tree/$5/source"')
		self.assertNotEqual(result.returncode, 0)
		self.assertFalse(result.stdout)
		self.assertIn(f"unexpected retired module: {self.dest}", result.stderr)
		self.assertTrue(link.exists())
		self.assertTrue(self.source.exists())
		self.assertEqual(self.dest.read_bytes(), b"original")

	def test_missing_active_cache_directory_blocks_erase(self):
		self.cached.parent.rename(self.cached.parent.with_name("saved"))
		result = self.remove()
		self.assertNotEqual(result.returncode, 0)
		self.assertFalse(result.stdout)
		self.assertIn("missing retired module cache", result.stderr)

	def test_build_all_kernels_before_replacement(self):
		retained, link = self.register_retained(10)
		for kernel in (self.kernel, retained):
			root = self.root / "lib/modules" / kernel
			(root / "modules.builtin").touch()
			header = root / "build/include/generated/utsrelease.h"
			header.parent.mkdir(parents=True)
			header.write_text(f'#define UTS_RELEASE "{kernel}"\n')
		refresh = self.root / "usr/lib/amlfs-lustre/refresh-kernel"
		refresh.parent.mkdir(parents=True)
		refresh.write_text("#!/bin/bash\nexit 0\n")
		refresh.chmod(0o755)
		stub = """
		case "$1" in
		build) echo "build $7"; [[ ! -f "fail-$7" ]] ;;
		install) echo "install $8"; touch "$8" ;;
		status) if [[ -f $7 ]]; then echo "verified $7" >&2; echo ": installed"; fi ;;
		remove) echo remove >&2; unlink "$tree/$5/source" ;;
		esac"""
		version = link.parent.name
		failure = self.root / f"fail-{retained}"
		failure.touch()
		failed = self.invoke(version, retained, stub)
		self.assertNotEqual(failed.returncode, 0)
		builds = [f"build {self.kernel}", f"build {retained}"]
		self.assertEqual(failed.stdout.splitlines(), builds)
		self.assertFalse(failed.stderr)
		self.assertTrue(self.source.exists())
		failure.unlink()
		result = self.invoke(version, retained, stub)
		self.assertEqual(result.returncode, 0, result.stderr)
		self.assertEqual(result.stdout.splitlines(), builds +
				 [f"install {self.kernel}", f"install {retained}"])
		self.assertEqual(result.stderr.splitlines(),
				 [f"verified {self.kernel}", f"verified {retained}", "remove"])

	def test_modified_retired_module_is_not_removed(self):
		self.dest.write_bytes(b"replacement")
		result = self.remove()
		self.assertNotEqual(result.returncode, 0)
		self.assertIn("modified retired module", result.stderr)
		self.assertFalse(result.stdout)
		self.assertTrue(self.source.exists())

	def test_success_without_unregistering_preserves_source(self):
		result = self.remove()
		self.assertNotEqual(result.returncode, 0)
		self.assertIn("DKMS did not remove", result.stderr)
		self.assertTrue(self.source.exists())

	def test_retained_kernel_with_referenced_source(self):
		(self.root / "lib/modules" / self.kernel / "modules.builtin").touch()
		result = self.remove()
		self.assertNotEqual(result.returncode, 0)
		self.assertIn("DKMS still references", result.stderr)
		self.assertTrue(self.source.exists())


class DnfFilterTest(unittest.TestCase):
	def setUp(self):
		# Exercise the actual hook without installing DNF on the build host.
		with patch.dict(sys.modules, dnf=Mock(Plugin=object),
				hawkey=Mock()):
			module = runpy.run_path(str(Path(__file__).with_name(
				"amlfs_lustre.py")))
		self.plugin = module["AmlfsLustre"]()
		self.exclusions = module["exclusions"]
		self.plugin.base = Mock()
		self.plugin.cli = Mock(command=None)
		self.plugin.cli.demands.resolving = True

	def test_one_policy_must_cover_retained_and_incoming_kernels(self):
		client = "amlfs-lustre-client"
		policy = client + "-kernel-policy"
		pair = client + "-compat-test"
		a, b = policy + "-A", policy + "-B"

		def package(name, provides=(), requires=()):
			p = Mock(provides=provides, requires=requires)
			p.name = name
			p.evr_cmp.return_value = 1
			return p

		old = package("kmod-" + client + "-A", requires=[pair, a])
		new = package("kmod-" + client + "-B", requires=[pair, b])
		core = package("kernel-core", ["kernel-uname-r = B"])
		sack = self.plugin.base.sack

		def installed(name=None, **filters):
			if name == policy:
				return [package(policy, [a])]
			if name == "kernel-core":
				return [package(name)]
			if "provides" in filters:
				return [old]
			return [old, package(client, requires=[pair]),
				package(client + "-utils", [pair])]

		def available(name=None, **filters):
			if name == policy:
				return [replacement]
			return [new] if "name__glob" in filters else [core]

		sack.query().installed().filter.side_effect = installed
		sack.query().available().filter.side_effect = available
		for cumulative in (False, True):
			with self.subTest(cumulative=cumulative):
				replacement = package(policy, [a, b] if cumulative else [b])
				blocked, reasons = self.exclusions(sack)
				self.assertCountEqual(blocked, [] if cumulative else [replacement, core])
				self.assertEqual(len(reasons), len(blocked))

	def test_queries_and_named_operations_leave_sack_untouched(self):
		cli = self.plugin.cli
		cli.demands.resolving = False
		self.plugin.sack()
		cli.demands.resolving = True
		cli.command = Mock(aliases=("upgrade", "update"))
		cli.command.opts.pkg_specs = ["kernel"]
		self.plugin.sack()
		cli.command = Mock(aliases=("remove",))
		self.plugin.sack()
		self.plugin.base.sack.query.assert_not_called()

	def test_bad_metadata_leaves_resolution_to_rpm(self):
		sack = self.plugin.base.sack
		sack.query.side_effect = ValueError("bad metadata")
		with self.assertLogs("dnf", level="WARNING") as log:
			self.plugin.sack()
		self.assertIn("relying on RPM", log.output[0])
		sack.add_excludes.assert_not_called()


class SourceTest(unittest.TestCase):
	@unittest.skipUnless(shutil.which("make"), "needs make")
	def test_lnet_uses_only_the_generated_client_unit(self):
		with tempfile.TemporaryDirectory() as tmp:
			source = Path(tmp)
			scripts = source / "lustre/scripts/systemd"
			scripts.mkdir(parents=True)
			(scripts / "Makefile").write_text(
				"lnet.service: lnet.service.in\n"
				"\tsed 's,@sbindir@,/usr/sbin,g' $< > $@\n")
			(scripts / "lnet.service.in").write_text("ExecStart=@sbindir@/lnetctl\n")
			(scripts / "lsvcgss.service").touch()
			for distro, lib in (("ubuntu22.04", "lib"), ("ubuntu24.04", "usr/lib"),
					    ("rhel10", "usr/lib"), ("azurelinux3", "usr/lib")):
				with self.subTest(distro=distro):
					root = source / distro
					(root / "usr/sbin").mkdir(parents=True)
					for helper in ("lnetctl", "lustre_rmmod"):
						(root / "usr/sbin" / helper).touch(mode=0o755)
					init = root / "etc/init.d/lnet"
					init.parent.mkdir(parents=True)
					init.touch()
					builder["stage_lnet"](source, root, distro)
					unit = root / lib / "systemd/system/lnet.service"
					self.assertEqual(list(root.rglob("*.service")), [unit])
					self.assertEqual(unit.read_text(), "ExecStart=/usr/sbin/lnetctl\n")
					self.assertFalse(init.exists())

	def test_lnet_rejects_unrendered_unit_and_missing_stop_helper(self):
		with tempfile.TemporaryDirectory() as tmp, patch("subprocess.run"):
			root = Path(tmp)
			unit = root / "lustre/scripts/systemd/lnet.service"
			unit.parent.mkdir(parents=True)
			unit.write_text("ExecStop=@sbindir@/lustre_rmmod\n")
			with self.assertRaisesRegex(ValueError, "unresolved"):
				builder["stage_lnet"](root, root, "ubuntu24.04")
			unit.write_text("ExecStop=/usr/sbin/lustre_rmmod\n")
			(root / "usr/sbin").mkdir(parents=True)
			(root / "usr/sbin/lnetctl").touch(mode=0o755)
			with self.assertRaisesRegex(ValueError, "lustre_rmmod"):
				builder["stage_lnet"](root, root, "ubuntu24.04")

	@unittest.skipUnless(shutil.which("dpkg-deb"), "needs DEB tools")
	def test_solver_tracker_retains_breaks_and_trial_dependency(self):
		name = "amlfs-lustre-client-track-azure-6.8"
		rule = "linux-image-azure-6.8 (>> 6.8.0-1074.83)"
		self.assertFalse(valid_field(name, "Breaks", rule, False))
		self.assertFalse(valid_field(builder["POLICY"], "Breaks", rule, True))
		self.assertFalse(valid_field(name, "Breaks", rule + "\n", True))
		with tempfile.TemporaryDirectory() as tmp:
			root = Path(tmp)
			payload = root / "empty"
			payload.mkdir()
			metadata = root / "packages.json"
			metadata.write_text(json.dumps({name: {
				"Package": name, "Architecture": "amd64",
				"Version": "6.8.0-1074.83+amlfs1",
				"Depends": "kmod", "Breaks": rule}}))
			script = Path(__file__).with_name("build-trial.py")
			deb = root / "tracker.deb"
			subprocess.run([sys.executable, "-B", script, metadata,
					name, payload, deb], check=True)
			query = builder["query"]
			self.assertEqual(query("dpkg-deb", "-f", deb, "Breaks"), rule)
			self.assertIn("amlfs-lustre-trial-environment",
				      query("dpkg-deb", "-f", deb, "Depends"))

	def test_el8_and_el9_allow_policy_only_not_client_compilation(self):
		for major in ("8", "9"):
			os = {"ID": "rhel", "VERSION_ID": major + ".0"}
			manifest = {"distro": "rhel" + major, "kernels": [],
				    "architecture": "x86_64"}
			with self.subTest(major=major), \
			     patch("platform.freedesktop_os_release", return_value=os), \
			     patch("platform.machine", return_value="x86_64"):
				check = builder["check_target"]
				self.assertFalse(check(manifest, policy_only=True))
				with self.assertRaisesRegex(ValueError, "unsupported"):
					check(manifest)

	@unittest.skipUnless(shutil.which("rpmbuild"), "needs RPM tools")
	def test_solver_policy_includes_dnf_filter_and_trial_guard(self):
		name = builder["POLICY"]
		script = Path(__file__).with_name("build-trial.py")
		with tempfile.TemporaryDirectory() as tmp:
			root = Path(tmp)
			payload = root / "empty"
			payload.mkdir()
			metadata = root / "packages.json"
			metadata.write_text(json.dumps({name: {
				"Name": name, "BuildArch": "x86_64",
				"Version": "2.17.0", "Release": "28.3.gc7c975e74eab.el9",
				"Requires": "module", "Provides": "policy"}}))
			rpm = root / "trial.rpm"
			subprocess.run([sys.executable, "-B", script, metadata,
					name, payload, rpm], check=True)
			files = builder["query"]("rpm", "-qlp", rpm).splitlines()
			self.assertIn("/usr/lib/python3.9/site-packages/"
				      "dnf-plugins/amlfs_lustre.py", files)
			self.assertIn("/etc/dnf/plugins/amlfs_lustre.conf", files)
			deps = builder["query"]("rpm", "-qp", "--requires", rpm)
			for dep in ("python3-dnf", "python3-hawkey",
				    "amlfs-lustre-trial-environment"):
				self.assertIn(dep, deps.splitlines())

	def test_only_rhel_policy_installs_filter(self):
		name = builder["POLICY"]
		package = builder["package"]
		with tempfile.TemporaryDirectory() as tmp, \
		     patch.dict(package.__globals__, build_rpm=Mock()):
			for distro in ("el8", "el9", "el10", "azl3"):
				root = Path(tmp) / distro
				fields = {"Name": name, "Version": "2.17.0",
					  "Release": "28.2.gc7c975e74eab." + distro,
					  "BuildArch": "x86_64",
					  "Requires": "module", "Provides": "policy"}
				package(name, fields, root, Path(tmp), False)
				config = root / "etc/dnf/plugins/amlfs_lustre.conf"
				plugins = list(root.rglob("amlfs_lustre.py"))
				if distro == "azl3":
					self.assertFalse(config.exists() or plugins)
					self.assertNotIn("python3-dnf", fields["Requires"])
				else:
					self.assertIn("enabled=1", config.read_text())
					self.assertEqual(len(plugins), 1)
					self.assertIn("python3-dnf", fields["Requires"])

	def test_tdnf_minimum_tracks_only_al3_utility_source(self):
		name = "amlfs-lustre-client-utils"
		package = builder["package"]
		with tempfile.TemporaryDirectory() as tmp, \
		     patch.dict(package.__globals__, build_rpm=Mock()):
			for build, revision, distro in ((24, 1, "azl3"), (28, 1, "azl3"),
							(28, 2, "azl3"), (28, 2, "el10")):
				release = f"{build}.{revision}.gc7c975e74eab.{distro}"
				fields = {"Name": name, "Version": "2.17.0~rc1",
					  "Release": release, "BuildArch": "x86_64"}
				root = Path(tmp) / release
				package(name, fields, root, Path(tmp), False)
				files = list(root.rglob("*.conf"))
				if distro == "el10":
					self.assertFalse(files)
					continue
				minimum = f"2.17.0~rc1-{build}"
				conf = root / "etc/tdnf/minversions.d" / f"{name}-{minimum}.conf"
				self.assertEqual(files, [conf])
				self.assertEqual(conf.read_text(), f"{name}={minimum}\n")

	@unittest.skipUnless(shutil.which("rpmbuild"), "needs RPM tools")
	def test_dkms_uses_transaction_trigger_only_on_al3(self):
		name = "amlfs-lustre-client-dkms"
		for distro in ("azl3", "el10"):
			with self.subTest(distro=distro), tempfile.TemporaryDirectory() as tmp:
				work = Path(tmp)
				src = work / "src"
				src.mkdir()
				release = f"28.1.gc7c975e74eab.{distro}"
				fields = {"Name": name, "Version": "2.17.0",
					  "Release": release, "BuildArch": "noarch"}
				builder["package"](name, fields, work / "root", work,
						   False, source=src)
				rpm, = work.glob("*.rpm")
				triggers = builder["query"]("rpm", "-qp", "--filetriggers", rpm)
				scripts = builder["query"]("rpm", "-qp", "--scripts", rpm)
				command = f"dkms-client.sh '2.17.0-{release}'"
				self.assertIn(command + " verify", scripts)
				if distro == "azl3":
					self.assertIn("-- /lib/modules", triggers)
					self.assertIn(command + " kernel", triggers)
					self.assertNotIn("postinstall scriptlet", scripts)
				else:
					self.assertFalse(triggers)
					self.assertIn(command + "\n", scripts)

	def test_rich_dependencies_only_for_rpm_policy_and_al3_kmod(self):
		name = "amlfs-lustre-client-kernel-policy"
		rule = "(module if (kernel = 0:6.6.150.1-1.azl3 and kmod))"
		self.assertTrue(valid_field(name, "Requires", rule, False))
		self.assertFalse(valid_field(name, "Conflicts", rule, True))
		self.assertFalse(valid_field(name, "Release", rule, False))
		self.assertFalse(valid_field("other", "Requires", rule, False))
		kmod = "kmod-amlfs-lustre-client-6.6.150.1-1.azl3"
		self.assertTrue(valid_field(kmod, "Requires", rule, False))
		self.assertFalse(valid_field(kmod, "Conflicts", rule, False))
		self.assertFalse(valid_field(kmod, "Requires", rule, True))
		self.assertFalse(valid_field(kmod + ".el9", "Requires", rule, False))
		for extra in ("\nRequires: extra", "%{version}"):
			self.assertFalse(valid_field(name, "Requires",
						     rule + extra, False))
			self.assertFalse(valid_field(kmod, "Requires",
						     rule + extra, False))

	def test_prebuilt_rejects_empty_policy_before_build(self):
		with tempfile.TemporaryDirectory() as tmp:
			plan = Path(tmp)
			manifest = {"distro": "azurelinux3", "kernels": [],
				    "architecture": "x86_64",
				    "kernel_coverage": [{"release": "6.6.150.1-1.azl3"}]}
			(plan / "manifest.json").write_text(json.dumps(manifest))
			(plan / "packages.json").write_text(json.dumps({
				"amlfs-lustre-client-kernel-policy": {}}))
			os = {"ID": "azurelinux", "VERSION_ID": "3.0"}
			with patch("platform.freedesktop_os_release", return_value=os), \
			     patch("platform.machine", return_value="x86_64"), \
			     self.assertRaisesRegex(ValueError, "coverage"):
				builder["build"](plan, plan / "out", prebuilt_only=True)
			self.assertFalse((plan / "out").exists())

	def test_wrong_target_rejected_before_compile(self):
		with patch("platform.freedesktop_os_release",
			   return_value={"ID": "azurelinux", "VERSION_ID": "3.0"}):
			with self.assertRaisesRegex(ValueError, "platform"):
				builder["check_target"]({
					"distro": "rhel10", "architecture": "x86_64"})

	@unittest.skipUnless(shutil.which("dpkg-deb"), "needs DEB tools")
	def test_dkms_revision_keeps_runtime_and_changes_registration(self):
		with tempfile.TemporaryDirectory() as tmp:
			plan = Path(tmp)
			modules = plan / "modules"
			modules.mkdir()
			version = "LUSTRE_VERSION = 2.17.0_28_gc7c975e\n"
			(modules / "LUSTRE-VERSION-FILE").write_text(version)
			manifest = {"distro": "ubuntu24.04", "kernels": [],
				    "include_dkms": True, "architecture":
				    subprocess.check_output(
					    ["dpkg", "--print-architecture"],
					    text=True).strip()}
			(plan / "manifest.json").write_text(json.dumps(manifest))
			for revision in (1, 2):
				native = f"2.17.0-28.{revision}.gc7c975e74eab+ubuntu24.04"
				self.check_dkms(plan, version, native)

	def check_dkms(self, plan, version, native):
		name = "amlfs-lustre-client-dkms"
		fields = {"Package": name, "Architecture": "all",
			  "Version": native, "Depends": "dkms"}
		(plan / "packages.json").write_text(json.dumps({name: fields}))
		output = plan / native
		with patch("platform.freedesktop_os_release",
			   return_value={"ID": "ubuntu", "VERSION_ID": "24.04"}):
			builder["build"](plan, output, dkms_only=True)
		archive, = output.glob("*.deb")
		dest = output / "extract"
		subprocess.run(["dpkg-deb", "-R", archive, dest], check=True)
		src = dest / "usr/share/amlfs-lustre/dkms"
		self.assertEqual((src / "LUSTRE-VERSION-FILE").read_text(),
				 version)
		self.assertIn(f'PACKAGE_VERSION="{native}"',
			      (src / "dkms.conf").read_text())
		self.assertIn(native, (dest / "DEBIAN/postinst").read_text())
		self.assertTrue((src / "amlfs-compile.sh").is_file())
		refresh = dest / "usr/lib/amlfs-lustre/refresh-kernel"
		self.assertEqual(refresh.stat().st_mode & 0o777, 0o755)
		self.assertFalse(list(dest.rglob("*.ko")))


if __name__ == "__main__":
	unittest.main()
