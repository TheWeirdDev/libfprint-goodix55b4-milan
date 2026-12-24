/*
 * The whole driver, from open to close, against a simulated sensor
 * (goodix55b4-sim.h): libfprint's FpDevice and USB transfers, the USB
 * framing, the TLS handshake and image decryption, finger detection and the
 * matcher. Build and run: scripts/run-tests.sh
 *
 * The fingerprints are generated: sine ridges with many phase
 * singularities, which is where ridges end or fork.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <gio/gio.h>
#include <glib.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>

#include "drivers_api.h"
#include "goodix55b4-sim.h"

/* goodix.c sets FP_COMPONENT after including fpi-log.h: no domain. */
#define USB_LOG NULL
#define TLS_LOG "libfprint-goodixtls"
#define DRIVER_LOG "libfprint-goodix55b4"

#define CLEAR_LEVEL 3000

GType fpi_device_goodix55b4_get_type (void);

/* The key pair of the simulated sensor, given to the driver as a key file.
 * The driver only compares the hash, so it need not belong to the key. */
static guint8 test_psk[32];
static guint8 test_psk_hash[32];

typedef struct
{
  Sim          *sim;
  FpDevice     *dev;
  GCancellable *cancellable;
  GAsyncResult *result;         /* of the last action, once it completed */
  char         *state_dir;
} Fixture;

/* ---- surfaces ---- */

/* An L that fits no other orientation: ridges 1000 counts below clear. */
static gboolean
in_letter (guint row, guint column)
{
  return (column >= 20 && column < 35 && row >= 10 && row < 75) ||
         (column >= 20 && column < 80 && row >= 60 && row < 75);
}

static void
render_letter (guint16 *out)
{
  for (guint i = 0; i < GOODIX55B4_PIXELS; i++)
    out[i] = CLEAR_LEVEL -
             (in_letter (i / GOODIX55B4_WIDTH, i % GOODIX55B4_WIDTH) ? 1000 : 0);
}

/* The part of finger `seed` that lies on the sensor when it is placed
 * (dx, dy) pixels off centre. */
static void
render_finger (guint16 *out, guint32 seed, int dx, int dy)
{
  enum { MINUTIAE = 60 };
  g_autoptr(GRand) rand = g_rand_new_with_seed (seed);
  double angle = g_rand_double_range (rand, 0, G_PI);
  double x[MINUTIAE], y[MINUTIAE], sign[MINUTIAE];

  for (guint m = 0; m < MINUTIAE; m++)
    {
      x[m] = g_rand_double_range (rand, -80, 80);
      y[m] = g_rand_double_range (rand, -70, 70);
      sign[m] = g_rand_boolean (rand) ? 1 : -1;
    }
  for (int i = 0; i < GOODIX55B4_PIXELS; i++)
    {
      double px = i % GOODIX55B4_WIDTH - GOODIX55B4_WIDTH / 2 + dx;
      double py = i / GOODIX55B4_WIDTH - GOODIX55B4_HEIGHT / 2 + dy;
      double phase = 2 * G_PI / 9 * (px * cos (angle) + py * sin (angle)) +
                     px * py / 900;

      for (guint m = 0; m < MINUTIAE; m++)
        phase += sign[m] * atan2 (py - y[m], px - x[m]);
      out[i] = CLEAR_LEVEL - 700 - (int) (300 * sin (phase));
    }
}

static void
put_finger (Fixture *f, guint32 seed, int dx, int dy)
{
  guint16 clear[GOODIX55B4_PIXELS];
  guint16 finger[GOODIX55B4_PIXELS];

  for (guint i = 0; i < GOODIX55B4_PIXELS; i++)
    clear[i] = CLEAR_LEVEL;
  if (seed)
    render_finger (finger, seed, dx, dy);
  else
    render_letter (finger);
  sim_set_frames (f->sim, clear, finger);
}

/* ---- fixture ---- */

