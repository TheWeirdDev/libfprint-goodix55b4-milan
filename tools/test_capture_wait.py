"""wait_finger_up lift watchdog, against a scripted fake device (needs pyusb)."""

import importlib.util
import os
import sys
import unittest

if importlib.util.find_spec("usb") is None:  # the tool cannot run without it either
    raise unittest.SkipTest("pyusb not installed")

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import capture_dataset_55b4 as cap
import usb.core

CLEAR = [178, 198, 188, 168, 185, 202, 193, 171, 183, 199, 188, 167]
UP = [150] * 12


class FakeDev:
    """Replays (irq, touch, values) tuples; None raises a USB timeout."""

    def __init__(self, script):
        self.script = list(script)
        self.calls = []
        self.logs = []

    def fdt(self, cmd, op, thresholds, timeout_ms, ack_timeout_ms=None):
        self.calls.append((cmd, list(thresholds), timeout_ms))
        step = self.script.pop(0)
        if step is None:
            raise usb.core.USBTimeoutError("timeout")
        return step

    def log(self, kind, **kw):
        self.logs.append((kind, kw))


class WaitFingerUp(unittest.TestCase):
    def test_lift_event_returns_next_down_table(self):
        dev = FakeDev([(cap.IRQ_UP, 0, CLEAR)])
        self.assertEqual(cap.wait_finger_up(dev, UP), CLEAR)
        self.assertEqual(dev.calls, [(cap.CMD_FDT_UP, UP, cap.UP_WATCHDOG_MS)])

    def test_watchdog_rearms_once_with_untouched_table(self):
        dev = FakeDev([None, (cap.IRQ_UP, 0, CLEAR)])
        self.assertEqual(cap.wait_finger_up(dev, UP), CLEAR)
        forced = [cap.FDT_UP_DELTA - 2] * 12
        self.assertEqual(dev.calls[1][:2], (cap.CMD_FDT_UP, forced))
        self.assertEqual(dev.calls[1][2], 60000)
        self.assertEqual(dev.logs[0][0], "fdt-rearm")
        self.assertEqual(dev.logs[0][1]["reason"], "up-watchdog")

    def test_second_timeout_propagates(self):
        dev = FakeDev([None, None])
        with self.assertRaises(usb.core.USBTimeoutError):
            cap.wait_finger_up(dev, UP)

    def test_without_watchdog_timeout_propagates(self):
        dev = FakeDev([None])
        with self.assertRaises(usb.core.USBTimeoutError):
            cap.wait_finger_up(dev, UP, watchdog=False)
        self.assertEqual(dev.calls[0][2], 60000)

    def test_unexpected_irq_rearms_same_table(self):
        dev = FakeDev([(0x0100, 0, CLEAR), (cap.IRQ_UP, 0, CLEAR)])
        cap.wait_finger_up(dev, UP)
        self.assertEqual([c[1] for c in dev.calls], [UP, UP])


if __name__ == "__main__":
    unittest.main()
