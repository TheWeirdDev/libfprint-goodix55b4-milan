/*
 * End-to-end tests of the Milan engine on real 55b4 frames, driven like the
 * driver does (goodix55b4-state.c, goodix55b4-enroll.c, milan/runtime.c,
 * milan/print.c, goodix55b4-study.c): enroll, verify, identify, impostors,
 * study.
 *
 * Fingerprints are personal data and are not in the repository. The tests
 * are skipped unless GOODIX55B4_DATASET points to a directory captured with
 * tools/capture_dataset_55b4.py (frames: <finger>-NN.raw, 108x88 LE u16;
 * no-finger frames: setup-<run>-NN.raw). GOODIX55B4_DATASET_MANIFEST may
 * name a file of "<finger> <setup file> <first touch> <last touch>" lines;
 * the default matches the reference set. A line with a fifth field
 * "probe=<finger>" is a probe set of that enrolled finger (for example damp
 * skin): never enrolled, only matched. A probe set captured over several
 * runs takes one line per run, each with that run's setup frame.
 * GOODIX55B4_DATASET_VERBOSE=1 logs every probe touch (status, score,
 * quality); GOODIX55B4_DATASET_SWEEP=1 (or -m slow) runs the bounded
 * study score-floor sweep.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>

#include "goodix55b4.h"
#include "goodix55b4-enroll.h"
#include "goodix55b4-outcome.h"
#include "goodix55b4-state.h"
#include "goodix55b4-study.h"
#include "milan/print.h"
#include "milan/runtime.h"

#define ENROLL_STAGES (12) /* nr_enroll_stages in goodix55b4.c */
#define FRAME_BYTES   (GOODIX55B4_PIXELS * 2)

/* Floors, below the reference set (21/21 genuine and identified, 0/120
 * false accepts; see the test log): a regression
 * in the engine or the glue shows up as a drop under them. */
#define MIN_GENUINE_ACCEPT_RATE (0.85)
#define MIN_IDENTIFY_RATE       (0.85)
/* Damp probes against dry templates: 62..66 of 95 without study, 87..91
 * after studying them (native or bounded), dry still 21/21. */
#define MIN_DAMP_ACCEPT_RATE     (0.50)
#define MIN_DAMP_LEARNED_RATE    (0.75)

static const char *default_manifest =
  /* right-index-00 is from an earlier session whose setup frame was not
   * kept per run; -01..-20 are from run 1792311381. */
  "right-index  setup-1792311381-02.raw 1 20\n"
  "right-middle setup-1792311618-02.raw 0 19\n"
  "left-index   setup-1792311683-02.raw 0 19\n"
  /* Damp skin (washed hands, not dried), 2026-12-11. Runs were restarted
   * after capture-tool hangs, hence the split ranges. left-index-damp-12
   * (the only touch of run 1796987820) was taken with the wrong finger and
   * is left out. */
  "right-index-damp  setup-1796987726-02.raw  0 19 probe=right-index\n"
  "left-index-damp   setup-1796987770-02.raw  0 11 probe=left-index\n"
  "left-index-damp   setup-1796987833-02.raw 13 25 probe=left-index\n"
  "left-index-damp   setup-1796987926-02.raw 26 26 probe=left-index\n"
  "left-index-damp   setup-1796987937-02.raw 27 46 probe=left-index\n"
  "right-middle-damp setup-1796987870-02.raw  0  8 probe=right-middle\n"
  "right-middle-damp setup-1796987889-02.raw  9 28 probe=right-middle\n";

typedef struct
{
  gchar     *name;
  guint16   *setup;
  GPtrArray *frames;      /* guint16[GOODIX55B4_PIXELS] */
  guint      enroll_used; /* frames [0, enroll_used) built the template */
  GBytes    *template;
  guint      owner;       /* probe sets: index of the enrolled finger */
  guint      first;       /* touch number of frames[0] */
} Finger;

typedef struct
{
  GPtrArray             *fingers;
  GPtrArray             *probes; /* probe-only sets (Finger), manifest order */
  Goodix55b4EngineState *engine;
  guint64                epoch;
  const guint16         *setup;  /* setup frame of the current "open" */
  gboolean               opened;
} Dataset;

static Dataset *dataset;

/* ---- loading ---- */

static guint16 *
load_frame (const char *dir, const char *name)
{
  g_autofree gchar *path = g_build_filename (dir, name, NULL);
  g_autofree gchar *data = NULL;
  g_autoptr(GError) error = NULL;
  gsize len;
  guint16 *frame;

  if (!g_file_get_contents (path, &data, &len, &error))
    g_error ("%s", error->message);
  if (len != FRAME_BYTES)
    g_error ("%s: %zu bytes, expected %d", path, len, FRAME_BYTES);
  frame = g_new (guint16, GOODIX55B4_PIXELS);
  for (guint i = 0; i < GOODIX55B4_PIXELS; i++)
    frame[i] = (guint8) data[2 * i] | ((guint8) data[2 * i + 1] << 8);
  return frame;
}

static void
finger_free (Finger *f)
{
  g_free (f->name);
  g_free (f->setup);
  g_ptr_array_unref (f->frames);
  g_clear_pointer (&f->template, g_bytes_unref);
  g_free (f);
}

