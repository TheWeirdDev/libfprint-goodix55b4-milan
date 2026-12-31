/*
 * Tests for cancelling a scan (goodix55b4.c): the real driver on a real
 * FpDevice, with the protocol layer (goodix.c, goodix_cmd.c) replaced by the
 * stubs below. Activation commands are answered at once; a scan's commands
 * stay pending until the test replies, so a cancel can be placed exactly
 * between a request and its reply.
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <gio/gio.h>
#include <string.h>

#include "goodix.h"
#include "goodix55b4.h"
#include "goodix55b4-secrets.h"

GType fpi_device_goodix55b4_get_type (void);

/* ---- stub protocol layer ---- */

typedef enum { CMD_NONE, CMD_DOWN, CMD_UP, CMD_IMAGE, CMD_PRESSED, N_CMDS } Cmd;

static struct
{
  FpDevice             *dev;
  Cmd                   pending;
  GoodixDefaultCallback callback;
  gpointer              user_data;
  gboolean              opening;        /* answer everything at once */
  gboolean              finger_at_open;
  guint                 sent[N_CMDS];
  guint                 aborted;        /* commands dropped while pending */
} hw;

G_DEFINE_TYPE (FpiDeviceGoodixTls, fpi_device_goodixtls, FP_TYPE_DEVICE)

static void
fpi_device_goodixtls_init (FpiDeviceGoodixTls *self)
{
}

static void
fpi_device_goodixtls_class_init (FpiDeviceGoodixTlsClass *klass)
{
}

static void
reply (Cmd cmd, guint8 *data, guint16 len, GError *error)
{
  g_assert_cmpint (hw.pending, ==, cmd);
  hw.pending = CMD_NONE;
  hw.callback (hw.dev, data, len, hw.user_data, error);
}

/* irq, touch mask, then 12 channels, all at the same value. */
static void
reply_fdt (Cmd cmd, guint16 irq, guint16 touch)
{
  guint8 d[4 + 2 * GOODIX55B4_FDT_CHANNELS] = { irq & 0xff, irq >> 8,
                                                touch & 0xff, touch >> 8 };

  for (guint i = 0; i < GOODIX55B4_FDT_CHANNELS; i++)
    d[4 + 2 * i] = 0xb0;
  reply (cmd, d, sizeof (d), NULL);
}

static void
reply_image (void)
{
  g_autofree guint8 *d = g_malloc0 (GOODIX55B4_PACKED_BYTES);

  reply (CMD_IMAGE, d, GOODIX55B4_PACKED_BYTES, NULL);
}

static void
request (Cmd cmd, GoodixDefaultCallback callback, gpointer user_data)
{
  /* The real layer refuses a second command (FP_DEVICE_ERROR_BUSY). */
  g_assert_cmpint (hw.pending, ==, CMD_NONE);
  hw.pending = cmd;
  hw.callback = callback;
  hw.user_data = user_data;
  hw.sent[cmd]++;
  if (!hw.opening)
    return;
  if (cmd == CMD_IMAGE)
    reply_image ();
  else if (hw.finger_at_open)
    reply_fdt (cmd, GOODIX55B4_IRQ_TOUCH, 0xfff);
  else
    reply_fdt (cmd, 0, 0);
}

#define STUB_FDT(name, cmd)                                                  \
  void name (FpDevice *dev, guint8 *mode, guint16 length,                    \
             GDestroyNotify free_func, GoodixDefaultCallback callback,       \
             gpointer user_data)                                             \
  {                                                                          \
    free_func (mode);                                                        \
    request (cmd, callback, user_data);                                      \
  }

STUB_FDT (goodix_send_mcu_switch_to_fdt_down, CMD_DOWN)
STUB_FDT (goodix_send_mcu_switch_to_fdt_up, CMD_UP)
STUB_FDT (goodix_send_mcu_switch_to_fdt_mode, CMD_PRESSED)

void
goodix_tls_read_image (FpDevice *dev, GoodixImageCallback callback,
                       gpointer user_data)
{
  request (CMD_IMAGE, callback, user_data);
}

void
goodix_abort_command (FpDevice *dev)
{
  if (hw.pending != CMD_NONE)
    hw.aborted++;
  hw.pending = CMD_NONE;
}

gboolean
goodix_dev_init (FpDevice *dev, GError **error)
{
  return TRUE;
}

gboolean
goodix_dev_deinit (FpDevice *dev, GError **error)
{
  return TRUE;
}

void
goodix_start_read_loop (FpDevice *dev)
{
}