static void
device_new (Fixture *f)
{
  f->dev = g_object_new (fpi_device_goodix55b4_get_type (),
                         "fpi-usb-device", sim_usb_device (f->sim), NULL);
}

static void
fixture_setup (Fixture *f, gconstpointer unused)
{
  g_autoptr(GError) error = NULL;

  f->state_dir = g_dir_make_tmp ("goodix55b4-sim-XXXXXX", &error);
  g_assert_no_error (error);
  g_setenv ("GOODIX55B4_STATE_DIR", f->state_dir, TRUE);
  f->sim = sim_new (test_psk);
  sim_set_psk_hash (f->sim, test_psk_hash);
  put_finger (f, 0, 0, 0);
  f->cancellable = g_cancellable_new ();
  device_new (f);
}

static void
spin (void)
{
  while (g_main_context_iteration (NULL, FALSE))
    ;
}

static void
remove_tree (const char *path)
{
  g_autoptr(GDir) dir = g_dir_open (path, 0, NULL);
  const char *name;

  while (dir && (name = g_dir_read_name (dir)))
    {
      g_autofree char *child = g_build_filename (path, name, NULL);

      remove_tree (child);
    }
  g_assert_cmpint (g_remove (path), ==, 0);
}

static void
fixture_teardown (Fixture *f, gconstpointer unused)
{
  g_assert_null (f->result);
  spin ();
  g_assert_finalize_object (f->dev);
  g_assert_finalize_object (f->cancellable);
  sim_free (f->sim);
  remove_tree (f->state_dir);
  g_free (f->state_dir);
}

static void
open_ok (Fixture *f)
{
  g_autoptr(GError) error = NULL;

  fp_device_open_sync (f->dev, NULL, &error);
  g_assert_no_error (error);
  g_assert_true (sim_usb_is_claimed (f->sim));
}

/* A failed open must leave the interface free. The handle stays open in
 * libfprint 1.94.100, which only closes it after a successful open. */
static void
open_fails (Fixture *f, GQuark domain, gint code)
{
  g_autoptr(GError) error = NULL;

  g_assert_false (fp_device_open_sync (f->dev, NULL, &error));
  g_assert_error (error, domain, code);
  g_assert_false (sim_usb_is_claimed (f->sim));
}

static void
close_ok (Fixture *f)
{
  g_autoptr(GError) error = NULL;

  fp_device_close_sync (f->dev, NULL, &error);
  g_assert_no_error (error);
  g_assert_false (sim_usb_is_claimed (f->sim));
  g_assert_false (sim_usb_is_open (f->sim));
}

/* ---- actions ---- */

#define wait_until(condition)                                                \
  while (!(condition))                                                       \
    g_main_context_iteration (NULL, TRUE)

static void
action_done (GObject *source, GAsyncResult *result, gpointer user_data)
{
  Fixture *f = user_data;

  g_assert_null (f->result);
  f->result = g_object_ref (result);
}

static void
capture_start (Fixture *f)
{
  g_cancellable_reset (f->cancellable);
  fp_device_capture (f->dev, TRUE, f->cancellable, action_done, f);
}

static FpImage *
capture_finish (Fixture *f, GError **error)
{
  g_autoptr(GAsyncResult) result = NULL;

  wait_until (f->result);
  result = g_steal_pointer (&f->result);
  return fp_device_capture_finish (f->dev, result, error);
}

static void
capture_fails (Fixture *f, GQuark domain, gint code)
{
  g_autoptr(GError) error = NULL;

  g_assert_null (capture_finish (f, &error));
  g_assert_error (error, domain, code);
}

static void
lift (Fixture *f)
{
  sim_set_finger (f->sim, FALSE);
}

/* Touches once the driver waits for it. */
static void
touch (Fixture *f)
{
  wait_until (sim_armed (f->sim) == 0x32);
  sim_set_finger (f->sim, TRUE);
}

