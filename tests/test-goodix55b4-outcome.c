/*
 * Unit tests for the scan outcome decisions
 * (driver/goodix55b4/goodix55b4-outcome.c).
 *
 * The touch masks are the "pressed" FDT readings logged by one unit around
 * fprintd verify attempts (2026-11-29..12-08): the two empty ones each came
 * before a no-match on a brush (quality 18 and 30); the partial ones came
 * before genuine matches and must still reach the engine.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <glib.h>
#include <string.h>

#include "drivers_api.h"
#include "goodix55b4-outcome.h"

/* Pressed masks of genuine matches (the sparsest logged were 0xec0 and
 * 0x0ef), plus a single channel: any touched channel reaches the engine. */
static const guint16 matched_masks[] = { 0xfff, 0xffe, 0xec0, 0x0ef, 0x001 };

static void
test_lifted_is_retry (void)
{
  g_autoptr(GError) error = goodix55b4_pressed_retry (TRUE, 0x000);

  g_assert_error (error, FP_DEVICE_RETRY, FP_DEVICE_RETRY_TOO_SHORT);
}

static void
test_touched_goes_to_engine (void)
{
  for (guint i = 0; i < G_N_ELEMENTS (matched_masks); i++)
    {
      g_autoptr(GError) error = goodix55b4_pressed_retry (TRUE, matched_masks[i]);

      g_assert_no_error (error);
    }
}

static void
test_disabled_never_retries (void)
{
  g_autoptr(GError) error = goodix55b4_pressed_retry (FALSE, 0x000);

  g_assert_no_error (error);
}

static void
test_flag (void)
{
  g_unsetenv ("GOODIX55B4_LIFT_CHECK");
  g_assert_true (goodix55b4_lift_check_enabled ());
  g_setenv ("GOODIX55B4_LIFT_CHECK", "1", TRUE);
  g_assert_true (goodix55b4_lift_check_enabled ());
  g_setenv ("GOODIX55B4_LIFT_CHECK", "0", TRUE);
  g_assert_false (goodix55b4_lift_check_enabled ());
  g_setenv ("GOODIX55B4_LIFT_CHECK", "", TRUE);
  g_assert_true (goodix55b4_lift_check_enabled ());
  /* Unknown values keep the check on, with a warning. */
  g_setenv ("GOODIX55B4_LIFT_CHECK", "off", TRUE);
  g_test_expect_message ("libfprint-goodix55b4", G_LOG_LEVEL_WARNING,
                         "*unknown GOODIX55B4_LIFT_CHECK 'off'*");
  g_assert_true (goodix55b4_lift_check_enabled ());
  g_test_assert_expected_messages ();
  g_unsetenv ("GOODIX55B4_LIFT_CHECK");
}

static void
test_quality_retry_low_no_match (void)
{
  guint left = GOODIX55B4_QUALITY_RETRIES_PER_OPEN;

  /* Logged no-matches below the threshold. */
  g_assert_true (goodix55b4_quality_retry (TRUE, GOODIX_MILAN_RUNTIME_NO_MATCH,
                                           52, &left));
  g_assert_cmpuint (left, ==, GOODIX55B4_QUALITY_RETRIES_PER_OPEN - 1);
  g_assert_true (goodix55b4_quality_retry (TRUE, GOODIX_MILAN_RUNTIME_NO_MATCH,
                                           GOODIX55B4_QUALITY_RETRY_BELOW - 1,
                                           &left));
  g_assert_cmpuint (left, ==, GOODIX55B4_QUALITY_RETRIES_PER_OPEN - 2);
}

static void
test_quality_retry_threshold (void)
{
  guint left = GOODIX55B4_QUALITY_RETRIES_PER_OPEN;

  /* At or above the threshold a no-match stays one. */
  g_assert_false (goodix55b4_quality_retry (TRUE, GOODIX_MILAN_RUNTIME_NO_MATCH,
                                            GOODIX55B4_QUALITY_RETRY_BELOW,
                                            &left));
  g_assert_false (goodix55b4_quality_retry (TRUE, GOODIX_MILAN_RUNTIME_NO_MATCH,
                                            93, &left));
  g_assert_cmpuint (left, ==, GOODIX55B4_QUALITY_RETRIES_PER_OPEN);
}

