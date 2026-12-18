"""Unit tests for tools/gx_fdt.py: python3 -m unittest discover -s tools -p 'test_*.py'

Fixtures are FDT readings (12 channel levels + touch mask) from a damp-finger
capture session; they contain no image data.
"""

import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gx_fdt import FDT_CHANNELS, clamp, forced_up_table, legacy_up_table, up_table

DELTA = 0x14
# Clear-sensor levels of the unit the fixtures come from.
BASELINE = [178, 198, 188, 168, 185, 202, 193, 171, 183, 199, 188, 167]

# All five pressed readings (0x36) after which the old rule never saw a lift.
# Each has a channel at baseline whose touch bit is 0.
HUNG = [
    (0xF73, [145, 179, 184, 168, 136, 165, 154, 153, 140, 145, 155, 127]),
    (0xEFF, [154, 147, 132, 112, 162, 149, 133, 116, 183, 151, 130, 108]),
    (0xFFC, [178, 189, 165, 121, 138, 161, 142, 126, 141, 148, 143, 118]),
    (0xF70, [176, 196, 187, 168, 133, 137, 157, 164, 127, 145, 136, 111]),
    (0x0EF, [121, 138, 134, 113, 182, 142, 131, 126, 184, 199, 187, 163]),
]


class UpTable(unittest.TestCase):
    def test_touched_channels_get_value_plus_delta(self):
        pressed = [120] * FDT_CHANNELS
        self.assertEqual(up_table(pressed, 0xFFF, DELTA), [120 + DELTA] * FDT_CHANNELS)

    def test_untouched_channels_get_delta_minus_two(self):
        pressed = [150] * FDT_CHANNELS
        got = up_table(pressed, 0x00F, DELTA)
        self.assertEqual(got[:4], [150 + DELTA] * 4)
        self.assertEqual(got[4:], [DELTA - 2] * 8)

    def test_bit_i_maps_to_channel_i(self):
        for i in range(FDT_CHANNELS):
            got = up_table([100] * FDT_CHANNELS, 1 << i, DELTA)
            self.assertEqual(got[i], 100 + DELTA)
            self.assertEqual(sum(1 for v in got if v == DELTA - 2), FDT_CHANNELS - 1)

    def test_empty_mask_counts_as_full_touch(self):
        pressed = [130] * FDT_CHANNELS
        self.assertEqual(up_table(pressed, 0, DELTA), up_table(pressed, 0xFFF, DELTA))

    def test_bits_above_channel_count_are_ignored(self):
        pressed = [130] * FDT_CHANNELS
        self.assertEqual(
            up_table(pressed, 0xF000 | 0x0FF, DELTA), up_table(pressed, 0x0FF, DELTA)
        )

    def test_clamped_to_fe(self):
        self.assertEqual(
            up_table([0xF0] * FDT_CHANNELS, 0xFFF, DELTA), [0xFE] * FDT_CHANNELS
        )

    def test_rejects_wrong_channel_count(self):
        with self.assertRaises(ValueError):
            up_table([100] * 11, 0xFFF, DELTA)

    def test_rejects_bad_delta(self):
        with self.assertRaises(ValueError):
            up_table([100] * FDT_CHANNELS, 0xFFF, 2)

    def test_hung_readings_become_liftable(self):
        """Regression: every threshold must be reachable from the clear level."""
        for touch, pressed in HUNG:
            with self.subTest(touch=hex(touch)):
                old = legacy_up_table(pressed, DELTA)
                self.assertTrue(
                    any(t > b + 15 for t, b in zip(old, BASELINE)),
                    "fixture no longer shows the old failure",
                )
                new = up_table(pressed, touch, DELTA)
                for ch, (t, b) in enumerate(zip(new, BASELINE)):
                    if not touch & (1 << ch):
                        self.assertLess(t, b, f"untouched channel {ch} unreachable")

    def test_full_touch_matches_legacy_rule(self):
        """No behaviour change when every channel is touched."""
        pressed = HUNG[0][1]
        self.assertEqual(
            up_table(pressed, 0xFFF, DELTA), legacy_up_table(pressed, DELTA)
        )


class Helpers(unittest.TestCase):
    def test_forced_table(self):
        self.assertEqual(forced_up_table(DELTA), [DELTA - 2] * FDT_CHANNELS)

    def test_clamp_bounds(self):
        self.assertEqual(
            clamp([-5, 0, 1, 0xFE, 0xFF, 300]), [1, 1, 1, 0xFE, 0xFE, 0xFE]
        )


if __name__ == "__main__":
    unittest.main()
