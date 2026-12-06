/*
 * Unit tests for the Milan engine outside the matcher: allocation failure
 * in feature collection, the preprocessing mask's valid percentage, and
 * the logging of failure paths in study, enrollment, normalization,
 * preprocessing and extraction.
 *
 * Templates come from goodix55b4-milan-fixtures.h. The out-of-memory test
 * needs ASAN_OPTIONS=allocator_may_return_null=1 (set by meson.build), so
 * an impossible allocation returns NULL instead of aborting.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <glib.h>
#include <string.h>

#include "goodix55b4-milan-fixtures.h"
#include "milan/feature/feature.h"
#include "milan/match/match.h"
#include "milan/preprocess/state.h"

#define MASK_ROWS 10
#define MASK_COLUMNS 10
#define MASK_PIXELS (MASK_ROWS * MASK_COLUMNS)
#define ADC_MAX 0x0fff

static const int32_t identity_relation[7] = { 0, 0x100, 0, 0, 0, 0x100, 0 };

/* Finding: a failed calloc returned 0, which callers read as "no features"
 * and answered with a retry pass. It now fails, with a warning. */
static void
test_collect_out_of_memory (void)
{
  size_t count = 7;

  g_test_expect_message (MILAN_TEST_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                         "*out of memory collecting features*");
  /* 2^50 bytes: no allocator grants it. */
  g_assert_cmpint (goodix_milan_feature_collect_materialized (
                     NULL, NULL, NULL, NULL, (size_t) 1 << 20,
                     (size_t) 1 << 30, NULL, NULL, NULL, 10, &count), ==, -1);
  g_test_assert_expected_messages ();
  g_assert_cmpuint (count, ==, 0);
}

/* rows * columns overflowing used to allocate a wrapped, tiny buffer. */
static void
test_collect_size_overflow (void)
{
  size_t count = 7;

  g_test_expect_message (MILAN_TEST_LOG_DOMAIN, G_LOG_LEVEL_DEBUG,
                         "*frame is too large*");
  g_assert_cmpint (goodix_milan_feature_collect_materialized (
                     NULL, NULL, NULL, NULL, SIZE_MAX, 2, NULL, NULL, NULL,
                     10, &count), ==, -1);
  g_test_assert_expected_messages ();
  g_assert_cmpuint (count, ==, 0);
}

static void
test_collect_requires_count (void)
{
  g_test_expect_message (MILAN_TEST_LOG_DOMAIN, G_LOG_LEVEL_DEBUG,
                         "*missing count argument*");
  g_assert_cmpint (goodix_milan_feature_collect_materialized (
                     NULL, NULL, NULL, NULL, 1, 1, NULL, NULL, NULL, 10,
                     NULL), ==, -1);
  g_test_assert_expected_messages ();
}

static void
run_build_mask (const guint16 *live,
                const guint16 *setup,
                guint8        *mask,
                guint16       *valid_percent)
{
  guint16 threshold = 0;

  g_assert_cmpint (goodix_milan_preprocess_build_mask (
                     live, setup, MASK_ROWS, MASK_COLUMNS, mask, &threshold,
                     valid_percent), ==, 0);
}

/* Finding: a pixel both below the threshold and saturated counted as
 * invalid twice, so an all-saturated frame reported -100% (65436). */
static void
test_build_mask_saturated_counted_once (void)
{
  guint16 live[MASK_PIXELS];
  guint16 setup[MASK_PIXELS] = { 0 };
  guint8 mask[MASK_PIXELS];
  guint16 valid_percent = 0xffff;

  for (gsize i = 0; i < MASK_PIXELS; i++)
    live[i] = ADC_MAX;
  run_build_mask (live, setup, mask, &valid_percent);
  g_assert_cmpuint (valid_percent, ==, 0);
  for (gsize i = 0; i < MASK_PIXELS; i++)
    g_assert_cmpuint (mask[i], ==, 0);
}

/* Half the pixels saturated and below threshold, half well above it:
 * 50%, where the double count gave 0%. */
static void
test_build_mask_half_valid (void)
{
  guint16 live[MASK_PIXELS];
  guint16 setup[MASK_PIXELS];
  guint8 mask[MASK_PIXELS];
  guint16 valid_percent = 0xffff;

  for (gsize i = 0; i < MASK_PIXELS; i++)
    {
      gboolean valid = i % 2 == 0;

      live[i] = valid ? 0 : ADC_MAX;
      setup[i] = valid ? 1000 : 0;
    }
  run_build_mask (live, setup, mask, &valid_percent);
  g_assert_cmpuint (valid_percent, ==, 50);
  for (gsize i = 0; i < MASK_PIXELS; i++)
    g_assert_cmpuint (mask[i], ==, i % 2 == 0 ? 0xff : 0);
}