static Dataset *
dataset_load (const char *dir)
{
  const char *manifest_path = g_getenv ("GOODIX55B4_DATASET_MANIFEST");
  g_autofree gchar *manifest = NULL;
  g_auto(GStrv) lines = NULL;
  Dataset *d = g_new0 (Dataset, 1);

  if (manifest_path)
    {
      g_autoptr(GError) error = NULL;

      if (!g_file_get_contents (manifest_path, &manifest, NULL, &error))
        g_error ("%s", error->message);
    }
  lines = g_strsplit (manifest ? manifest : default_manifest, "\n", -1);

  d->fingers = g_ptr_array_new_with_free_func ((GDestroyNotify) finger_free);
  d->probes = g_ptr_array_new_with_free_func ((GDestroyNotify) finger_free);
  for (guint l = 0; lines[l]; l++)
    {
      g_auto(GStrv) f = g_strsplit_set (g_strstrip (lines[l]), " \t", -1);
      g_autoptr(GPtrArray) fields = g_ptr_array_new ();
      Finger *finger;
      guint first, last;

      for (guint i = 0; f[i]; i++)
        if (*f[i])
          g_ptr_array_add (fields, f[i]);
      if (fields->len == 0 || *(char *) fields->pdata[0] == '#')
        continue;
      if (fields->len != 4 && fields->len != 5)
        g_error ("manifest line %u: expected 4 or 5 fields, got %u", l + 1,
                 fields->len);
      first = atoi (fields->pdata[2]);
      last = atoi (fields->pdata[3]);
      if (last < first)
        g_error ("manifest line %u: last touch %u before first %u", l + 1,
                 last, first);

      finger = g_new0 (Finger, 1);
      finger->name = g_strdup (fields->pdata[0]);
      finger->first = first;
      finger->setup = load_frame (dir, fields->pdata[1]);
      finger->frames = g_ptr_array_new_with_free_func (g_free);
      for (guint t = first; t <= last; t++)
        {
          g_autofree gchar *name = g_strdup_printf ("%s-%02u.raw", finger->name, t);

          g_ptr_array_add (finger->frames, load_frame (dir, name));
        }
      if (fields->len == 5)
        {
          const char *owner = fields->pdata[4];
          guint o;

          if (!g_str_has_prefix (owner, "probe="))
            g_error ("manifest line %u: fifth field must be probe=<finger>, "
                     "got '%s'", l + 1, owner);
          owner += strlen ("probe=");
          for (o = 0; o < d->fingers->len; o++)
            if (g_str_equal (((Finger *) d->fingers->pdata[o])->name, owner))
              break;
          if (o == d->fingers->len)
            g_error ("manifest line %u: probe of '%s', which is not an "
                     "enrolled finger listed above it", l + 1, owner);
          finger->owner = o;
          g_ptr_array_add (d->probes, finger);
        }
      else
        {
          g_ptr_array_add (d->fingers, finger);
        }
    }
  g_assert_cmpuint (d->fingers->len, >=, 2);

  d->engine = g_new0 (Goodix55b4EngineState, 1);
  goodix55b4_state_init (d->engine);
  return d;
}

/* ---- the driver's engine flow ---- */

/* dev_open: a new no-finger frame is a new setup generation (engine state
 * persisted across opens, as with /var/lib/fprint/goodix55b4). */
static void
sim_open (Dataset *d, const Finger *session)
{
  if (d->setup == session->setup)
    return;
  if (d->opened)
    goodix55b4_state_new_generation (d->engine);
  d->opened = TRUE;
  d->setup = session->setup;
}

/* engine_run + engine_task_done. */
static GoodixMilanRuntimeOutput *
sim_run (Dataset *d, GoodixMilanPreprocessPurpose purpose,
         const guint16 *frame, GPtrArray *gallery)
{
  GoodixMilanRuntimeInput *input;
  GoodixMilanRuntimeOutput *out;

  input = goodix_milan_runtime_input_new (
    ++d->epoch, 1, purpose, &d->engine->state, &d->engine->profile,
    d->setup, frame, GOODIX55B4_TCODE, GOODIX55B4_DAC_HIGH,
    GOODIX55B4_DAC_LOW, GOODIX55B4_SENSOR_SUBTYPE,
    gallery ? (GoodixMilanRuntimeGalleryInput **) gallery->pdata : NULL,
    gallery ? gallery->len : 0);
  g_assert_nonnull (input);
  out = goodix_milan_runtime_run (input);
  goodix_milan_runtime_input_free (input);
  g_assert_nonnull (out);
  g_assert_cmpuint (out->action_epoch, ==, d->epoch);
  goodix55b4_state_apply_output (d->engine, out);
  return out;
}

