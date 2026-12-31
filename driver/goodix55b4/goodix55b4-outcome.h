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

/* Feature flag: GOODIX55B4_CANCEL_GUARD=0 lets a cancel drop an image or
 * "pressed" reading in flight, as before. On by default. */
gboolean goodix55b4_cancel_guard_enabled (void);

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

/* A no-match on a poor image is more often a bad touch than a wrong finger.
 * Of 255 attempts logged on one unit (2026-11-22..12-10), those with engine
 * quality below 60 ended as no-match 59% of the time (17 of 29), those at
 * 60 or above 6% (14 of 226). Such a no-match is reported as a retry, which
 * does not use up one of pam_fprintd's tries. Matches are never changed.
 *
 * A retry gives another attempt, so this is capped per device open (one
 * fprintd claim, i.e. one PAM conversation): at most
 * GOODIX55B4_QUALITY_RETRIES_PER_OPEN extra attempts, all on poor images.
 * In the reference dataset 14 of 120 impostor touches were below 60, and no
 * impostor touch scored above -4 (a match needs > 0). */
#define GOODIX55B4_QUALITY_RETRY_BELOW      (60)
#define GOODIX55B4_QUALITY_RETRIES_PER_OPEN (2)

/* Feature flag: GOODIX55B4_QUALITY_RETRY=0 reports every no-match as one.
 * On by default. */
gboolean goodix55b4_quality_retry_enabled (void);

/* TRUE when this identify/verify result should be reported as a retry
 * instead of a no-match: enabled, status NO_MATCH, quality below
 * GOODIX55B4_QUALITY_RETRY_BELOW and *retries_left > 0, which it then
 * decrements. */
gboolean goodix55b4_quality_retry (gboolean                 enabled,
                                   GoodixMilanRuntimeStatus status,
                                   gint                     quality,
                                   guint                   *retries_left);
