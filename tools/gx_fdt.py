"""FDT threshold tables for the 55b4 capture tool (pure, no USB).

Mirrors the driver (driver/goodix55b4/goodix55b4-calib.c,
goodix55b4_fdt_up_table): a channel the touch mask marks as touched gets
value + delta, an untouched one gets delta - 2. An untouched channel sits at
its baseline, so a value + delta threshold there can never be crossed and
the finger-up event never fires (seen with damp fingers, which raise the
down event before the whole pad is in contact).
"""

FDT_CHANNELS = 12


def clamp(values):
    """Clamp threshold values to the range the MCU accepts (1..0xfe)."""
    return [max(1, min(0xFE, v)) for v in values]


def up_table(pressed, touch, delta):
    """Finger-up thresholds from a pressed FDT reading and its touch mask.

    A touch mask of 0 is treated as all channels touched (driver rule: a
    touch IRQ without channel bits counts as a full touch).
    """
    if len(pressed) != FDT_CHANNELS:
        raise ValueError(f"expected {FDT_CHANNELS} FDT values, got {len(pressed)}")
    if not 0 < delta - 2 <= 0xFE:
        raise ValueError(f"FDT delta {delta} out of range")
    mask = touch or (1 << FDT_CHANNELS) - 1
    return clamp(
        v + delta if mask & (1 << i) else delta - 2 for i, v in enumerate(pressed)
    )


def legacy_up_table(pressed, delta):
    """Previous rule (value + delta on every channel); hangs on partial touches.

    @deprecated: kept for --legacy-up-table only; use up_table.
    """
    return clamp(v + delta for v in pressed)


def forced_up_table(delta):
    """All-untouched table: the MCU answers it at once (lift watchdog)."""
    return [delta - 2] * FDT_CHANNELS
