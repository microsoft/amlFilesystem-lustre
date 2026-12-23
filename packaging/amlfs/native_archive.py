# SPDX-License-Identifier: GPL-2.0
"""Native archive writers shared by the solver and source build trials."""

import re
import shutil
import subprocess
from pathlib import Path

DNF_PYTHON = {"el8": "3.6", "el9": "3.9", "el10": "3.12"}
APT_TRACKERS = {"amlfs-lustre-client-track-" + family
		for family in ("azure-6.8", "azure-lts-24.04")}


def valid_field(name, key, value, deb):
	"""Allow RPM rich dependencies on policy relations and AL3 kmod requirements."""
	if key == "Breaks":
		return deb and name in APT_TRACKERS and re.fullmatch(
			r"[a-z0-9., ()<>-]+", value)
	policy = name == "amlfs-lustre-client-kernel-policy"
	al3_kmod = name.startswith("kmod-amlfs-lustre-client-") and name.endswith(".azl3")
	rich = not deb and ((policy and key in ("Requires", "Conflicts")) or
			    (al3_kmod and key == "Requires"))
	pattern = r"[A-Za-z0-9.:,+~_ ()=-]+" if rich else r"[A-Za-z0-9.:,+~_ =-]+"
	return key.isalpha() and re.fullmatch(pattern, value)


def install_apt_check(root):
	"""Ship the check and its registration together, not as user config."""
	hook = "/usr/lib/amlfs-lustre/check-apt-removals"
	dest = root / hook.lstrip("/")
	dest.parent.mkdir(parents=True)
	shutil.copyfile(Path(__file__).with_name("check-apt-removals"), dest)
	dest.chmod(0o755)
	config = root / "etc/apt/apt.conf.d/90amlfs-lustre"
	config.parent.mkdir(parents=True)
	config.write_text(f'DPkg::Pre-Install-Pkgs {{ "{hook}"; }};\n'
			  f'DPkg::Tools::Options::{hook}::Version "2";\n')


def install_dnf_filter(root, fields):
	"""Use the target DNF interpreter, not the builder's Python version."""
	python = DNF_PYTHON.get(fields["Release"].rsplit(".", 1)[-1])
	if not python:
		return
	if not fields.get("Provides") or not fields.get("Requires"):
		raise ValueError("missing RHEL kernel coverage policy")
	plugins = root / f"usr/lib/python{python}/site-packages/dnf-plugins"
	plugins.mkdir(parents=True)
	shutil.copyfile(Path(__file__).with_name("amlfs_lustre.py"),
			plugins / "amlfs_lustre.py")
	config = root / "etc/dnf/plugins/amlfs_lustre.conf"
	config.parent.mkdir(parents=True)
	config.write_text("[main]\nenabled=1\n")
	fields["Requires"] += ", python3-dnf, python3-hawkey"


def build_deb(root, header, output, policy, scripts=None):
	control = root / "DEBIAN"
	control.mkdir(exist_ok=True)
	(control / "control").write_text(
		header + "Maintainer: Azure Managed Lustre <amlfs@microsoft.com>\n"
		"Description: AMLFS package trial (not for deployment)\n")
	configs = [f"/{p.relative_to(root)}\n" for p in (root / "etc").rglob("*")
		   if p.is_file() and not p.is_symlink()]
	if configs:
		(control / "conffiles").write_text("".join(sorted(configs)))
	if policy:
		install_apt_check(root)
	for action, body in (scripts or {}).items():
		path = control / action
		path.write_text("#!/bin/bash\nset -eu\n" + body + "\n")
		path.chmod(0o755)
	subprocess.run(["dpkg-deb", "--root-owner-group", "--build", root,
			output], check=True)


def build_rpm(root, header, output, scripts=None, azure_kmod=False):
	# Disable RPM post-processing, not shared library discovery.
	spec = root.parent / "package.spec"
	files = []
	for entry in sorted(root.rglob("*")):
		if entry.is_dir() and not entry.is_symlink():
			continue
		name = "/" + str(entry.relative_to(root))
		if not re.fullmatch(r"/[A-Za-z0-9_+./@~-]+", name):
			raise ValueError(f"unsupported RPM file name: {name}")
		prefix = "%config(noreplace) " if name.startswith("/etc/") else ""
		files.append(prefix + name)
	options = ""
	if scripts is None:
		options = "AutoReqProv: no\n"
	elif azure_kmod:
		# As in lustre.spec.in, Azure Linux supplies an exact kernel
		# EVR but no RPM ksym() capabilities.
		options = "%global __requires_exclude ^ksym\\\\(\n"
	elif (root / "usr/share/amlfs-lustre/dkms").is_dir():
		tree = "^/usr/share/amlfs-lustre/dkms/.*$\n"
		options = ("%global __requires_exclude_from " + tree +
			   "%global __provides_exclude_from " + tree)
	actions = ""
	for key, body in (scripts or {}).items():
		paths = " -- /lib/modules" if key == "transfiletriggerin" else ""
		actions += f"%{key} -p /bin/bash{paths}\nset -eu\n{body}\n"
	spec.write_text(header + options + """\
Summary: AMLFS package trial (not for deployment)
License: GPL-2.0-only AND LGPL-2.1-or-later
%global __os_install_post %{nil}
%global debug_package %{nil}
%description
Isolated package trial, not signed for deployment.
%install
mkdir -p "%{buildroot}"
cp -a "%{_topdir}/root/." "%{buildroot}/"
""" + actions + "%files\n%defattr(-,root,root)\n" + "\n".join(files) + "\n")
	subprocess.run(["rpmbuild", "-bb", "--define", f"_topdir {root.parent}",
			"--define", "_build_id_links none", spec], check=True)
	rpm, = (root.parent / "RPMS").rglob("*.rpm")
	shutil.copyfile(rpm, output)