/* dev_enroll .. enroll_finish, then the print storage round trip. */
static void
sim_enroll (Dataset *d, Finger *f)
{
  Goodix55b4Enroll e = { 0 };
  g_autoptr(GBytes) tpl = NULL;
  g_autoptr(GVariant) stored = NULL;
  g_autoptr(GError) error = NULL;
  guint i;

  sim_open (d, f);
  goodix55b4_enroll_start (&e);
  for (i = 0; i < f->frames->len && goodix55b4_enroll_count (&e) < ENROLL_STAGES; i++)
    {
      GoodixMilanRuntimeOutput *out =
        sim_run (d, GOODIX_MILAN_PURPOSE_ENROLL, f->frames->pdata[i], NULL);

      g_assert_cmpint (out->status, !=, GOODIX_MILAN_RUNTIME_CANCELLED);
      goodix55b4_enroll_step (&e, out);
      goodix_milan_runtime_output_free (out);
    }
  g_test_message ("%s: %u stages from %u touches", f->name,
                  goodix55b4_enroll_count (&e), i);
  g_assert_cmpuint (goodix55b4_enroll_count (&e), ==, ENROLL_STAGES);
  f->enroll_used = i;

  tpl = goodix55b4_enroll_publish (&e);
  goodix55b4_enroll_clear (&e);
  g_assert_nonnull (tpl);

  /* As fprintd stores it (fpi-data) and the driver reads it back. */
  stored = goodix_milan_print_build_data (tpl, &error);
  g_assert_no_error (error);
  g_assert_true (goodix_milan_print_parse_data (stored, &f->template, &error));
  g_assert_no_error (error);
  g_assert_true (g_bytes_equal (tpl, f->template));
}

static GPtrArray *
gallery_of (GBytes *const *templates, guint n)
{
  GPtrArray *g = g_ptr_array_new_with_free_func (
    (GDestroyNotify) goodix_milan_runtime_gallery_input_free);

  for (guint i = 0; i < n; i++)
    g_ptr_array_add (g, goodix_milan_runtime_gallery_input_new (i, templates[i]));
  return g;
}

static Dataset *
get_dataset (void)
{
  const char *dir = g_getenv ("GOODIX55B4_DATASET");

  if (!dir || !*dir)
    {
      g_test_skip ("GOODIX55B4_DATASET not set");
      return NULL;
    }
  if (!dataset)
    {
      dataset = dataset_load (dir);
      for (guint i = 0; i < dataset->fingers->len; i++)
        sim_enroll (dataset, dataset->fingers->pdata[i]);
    }
  return dataset;
}

/* ---- tests ---- */

static void
test_enroll (void)
{
  Dataset *d = get_dataset ();

  if (!d)
    return;
  for (guint i = 0; i < d->fingers->len; i++)
    {
      Finger *f = d->fingers->pdata[i];
      GoodixMilanPrintTemplateInfo info;
      g_autoptr(GError) error = NULL;

      g_assert_true (goodix_milan_print_validate_template (f->template, &info,
                                                           &error));
      g_assert_no_error (error);
      g_assert_cmpuint (info.feature_count, >=, 1);
      /* Some touches must be left to verify with. */
      g_assert_cmpuint (f->enroll_used, <, f->frames->len);
    }
}

static void
test_verify_genuine (void)
{
  Dataset *d = get_dataset ();
  guint match = 0, no_match = 0, retry = 0;

  if (!d)
    return;
  for (guint i = 0; i < d->fingers->len; i++)
    {
      Finger *f = d->fingers->pdata[i];
      g_autoptr(GPtrArray) gallery = gallery_of (&f->template, 1);

      sim_open (d, f);
      for (guint t = f->enroll_used; t < f->frames->len; t++)
        {
          GoodixMilanRuntimeOutput *out =
            sim_run (d, GOODIX_MILAN_PURPOSE_IDENTIFY, f->frames->pdata[t], gallery);

          if (out->status == GOODIX_MILAN_RUNTIME_MATCH)
            match++;
          else if (out->status == GOODIX_MILAN_RUNTIME_RETRY)
            retry++;
          else
            {
              g_assert_cmpint (out->status, ==, GOODIX_MILAN_RUNTIME_NO_MATCH);
              no_match++;
            }
          goodix_milan_runtime_output_free (out);
        }
    }
  g_test_message ("genuine: %u match, %u no match, %u retry", match,
                  no_match, retry);
  g_assert_cmpuint (match + no_match, >, 0);
  g_assert_cmpfloat ((double) match / (match + no_match), >=,
                     MIN_GENUINE_ACCEPT_RATE);
}

static void
test_impostors (void)
{
  Dataset *d = get_dataset ();
  guint tried = 0;

  if (!d)
    return;
  /* Every touch of every other finger against each template: no false
   * accept may happen. */
  for (guint i = 0; i < d->fingers->len; i++)
    {
      Finger *owner = d->fingers->pdata[i];
      g_autoptr(GPtrArray) gallery = gallery_of (&owner->template, 1);

      for (guint j = 0; j < d->fingers->len; j++)
        {
          Finger *probe = d->fingers->pdata[j];

          if (j == i)
            continue;
          sim_open (d, probe);
          for (guint t = 0; t < probe->frames->len; t++)
            {
              GoodixMilanRuntimeOutput *out =
                sim_run (d, GOODIX_MILAN_PURPOSE_IDENTIFY,
                         probe->frames->pdata[t], gallery);

              if (out->status == GOODIX_MILAN_RUNTIME_MATCH)
                g_error ("false accept: %s-%02u matched %s (score %d)",
                         probe->name, t, owner->name, out->score);
              tried++;
              goodix_milan_runtime_output_free (out);
            }
        }
    }
  g_test_message ("impostor attempts: %u, false accepts: 0", tried);
}

