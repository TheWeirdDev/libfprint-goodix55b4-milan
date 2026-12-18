#!/usr/bin/env python3
"""Which driver libfprint binds a Goodix USB ID to, with no hardware.

tests/fixtures/27c6-55a4.umockdev is the sysfs record of a real 27c6:55a4
(Lenovo ThinkBook 14 G2 ITL; umockdev-record reads sysfs only). The sibling
IDs are made from it by changing the product ID, and 27c6:55a2 (a different
Goodix part, still unsupported) checks that the driver does not take every
Goodix ID. Each case runs tests/goodix55b4-enum under umockdev-run.

  test_usb_ids.py ENUM_BINARY
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
FIXTURE = os.path.join(HERE, "fixtures", "27c6-55a4.umockdev")
ENUM = None


def fixture_for(pid):
    """The 55a4 record with its product ID changed to `pid` (hex string)
    everywhere the sensor's entry holds it: the device node and sysfs
    descriptors (little-endian), idProduct, and the udev properties."""
    with open(FIXTURE) as f:
        text = f.read()
    # Only the sensor's own entry (the first P: block) is changed.
    head, sep, rest = text.partition("\nP: ")
    le = pid[2:4].upper() + pid[0:2].upper()
    head = head.replace("C627A455", "C627" + le)
    head = re.sub(r"(?m)^(A: idProduct=|E: ID_MODEL_ID=|E: ID_USB_MODEL_ID=)55a4",
                  r"\g<1>" + pid, head)
    head = head.replace("E: PRODUCT=27c6/55a4/", "E: PRODUCT=27c6/%s/" % pid)
    if pid != "55a4":
        assert "55a4" not in head.lower().replace("27c6/", ""), "ID left behind"
    return head + sep + rest


class UsbIds(unittest.TestCase):
    def enumerate(self, pid):
        with tempfile.NamedTemporaryFile("w", suffix=".umockdev", delete=False) as f:
            f.write(fixture_for(pid))
        self.addCleanup(os.unlink, f.name)
        env = dict(os.environ)
        # umockdev preloads itself; ASan must then not insist on coming first.
        env["ASAN_OPTIONS"] = env.get("ASAN_OPTIONS", "") + ":verify_asan_link_order=0"
        env.setdefault("G_MESSAGES_DEBUG", "")
        out = subprocess.run(
            ["umockdev-run", "-d", f.name, "--", ENUM],
            check=True, capture_output=True, text=True, env=env, timeout=60)
        return out.stdout

    def assertBinds(self, pid):
        out = self.enumerate(pid)
        self.assertRegex(out, r"(?m)^goodix55b4 Goodix 55x4 Fingerprint Sensor \(Milan\)$")
        self.assertIn("count 1", out)

    def test_fixture_is_55a4(self):
        with open(FIXTURE) as f:
            text = f.read()
        self.assertIn("A: idVendor=27c6\\n", text)
        self.assertIn("A: idProduct=55a4\\n", text)
        self.assertRegex(text, r"N: bus/usb/\d+/\d+=12010002[0-9A-F]{6}40C627A455")

    def test_55a4_binds(self):
        self.assertBinds("55a4")

    def test_55b4_binds(self):
        self.assertBinds("55b4")

    def test_5584_binds(self):
        self.assertBinds("5584")

    def test_swap_changes_every_copy(self):
        for pid in ("55b4", "5584", "55a2"):
            head = fixture_for(pid).partition("\nP: ")[0]
            le = pid[2:4].upper() + pid[0:2].upper()
            self.assertEqual(head.count("C627" + le), 2, pid)  # N: and H:
            self.assertNotIn("C627A455", head)

    def test_55a2_does_not_bind(self):
        out = self.enumerate("55a2")
        self.assertNotIn("goodix55b4", out)
        self.assertIn("count 0", out)


if __name__ == "__main__":
    if len(sys.argv) < 2 or not os.access(sys.argv[1], os.X_OK):
        sys.exit(__doc__)
    if shutil.which("umockdev-run") is None:
        print("1..0 # SKIP umockdev-run not installed")
        sys.exit(77)
    ENUM = sys.argv.pop(1)
    unittest.main(verbosity=2)