/* One touch, and every pixel where it belongs. */
static void
capture_works (Fixture *f)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(FpImage) image = NULL;
  const guchar *data;
  gsize length;

  lift (f);
  capture_start (f);
  touch (f);
  image = capture_finish (f, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (fp_image_get_width (image), ==, GOODIX55B4_WIDTH);
  g_assert_cmpuint (fp_image_get_height (image), ==, GOODIX55B4_HEIGHT);
  data = fp_image_get_data (image, &length);
  g_assert_cmpuint (length, ==, GOODIX55B4_PIXELS);
  for (guint row = 0; row < GOODIX55B4_HEIGHT; row++)
    for (guint column = 0; column < GOODIX55B4_WIDTH; column++)
      g_assert_cmpuint (data[row * GOODIX55B4_WIDTH + column], ==,
                        in_letter (row, column) ? 0 : 255);
}

#define expect_warning(domain, pattern)                                      \
  g_test_expect_message (domain, G_LOG_LEVEL_WARNING, pattern)

/* ---- tests: a healthy sensor ---- */

static void
test_open_scan_close (Fixture *f, gconstpointer unused)
{
  for (guint i = 0; i < 2; i++)
    {
      open_ok (f);
      g_assert_cmpuint (sim_count (f->sim, 0x90), ==, 1);
      g_assert_cmpuint (sim_count (f->sim, 0xd4), ==, 1);
      capture_works (f);
      capture_works (f);        /* on the same TLS session */
      lift (f);
      close_ok (f);
      g_assert_cmpuint (sim_count (f->sim, 0x60), ==, 1);
      g_assert_cmpuint (sim_count (f->sim, 0x92), ==, 1);
      sim_clear_counts (f->sim);
    }
  g_assert_cmpuint (sim_usb_resets (f->sim), ==, 0);
}

/* However the bus cuts the stream up, the driver sees the same packs. */
static void
test_transfer_sizes (Fixture *f, gconstpointer unused)
{
  static const gsize sizes[] = { 64, 512, 7 };

  for (guint i = 0; i < G_N_ELEMENTS (sizes); i++)
    {
      sim_set_transfer_size (f->sim, sizes[i]);
      open_ok (f);
      capture_works (f);
      lift (f);
      close_ok (f);
    }
  sim_set_transfer_size (f->sim, 0);
  sim_set_coalesce (f->sim, TRUE);
  open_ok (f);
  capture_works (f);
  lift (f);
  close_ok (f);
}

static GPtrArray *
gallery_of (FpPrint *print)
{
  GPtrArray *gallery = g_ptr_array_new_with_free_func (g_object_unref);

  g_ptr_array_add (gallery, g_object_ref (print));
  return gallery;
}

typedef struct
{
  Fixture *f;
  guint32  seed;
  guint    touches;
} Enroll;

/* The next touch lands a little further along the finger. */
static void
enroll_place (Enroll *e)
{
  int column = e->touches % 4, row = e->touches / 4 % 4;

  put_finger (e->f, e->seed, column * 12 - 18, row * 10 - 15);
  e->touches++;
}

static void
finger_status_cb (GObject *object, GParamSpec *pspec, gpointer user_data)
{
  Enroll *e = user_data;
  FpFingerStatusFlags status = fp_device_get_finger_status (FP_DEVICE (object));

  if (status & FP_FINGER_STATUS_NEEDED)
    enroll_place (e);
}

