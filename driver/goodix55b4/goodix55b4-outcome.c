/*
 * Goodix 55b4 — decisions on a scan's outcome around the Milan engine
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#define FP_COMPONENT "goodix55b4"

#include "goodix55b4-outcome.h"

#include "drivers_api.h"

gboolean
goodix55b4_lift_check_enabled (void)
{
  const char *v = g_getenv ("GOODIX55B4_LIFT_CHECK");

  if (g_strcmp0 (v, "0") == 0)
    return FALSE;
  if (v && *v && g_strcmp0 (v, "1") != 0)
    fp_warn ("unknown GOODIX55B4_LIFT_CHECK '%s', keeping the check on", v);
  return TRUE;
}

GError *
goodix55b4_pressed_retry (gboolean enabled, guint16 touch)
{
  if (!enabled || touch != 0)
    return NULL;
  /* What fpi_device_retry_new_msg() builds, through public API only, so
   * the unit tests can link this file against the installed library. */
  return g_error_new_literal (FP_DEVICE_RETRY, FP_DEVICE_RETRY_TOO_SHORT,
                              "The finger left before the image was read; "
                              "touch the sensor again");
}

gboolean
goodix55b4_best_gallery_score (const GoodixMilanRuntimeOutput *out,
                               gint32                         *score)
{
  gboolean found = FALSE;
  gint32 best = G_MININT32;

  g_return_val_if_fail (out != NULL, FALSE);
  g_return_val_if_fail (score != NULL, FALSE);

  if (!out->gallery_results)
    return FALSE;
  for (guint i = 0; i < out->gallery_results->len; i++)
    {
      const GoodixMilanRuntimeGalleryResult *r =
        g_ptr_array_index (out->gallery_results, i);

      if (!r->valid || !r->evaluated)
        continue;
      if (!found || r->score > best)
        best = r->score;
      found = TRUE;
    }
  if (found)
    *score = best;
  return found;
}
