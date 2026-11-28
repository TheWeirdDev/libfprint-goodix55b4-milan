/*
 * Goodix 55b4 — absolute finger-on check for the open-time FDT baseline
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#define FP_COMPONENT "goodix55b4"

#include "goodix55b4-baseline.h"

#include <errno.h>
#include <gio/gio.h>
#include <string.h>

#include "fpi-log.h"

/* "G55BBL" + format version; bump on any layout change. */
static const char BASELINE_MAGIC[8] = { 'G', '5', '5', 'B', 'B', 'L', '0', '1' };

typedef struct __attribute__((packed))
{
  char   magic[8];
  guint8 values[GOODIX55B4_BASELINE_CHANNELS];
  guint8 reserved[4];
  guint8 sha256[32];    /* over everything above */
} BaselineFile;

G_STATIC_ASSERT (sizeof (BaselineFile) == 56);

static void
digest (const BaselineFile *f, guint8 out[32])
{
  g_autoptr(GChecksum) c = g_checksum_new (G_CHECKSUM_SHA256);
  gsize len = 32;

  g_checksum_update (c, (const guchar *) f, G_STRUCT_OFFSET (BaselineFile, sha256));
  g_checksum_get_digest (c, out, &len);
}

Goodix55b4BaselineVerdict
goodix55b4_baseline_check (const Goodix55b4Baseline *reference,
                           const guint8              values[GOODIX55B4_BASELINE_CHANNELS],
                           guint                    *max_drop)
{
  guint drop = 0;

  if (max_drop)
    *max_drop = 0;
  if (!reference)
    return GOODIX55B4_BASELINE_NO_REFERENCE;
  for (guint i = 0; i < GOODIX55B4_BASELINE_CHANNELS; i++)
    if (reference->values[i] > values[i])
      drop = MAX (drop, (guint) (reference->values[i] - values[i]));
  if (max_drop)
    *max_drop = drop;
  return drop > GOODIX55B4_BASELINE_MAX_DROP ? GOODIX55B4_BASELINE_FINGER :
         GOODIX55B4_BASELINE_CLEAR;
}

gboolean
goodix55b4_baseline_should_update (const Goodix55b4Baseline *reference,
                                   const guint8              values[GOODIX55B4_BASELINE_CHANNELS])
{
  if (!reference)
    return TRUE;
  for (guint i = 0; i < GOODIX55B4_BASELINE_CHANNELS; i++)
    if (ABS ((int) values[i] - (int) reference->values[i]) >=
        GOODIX55B4_BASELINE_UPDATE_DELTA)
      return TRUE;
  return FALSE;
}

gboolean
goodix55b4_baseline_load (const char *path, Goodix55b4Baseline *out,
                          GError **error)
{
  g_autofree gchar *data = NULL;
  gsize len = 0;
  BaselineFile f;
  guint8 sum[32];

  if (!g_file_get_contents (path, &data, &len, error))
    return FALSE;
  if (len != sizeof (f))
    goto invalid;
  memcpy (&f, data, sizeof (f));
  if (memcmp (f.magic, BASELINE_MAGIC, sizeof (BASELINE_MAGIC)) != 0)
    goto invalid;
  digest (&f, sum);
  if (memcmp (sum, f.sha256, sizeof (sum)) != 0)
    goto invalid;
  memcpy (out->values, f.values, sizeof (out->values));
  return TRUE;

invalid:
  g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
               "%s: not a valid baseline file", path);
  return FALSE;
}

gboolean
goodix55b4_baseline_save (const char *path, const Goodix55b4Baseline *baseline,
                          GError **error)
{
  g_autofree gchar *dir = g_path_get_dirname (path);
  BaselineFile f = { 0 };

  if (g_mkdir_with_parents (dir, 0700) != 0)
    {
      int saved_errno = errno;

      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (saved_errno),
                   "Cannot create %s: %s", dir, g_strerror (saved_errno));
      return FALSE;
    }
  memcpy (f.magic, BASELINE_MAGIC, sizeof (BASELINE_MAGIC));
  memcpy (f.values, baseline->values, sizeof (f.values));
  digest (&f, f.sha256);
  /* temp file + rename: a crash leaves the previous reference intact */
  return g_file_set_contents_full (path, (const gchar *) &f, sizeof (f),
                                   G_FILE_SET_CONTENTS_CONSISTENT, 0600, error);
}

gboolean
goodix55b4_baseline_check_enabled (void)
{
  const char *v = g_getenv ("GOODIX55B4_BASELINE_CHECK");

  if (g_strcmp0 (v, "0") == 0)
    return FALSE;
  if (v && *v && g_strcmp0 (v, "1") != 0)
    fp_warn ("unknown GOODIX55B4_BASELINE_CHECK '%s', keeping the check on", v);
  return TRUE;
}

/* On the writer's thread. */
static gboolean
baseline_write (const char *key, gpointer item, gpointer user_data,
                gboolean *written, GError **error)
{
  *written = goodix55b4_baseline_save (user_data, item, error);
  return *written;
}

Goodix55b4Writer *
goodix55b4_baseline_writer_new (const char *path)
{
  return goodix55b4_writer_new ("clear baseline", baseline_write,
                                g_strdup (path), g_free);
}