static FpPrint *
enroll (Fixture *f, guint32 seed)
{
  Enroll e = { .f = f, .seed = seed };
  g_autoptr(GError) error = NULL;
  g_autoptr(GAsyncResult) result = NULL;
  FpPrint *print;
  gulong id = g_signal_connect (f->dev, "notify::finger-status",
                                G_CALLBACK (finger_status_cb), &e);

  fp_device_enroll (f->dev, fp_print_new (f->dev), NULL, NULL, NULL, NULL,
                    action_done, f);
  while (!f->result)
    {
      if (sim_armed (f->sim) == 0x32)
        sim_set_finger (f->sim, TRUE);
      else if (sim_armed (f->sim) == 0x34)
        lift (f);
      g_main_context_iteration (NULL, TRUE);
      g_assert_cmpuint (e.touches, <, 60);
    }
  lift (f);
  g_signal_handler_disconnect (f->dev, id);
  result = g_steal_pointer (&f->result);
  print = fp_device_enroll_finish (f->dev, result, &error);
  g_assert_no_error (error);
  g_test_message ("enrolled finger %u in %u touches", seed, e.touches);
  return print;
}

static gboolean
identify (Fixture *f, FpPrint *print, guint32 seed, int dx, int dy)
{
  g_autoptr(GPtrArray) gallery = gallery_of (print);
  g_autoptr(GAsyncResult) result = NULL;
  g_autoptr(GError) error = NULL;
  g_autoptr(FpPrint) match = NULL;

  put_finger (f, seed, dx, dy);
  lift (f);
  fp_device_identify (f->dev, gallery, NULL, NULL, NULL, NULL, action_done, f);
  touch (f);
  wait_until (f->result);
  result = g_steal_pointer (&f->result);
  g_assert_true (fp_device_identify_finish (f->dev, result, &match, NULL,
                                            &error));
  g_assert_no_error (error);
  lift (f);
  return match != NULL;
}

/* Enroll, then recognise the finger and refuse others, across a reopen. */
static void
test_enroll_and_identify (Fixture *f, gconstpointer unused)
{
  g_autoptr(FpPrint) print = NULL;

  open_ok (f);
  print = enroll (f, 1);
  g_assert_true (identify (f, print, 1, -5, -5));
  g_assert_false (identify (f, print, 2, 0, 0));
  close_ok (f);

  open_ok (f);
  g_assert_true (identify (f, print, 1, -12, -10));
  g_assert_false (identify (f, print, 3, 0, 0));
  close_ok (f);
}

/* The sensor calls a finger that rests on it at open "untouched". The
 * reference from the last clear open tells, and the no-finger frame waits
 * for the lift. */
static void
test_finger_on_at_open (Fixture *f, gconstpointer unused)
{
  open_ok (f);
  close_ok (f);

  sim_set_finger (f->sim, TRUE);
  sim_clear_counts (f->sim);
  open_ok (f);
  g_assert_cmpuint (sim_count (f->sim, 0x20), ==, 0);
  capture_start (f);
  wait_until (sim_armed (f->sim) == 0x32);
  lift (f);
  wait_until (sim_armed (f->sim) == 0x32);
  g_assert_cmpuint (sim_count (f->sim, 0x20), ==, 1);
  sim_set_finger (f->sim, TRUE);
  {
    g_autoptr(GError) error = NULL;
    g_autoptr(FpImage) image = capture_finish (f, &error);

    g_assert_no_error (error);
    g_assert_nonnull (image);
  }
  capture_works (f);
  lift (f);
  close_ok (f);
}

/* ---- tests: cancelling ---- */

static void
start_and_hold (Fixture *f, guint8 cmd)
{
  lift (f);
  capture_start (f);
  wait_until (sim_armed (f->sim) == 0x32);
  sim_hold (f->sim, cmd);
  sim_set_finger (f->sim, TRUE);
  wait_until (sim_is_holding (f->sim));
  spin ();                      /* the ACK */
}

/* A reading in flight is finished first; scanning then goes on without
 * reopening the device, on the same TLS session. */