static void
test_identify (void)
{
  Dataset *d = get_dataset ();
  g_autofree GBytes **templates = NULL;
  g_autoptr(GPtrArray) gallery = NULL;
  guint right = 0, none = 0, total = 0;

  if (!d)
    return;
  templates = g_new (GBytes *, d->fingers->len);
  for (guint i = 0; i < d->fingers->len; i++)
    templates[i] = ((Finger *) d->fingers->pdata[i])->template;
  gallery = gallery_of (templates, d->fingers->len);

  for (guint i = 0; i < d->fingers->len; i++)
    {
      Finger *f = d->fingers->pdata[i];

      sim_open (d, f);
      for (guint t = f->enroll_used; t < f->frames->len; t++)
        {
          GoodixMilanRuntimeOutput *out =
            sim_run (d, GOODIX_MILAN_PURPOSE_IDENTIFY, f->frames->pdata[t], gallery);

          if (out->status == GOODIX_MILAN_RUNTIME_MATCH)
            {
              /* Never someone else's finger. */
              if (out->winner_index != i)
                g_error ("%s-%02u identified as %s", f->name, t,
                         ((Finger *) d->fingers->pdata[out->winner_index])->name);
              right++;
            }
          else if (out->status != GOODIX_MILAN_RUNTIME_RETRY)
            none++;
          if (out->status != GOODIX_MILAN_RUNTIME_RETRY)
            total++;
          goodix_milan_runtime_output_free (out);
        }
    }
  g_test_message ("identify: %u right, %u not found, 0 wrong", right, none);
  g_assert_cmpuint (total, >, 0);
  g_assert_cmpfloat ((double) right / total, >=, MIN_IDENTIFY_RATE);
}

static void
test_study (void)
{
  Dataset *d = get_dataset ();
  Finger *f, *other;
  g_autoptr(GPtrArray) gallery = NULL;
  g_autoptr(GBytes) studied = NULL;
  g_autoptr(GBytes) loaded = NULL;
  g_autoptr(GError) error = NULL;
  g_autofree gchar *dir = NULL;
  g_autofree gchar *key = NULL;
  g_autofree gchar *entry = NULL;

  if (!d)
    return;
  f = d->fingers->pdata[0];
  other = d->fingers->pdata[1];
  gallery = gallery_of (&f->template, 1);

  /* The first genuine match yields the template with the probe studied in
   * (study_store in goodix55b4.c). */
  sim_open (d, f);
  for (guint t = f->enroll_used; t < f->frames->len && !studied; t++)
    {
      GoodixMilanRuntimeOutput *out =
        sim_run (d, GOODIX_MILAN_PURPOSE_IDENTIFY, f->frames->pdata[t], gallery);

      if (out->status == GOODIX_MILAN_RUNTIME_MATCH && out->final_candidate)
        studied = g_bytes_ref (out->final_candidate);
      goodix_milan_runtime_output_free (out);
    }
  if (!studied)
    {
      g_test_skip ("no genuine match produced a studied template");
      return;
    }

  dir = g_dir_make_tmp ("goodix55b4-dataset-XXXXXX", &error);
  g_assert_no_error (error);
  key = goodix55b4_study_key (f->template);
  g_assert_true (goodix55b4_study_save (dir, key, studied, &error));
  g_assert_no_error (error);
  loaded = goodix55b4_study_load (dir, key, &error);
  g_assert_no_error (error);
  g_assert_true (g_bytes_equal (loaded, studied));

  /* The studied template still rejects the other fingers. */
  {
    g_autoptr(GPtrArray) studied_gallery = gallery_of (&loaded, 1);

    sim_open (d, other);
    for (guint t = 0; t < other->frames->len; t++)
      {
        GoodixMilanRuntimeOutput *out =
          sim_run (d, GOODIX_MILAN_PURPOSE_IDENTIFY, other->frames->pdata[t],
                   studied_gallery);

        if (out->status == GOODIX_MILAN_RUNTIME_MATCH)
          g_error ("false accept after study: %s-%02u", other->name, t);
        goodix_milan_runtime_output_free (out);
      }
  }

  entry = g_strconcat (dir, G_DIR_SEPARATOR_S, key, ".bin", NULL);
  g_unlink (entry);
  g_rmdir (dir);
}

/* Long-run study under a policy, as the driver applies it: every touch of
 * the finger, twice, the kept template replacing the current one. */
