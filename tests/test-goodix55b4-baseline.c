/*
 * Unit tests for the finger-on-at-open check
 * (driver/goodix55b4/goodix55b4-baseline.c).
 *
 * The readings are FDT values logged by one unit: opens with a clear sensor,
 * and opens where a finger already rested on it and the MCU nevertheless
 * reported "untouched" (IRQ 0x0180, touch 0), which poisoned the setup
 * frame so that every match of that open failed.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

#include "goodix55b4-baseline.h"

#define N GOODIX55B4_BASELINE_CHANNELS

/* Median of 113 open-time baselines. */
static const Goodix55b4Baseline reference = { {
  0xb2, 0xc6, 0xbc, 0xa8, 0xb9, 0xca, 0xc1, 0xab, 0xb7, 0xc6, 0xbc, 0xa7,
} };

/* Clear opens: within 4 counts of the reference. */
static const guint8 clear_readings[][N] = {
  { 0xb3, 0xc6, 0xbc, 0xa8, 0xba, 0xca, 0xc2, 0xab, 0xb7, 0xc7, 0xbd, 0xa8 },
  { 0xb2, 0xc5, 0xbb, 0xa7, 0xb9, 0xc9, 0xc1, 0xab, 0xb6, 0xc6, 0xbc, 0xa7 },
  { 0xb3, 0xc7, 0xbd, 0xa8, 0xba, 0xcb, 0xc2, 0xac, 0xb8, 0xc7, 0xbd, 0xa8 },
  /* the lowest clear one logged (max drop 4) */
  { 0xb1, 0xc2, 0xb9, 0xa4, 0xb7, 0xc7, 0xbf, 0xa8, 0xb4, 0xc3, 0xb9, 0xa3 },
};

/* Finger on, flags clear: each of these opens failed every match. */
static const guint8 finger_readings[][N] = {
  { 0x80, 0x99, 0x85, 0x70, 0x87, 0x95, 0x97, 0x77, 0x83, 0x98, 0x84, 0x81 },
  { 0xa1, 0x9c, 0x8d, 0x76, 0xae, 0x9a, 0x8a, 0x77, 0xb5, 0xa1, 0x88, 0x6f },
  { 0x96, 0x92, 0x93, 0x72, 0x8b, 0x94, 0x8c, 0x79, 0x86, 0x88, 0x83, 0x6e },
  /* partial touch: several channels still at the clear level */
  { 0xb2, 0xc3, 0xb3, 0x84, 0xb7, 0xad, 0x93, 0x83, 0xb3, 0x95, 0x91, 0x72 },
};

typedef struct
{
  gchar *dir;
  gchar *path;
} Fixture;

static void
fixture_setup (Fixture *f, gconstpointer data)
{
  g_autoptr(GError) error = NULL;

  f->dir = g_dir_make_tmp ("goodix55b4-baseline-XXXXXX", &error);
  g_assert_no_error (error);
  f->path = g_build_filename (f->dir, "sub", GOODIX55B4_BASELINE_FILE, NULL);
}

static void
fixture_teardown (Fixture *f, gconstpointer data)
{
  g_autofree gchar *sub = g_path_get_dirname (f->path);

  g_unlink (f->path);
  g_rmdir (sub);
  g_rmdir (f->dir);
  g_free (f->path);
  g_free (f->dir);
}

static void
test_clear_readings (void)
{
  for (gsize i = 0; i < G_N_ELEMENTS (clear_readings); i++)
    {
      guint drop = 99;

      g_assert_cmpint (goodix55b4_baseline_check (&reference, clear_readings[i],
                                                  &drop),
                       ==, GOODIX55B4_BASELINE_CLEAR);
      g_assert_cmpuint (drop, <=, 4);
    }
}

static void
test_finger_readings (void)
{
  for (gsize i = 0; i < G_N_ELEMENTS (finger_readings); i++)
    {
      guint drop = 0;

      g_assert_cmpint (goodix55b4_baseline_check (&reference, finger_readings[i],
                                                  &drop),
                       ==, GOODIX55B4_BASELINE_FINGER);
      g_assert_cmpuint (drop, >=, 53);
    }
}

