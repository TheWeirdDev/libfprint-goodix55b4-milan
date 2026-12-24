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

static gboolean
flag_enabled (const char *name)
{
  const char *v = g_getenv (name);

  if (g_strcmp0 (v, "0") == 0)
    return FALSE;
  if (v && *v && g_strcmp0 (v, "1") != 0)
    fp_warn ("unknown %s '%s', keeping the check on", name, v);
  return TRUE;
}

gboolean
goodix55b4_lift_check_enabled (void)
{
  return flag_enabled ("GOODIX55B4_LIFT_CHECK");
}

gboolean
goodix55b4_cancel_guard_enabled (void)
{
  return flag_enabled ("GOODIX55B4_CANCEL_GUARD");
}

gboolean
goodix55b4_quality_retry_enabled (void)
{
  return flag_enabled ("GOODIX55B4_QUALITY_RETRY");
}

gboolean
goodix55b4_quality_retry (gboolean                 enabled,
                          GoodixMilanRuntimeStatus status,
                          gint                     quality,
                          guint                   *retries_left)
{
  g_return_val_if_fail (retries_left != NULL, FALSE);

  if (!enabled || status != GOODIX_MILAN_RUNTIME_NO_MATCH ||
      quality >= GOODIX55B4_QUALITY_RETRY_BELOW || *retries_left == 0)
    return FALSE;
  (*retries_left)--;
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