static void
run_study_policy (Dataset *d, Goodix55b4StudyPolicy policy)
{
  const char *name = goodix55b4_study_policy_name (policy);

  for (guint i = 0; i < d->fingers->len; i++)
    {
      Finger *f = d->fingers->pdata[i];
      g_autoptr(GBytes) cur = g_bytes_ref (f->template);
      GoodixMilanPrintTemplateInfo info;
      guint uses = 0, matches = 0, kept = 0, features, false_accepts = 0;
      gboolean full = FALSE;

      g_assert_true (goodix_milan_print_validate_template (cur, &info, NULL));
      features = info.feature_count;
      sim_open (d, f);
      for (guint pass = 0; pass < 2; pass++)
        for (guint t = 0; t < f->frames->len; t++)
          {
            g_autoptr(GPtrArray) gallery = gallery_of (&cur, 1);
            GoodixMilanRuntimeOutput *out =
              sim_run (d, GOODIX_MILAN_PURPOSE_IDENTIFY, f->frames->pdata[t], gallery);

            uses++;
            if (out->status == GOODIX_MILAN_RUNTIME_MATCH)
              matches++;
            if (goodix55b4_study_should_store (policy, out, cur))
              {
                g_assert_true (goodix_milan_print_validate_template (
                  out->final_candidate, &info, NULL));
                if (policy == GOODIX55B4_STUDY_BOUNDED)
                  {
                    /* Only ever grows; nothing once full. */
                    g_assert_false (full);
                    g_assert_cmpuint (info.feature_count, ==, features + 1);
                  }
                features = info.feature_count;
                full = features == info.maximum_features;
                g_bytes_unref (cur);
                cur = g_bytes_ref (out->final_candidate);
                kept++;
              }
            goodix_milan_runtime_output_free (out);
          }

      /* The studied template still rejects every other finger. */
      for (guint j = 0; j < d->fingers->len; j++)
        {
          Finger *p = d->fingers->pdata[j];
          g_autoptr(GPtrArray) gallery = gallery_of (&cur, 1);

          if (j == i)
            continue;
          sim_open (d, p);
          for (guint t = 0; t < p->frames->len; t++)
            {
              GoodixMilanRuntimeOutput *out =
                sim_run (d, GOODIX_MILAN_PURPOSE_IDENTIFY, p->frames->pdata[t], gallery);

              false_accepts += out->status == GOODIX_MILAN_RUNTIME_MATCH;
              goodix_milan_runtime_output_free (out);
            }
        }
      g_test_message ("%s/%s: %u/%u matched, %u kept, %u features, "
                      "%u false accepts", name, f->name, matches, uses, kept,
                      features, false_accepts);
      g_assert_cmpuint (false_accepts, ==, 0);
      g_assert_cmpfloat ((double) matches / uses, >=, MIN_GENUINE_ACCEPT_RATE);
      g_assert_cmpuint (features, <=, 40);
      sim_open (d, f);
    }
}

static void
test_study_policy_native (void)
{
  Dataset *d = get_dataset ();

  if (d)
    run_study_policy (d, GOODIX55B4_STUDY_NATIVE);
}

static void
test_study_policy_bounded (void)
{
  Dataset *d = get_dataset ();

  if (d)
    run_study_policy (d, GOODIX55B4_STUDY_BOUNDED);
}

/* PAM conversations of impostor touches, with no-matches on poor images
 * reported as retries (goodix55b4-outcome.h): each conversation is one open
 * with pam_fprintd's 3 tries, so it may take at most
 * 3 + GOODIX55B4_QUALITY_RETRIES_PER_OPEN touches, and none may match. */
#define PAM_MAX_TRIES (3)

static void
test_quality_retry (void)
{
  Dataset *d = get_dataset ();
  guint conversations = 0, retries = 0, touches = 0, longest = 0;

  if (!d)
    return;
  for (guint i = 0; i < d->fingers->len; i++)
    {
      Finger *owner = d->fingers->pdata[i];
      g_autoptr(GPtrArray) gallery = gallery_of (&owner->template, 1);

      for (guint j = 0; j < d->fingers->len; j++)
        {
          Finger *probe = d->fingers->pdata[j];
          guint tries = 0, left = GOODIX55B4_QUALITY_RETRIES_PER_OPEN, used = 0;

          if (j == i)
            continue;
          sim_open (d, probe);
          for (guint t = 0; t < probe->frames->len; t++)
            {
              GoodixMilanRuntimeOutput *out =
                sim_run (d, GOODIX_MILAN_PURPOSE_IDENTIFY,
                         probe->frames->pdata[t], gallery);
              GoodixMilanRuntimeStatus status = out->status;

              if (status == GOODIX_MILAN_RUNTIME_MATCH)
                g_error ("false accept: %s-%02u matched %s (score %d)",
                         probe->name, t, owner->name, out->score);
              touches++;
              used++;
              if (goodix55b4_quality_retry (TRUE, status, out->quality, &left))
                retries++;
              else if (status == GOODIX_MILAN_RUNTIME_NO_MATCH)
                tries++;
              goodix_milan_runtime_output_free (out);

              if (tries == PAM_MAX_TRIES)
                {
                  /* Conversation over: the next touch is a new open. */
                  g_assert_cmpuint (used, <=, PAM_MAX_TRIES +
                                    GOODIX55B4_QUALITY_RETRIES_PER_OPEN);
                  longest = MAX (longest, used);
                  conversations++;
                  tries = 0;
                  used = 0;
                  left = GOODIX55B4_QUALITY_RETRIES_PER_OPEN;
                }
            }
        }
    }
  g_test_message ("impostor PAM conversations: %u (%u touches), %u poor-image "
                  "retries, longest %u touches, false accepts: 0",
                  conversations, touches, retries, longest);
  g_assert_cmpuint (conversations, >, 0);
}

/* ---- probe sets (damp skin) ---- */

/* Engine quality below which PR #13 (goodix55b4-outcome.h) turns a no-match
 * into a retry; reported here to see how often damp touches fall under it. */
#define DAMP_QUALITY_SPLIT (60)