void
goodix_send_nop (FpDevice *dev, GoodixNoneCallback callback, gpointer user_data)
{
  callback (dev, user_data, NULL);
}

void
goodix_send_enable_chip (FpDevice *dev, gboolean enable,
                         GoodixNoneCallback callback, gpointer user_data)
{
  callback (dev, user_data, NULL);
}

void
goodix_send_firmware_version (FpDevice *dev,
                              GoodixFirmwareVersionCallback callback,
                              gpointer user_data)
{
  gchar fw[] = GOODIX55B4_FIRMWARE_PREFIX "10041";

  callback (dev, fw, user_data, NULL);
}

void
goodix_send_preset_psk_read (FpDevice *dev, guint32 flags, guint16 length,
                             GoodixPresetPskReadCallback callback,
                             gpointer user_data)
{
  guint8 hash[GOODIX55B4_PSK_LEN];

  memcpy (hash, goodix55b4_psk_hash (), sizeof (hash));
  callback (dev, TRUE, flags, hash, sizeof (hash), user_data, NULL);
}

void
goodix_send_reset (FpDevice *dev, gboolean reset_sensor, guint8 sleep_time,
                   GoodixResetCallback callback, gpointer user_data)
{
  callback (dev, TRUE, GOODIX55B4_RESET_NUMBER, user_data, NULL);
}

void
goodix_send_read_sensor_register (FpDevice *dev, guint16 address,
                                  guint8 length, GoodixDefaultCallback callback,
                                  gpointer user_data)
{
  guint8 chip_id[] = { 0x0c, 0xa1, 0x00, 0x22 }; /* 0x00220ca1 */

  callback (dev, chip_id, sizeof (chip_id), user_data, NULL);
}

void
goodix_send_read_otp (FpDevice *dev, GoodixDefaultCallback callback,
                      gpointer user_data)
{
  guint8 otp[32] = { [22] = 0xf8, [23] = 0x07 }; /* tcode 0x100, delta 0x14 */

  callback (dev, otp, sizeof (otp), user_data, NULL);
}

void
goodix_send_mcu_switch_to_idle_mode (FpDevice *dev, guint8 sleep_time,
                                     GoodixNoneCallback callback,
                                     gpointer user_data)
{
  callback (dev, user_data, NULL);
}

void
goodix_send_upload_config_mcu (FpDevice *dev, guint8 *config, guint16 length,
                               GDestroyNotify free_func,
                               GoodixSuccessCallback callback,
                               gpointer user_data)
{
  callback (dev, TRUE, user_data, NULL);
}

void
goodix_tls (FpDevice *dev, GoodixNoneCallback callback, gpointer user_data)
{
  callback (dev, user_data, NULL);
}

void
goodix_send_mcu_switch_to_sleep_mode (FpDevice *dev, guint8 sleep_time,
                                      GoodixNoneCallback callback,
                                      gpointer user_data)
{
  callback (dev, user_data, NULL);
}

void
goodix_send_mcu_switch_to_sleep_mode_realtek (FpDevice *dev, guint8 value,
                                              GoodixSuccessCallback callback,
                                              gpointer user_data)
{
  callback (dev, TRUE, user_data, NULL);
}

/* ---- fixture ---- */

typedef struct
{
  FpDevice     *dev;
  GCancellable *cancellable;
  GAsyncResult *result;     /* of the running action, once it completed */
} Fixture;

static void
spin (void)
{
  while (g_main_context_iteration (NULL, FALSE))
    ;
}

static void
fixture_open (Fixture *f, gconstpointer finger_at_open)
{
  g_autoptr(GError) error = NULL;

  memset (&hw, 0, sizeof (hw));
  f->dev = g_object_new (fpi_device_goodix55b4_get_type (), NULL);
  f->cancellable = g_cancellable_new ();
  hw.dev = f->dev;
  hw.finger_at_open = GPOINTER_TO_INT (finger_at_open);
  hw.opening = TRUE;
  fp_device_open_sync (f->dev, NULL, &error);
  g_assert_no_error (error);
  hw.opening = FALSE;
  memset (hw.sent, 0, sizeof (hw.sent));
}

/* Closing with an unbalanced critical section would warn, which is fatal. */
static void
fixture_close (Fixture *f, gconstpointer unused)
{
  g_autoptr(GError) error = NULL;

  g_assert_null (f->result);
  fp_device_close_sync (f->dev, NULL, &error);
  g_assert_no_error (error);
  g_clear_object (&f->cancellable);
  g_assert_finalize_object (f->dev);
}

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
  spin ();
}