static void
test_quality_retry_other_status (void)
{
  const GoodixMilanRuntimeStatus kept[] = {
    GOODIX_MILAN_RUNTIME_MATCH, GOODIX_MILAN_RUNTIME_RETRY,
    GOODIX_MILAN_RUNTIME_INVALID_DATA, GOODIX_MILAN_RUNTIME_CANCELLED,
  };
  guint left = GOODIX55B4_QUALITY_RETRIES_PER_OPEN;

  /* A match on a poor image (one was logged at quality 39) is never
   * turned into a retry, nor is anything but a no-match. */
  for (guint i = 0; i < G_N_ELEMENTS (kept); i++)
    g_assert_false (goodix55b4_quality_retry (TRUE, kept[i], 10, &left));
  g_assert_cmpuint (left, ==, GOODIX55B4_QUALITY_RETRIES_PER_OPEN);
}

static void
test_quality_retry_cap (void)
{
  guint left = GOODIX55B4_QUALITY_RETRIES_PER_OPEN;
  guint retries = 0;

  for (guint i = 0; i < 10; i++)
    retries += goodix55b4_quality_retry (TRUE, GOODIX_MILAN_RUNTIME_NO_MATCH,
                                         30, &left);
  g_assert_cmpuint (retries, ==, GOODIX55B4_QUALITY_RETRIES_PER_OPEN);
  g_assert_cmpuint (left, ==, 0);
}

static void
test_quality_retry_disabled (void)
{
  guint left = GOODIX55B4_QUALITY_RETRIES_PER_OPEN;

  g_assert_false (goodix55b4_quality_retry (FALSE, GOODIX_MILAN_RUNTIME_NO_MATCH,
                                            30, &left));
  g_assert_cmpuint (left, ==, GOODIX55B4_QUALITY_RETRIES_PER_OPEN);
}

static void
test_quality_retry_flag (void)
{
  g_unsetenv ("GOODIX55B4_QUALITY_RETRY");
  g_assert_true (goodix55b4_quality_retry_enabled ());
  g_setenv ("GOODIX55B4_QUALITY_RETRY", "0", TRUE);
  g_assert_false (goodix55b4_quality_retry_enabled ());
  g_setenv ("GOODIX55B4_QUALITY_RETRY", "bogus", TRUE);
  g_test_expect_message ("libfprint-goodix55b4", G_LOG_LEVEL_WARNING,
                         "*unknown GOODIX55B4_QUALITY_RETRY 'bogus'*");
  g_assert_true (goodix55b4_quality_retry_enabled ());
  g_test_assert_expected_messages ();
  g_unsetenv ("GOODIX55B4_QUALITY_RETRY");
}

static void
test_cancel_guard_flag (void)
{
  g_unsetenv ("GOODIX55B4_CANCEL_GUARD");
  g_assert_true (goodix55b4_cancel_guard_enabled ());
  g_setenv ("GOODIX55B4_CANCEL_GUARD", "0", TRUE);
  g_assert_false (goodix55b4_cancel_guard_enabled ());
  g_unsetenv ("GOODIX55B4_CANCEL_GUARD");
}

static GoodixMilanRuntimeGalleryResult *
result_new (guint index, gboolean valid, gboolean evaluated, gint32 score)
{
  GoodixMilanRuntimeGalleryResult *r = g_new0 (GoodixMilanRuntimeGalleryResult, 1);

  r->gallery_index = index;
  r->valid = valid;
  r->evaluated = evaluated;
  r->score = score;
  return r;
}

static void
output_init (GoodixMilanRuntimeOutput *out, gint32 engine_score)
{
  memset (out, 0, sizeof (*out));
  out->score = engine_score;
  out->gallery_results = g_ptr_array_new_with_free_func (g_free);
}

