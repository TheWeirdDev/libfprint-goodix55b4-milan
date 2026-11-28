/*
 * Goodix 55b4 — absolute finger-on check for the open-time FDT baseline
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#pragma once

#include <glib.h>

#include "goodix55b4-writer.h"

/* The open captures the no-finger ("setup") frame every later image is
 * corrected against. The MCU's touch flags are relative: when a finger is
 * already resting on the sensor as the device opens (e.g. touched to wake
 * the lock screen) the MCU takes it as its reference and reports
 * "untouched" (IRQ 0x0180, touch 0), so the setup frame holds the finger and
 * every match of that open fails with score -4 (almost no correspondences).
 *
 * The raw FDT values are absolute, though: a finger lowers them. Compared
 * with the last clear reading of this unit, clear readings stay within 4
 * counts on every channel, finger-on ones drop 53..66 (113 opens of one
 * unit, 2026-10-26..11-28). The reference is the last clear reading, kept
 * at <state dir>/GOODIX55B4_BASELINE_FILE. */

#define GOODIX55B4_BASELINE_CHANNELS (12)
#define GOODIX55B4_BASELINE_FILE "clear-baseline.bin"

/* A channel this many counts below the reference means a finger. */
#define GOODIX55B4_BASELINE_MAX_DROP (24)
/* The reference is rewritten when a clear reading differs from it by this
 * much on some channel: follows drift without a write per open. */
#define GOODIX55B4_BASELINE_UPDATE_DELTA (3)

typedef struct
{
  guint8 values[GOODIX55B4_BASELINE_CHANNELS];
} Goodix55b4Baseline;

typedef enum {
  GOODIX55B4_BASELINE_NO_REFERENCE, /* nothing to compare with */
  GOODIX55B4_BASELINE_CLEAR,
  GOODIX55B4_BASELINE_FINGER,
} Goodix55b4BaselineVerdict;

/* Compares `values` with `reference` (NULL: none yet). *max_drop (may be
 * NULL) receives the largest per-channel drop below the reference, 0 when
 * every channel is at or above it. */
Goodix55b4BaselineVerdict goodix55b4_baseline_check (
  const Goodix55b4Baseline *reference,
  const guint8              values[GOODIX55B4_BASELINE_CHANNELS],
  guint                    *max_drop);

/* TRUE when a reading judged clear should become the new reference. */
gboolean goodix55b4_baseline_should_update (
  const Goodix55b4Baseline *reference,
  const guint8              values[GOODIX55B4_BASELINE_CHANNELS]);

/* FALSE with G_FILE_ERROR_NOENT when there is none; G_IO_ERROR_INVALID_DATA
 * for a damaged file. */
gboolean goodix55b4_baseline_load (const char         *path,
                                   Goodix55b4Baseline *out,
                                   GError            **error);
gboolean goodix55b4_baseline_save (const char               *path,
                                   const Goodix55b4Baseline *baseline,
                                   GError                  **error);

/* Feature flag: GOODIX55B4_BASELINE_CHECK=0 restores the flag-only check
 * (no reference is read or written). On by default. */
gboolean goodix55b4_baseline_check_enabled (void);

/* Writes queued Goodix55b4Baseline items (key ignored) to `path`. */
Goodix55b4Writer *goodix55b4_baseline_writer_new (const char *path);