static void
capture_assert_error (Fixture *f, GQuark domain, gint code)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GAsyncResult) result = g_steal_pointer (&f->result);

  g_assert_nonnull (result);
  g_assert_null (fp_device_capture_finish (f->dev, result, &error));
  g_assert_error (error, domain, code);
}

/* A whole touch: the device still works and nothing is left over. */
static void
capture_assert_works (Fixture *f)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GAsyncResult) result = NULL;
  g_autoptr(FpImage) image = NULL;

  capture_start (f);
  if (hw.pending == CMD_UP)
    reply_fdt (CMD_UP, GOODIX55B4_IRQ_UP, 0);
  reply_fdt (CMD_DOWN, GOODIX55B4_IRQ_TOUCH, 0xfff);
  reply_image ();
  reply_fdt (CMD_PRESSED, GOODIX55B4_IRQ_TOUCH, 0xfff);
  spin ();
  result = g_steal_pointer (&f->result);
  g_assert_nonnull (result);
  image = fp_device_capture_finish (f->dev, result, &error);
  g_assert_no_error (error);
  g_assert_nonnull (image);
}

/* Cancels with cmd in flight: nothing may happen until its reply. */
static void
cancel_and_assert_held (Fixture *f, Cmd cmd)
{
  g_assert_cmpint (hw.pending, ==, cmd);
  g_cancellable_cancel (f->cancellable);
  spin ();
  g_assert_cmpuint (hw.aborted, ==, 0);
  g_assert_cmpint (hw.pending, ==, cmd);
  g_assert_null (f->result);
}

/* ---- tests ---- */