static void
test_cancel_in_flight (Fixture *f, gconstpointer unused)
{
  static const guint8 cmds[] = { 0x20, 0x36 };

  open_ok (f);
  for (guint i = 0; i < G_N_ELEMENTS (cmds); i++)
    {
      start_and_hold (f, cmds[i]);
      g_cancellable_cancel (f->cancellable);
      spin ();
      g_assert_null (f->result);
      sim_release (f->sim);
      capture_fails (f, G_IO_ERROR, G_IO_ERROR_CANCELLED);
      capture_works (f);
    }
  lift (f);
  close_ok (f);
  g_assert_cmpuint (sim_count (f->sim, 0xd0), ==, 1);
}

static void
test_cancel_finger_wait (Fixture *f, gconstpointer unused)
{
  open_ok (f);
  capture_start (f);
  wait_until (sim_armed (f->sim) == 0x32);
  spin ();
  g_cancellable_cancel (f->cancellable);
  capture_fails (f, G_IO_ERROR, G_IO_ERROR_CANCELLED);

  /* The sensor still waits, and reports a touch nobody asked for. */
  expect_warning (USB_LOG, "*excpect a reply for command: 0x32*");
  sim_set_finger (f->sim, TRUE);
  spin ();
  g_test_assert_expected_messages ();
  capture_works (f);
  lift (f);
  close_ok (f);
}

/* What the guard is for. Without it the late image is taken for the reply
 * to the next command, and the TLS session never recovers. If this starts
 * to pass a scan, test_cancel_in_flight no longer proves anything. */