static void
test_threshold_edge (void)
{
  Goodix55b4Baseline r = { { 0 } };
  guint8 v[N];
  guint drop = 0;

  memset (r.values, 0xb0, N);
  memset (v, 0xb0, N);
  v[5] = 0xb0 - GOODIX55B4_BASELINE_MAX_DROP;
  g_assert_cmpint (goodix55b4_baseline_check (&r, v, &drop), ==,
                   GOODIX55B4_BASELINE_CLEAR);
  g_assert_cmpuint (drop, ==, GOODIX55B4_BASELINE_MAX_DROP);
  v[5]--;
  g_assert_cmpint (goodix55b4_baseline_check (&r, v, &drop), ==,
                   GOODIX55B4_BASELINE_FINGER);
  g_assert_cmpuint (drop, ==, GOODIX55B4_BASELINE_MAX_DROP + 1);
}

/* A reference taken with a finger on (first open ever) must not flag later
 * clear opens, whose values are all higher. */
static void
test_rise_is_clear (void)
{
  Goodix55b4Baseline poisoned;
  guint drop = 99;

  memcpy (poisoned.values, finger_readings[0], N);
  g_assert_cmpint (goodix55b4_baseline_check (&poisoned, clear_readings[0],
                                              &drop),
                   ==, GOODIX55B4_BASELINE_CLEAR);
  g_assert_cmpuint (drop, ==, 0);
  g_assert_true (goodix55b4_baseline_should_update (&poisoned,
                                                    clear_readings[0]));
}

static void
test_no_reference (void)
{
  guint drop = 99;

  g_assert_cmpint (goodix55b4_baseline_check (NULL, finger_readings[0], &drop),
                   ==, GOODIX55B4_BASELINE_NO_REFERENCE);
  g_assert_cmpuint (drop, ==, 0);
  g_assert_cmpint (goodix55b4_baseline_check (NULL, clear_readings[0], NULL),
                   ==, GOODIX55B4_BASELINE_NO_REFERENCE);
  g_assert_true (goodix55b4_baseline_should_update (NULL, clear_readings[0]));
}

static void
test_should_update (void)
{
  guint8 v[N];

  memcpy (v, reference.values, N);
  g_assert_false (goodix55b4_baseline_should_update (&reference, v));
  v[3] += GOODIX55B4_BASELINE_UPDATE_DELTA - 1;
  v[7] -= GOODIX55B4_BASELINE_UPDATE_DELTA - 1;
  g_assert_false (goodix55b4_baseline_should_update (&reference, v));
  v[11] -= GOODIX55B4_BASELINE_UPDATE_DELTA;
  g_assert_true (goodix55b4_baseline_should_update (&reference, v));
  memcpy (v, reference.values, N);
  v[0] += GOODIX55B4_BASELINE_UPDATE_DELTA;
  g_assert_true (goodix55b4_baseline_should_update (&reference, v));
}

static void
test_round_trip (Fixture *f, gconstpointer data)
{
  g_autoptr(GError) error = NULL;
  Goodix55b4Baseline loaded = { { 0 } };

  g_assert_true (goodix55b4_baseline_save (f->path, &reference, &error));
  g_assert_no_error (error);
  g_assert_true (goodix55b4_baseline_load (f->path, &loaded, &error));
  g_assert_no_error (error);
  g_assert_cmpmem (loaded.values, N, reference.values, N);
}

static void
test_missing (Fixture *f, gconstpointer data)
{
  g_autoptr(GError) error = NULL;
  Goodix55b4Baseline loaded;

  g_assert_false (goodix55b4_baseline_load (f->path, &loaded, &error));
  g_assert_error (error, G_FILE_ERROR, G_FILE_ERROR_NOENT);
}