static void
test_image (Fixture *f, gconstpointer unused)
{
  capture_start (f);
  reply_fdt (CMD_DOWN, GOODIX55B4_IRQ_TOUCH, 0xfff);
  cancel_and_assert_held (f, CMD_IMAGE);
  reply_image ();
  spin ();
  capture_assert_error (f, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  /* Stopped right after the reply, without another reading. */
  g_assert_cmpuint (hw.sent[CMD_PRESSED], ==, 0);
  g_assert_cmpuint (hw.aborted, ==, 0);
  capture_assert_works (f);
}

static void
test_pressed (Fixture *f, gconstpointer unused)
{
  capture_start (f);
  reply_fdt (CMD_DOWN, GOODIX55B4_IRQ_TOUCH, 0xfff);
  reply_image ();
  cancel_and_assert_held (f, CMD_PRESSED);
  reply_fdt (CMD_PRESSED, GOODIX55B4_IRQ_TOUCH, 0xfff);
  spin ();
  capture_assert_error (f, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  capture_assert_works (f);
}

/* Opened with a finger on: the no-finger frame is read by the first scan. */
static void
test_refresh_setup (Fixture *f, gconstpointer unused)
{
  capture_start (f);
  reply_fdt (CMD_UP, GOODIX55B4_IRQ_UP, 0);
  cancel_and_assert_held (f, CMD_IMAGE);
  reply_image ();
  spin ();
  capture_assert_error (f, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_assert_cmpuint (hw.sent[CMD_DOWN], ==, 0);

  /* The frame was not taken: the next scan reads it again. */
  capture_start (f);
  reply_image ();
  g_assert_cmpint (hw.pending, ==, CMD_DOWN);
  g_cancellable_cancel (f->cancellable);
  spin ();
  capture_assert_error (f, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  capture_assert_works (f);
}

/* The finger waits last as long as the user likes: never held back. */
static void
test_finger_wait_is_immediate (Fixture *f, gconstpointer unused)
{
  capture_start (f);
  g_assert_cmpint (hw.pending, ==, CMD_DOWN);
  g_cancellable_cancel (f->cancellable);
  spin ();
  g_assert_cmpuint (hw.aborted, ==, 1);
  capture_assert_error (f, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  capture_assert_works (f); /* leaves the finger on */

  capture_start (f);
  g_assert_cmpint (hw.pending, ==, CMD_UP);
  g_cancellable_cancel (f->cancellable);
  spin ();
  g_assert_cmpuint (hw.aborted, ==, 2);
  capture_assert_error (f, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

/* No reply: the command's timeout ends the exchange and the critical
 * section with it, so the next cancel is not held back. */
static void
test_timeout_releases (Fixture *f, gconstpointer unused)
{
  static const Cmd cmds[] = { CMD_IMAGE, CMD_PRESSED };

  for (guint i = 0; i < G_N_ELEMENTS (cmds); i++)
    {
      capture_start (f);
      reply_fdt (CMD_DOWN, GOODIX55B4_IRQ_TOUCH, 0xfff);
      if (cmds[i] == CMD_PRESSED)
        reply_image ();
      reply (cmds[i], NULL, 0, g_error_new_literal (
               G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "Command timed out"));
      spin ();
      capture_assert_error (f, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
    }

  capture_start (f);
  g_cancellable_cancel (f->cancellable);
  spin ();
  g_assert_cmpuint (hw.aborted, ==, 1);
  capture_assert_error (f, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

static void
test_enroll (Fixture *f, gconstpointer unused)
{
  g_autoptr(GAsyncResult) result = NULL;
  g_autoptr(GError) error = NULL;

  fp_device_enroll (f->dev, fp_print_new (f->dev), f->cancellable, NULL, NULL,
                    NULL, action_done, f);
  spin ();
  reply_fdt (CMD_DOWN, GOODIX55B4_IRQ_TOUCH, 0xfff);
  cancel_and_assert_held (f, CMD_IMAGE);
  reply_image ();
  spin ();
  result = g_steal_pointer (&f->result);
  g_assert_nonnull (result);
  g_assert_null (fp_device_enroll_finish (f->dev, result, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  capture_assert_works (f);
}

/* GOODIX55B4_CANCEL_GUARD=0: the previous behaviour, dropped at once. */
static void
test_guard_off (void)
{
  Fixture f = { 0 };

  g_setenv ("GOODIX55B4_CANCEL_GUARD", "0", TRUE);
  g_test_expect_message ("libfprint-goodix55b4", G_LOG_LEVEL_WARNING,
                         "*GOODIX55B4_CANCEL_GUARD=0*");
  fixture_open (&f, GINT_TO_POINTER (FALSE));
  g_test_assert_expected_messages ();
  g_unsetenv ("GOODIX55B4_CANCEL_GUARD");

  capture_start (&f);
  reply_fdt (CMD_DOWN, GOODIX55B4_IRQ_TOUCH, 0xfff);
  g_cancellable_cancel (f.cancellable);
  spin ();
  g_assert_cmpuint (hw.aborted, ==, 1);
  capture_assert_error (&f, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  capture_assert_works (&f);
  fixture_close (&f, NULL);
}

#define ADD(path, finger_at_open, func)                                      \
  g_test_add ("/cancel/" path, Fixture, GINT_TO_POINTER (finger_at_open),    \
              fixture_open, func, fixture_close)

int
main (int argc, char **argv)
{
  g_autoptr(GTypeClass) klass = NULL;
  g_autofree gchar *dir = NULL;
  g_autofree gchar *baseline = NULL;
  g_autofree gchar *key_file = NULL;
  g_autoptr(GString) key = g_string_new (NULL);
  int ret;

  g_test_init (&argc, &argv, NULL);
  dir = g_dir_make_tmp ("goodix55b4-cancel-XXXXXX", NULL);
  g_assert_nonnull (dir);
  g_setenv ("GOODIX55B4_STATE_DIR", dir, TRUE);
  /* A key file of our own, so that /etc/goodix55b4/psk.hex on this machine
   * does not matter. Its value does not either: there is no TLS here. */
  for (guint i = 0; i < 2 * GOODIX55B4_PSK_LEN; i++)
    g_string_append_printf (key, "%02x%s", i,
                            i % GOODIX55B4_PSK_LEN == GOODIX55B4_PSK_LEN - 1 ? "\n" : "");
  key_file = g_build_filename (dir, "psk.hex", NULL);
  g_assert_true (g_file_set_contents (key_file, key->str, -1, NULL));
  g_setenv ("GOODIX55B4_PSK_FILE", key_file, TRUE);
  /* No USB device behind it: libfprint must not try to open one. */
  klass = g_type_class_ref (fpi_device_goodix55b4_get_type ());
  FP_DEVICE_CLASS (klass)->type = FP_DEVICE_TYPE_VIRTUAL;

  ADD ("image", FALSE, test_image);
  ADD ("pressed", FALSE, test_pressed);
  ADD ("refresh-setup", TRUE, test_refresh_setup);
  ADD ("finger-wait-is-immediate", FALSE, test_finger_wait_is_immediate);
  ADD ("timeout-releases", FALSE, test_timeout_releases);
  ADD ("enroll", FALSE, test_enroll);
  g_test_add_func ("/cancel/guard-off", test_guard_off);
  ret = g_test_run ();

  baseline = g_build_filename (dir, "clear-baseline.bin", NULL);
  g_unlink (baseline);
  g_unlink (key_file);
  g_rmdir (dir);
  return ret;
}
