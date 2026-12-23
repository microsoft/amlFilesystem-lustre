#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Assemble isolated solver trials from Clients metadata and staged files.

No signing or publication. The trial-only dependency must be
supplied separately by the disposable test environment.
"""

import argparse
import json
import re
import shutil
import tempfile
from pathlib import Path

from native_archive import (APT_TRACKERS, build_deb, build_rpm,
			    install_dnf_filter, valid_field)


def stage_dkms(source, root, version):
	"""Install a clean source export with a per-package DKMS cache key."""
	config = (source / "debian/dkms.conf.in").read_text()
	if (source / ".git").exists() or '@UPVERSION@' not in config:
		raise ValueError("expected a clean Lustre client source export")
	dest = root / "usr/src" / ("lustre-client-modules-" + version)
	shutil.copytree(source, dest, symlinks=True)
	with (dest / "dkms.conf").open("x") as output:
		output.write(config.replace("@UPVERSION@", version))


def main():
	parser = argparse.ArgumentParser(description=__doc__)
	parser.add_argument("metadata", type=Path)
	parser.add_argument("package")
	parser.add_argument("payload", type=Path)
	parser.add_argument("output", type=Path)
	args = parser.parse_args()
	fields = json.loads(args.metadata.read_text())[args.package]
	deb = "Package" in fields
	name = fields["Package" if deb else "Name"]
	if name != args.package or not re.fullmatch(r"[a-zA-Z0-9+_.-]+", name):
		parser.error("package name does not match metadata")
	requires = "Depends" if deb else "Requires"
	fields[requires] = ", ".join(filter(None, [
		fields.get(requires), "amlfs-lustre-trial-environment"]))
	for key, value in fields.items():
		if key not in {"Name", "Package", "Version", "Release", "BuildArch",
			       "Architecture", requires, "Provides", "Conflicts",
			       "Breaks"}:
			parser.error(f"unexpected native field: {key}")
		if not valid_field(name, key, value, deb):
			parser.error(f"invalid native field: {key}")
	version = fields["Version"]
	if not deb:
		version += "-" + fields["Release"]
	if name in APT_TRACKERS or name in (
		"amlfs-lustre-client", "amlfs-lustre-client-kernel-policy"
	):
		if any(args.payload.iterdir()):
			parser.error("expected an empty metapackage or policy input")
	with tempfile.TemporaryDirectory() as temp:
		root = Path(temp) / "root"
		artifact = Path(temp) / ("trial.deb" if deb else "trial.rpm")
		if name == "amlfs-lustre-client-dkms":
			stage_dkms(args.payload, root, version)
		else:
			shutil.copytree(args.payload, root, symlinks=True)
		if not deb and name == "amlfs-lustre-client-kernel-policy" and fields.get("Provides"):
			install_dnf_filter(root, fields)
		header = "".join(f"{k}: {v}\n" for k, v in fields.items())
		if deb:
			build_deb(root, header, artifact,
				  name == "amlfs-lustre-client-kernel-policy")
		else:
			build_rpm(root, header, artifact)
		with artifact.open("rb") as src, args.output.open("xb") as dest:
			shutil.copyfileobj(src, dest)


if __name__ == "__main__":
	main()
