/*
 * Unit tests for the Milan matcher's handling of malformed enrolled
 * templates (driver/goodix55b4/milan/match/match.c).
 *
 * Templates come from goodix55b4-milan-fixtures.h. No sensor frames are
 * needed: these tests cover the matcher's bounds and logging, not its
 * scores.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <glib.h>
#include <string.h>

#include "goodix55b4-milan-fixtures.h"

/* The codec itself accepts every count the tests use. */
static void
assert_template_unpacks (GBytes *template, gsize feature_count)
{
  g_autofree GoodixMilanUnpackedTemplate *unpacked =
    g_new0 (GoodixMilanUnpackedTemplate, 1);
  gsize size;
  const guint8 *data = g_bytes_get_data (template, &size);

  g_assert_cmpint (goodix_milan_template_unpack (data, size, unpacked), ==, 0);
  g_assert_cmpuint (unpacked->feature_count, ==, feature_count);
  g_assert_cmpuint (unpacked->metadata.sensor_type, ==,
                    GOODIX_MILAN_PRINT_SENSOR_TYPE);
}

static int
run_match (GBytes *template, GoodixMilanMatchResult *result)
{
  static const guint8 bitmap[286] = { 0 };
  static const guint8 inline_mask[72] = { 0 };
  static const guint8 rescue_mask[308] = { 0 };
  GoodixMilanFeatureRecord probe_records[1];
  gsize size;
  const guint8 *data = g_bytes_get_data (template, &size);

  memset (probe_records, 0, sizeof (probe_records));
  return goodix_milan_match_live_probe_result (
    bitmap, bitmap, bitmap, inline_mask, rescue_mask, probe_records,
    G_N_ELEMENTS (probe_records), 0, 0, 0, 0, data, size, NULL, NULL, NULL,
    SIZE_MAX, result);
}

/* More features than the matcher's per-feature tables hold: rejected up
 * front with a warning, before any table is indexed. */
static void
test_rejects_oversized_template (gconstpointer data)
{
  gsize feature_count = GPOINTER_TO_SIZE (data);
  g_autoptr(GBytes) template = milan_test_build_template (feature_count);
  GoodixMilanMatchResult result;

  assert_template_unpacks (template, feature_count);
  g_test_expect_message (MILAN_TEST_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                         "*template has * features, more than the "
                         "supported 40*");
  g_assert_cmpint (run_match (template, &result), ==, -1);
  g_test_assert_expected_messages ();
  g_assert_cmpuint (result.matched_feature_index, ==, SIZE_MAX);
  g_assert_cmpuint (result.lifecycle_update_feature_mask, ==, 0);
}

/* Exactly the limit is still matched: no warning (warnings are fatal in
 * GLib tests), and no error from the matcher. */
static void
test_accepts_template_at_limit (void)
{
  g_autoptr(GBytes) template = milan_test_build_template (40);
  GoodixMilanMatchResult result;

  assert_template_unpacks (template, 40);
  g_assert_cmpint (run_match (template, &result), ==, 0);
  g_assert_cmpuint (result.matched_feature_index, ==, SIZE_MAX);
  g_assert_cmpint (result.score, <=, 0);
}

/* A feature that cannot be parsed is skipped, and the skip is logged. The
 * zero tail state names feature 0 in both match-order slots. */
static void
test_logs_skipped_feature (void)
{
  g_autoptr(GBytes) template = milan_test_build_template (2);
  GoodixMilanMatchResult result;

  g_test_expect_message (MILAN_TEST_LOG_DOMAIN, G_LOG_LEVEL_DEBUG,
                         "*skipping feature 0: element does not parse*");
  g_test_expect_message (MILAN_TEST_LOG_DOMAIN, G_LOG_LEVEL_DEBUG,
                         "*skipping feature 0: element does not parse*");
  g_assert_cmpint (run_match (template, &result), ==, 0);
  g_test_assert_expected_messages ();
  g_assert_cmpuint (result.matched_feature_index, ==, SIZE_MAX);
}

/* A template the codec refuses is logged and fails the match. */
static void
test_logs_unpack_failure (void)
{
  g_autoptr(GBytes) template = milan_test_build_template (2);
  g_autoptr(GBytes) corrupt_template = milan_test_corrupt_template (template);
  GoodixMilanMatchResult result;

  g_test_expect_message (MILAN_TEST_LOG_DOMAIN, G_LOG_LEVEL_DEBUG,
                         "*enrolled template does not unpack*");
  g_assert_cmpint (run_match (corrupt_template, &result), ==, -1);
  g_test_assert_expected_messages ();
}

int
main (int argc, char *argv[])
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_data_func ("/milan-match/oversized/41", GSIZE_TO_POINTER (41),
                        test_rejects_oversized_template);
  g_test_add_data_func ("/milan-match/oversized/50", GSIZE_TO_POINTER (50),
                        test_rejects_oversized_template);
  g_test_add_func ("/milan-match/at-limit", test_accepts_template_at_limit);
  g_test_add_func ("/milan-match/logs-skipped-feature",
                   test_logs_skipped_feature);
  g_test_add_func ("/milan-match/logs-unpack-failure",
                   test_logs_unpack_failure);
  return g_test_run ();
}