static Dataset *
get_probes (void)
{
  Dataset *d = get_dataset ();

  if (d && d->probes->len == 0)
    {
      g_test_skip ("no probe sets in the manifest");
      return NULL;
    }
  return d;
}

static gint
cmp_int (gconstpointer a, gconstpointer b)
{
  return *(const gint *) a - *(const gint *) b;
}

/* "min/median/max" of a GArray of gint, sorted in place. */
static gchar *
spread (GArray *v)
{
  if (v->len == 0)
    return g_strdup ("-");
  g_array_sort (v, cmp_int);
  return g_strdup_printf ("%d/%d/%d", g_array_index (v, gint, 0),
                          g_array_index (v, gint, v->len / 2),
                          g_array_index (v, gint, v->len - 1));
}

/* Each probe touch against its finger's enrolled template (verify) and
 * against every enrolled template (identify; never another finger). */
static void
test_damp_verify (void)
{
  Dataset *d = get_probes ();
  g_autofree GBytes **templates = NULL;
  g_autoptr(GPtrArray) all = NULL;
  g_autoptr(GArray) match_scores = g_array_new (FALSE, FALSE, sizeof (gint));
  g_autoptr(GArray) match_q = g_array_new (FALSE, FALSE, sizeof (gint));
  g_autoptr(GArray) miss_q = g_array_new (FALSE, FALSE, sizeof (gint));
  g_autofree gchar *s_scores = NULL, *s_match_q = NULL, *s_miss_q = NULL;
  guint match = 0, no_match = 0, retry = 0, identified = 0, identify_total = 0;
  guint miss_low_q = 0, match_low_q = 0;

  if (!d)
    return;
  templates = g_new (GBytes *, d->fingers->len);
  for (guint i = 0; i < d->fingers->len; i++)
    templates[i] = ((Finger *) d->fingers->pdata[i])->template;
  all = gallery_of (templates, d->fingers->len);

  for (guint p = 0; p < d->probes->len; p++)
    {
      Finger *probe = d->probes->pdata[p];
      Finger *owner = d->fingers->pdata[probe->owner];
      g_autoptr(GPtrArray) own = gallery_of (&owner->template, 1);

      sim_open (d, probe);
      for (guint t = 0; t < probe->frames->len; t++)
        {
          GoodixMilanRuntimeOutput *out =
            sim_run (d, GOODIX_MILAN_PURPOSE_IDENTIFY, probe->frames->pdata[t], own);

          if (out->status == GOODIX_MILAN_RUNTIME_MATCH)
            {
              match++;
              g_array_append_val (match_scores, out->score);
              g_array_append_val (match_q, out->quality);
              match_low_q += out->quality < DAMP_QUALITY_SPLIT;
            }
          else if (out->status == GOODIX_MILAN_RUNTIME_RETRY)
            {
              retry++;
            }
          else
            {
              g_assert_cmpint (out->status, ==, GOODIX_MILAN_RUNTIME_NO_MATCH);
              no_match++;
              g_array_append_val (miss_q, out->quality);
              miss_low_q += out->quality < DAMP_QUALITY_SPLIT;
            }
          if (g_getenv ("GOODIX55B4_DATASET_VERBOSE"))
            g_test_message ("%s-%02u vs %s: status %d score %d quality %d",
                            probe->name, t + probe->first, owner->name,
                            out->status, out->score, out->quality);
          goodix_milan_runtime_output_free (out);

          out = sim_run (d, GOODIX_MILAN_PURPOSE_IDENTIFY, probe->frames->pdata[t], all);
          if (out->status == GOODIX_MILAN_RUNTIME_MATCH)
            {
              if (out->winner_index != probe->owner)
                g_error ("%s-%02u (probe of %s) identified as %s", probe->name,
                         t + probe->first, owner->name,
                         ((Finger *) d->fingers->pdata[out->winner_index])->name);
              identified++;
            }
          identify_total += out->status != GOODIX_MILAN_RUNTIME_RETRY;
          goodix_milan_runtime_output_free (out);
        }
    }
  s_scores = spread (match_scores);
  s_match_q = spread (match_q);
  s_miss_q = spread (miss_q);
  g_test_message ("damp verify: %u match, %u no match, %u retry; "
                  "identify: %u/%u right, 0 wrong", match, no_match, retry,
                  identified, identify_total);
  g_test_message ("damp match score min/med/max %s; quality: match %s "
                  "(%u below %d), no match %s (%u below %d)", s_scores,
                  s_match_q, match_low_q, DAMP_QUALITY_SPLIT, s_miss_q,
                  miss_low_q, DAMP_QUALITY_SPLIT);
  g_assert_cmpuint (match + no_match, >, 0);
  g_assert_cmpfloat ((double) match / (match + no_match), >=,
                     MIN_DAMP_ACCEPT_RATE);
}