static void
test_best_score_no_match (void)
{
  GoodixMilanRuntimeOutput out;
  gint32 score = 12345;

  /* The engine reports the last entry's -4; the first entry did better. */
  output_init (&out, -4);
  g_ptr_array_add (out.gallery_results, result_new (0, TRUE, TRUE, 0));
  g_ptr_array_add (out.gallery_results, result_new (1, TRUE, TRUE, -4));
  g_assert_true (goodix55b4_best_gallery_score (&out, &score));
  g_assert_cmpint (score, ==, 0);
  g_ptr_array_unref (out.gallery_results);
}

static void
test_best_score_skips_invalid (void)
{
  GoodixMilanRuntimeOutput out;
  gint32 score = 12345;

  output_init (&out, -9);
  /* Invalid entries carry no meaningful score, whatever it says. */
  g_ptr_array_add (out.gallery_results, result_new (0, FALSE, TRUE, 99));
  g_ptr_array_add (out.gallery_results, result_new (1, TRUE, FALSE, 98));
  g_ptr_array_add (out.gallery_results, result_new (2, TRUE, TRUE, -9));
  g_ptr_array_add (out.gallery_results, result_new (3, TRUE, TRUE, -7));
  g_assert_true (goodix55b4_best_gallery_score (&out, &score));
  g_assert_cmpint (score, ==, -7);
  g_ptr_array_unref (out.gallery_results);
}

static void
test_best_score_match_is_winner (void)
{
  GoodixMilanRuntimeOutput out;
  gint32 score = 12345;

  /* The engine stops at the first accepting entry: best = winner's. */
  output_init (&out, 54);
  g_ptr_array_add (out.gallery_results, result_new (0, TRUE, TRUE, -7));
  g_ptr_array_add (out.gallery_results, result_new (1, TRUE, TRUE, 54));
  g_assert_true (goodix55b4_best_gallery_score (&out, &score));
  g_assert_cmpint (score, ==, out.score);
  g_ptr_array_unref (out.gallery_results);
}

static void
test_best_score_none_evaluated (void)
{
  GoodixMilanRuntimeOutput out;
  gint32 score = 12345;

  /* Enroll: no gallery results at all. */
  output_init (&out, 7);
  g_assert_false (goodix55b4_best_gallery_score (&out, &score));
  g_assert_cmpint (score, ==, 12345);
  g_ptr_array_unref (out.gallery_results);

  /* No result array. */
  memset (&out, 0, sizeof (out));
  g_assert_false (goodix55b4_best_gallery_score (&out, &score));
  g_assert_cmpint (score, ==, 12345);

  /* Only invalid entries. */
  output_init (&out, 0);
  g_ptr_array_add (out.gallery_results, result_new (0, FALSE, FALSE, 0));
  g_assert_false (goodix55b4_best_gallery_score (&out, &score));
  g_assert_cmpint (score, ==, 12345);
  g_ptr_array_unref (out.gallery_results);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/outcome/lifted-is-retry", test_lifted_is_retry);
  g_test_add_func ("/outcome/touched-goes-to-engine",
                   test_touched_goes_to_engine);
  g_test_add_func ("/outcome/disabled-never-retries",
                   test_disabled_never_retries);
  g_test_add_func ("/outcome/flag", test_flag);
  g_test_add_func ("/outcome/quality-retry/low-no-match",
                   test_quality_retry_low_no_match);
  g_test_add_func ("/outcome/quality-retry/threshold",
                   test_quality_retry_threshold);
  g_test_add_func ("/outcome/quality-retry/other-status",
                   test_quality_retry_other_status);
  g_test_add_func ("/outcome/quality-retry/cap", test_quality_retry_cap);
  g_test_add_func ("/outcome/quality-retry/disabled",
                   test_quality_retry_disabled);
  g_test_add_func ("/outcome/quality-retry/flag", test_quality_retry_flag);
  g_test_add_func ("/outcome/cancel-guard-flag", test_cancel_guard_flag);
  g_test_add_func ("/outcome/best-score-no-match", test_best_score_no_match);
  g_test_add_func ("/outcome/best-score-skips-invalid",
                   test_best_score_skips_invalid);
  g_test_add_func ("/outcome/best-score-match-is-winner",
                   test_best_score_match_is_winner);
  g_test_add_func ("/outcome/best-score-none-evaluated",
                   test_best_score_none_evaluated);
  return g_test_run ();
}
