# SPDX-License-Identifier: GPL-2.0
"""Defer uncovered standard RHEL kernels during general DNF 4 upgrades."""

import logging
from collections import defaultdict
from functools import cmp_to_key

import dnf
import hawkey

LOG = logging.getLogger("dnf")
CLIENT = "amlfs-lustre-client"
UTILS = CLIENT + "-utils"
POLICY = CLIENT + "-kernel-policy"
KMOD = "kmod-" + CLIENT + "-"
KERNEL = ("kernel", "kernel-core", "kernel-modules-core",
	  "kernel-modules", "kernel-modules-extra")


def general_upgrade(cli):
	if not cli or not cli.demands.resolving:
		return False
	# dnf-automatic requests resolution without a CLI command.
	command = cli.command
	if command is None:
		return True
	if "upgrade" not in command.aliases:
		return False
	opts = command.opts
	return not (opts.pkg_specs or opts.grp_specs or opts.filenames)


def pairing(package):
	rules = package.provides if package.name == UTILS else package.requires
	cap, = (str(r) for r in rules if str(r).startswith(CLIENT + "-compat-"))
	return cap


def exclusions(sack):
	# A local exclusion can hide the installed build but must still
	# restrict every available candidate.
	installed = sack.query(flags=hawkey.IGNORE_EXCLUDES).installed()
	modules = list(installed.filter(provides=CLIENT + "-kmod"))
	if not modules:
		return [], []
	available = sack.query().available()
	required = {CLIENT, UTILS} | {p.name for p in modules}
	sources = defaultdict(set)
	current = {}
	candidates = []
	# Policy RPMs replace one another. Only count coverage from a single
	# policy that also satisfies the installed prebuilt modules.
	retained = {str(r) for p in modules for r in p.requires
		    if str(r).startswith(POLICY + "-")}
	coverage = set()
	blocked = []
	for query in (installed, available):
		for p in query.filter(name=POLICY):
			if query is installed:
				current[p.name] = p
			elif p.evr_cmp(current[POLICY]) <= 0:
				continue
			provides = {str(r) for r in p.provides}
			if retained <= provides:
				coverage.update(provides)
			elif query is available:
				# DNF best=True also tries to upgrade the policy itself.
				blocked.append(p)
		for p in query.filter(name__glob=[CLIENT, UTILS, KMOD + "*"]):
			if query is installed:
				current[p.name] = p
			elif p.name in current and p.evr_cmp(current[p.name]) <= 0:
				continue
			cap = pairing(p)
			sources[p.name].add(cap)
			if query is available and p.name in required:
				candidates.append((p, cap))
	valid = set.intersection(*(sources[name] for name in required))
	if not valid:
		raise ValueError("no common installed client source")

	# A pin or missing fallback kmod can make a client build incomplete.
	reasons = ["%s: missing retained kernel coverage" % p for p in blocked]
	for p, cap in candidates:
		if cap not in valid:
			blocked.append(p)
			reasons.append("%s: incomplete client set or local exclusion" % p)
	latest = max(installed.filter(name="kernel-core"),
		     key=cmp_to_key(lambda a, b: a.evr_cmp(b)))
	deferred = set()
	for core in available.filter(name="kernel-core", arch=latest.arch):
		if core.evr_cmp(latest) <= 0:
			continue
		abi, = (str(r).split(" = ", 1)[1] for r in core.provides
			if str(r).startswith("kernel-uname-r = "))
		if POLICY + "-" + abi not in coverage:
			reason = "no eligible kernel policy"
		elif not sources[KMOD + abi] & valid:
			reason = "no compatible kmod in enabled repositories"
		else:
			continue
		if core.evr not in deferred:
			deferred.add(core.evr)
			reasons.append("kernel %s: %s" % (abi, reason))
	if deferred:
		blocked.extend(p for p in available.filter(name=list(KERNEL),
							   arch=latest.arch)
			       if p.evr in deferred)
	return blocked, reasons


class AmlfsLustre(dnf.Plugin):
	name = "amlfs_lustre"

	def sack(self):
		# Collect all decisions before mutating the sack. RPM requirements
		# remain authoritative even if metadata or DNF's API changes.
		try:
			if not general_upgrade(self.cli):
				return
			blocked, reasons = exclusions(self.base.sack)
			if not blocked:
				return
			self.base.sack.add_excludes(blocked)
		except Exception as error:
			LOG.warning("AMLFS: filter unavailable; relying on RPM "
				    "dependencies: %s", error)
			return
		for reason in reasons:
			LOG.warning("AMLFS: deferring %s", reason)
