/*
 * Goodix 55b4 — decisions on a scan's outcome around the Milan engine
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#pragma once

#include <glib.h>

#include "milan/runtime.h"

/* After the image, the scan takes a "pressed" FDT reading. When it shows
 * no touched channel at all, the finger had left by the time the image was
 * read: the frame holds a brush or nothing. Of the attempts logged on one
 * unit (2026-11-29..12-08) both such frames (quality 18 and 30) ended as a
 * no-match, while none of 118 matches had one. A no-match counts against
 * pam_fprintd's tries; a retry does not.
 *
 * Only the touch mask is used: one genuine match had IRQ 0x0100 (no touch
 * flag) with channels 0xec0 still touched, so the IRQ bit alone would have
 * thrown it away. */

/* Feature flag: GOODIX55B4_LIFT_CHECK=0 sends such frames to the engine as
 * before. On by default. */
gboolean goodix55b4_lift_check_enabled (void);

/* A FP_DEVICE_RETRY_TOO_SHORT error when the check is enabled and `touch`
 * (the pressed reading's channel mask) is empty, NULL otherwise. */
GError *goodix55b4_pressed_retry (gboolean enabled,
                                  guint16  touch);

/* The best score among the evaluated, valid gallery entries. For a match
 * the engine's own `out->score` is the winner's; for a no-match it is the
 * score of the LAST entry tried, which hides a near miss on another finger.
 * FALSE (and *score untouched) when no entry was evaluated: the caller keeps
 * `out->score` (enroll, or an empty gallery). */
gboolean goodix55b4_best_gallery_score (const GoodixMilanRuntimeOutput *out,
                                        gint32                         *score);
