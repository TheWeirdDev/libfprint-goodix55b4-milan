#!/usr/bin/env python3
"""Tests for scripts/integrate.py: the device IDs it moves from libfprint's
"unsupported" lists to the goodix55b4 driver, and that it can run twice.

With LIBFPRINT_SRC set to a libfprint git checkout, the edits are made on
the files of the pinned release (REV in scripts/build-local.sh), as the
packages do. Without it, a small stand-in tree in the same format is used.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "scripts"))
import integrate  # noqa: E402

FILES = ("meson.build", "libfprint/meson.build", "tests/meson.build",
         "libfprint/fprint-list-udev-hwdb.c", "data/autosuspend.hwdb")


def pinned_rev():
    with open(os.path.join(ROOT, "scripts", "build-local.sh")) as f:
        return re.search(r"^REV=([0-9a-f]{40})", f.read(), re.M).group(1)


def driver_pids():
    """PIDs in id_table of driver/goodix55b4/goodix55b4.c, in order."""
    with open(os.path.join(ROOT, "driver", "goodix55b4", "goodix55b4.c")) as f:
        src = f.read()
    table = src[src.index("id_table[] = {"):]
    table = table[:table.index("};")]
    return tuple(re.findall(r"\.vid = 0x27c6, \.pid = 0x([0-9a-f]{4})", table))


STAND_IN = {
    "meson.build": "drivers_info = {\n    'goodixmoc': {},\n}\n",
    "libfprint/meson.build": "driver_sources = {\n}\ndrivers_cflags = []\n",
    "tests/meson.build": "drivers_tests = {\n    'egis_etu905': {},\n}\n",
    "libfprint/fprint-list-udev-hwdb.c":
        "static const FpIdEntry allowlist_id_table[] = {\n"
        "  { .vid = 0x27c6, .pid = 0x5584 },\n"
        "  { .vid = 0x27c6, .pid = 0x55a2 },\n"
        "  { .vid = 0x27c6, .pid = 0x55a4 },\n"
        "  { .vid = 0x27c6, .pid = 0x55b4 },\n",
    "data/autosuspend.hwdb":
        "# Supported by libfprint driver goodixmoc\nusb:v27C6p5840*\n"
        " ID_AUTOSUSPEND=1\n ID_PERSIST=0\n\n"
        "# Known unsupported devices\nusb:v27C6p5584*\nusb:v27C6p55A2*\n"
        "usb:v27C6p55A4*\nusb:v27C6p55B4*\nusb:v27C6p5740*\n"
        " ID_AUTOSUSPEND=1\n ID_PERSIST=0\n",
}


class Integrate(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="integrate-test-")
        self.addCleanup(shutil.rmtree, self.tmp)
        src = os.environ.get("LIBFPRINT_SRC")
        for rel in FILES:
            os.makedirs(os.path.dirname(os.path.join(self.tmp, rel)) or self.tmp,
                        exist_ok=True)
            if src:
                text = subprocess.run(
                    ["git", "-C", src, "show", "%s:%s" % (pinned_rev(), rel)],
                    check=True, capture_output=True, text=True).stdout
            else:
                text = STAND_IN[rel]
            with open(os.path.join(self.tmp, rel), "w") as f:
                f.write(text)
        self.real = bool(src)

    def run_integrate(self):
        subprocess.run([sys.executable, "-I",
                        os.path.join(ROOT, "scripts", "integrate.py"), self.tmp],
                       check=True, capture_output=True, text=True)

    def read(self, rel):
        with open(os.path.join(self.tmp, rel)) as f:
            return f.read()

    def snapshot(self):
        return {rel: self.read(rel) for rel in FILES}

    # ---------------------------------------------------------------------

    def test_pids_match_driver_id_table(self):
        self.assertEqual(integrate.PIDS, driver_pids())
        self.assertIn("55a4", integrate.PIDS)

    def test_hwdb_block(self):
        self.run_integrate()
        hwdb = self.read("data/autosuspend.hwdb")
        block = ("# Supported by libfprint driver goodix55b4\n" +
                 "".join("usb:v27C6p%s*\n" % p.upper() for p in driver_pids()) +
                 " ID_AUTOSUSPEND=1\n ID_PERSIST=0\n\n"
                 "# Supported by libfprint driver goodixmoc\n")
        self.assertEqual(hwdb.count("# Supported by libfprint driver goodix55b4"), 1)
        self.assertIn(block, hwdb)
        # Each ID appears exactly once, in our block.
        for pid in driver_pids():
            self.assertEqual(hwdb.count("usb:v27C6p%s*" % pid.upper()), 1, pid)
        # Neighbours in the unsupported list are left alone.
        self.assertIn("usb:v27C6p55A2*", hwdb)
        self.assertIn("usb:v27C6p5740*", hwdb)

    def test_unsupported_list(self):
        self.run_integrate()
        c = self.read("libfprint/fprint-list-udev-hwdb.c")
        for pid in driver_pids():
            self.assertNotIn(".pid = 0x%s" % pid, c)
        self.assertIn(".pid = 0x55a2", c)

    def test_build_files(self):
        self.run_integrate()
        self.assertIn("'goodix55b4': { 'helper': ['openssl'] }",
                      self.read("meson.build"))
        lib = self.read("libfprint/meson.build")
        self.assertEqual(lib.count("subdir('drivers/goodix55b4')"), 1)
        self.assertEqual(lib.count("drivers_cflags += goodix55b4_cflags"), 1)
        self.assertNotIn("'egis_etu905': {},", self.read("tests/meson.build"))
        self.assertTrue(os.path.isfile(os.path.join(
            self.tmp, "libfprint", "drivers", "goodix55b4", "goodix55b4.c")))

    def test_idempotent(self):
        self.run_integrate()
        first = self.snapshot()
        self.run_integrate()
        self.assertEqual(self.snapshot(), first)

    def test_upgrades_block_of_earlier_release(self):
        # A tree integrated by the previous release (55b4 and 5584 only)
        # must end up exactly like a fresh one.
        self.run_integrate()
        fresh = self.read("data/autosuspend.hwdb")
        old = fresh.replace("usb:v27C6p55A4*\n", "", 1)
        old = old.replace("# Known unsupported devices\n",
                          "# Known unsupported devices\nusb:v27C6p55A4*\n", 1)
        self.assertNotEqual(old, fresh)
        with open(os.path.join(self.tmp, "data", "autosuspend.hwdb"), "w") as f:
            f.write(old)
        self.run_integrate()
        self.assertEqual(self.read("data/autosuspend.hwdb"), fresh)

    def test_hwdb_order_follows_generator(self):
        # fprint-list-udev-hwdb prints a driver's IDs in id_table order, and
        # libfprint's udev-hwdb test compares that with data/autosuspend.hwdb.
        self.run_integrate()
        hwdb = self.read("data/autosuspend.hwdb")
        start = hwdb.index("# Supported by libfprint driver goodix55b4\n")
        lines = hwdb[start:].split("\n")[1:1 + len(driver_pids())]
        self.assertEqual(lines, ["usb:v27C6p%s*" % p.upper() for p in driver_pids()])


if __name__ == "__main__":
    unittest.main(verbosity=2)