static void
assert_rejected (const char *path)
{
  g_autoptr(GError) error = NULL;
  Goodix55b4Baseline loaded;

  g_assert_false (goodix55b4_baseline_load (path, &loaded, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
}

static void
test_damaged (Fixture *f, gconstpointer data)
{
  g_autoptr(GError) error = NULL;
  g_autofree gchar *orig = NULL;
  gsize len = 0;

  g_assert_true (goodix55b4_baseline_save (f->path, &reference, &error));
  g_assert_no_error (error);
  g_assert_true (g_file_get_contents (f->path, &orig, &len, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (len, ==, 56);

  /* each byte flipped: magic, values, reserved and checksum are covered */
  for (gsize i = 0; i < len; i++)
    {
      g_autofree gchar *bad = g_memdup2 (orig, len);

      bad[i] ^= 0x01;
      g_assert_true (g_file_set_contents (f->path, bad, len, &error));
      g_assert_no_error (error);
      assert_rejected (f->path);
    }
  /* truncated and extended */
  g_assert_true (g_file_set_contents (f->path, orig, len - 1, &error));
  assert_rejected (f->path);
  {
    g_autofree gchar *longer = g_malloc0 (len + 1);

    memcpy (longer, orig, len);
    g_assert_true (g_file_set_contents (f->path, longer, len + 1, &error));
    assert_rejected (f->path);
  }
  g_assert_true (g_file_set_contents (f->path, "", 0, &error));
  assert_rejected (f->path);
}

static void
test_save_unwritable (void)
{
  g_autoptr(GError) error = NULL;

  /* a regular file where the directory should be */
  g_autofree gchar *file = NULL;
  g_autofree gchar *path = NULL;
  int fd = g_file_open_tmp ("goodix55b4-baseline-XXXXXX", &file, &error);

  g_assert_no_error (error);
  close (fd);
  path = g_build_filename (file, GOODIX55B4_BASELINE_FILE, NULL);
  g_assert_false (goodix55b4_baseline_save (path, &reference, &error));
  g_assert_nonnull (error);
  g_unlink (file);
}

static void
test_flag (void)
{
  g_unsetenv ("GOODIX55B4_BASELINE_CHECK");
  g_assert_true (goodix55b4_baseline_check_enabled ());
  g_setenv ("GOODIX55B4_BASELINE_CHECK", "1", TRUE);
  g_assert_true (goodix55b4_baseline_check_enabled ());
  g_setenv ("GOODIX55B4_BASELINE_CHECK", "0", TRUE);
  g_assert_false (goodix55b4_baseline_check_enabled ());
  g_setenv ("GOODIX55B4_BASELINE_CHECK", "", TRUE);
  g_assert_true (goodix55b4_baseline_check_enabled ());
  g_setenv ("GOODIX55B4_BASELINE_CHECK", "bogus", TRUE);
  g_test_expect_message ("libfprint-goodix55b4", G_LOG_LEVEL_WARNING,
                         "*unknown GOODIX55B4_BASELINE_CHECK 'bogus'*");
  g_assert_true (goodix55b4_baseline_check_enabled ());
  g_test_assert_expected_messages ();
  g_unsetenv ("GOODIX55B4_BASELINE_CHECK");
}

static void
test_writer (Fixture *f, gconstpointer data)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(Goodix55b4Writer) w = goodix55b4_baseline_writer_new (f->path);
  Goodix55b4Baseline loaded = { { 0 } };
  Goodix55b4Baseline *item = g_memdup2 (&reference, sizeof (reference));

  goodix55b4_writer_queue (w, "baseline", item, g_free);
  goodix55b4_writer_flush (w);
  g_assert_cmpuint (goodix55b4_writer_writes (w), ==, 1);
  g_assert_true (goodix55b4_baseline_load (f->path, &loaded, &error));
  g_assert_no_error (error);
  g_assert_cmpmem (loaded.values, N, reference.values, N);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/goodix55b4/baseline/clear-readings", test_clear_readings);
  g_test_add_func ("/goodix55b4/baseline/finger-readings", test_finger_readings);
  g_test_add_func ("/goodix55b4/baseline/threshold-edge", test_threshold_edge);
  g_test_add_func ("/goodix55b4/baseline/rise-is-clear", test_rise_is_clear);
  g_test_add_func ("/goodix55b4/baseline/no-reference", test_no_reference);
  g_test_add_func ("/goodix55b4/baseline/should-update", test_should_update);
  g_test_add ("/goodix55b4/baseline/round-trip", Fixture, NULL, fixture_setup,
              test_round_trip, fixture_teardown);
  g_test_add ("/goodix55b4/baseline/missing", Fixture, NULL, fixture_setup,
              test_missing, fixture_teardown);
  g_test_add ("/goodix55b4/baseline/damaged", Fixture, NULL, fixture_setup,
              test_damaged, fixture_teardown);
  g_test_add_func ("/goodix55b4/baseline/save-unwritable", test_save_unwritable);
  g_test_add_func ("/goodix55b4/baseline/flag", test_flag);
  g_test_add ("/goodix55b4/baseline/writer", Fixture, NULL, fixture_setup,
              test_writer, fixture_teardown);
  return g_test_run ();
}