/* Every probe touch against every other finger's enrolled template. */
static void
test_damp_impostors (void)
{
  Dataset *d = get_probes ();
  guint tried = 0;

  if (!d)
    return;
  for (guint i = 0; i < d->fingers->len; i++)
    {
      Finger *owner = d->fingers->pdata[i];
      g_autoptr(GPtrArray) gallery = gallery_of (&owner->template, 1);

      for (guint p = 0; p < d->probes->len; p++)
        {
          Finger *probe = d->probes->pdata[p];

          if (probe->owner == i)
            continue;
          sim_open (d, probe);
          for (guint t = 0; t < probe->frames->len; t++)
            {
              GoodixMilanRuntimeOutput *out =
                sim_run (d, GOODIX_MILAN_PURPOSE_IDENTIFY,
                         probe->frames->pdata[t], gallery);

              if (out->status == GOODIX_MILAN_RUNTIME_MATCH)
                g_error ("false accept: %s-%02u matched %s (score %d)",
                         probe->name, t + probe->first, owner->name, out->score);
              tried++;
              goodix_milan_runtime_output_free (out);
            }
        }
    }
  g_test_message ("damp impostor attempts: %u, false accepts: 0", tried);
  g_assert_cmpuint (tried, >, 0);
}

/* goodix55b4_study_should_store, with the bounded score floor as a
 * parameter for the sweep. At the driver's floor it must agree with the
 * driver, so the sweep cannot drift from the real rule. */
static gboolean
damp_should_store (Goodix55b4StudyPolicy policy, gint min_score,
                   const GoodixMilanRuntimeOutput *out, GBytes *cur)
{
  gboolean keep = goodix55b4_study_should_store (policy, out, cur);
  gboolean swept;

  if (policy != GOODIX55B4_STUDY_BOUNDED)
    return keep;
  swept = goodix55b4_study_should_store (GOODIX55B4_STUDY_NATIVE, out, cur) &&
          out->study_action == GOODIX_MILAN_STUDY_APPEND &&
          out->score >= min_score;
  if (min_score == GOODIX55B4_STUDY_BOUNDED_MIN_SCORE)
    g_assert_cmpint (swept, ==, keep);
  return swept;
}

typedef struct
{
  guint learn_match, learn_uses, kept;
  guint damp_match, damp_uses; /* after learning, nothing kept */
  guint dry_match, dry_uses;   /* held-out dry touches, after learning */
  guint false_accepts, fa_uses;
} DampTotals;

/* Matches the frames of `set` from `from` on against `tpl`, without
 * learning. With `impostor_of` (the template's finger), every match is a
 * false accept and is logged. */
static guint
count_matches (Dataset *d, Finger *set, guint from, GBytes *tpl, guint *uses,
               const char *impostor_of)
{
  g_autoptr(GPtrArray) gallery = gallery_of (&tpl, 1);
  guint n = 0;

  sim_open (d, set);
  for (guint t = from; t < set->frames->len; t++)
    {
      GoodixMilanRuntimeOutput *out =
        sim_run (d, GOODIX_MILAN_PURPOSE_IDENTIFY, set->frames->pdata[t], gallery);

      if (out->status == GOODIX_MILAN_RUNTIME_MATCH)
        {
          n++;
          if (impostor_of)
            g_test_message ("false accept: %s-%02u matched studied %s "
                            "(score %d, quality %d)", set->name,
                            t + set->first, impostor_of, out->score,
                            out->quality);
        }
      (*uses)++;
      goodix_milan_runtime_output_free (out);
    }
  return n;
}

/* Daily use on damp skin under a policy: the finger's damp touches in
 * capture order, each studied template replacing the current one as the
 * driver does. Then, with the learned template and no more learning: the
 * damp touches again, the held-out dry touches, and every other finger
 * (dry and damp), which must never match. */
static DampTotals
run_damp_policy (Dataset *d, Goodix55b4StudyPolicy policy, gint min_score,
                 gboolean verbose)
{
  const char *name = goodix55b4_study_policy_name (policy);
  DampTotals sum = { 0 };

  for (guint i = 0; i < d->fingers->len; i++)
    {
      Finger *f = d->fingers->pdata[i];
      g_autoptr(GBytes) cur = g_bytes_ref (f->template);
      GoodixMilanPrintTemplateInfo info;
      DampTotals t = { 0 };
      guint probes = 0;

      for (guint p = 0; p < d->probes->len; p++)
        {
          Finger *probe = d->probes->pdata[p];

          if (probe->owner != i)
            continue;
          probes++;
          sim_open (d, probe);
          for (guint k = 0; k < probe->frames->len; k++)
            {
              g_autoptr(GPtrArray) gallery = gallery_of (&cur, 1);
              GoodixMilanRuntimeOutput *out =
                sim_run (d, GOODIX_MILAN_PURPOSE_IDENTIFY,
                         probe->frames->pdata[k], gallery);

              t.learn_uses++;
              t.learn_match += out->status == GOODIX_MILAN_RUNTIME_MATCH;
              if (damp_should_store (policy, min_score, out, cur))
                {
                  g_assert_true (goodix_milan_print_validate_template (
                    out->final_candidate, &info, NULL));
                  g_bytes_unref (cur);
                  cur = g_bytes_ref (out->final_candidate);
                  t.kept++;
                }
              goodix_milan_runtime_output_free (out);
            }
        }
      if (probes == 0)
        continue;

      for (guint p = 0; p < d->probes->len; p++)
        {
          Finger *probe = d->probes->pdata[p];

          if (probe->owner == i)
            t.damp_match += count_matches (d, probe, 0, cur, &t.damp_uses, NULL);
          else
            t.false_accepts += count_matches (d, probe, 0, cur, &t.fa_uses,
                                              f->name);
        }
      t.dry_match = count_matches (d, f, f->enroll_used, cur, &t.dry_uses, NULL);
      for (guint j = 0; j < d->fingers->len; j++)
        if (j != i)
          t.false_accepts += count_matches (d, d->fingers->pdata[j], 0, cur,
                                            &t.fa_uses, f->name);

      g_assert_true (goodix_milan_print_validate_template (cur, &info, NULL));
      g_assert_cmpuint (info.feature_count, <=, info.maximum_features);
      if (verbose)
        g_test_message ("damp %s/%s: learning %u/%u matched, %u kept, "
                        "%u features; then damp %u/%u, dry %u/%u, "
                        "%u/%u false accepts", name, f->name, t.learn_match,
                        t.learn_uses, t.kept, info.feature_count, t.damp_match,
                        t.damp_uses, t.dry_match, t.dry_uses, t.false_accepts,
                        t.fa_uses);
      sum.false_accepts += t.false_accepts;
      sum.learn_match += t.learn_match;
      sum.learn_uses += t.learn_uses;
      sum.kept += t.kept;
      sum.damp_match += t.damp_match;
      sum.damp_uses += t.damp_uses;
      sum.dry_match += t.dry_match;
      sum.dry_uses += t.dry_uses;
      sum.fa_uses += t.fa_uses;
    }
  g_assert_cmpuint (sum.learn_uses, >, 0);
  g_test_message ("damp %s (min score %d): learning %u/%u, kept %u; "
                  "then damp %u/%u, dry %u/%u, %u/%u false accepts", name,
                  min_score, sum.learn_match, sum.learn_uses, sum.kept,
                  sum.damp_match, sum.damp_uses, sum.dry_match, sum.dry_uses,
                  sum.false_accepts, sum.fa_uses);
  return sum;
}