static int
run_study_append (GBytes *current, GBytes *probe)
{
  int32_t live_overlap_counts[GOODIX_MILAN_TEMPLATE_FEATURE_CAPACITY] = { 0 };
  gsize capacity = 64 * 1024;
  g_autofree guint8 *packed = g_malloc0 (capacity);
  gsize packed_size = 0;
  gsize current_size, probe_size;
  const guint8 *current_data = g_bytes_get_data (current, &current_size);
  const guint8 *probe_data = g_bytes_get_data (probe, &probe_size);

  return goodix_milan_study_append (
    current_data, current_size, probe_data, probe_size, 0, identity_relation,
    NULL, NULL, 0, 0, 0, 0, 0, live_overlap_counts, packed, capacity,
    &packed_size);
}

static void
test_logs_study_append_probe (void)
{
  g_autoptr(GBytes) current = milan_test_build_template (2);
  g_autoptr(GBytes) probe = milan_test_build_template (1);
  g_autoptr(GBytes) corrupt_probe = milan_test_corrupt_template (probe);

  g_test_expect_message (MILAN_TEST_LOG_DOMAIN, G_LOG_LEVEL_DEBUG,
                         "Milan study append failed: probe template does not "
                         "unpack");
  g_assert_cmpint (run_study_append (current, corrupt_probe), ==, -1);
  g_test_assert_expected_messages ();
}

static void
test_logs_study_append_current (void)
{
  g_autoptr(GBytes) current = milan_test_build_template (2);
  g_autoptr(GBytes) corrupt_current = milan_test_corrupt_template (current);
  g_autoptr(GBytes) probe = milan_test_build_template (1);

  g_test_expect_message (MILAN_TEST_LOG_DOMAIN, G_LOG_LEVEL_DEBUG,
                         "Milan study append failed: current template does "
                         "not unpack");
  g_assert_cmpint (run_study_append (corrupt_current, probe), ==, -1);
  g_test_assert_expected_messages ();
}

/* A two-feature probe is not a study probe. */
static void
test_logs_study_append_multi_feature_probe (void)
{
  g_autoptr(GBytes) current = milan_test_build_template (2);
  g_autoptr(GBytes) probe = milan_test_build_template (2);

  g_test_expect_message (MILAN_TEST_LOG_DOMAIN, G_LOG_LEVEL_DEBUG,
                         "Milan study append failed: probe is not a "
                         "single-feature template");
  g_assert_cmpint (run_study_append (current, probe), ==, -1);
  g_test_assert_expected_messages ();
}

static void
test_logs_combine_multi_feature (void)
{
  g_autoptr(GPtrArray) templates =
    g_ptr_array_new_with_free_func ((GDestroyNotify) g_bytes_unref);
  g_autoptr(GBytes) combined = NULL;

  g_ptr_array_add (templates, milan_test_build_template (2));
  g_test_expect_message (MILAN_TEST_LOG_DOMAIN, G_LOG_LEVEL_DEBUG,
                         "Milan combine templates failed at template 0: "
                         "template does not unpack to one feature");
  combined = goodix_milan_match_combine_templates (templates);
  g_test_assert_expected_messages ();
  g_assert_null (combined);
}

static void
test_logs_combine_empty (void)
{
  g_autoptr(GPtrArray) templates = g_ptr_array_new ();
  g_autoptr(GBytes) combined = NULL;

  g_test_expect_message (MILAN_TEST_LOG_DOMAIN, G_LOG_LEVEL_DEBUG,
                         "*no templates, or more than 40*");
  combined = goodix_milan_match_combine_templates (templates);
  g_test_assert_expected_messages ();
  g_assert_null (combined);
}

static int
run_normalize (GBytes *template)
{
  gsize capacity = 64 * 1024;
  g_autofree guint8 *packed = g_malloc0 (capacity);
  gsize packed_size = 0;
  gsize size;
  const guint8 *data = g_bytes_get_data (template, &size);

  return goodix_milan_template_normalize (data, size, packed, capacity,
                                          &packed_size);
}

