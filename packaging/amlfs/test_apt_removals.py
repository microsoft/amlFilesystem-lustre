# SPDX-License-Identifier: GPL-2.0
"""Exercise the packaged APT hook without touching the host package database."""

import subprocess
import sys
import unittest
from pathlib import Path


HOOK = Path(__file__).with_name("check-apt-removals")
IMAGE = "linux-image-6.8.0-1074-azure"
MODULE = "linux-modules-amlfs-lustre-6.8.0-1074-azure"


def invoke(actions, header="VERSION 2\nOption=value\n\n"):
	return subprocess.run([sys.executable, HOOK], text=True,
			      input=header + actions, capture_output=True)


class AptRemovalTest(unittest.TestCase):
	def test_full_upgrade_cannot_discard_either_side_of_tracking(self):
		for family in ("azure-6.8", "azure-lts-24.04"):
			tracker = f"amlfs-lustre-client-track-{family}"
			image = "linux-image-" + family
			for remove, update in ((tracker, image), (image, tracker)):
				result = invoke(f"{remove} 1 > - **REMOVE**\n"
						f"{update} 1 < 2 /update.deb\n")
				self.assertNotEqual(result.returncode, 0)
				self.assertIn("apt upgrade", result.stderr)

	def test_tracker_removal_and_unrelated_updates_are_allowed(self):
		tracker = "amlfs-lustre-client-track-azure-6.8"
		remove = f"{tracker} 1 > - **REMOVE**\n"
		self.assertEqual(invoke(remove).returncode, 0)
		other = "linux-image-azure-lts-24.04 1 < 2 /other.deb\n"
		self.assertEqual(invoke(remove + other).returncode, 0)
		update = (f"{tracker} 1 < 2 /tracker.deb\n"
			  "linux-azure-6.8 1 < 2 /meta.deb\n")
		self.assertEqual(invoke(remove + update).returncode, 0)

	def test_dropping_tracker_cannot_add_uncovered_image(self):
		remove = "amlfs-lustre-client-track-azure-6.8 1 > - **REMOVE**\n"
		image = f"{IMAGE} - < 1 /image.deb\n"
		module = f"{MODULE} - < 1 /module.deb\n"
		self.assertNotEqual(invoke(remove + image).returncode, 0)
		self.assertEqual(invoke(remove + image + module).returncode, 0)
		self.assertEqual(invoke(image).returncode, 0)

	def test_full_upgrade_must_not_drop_fallback(self):
		result = invoke(f"{MODULE} 24 > - **REMOVE**\n"
				"amlfs-lustre-client-utils 24 < 28 /utils.deb\n")
		self.assertNotEqual(result.returncode, 0)
		self.assertIn("6.8.0-1074-azure", result.stderr)

	def test_ordinary_upgrade_and_kernel_retirement(self):
		result = invoke(f"{MODULE} 24 < 28 /modules.deb\n"
				f"{MODULE} 24 < 28 **CONFIGURE**\n")
		self.assertEqual(result.returncode, 0)
		result = invoke(f"{MODULE} 24 > - **REMOVE**\n"
				f"{IMAGE} 1 > - **REMOVE**\n")
		self.assertEqual(result.returncode, 0)

	def test_dkms_removal_requires_client_removal(self):
		remove = "amlfs-lustre-client-dkms 24 > - **REMOVE**\n"
		self.assertNotEqual(invoke(remove).returncode, 0)
		result = invoke(remove +
				"amlfs-lustre-client 24 > - **REMOVE**\n"
				"amlfs-lustre-client-utils 24 > - **REMOVE**\n")
		self.assertEqual(result.returncode, 0)

	def test_teardown_after_metapackage_removal(self):
		client = "amlfs-lustre-client 24 > - **REMOVE**\n"
		utils = "amlfs-lustre-client-utils 24 > - **REMOVE**\n"
		replace = "amlfs-lustre-client-utils - < 28 /utils.deb\n"
		self.assertEqual(invoke(client).returncode, 0)
		for provider in (MODULE, "amlfs-lustre-client-dkms"):
			with self.subTest(provider=provider):
				remove = f"{provider} 24 > - **REMOVE**\n"
				self.assertNotEqual(invoke(remove).returncode, 0)
				self.assertEqual(invoke(remove + utils).returncode, 0)
				self.assertNotEqual(invoke(remove + utils + replace).returncode, 0)

	def test_reject_unknown_protocol_or_truncated_action(self):
		self.assertNotEqual(invoke("", "VERSION 3\n\n").returncode, 0)
		self.assertNotEqual(invoke(f"{MODULE} 24 >").returncode, 0)


if __name__ == "__main__":
	unittest.main()