static void
test_cancel_unguarded (Fixture *f, gconstpointer unused)
{
  g_setenv ("GOODIX55B4_CANCEL_GUARD", "0", TRUE);
  expect_warning (DRIVER_LOG, "*GOODIX55B4_CANCEL_GUARD=0*");
  open_ok (f);
  g_test_assert_expected_messages ();
  g_unsetenv ("GOODIX55B4_CANCEL_GUARD");

  start_and_hold (f, 0x20);
  g_cancellable_cancel (f->cancellable);
  capture_fails (f, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  lift (f);
  capture_start (f);
  wait_until (sim_armed (f->sim) == 0x32);
  sim_release (f->sim);
  capture_fails (f, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO);
  close_ok (f);

  open_ok (f);                  /* a new session */
  capture_works (f);
  lift (f);
  close_ok (f);
}

/* ---- tests: a misbehaving sensor ---- */

static void
test_image_crc (Fixture *f, gconstpointer unused)
{
  open_ok (f);
  sim_corrupt_images (f->sim, 1);
  expect_warning (DRIVER_LOG, "*finger image CRC mismatch*(1/3)*");
  capture_works (f);
  g_test_assert_expected_messages ();

  lift (f);
  sim_corrupt_images (f->sim, 4);
  for (guint i = 0; i < 3; i++)
    expect_warning (DRIVER_LOG, "*finger image CRC mismatch*");
  capture_start (f);
  touch (f);
  capture_fails (f, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO);
  g_test_assert_expected_messages ();
  capture_works (f);
  lift (f);
  close_ok (f);
}

/* No reply to a reading: the scan ends after its timeout, not never. */
static void
test_reading_timeout (Fixture *f, gconstpointer unused)
{
  static const guint8 cmds[] = { 0x20, 0x36 };

  open_ok (f);
  for (guint i = 0; i < G_N_ELEMENTS (cmds); i++)
    {
      lift (f);
      sim_ignore (f->sim, cmds[i], 1);
      capture_start (f);
      touch (f);
      capture_fails (f, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
      capture_works (f);
    }
  lift (f);
  close_ok (f);
}

static void
test_usb_reset (Fixture *f, gconstpointer unused)
{
  sim_set_stuck (f->sim);
  expect_warning (DRIVER_LOG, "*resetting the USB device and retrying*");
  expect_warning (DRIVER_LOG, "*activation succeeded after USB reset*");
  open_ok (f);
  g_test_assert_expected_messages ();
  g_assert_cmpuint (sim_usb_resets (f->sim), ==, 1);
  capture_works (f);
  lift (f);
  close_ok (f);
}

static void
test_sleep_unanswered (Fixture *f, gconstpointer unused)
{
  open_ok (f);
  sim_ignore (f->sim, 0x92, 1);
  expect_warning (DRIVER_LOG, "*sleep command failed*timed out: 0x92*");
  close_ok (f);
  g_test_assert_expected_messages ();
  open_ok (f);
  capture_works (f);
  lift (f);
  close_ok (f);
}

/* Seen on hardware once: the sensor restarts in the middle of a close
 * (docs/FOLLOW-UPS.md). libfprint makes a new FpDevice when it is back. */
static void
test_reboot_during_close (Fixture *f, gconstpointer unused)
{
  g_autoptr(GError) error = NULL;

  open_ok (f);
  capture_works (f);
  lift (f);
  sim_unplug_on (f->sim, 0x92);
  expect_warning (USB_LOG, "*No such device; stopping the read loop*");
  expect_warning (DRIVER_LOG, "*sleep command failed*No such device*");
  g_assert_false (fp_device_close_sync (f->dev, NULL, &error));
  g_assert_error (error, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_NO_DEVICE);
  g_test_assert_expected_messages ();
  g_assert_false (sim_usb_is_open (f->sim));
  spin ();
  g_assert_finalize_object (f->dev);

  sim_replug (f->sim);
  device_new (f);
  /* 0x96, a8, e4, a2, 82, a6, 70 and the upload itself, as in the log */
  for (guint i = 0; i < 8; i++)
    expect_warning (USB_LOG, "*MCU has no config*");
  open_ok (f);
  g_test_assert_expected_messages ();
  capture_works (f);
  lift (f);
  close_ok (f);
}

/* 55a4 firmware 10063 drops the session if 0xd4 comes too soon (#17). */
static void
test_settle_wait (Fixture *f, gconstpointer unused)
{
  sim_set_min_settle_ms (f->sim, 20);
  open_ok (f);
  capture_works (f);
  lift (f);
  close_ok (f);
}

/* Without the wait: 0xd0 answers every image request. */
static void
test_settle_wait_off (Fixture *f, gconstpointer unused)
{
  static const char unexpected[] =
    "*Invalid protocol command: 0xd0 (waiting for 0x20, payload 2 bytes: 0000)*";

  g_setenv ("GOODIX55B4_TLS_SETTLE_MS", "0", TRUE);
  sim_set_min_settle_ms (f->sim, 1000);
  expect_warning (TLS_LOG, "*GOODIX55B4_TLS_SETTLE_MS*");
  expect_warning (USB_LOG, unexpected);
  expect_warning (DRIVER_LOG, "*resetting the USB device and retrying*");
  expect_warning (TLS_LOG, "*GOODIX55B4_TLS_SETTLE_MS*");
  expect_warning (USB_LOG, unexpected);
  expect_warning (DRIVER_LOG, "*activation failed*");
  open_fails (f, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
  g_test_assert_expected_messages ();
  g_unsetenv ("GOODIX55B4_TLS_SETTLE_MS");
}

/* ---- tests: sensors the driver must refuse ---- */

static void
test_refuse_firmware (Fixture *f, gconstpointer unused)
{
  sim_set_firmware (f->sim, "GF5288_HTSEC_APP_10020");
  expect_warning (DRIVER_LOG, "*Unsupported firmware*");
  open_fails (f, FP_DEVICE_ERROR, FP_DEVICE_ERROR_NOT_SUPPORTED);
  g_test_assert_expected_messages ();
}

static void
test_refuse_chip (Fixture *f, gconstpointer unused)
{
  static const guint8 other[4] = { 0x05, 0xa1, 0x00, 0x22 };

  sim_set_chip_id (f->sim, other);
  expect_warning (DRIVER_LOG, "*Unsupported sensor chip 0x002205a1*");
  open_fails (f, FP_DEVICE_ERROR, FP_DEVICE_ERROR_NOT_SUPPORTED);
  g_test_assert_expected_messages ();
  /* Nothing was written to an unknown die. */
  g_assert_cmpuint (sim_count (f->sim, 0x90), ==, 0);
}

static void
test_refuse_psk_hash (Fixture *f, gconstpointer unused)
{
  static const guint8 other[32] = { 0x42 };

  sim_set_psk_hash (f->sim, other);
  expect_warning (DRIVER_LOG, "*PSK hash does not match*");
  open_fails (f, FP_DEVICE_ERROR, FP_DEVICE_ERROR_NOT_SUPPORTED);
  g_test_assert_expected_messages ();
}

/* The right hash, but another key behind it. */
static void
test_refuse_psk (Fixture *f, gconstpointer unused)
{
  static const guint8 other[32] = { 0x42 };

  g_assert_finalize_object (f->dev);
  sim_free (f->sim);
  f->sim = sim_new (other);
  sim_set_psk_hash (f->sim, test_psk_hash);
  device_new (f);
  expect_warning (USB_LOG, "*TLS handshake failed*");
  expect_warning (DRIVER_LOG, "*activation failed*");
  open_fails (f, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO);
  g_test_assert_expected_messages ();
}

/* ---- main ---- */

/* The key file is read once per process. */
static char *
write_key_file (void)
{
  g_autoptr(GString) text = g_string_new (NULL);
  g_autoptr(GError) error = NULL;
  char *path = NULL;
  int fd;

  for (guint i = 0; i < 32; i++)
    {
      test_psk[i] = i * 7 + 1;
      test_psk_hash[i] = 0xa0 + i;
    }
  for (guint i = 0; i < 32; i++)
    g_string_append_printf (text, "%02x", test_psk[i]);
  g_string_append_c (text, '\n');
  for (guint i = 0; i < 32; i++)
    g_string_append_printf (text, "%02x", test_psk_hash[i]);
  g_string_append_c (text, '\n');

  fd = g_file_open_tmp ("goodix55b4-sim-key-XXXXXX", &path, &error);
  g_assert_no_error (error);
  g_assert_true (g_close (fd, &error));
  g_assert_true (g_file_set_contents (path, text->str, text->len, &error));
  g_setenv ("GOODIX55B4_PSK_FILE", path, TRUE);
  return path;
}

#define ADD(path, func)                                                      \
  g_test_add ("/sim/" path, Fixture, NULL, fixture_setup, func,              \
              fixture_teardown)

int
main (int argc, char **argv)
{
  g_autofree char *key_file = NULL;
  int ret;

  g_test_init (&argc, &argv, NULL);
  key_file = write_key_file ();

  ADD ("open-scan-close", test_open_scan_close);
  ADD ("transfer-sizes", test_transfer_sizes);
  ADD ("enroll-and-identify", test_enroll_and_identify);
  ADD ("finger-on-at-open", test_finger_on_at_open);
  ADD ("cancel/in-flight", test_cancel_in_flight);
  ADD ("cancel/finger-wait", test_cancel_finger_wait);
  ADD ("cancel/unguarded", test_cancel_unguarded);
  ADD ("image-crc", test_image_crc);
  ADD ("reading-timeout", test_reading_timeout);
  ADD ("usb-reset", test_usb_reset);
  ADD ("sleep-unanswered", test_sleep_unanswered);
  ADD ("reboot-during-close", test_reboot_during_close);
  ADD ("settle-wait", test_settle_wait);
  ADD ("settle-wait-off", test_settle_wait_off);
  ADD ("refuse/firmware", test_refuse_firmware);
  ADD ("refuse/chip", test_refuse_chip);
  ADD ("refuse/psk-hash", test_refuse_psk_hash);
  ADD ("refuse/psk", test_refuse_psk);
  ret = g_test_run ();

  g_unlink (key_file);
  return ret;
}