static void
test_logs_normalize_unpack (void)
{
  g_autoptr(GBytes) template = milan_test_build_template (2);
  g_autoptr(GBytes) corrupt = milan_test_corrupt_template (template);

  g_test_expect_message (MILAN_TEST_LOG_DOMAIN, G_LOG_LEVEL_DEBUG,
                         "Milan normalize failed: template does not unpack");
  g_assert_cmpint (run_normalize (corrupt), ==, -1);
  g_test_assert_expected_messages ();
}

/* No graph, so every feature must read as inactive; placeholder features
 * have no active flag to read. */
static void
test_logs_normalize_graph (void)
{
  g_autoptr(GBytes) template = milan_test_build_template (2);

  g_test_expect_message (MILAN_TEST_LOG_DOMAIN, G_LOG_LEVEL_DEBUG,
                         "Milan normalize failed: graph reference is "
                         "inconsistent");
  g_assert_cmpint (run_normalize (template), ==, -1);
  g_test_assert_expected_messages ();
}

static void
test_logs_publish_empty (void)
{
  g_autoptr(GoodixMilanEnrollmentTransaction) transaction =
    goodix_milan_enrollment_transaction_new ();
  g_autoptr(GBytes) published = NULL;

  g_assert_nonnull (transaction);
  g_test_expect_message (MILAN_TEST_LOG_DOMAIN, G_LOG_LEVEL_DEBUG,
                         "*publish: no transaction, or bad feature count*");
  published = goodix_milan_enrollment_transaction_publish (transaction);
  g_test_assert_expected_messages ();
  g_assert_null (published);
}

static void
test_logs_preprocess_missing_argument (void)
{
  int quality = -1;
  int coverage = -1;

  g_test_expect_message (MILAN_TEST_LOG_DOMAIN, G_LOG_LEVEL_DEBUG,
                         "*preprocess: missing argument*");
  g_assert_cmpint (goodix_milan_preprocess (
                     NULL, NULL, NULL, NULL, GOODIX_MILAN_PURPOSE_IDENTIFY,
                     NULL, &quality, &coverage), ==, -1);
  g_test_assert_expected_messages ();
}

static void
test_logs_extraction_bad_frame (void)
{
  static const guint8 frame[8] = { 0 };
  GoodixMilanFeatureRecord records[1];
  size_t record_count = 0;
  size_t zero_flag_count = 0;

  g_test_expect_message (MILAN_TEST_LOG_DOMAIN, G_LOG_LEVEL_DEBUG,
                         "*extraction: missing argument or bad frame size*");
  /* One row: too small to extract from. */
  g_assert_cmpint (goodix_milan_feature_extract_records_mode_configured (
                     frame, 1, sizeof (frame), records, G_N_ELEMENTS (records),
                     &record_count, &zero_flag_count, 0, 0), ==, -1);
  g_test_assert_expected_messages ();
}

int
main (int argc, char *argv[])
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/milan-engine/collect/out-of-memory",
                   test_collect_out_of_memory);
  g_test_add_func ("/milan-engine/collect/size-overflow",
                   test_collect_size_overflow);
  g_test_add_func ("/milan-engine/collect/requires-count",
                   test_collect_requires_count);
  g_test_add_func ("/milan-engine/build-mask/saturated-counted-once",
                   test_build_mask_saturated_counted_once);
  g_test_add_func ("/milan-engine/build-mask/half-valid",
                   test_build_mask_half_valid);
  g_test_add_func ("/milan-engine/logs/study-append-probe",
                   test_logs_study_append_probe);
  g_test_add_func ("/milan-engine/logs/study-append-current",
                   test_logs_study_append_current);
  g_test_add_func ("/milan-engine/logs/study-append-multi-feature-probe",
                   test_logs_study_append_multi_feature_probe);
  g_test_add_func ("/milan-engine/logs/combine-multi-feature",
                   test_logs_combine_multi_feature);
  g_test_add_func ("/milan-engine/logs/combine-empty",
                   test_logs_combine_empty);
  g_test_add_func ("/milan-engine/logs/normalize-unpack",
                   test_logs_normalize_unpack);
  g_test_add_func ("/milan-engine/logs/normalize-graph",
                   test_logs_normalize_graph);
  g_test_add_func ("/milan-engine/logs/publish-empty",
                   test_logs_publish_empty);
  g_test_add_func ("/milan-engine/logs/preprocess-missing-argument",
                   test_logs_preprocess_missing_argument);
  g_test_add_func ("/milan-engine/logs/extraction-bad-frame",
                   test_logs_extraction_bad_frame);
  return g_test_run ();
}