static void
test_damp_study (gconstpointer data)
{
  Dataset *d = get_probes ();

  DampTotals sum;

  if (!d)
    return;
  sum = run_damp_policy (d, GPOINTER_TO_INT (data),
                         GOODIX55B4_STUDY_BOUNDED_MIN_SCORE, TRUE);
  g_assert_cmpuint (sum.false_accepts, ==, 0);
  /* Studying damp touches must not cost dry ones. */
  g_assert_cmpfloat ((double) sum.dry_match / sum.dry_uses, >=,
                     MIN_GENUINE_ACCEPT_RATE);
  if (GPOINTER_TO_INT (data) != GOODIX55B4_STUDY_OFF)
    g_assert_cmpfloat ((double) sum.damp_match / sum.damp_uses, >=,
                       MIN_DAMP_LEARNED_RATE);
}

/* Bounded policy with other score floors (GOODIX55B4_STUDY_BOUNDED_MIN_SCORE
 * is chosen from this). Slow: only with -m slow / GOODIX55B4_DATASET_SWEEP. */
static void
test_damp_bounded_sweep (void)
{
  static const gint floors[] = { 0, 20, 25, 30, 35, 40 };
  Dataset *d;

  if (!g_test_slow () && !g_getenv ("GOODIX55B4_DATASET_SWEEP"))
    {
      g_test_skip ("slow; run with -m slow or GOODIX55B4_DATASET_SWEEP=1");
      return;
    }
  d = get_probes ();
  if (!d)
    return;
  for (guint i = 0; i < G_N_ELEMENTS (floors); i++)
    g_assert_cmpuint (run_damp_policy (d, GOODIX55B4_STUDY_BOUNDED, floors[i],
                                       FALSE).false_accepts, ==, 0);
}

int
main (int argc, char **argv)
{
  int ret;

  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/dataset/enroll", test_enroll);
  g_test_add_func ("/dataset/verify-genuine", test_verify_genuine);
  g_test_add_func ("/dataset/impostors", test_impostors);
  g_test_add_func ("/dataset/quality-retry", test_quality_retry);
  g_test_add_func ("/dataset/identify", test_identify);
  g_test_add_func ("/dataset/study", test_study);
  g_test_add_func ("/dataset/study-policy/native", test_study_policy_native);
  g_test_add_func ("/dataset/study-policy/bounded", test_study_policy_bounded);
  g_test_add_func ("/dataset/damp/verify", test_damp_verify);
  g_test_add_func ("/dataset/damp/impostors", test_damp_impostors);
  g_test_add_data_func ("/dataset/damp/study/off",
                        GINT_TO_POINTER (GOODIX55B4_STUDY_OFF), test_damp_study);
  g_test_add_data_func ("/dataset/damp/study/native",
                        GINT_TO_POINTER (GOODIX55B4_STUDY_NATIVE), test_damp_study);
  g_test_add_data_func ("/dataset/damp/study/bounded",
                        GINT_TO_POINTER (GOODIX55B4_STUDY_BOUNDED), test_damp_study);
  g_test_add_func ("/dataset/damp/bounded-sweep", test_damp_bounded_sweep);
  ret = g_test_run ();

  if (dataset)
    {
      g_ptr_array_unref (dataset->fingers);
      g_ptr_array_unref (dataset->probes);
      g_free (dataset->engine);
      g_free (dataset);
    }
  return ret;
}
