/*
 * A simulated 55b4 sensor (see goodix55b4-sim.h).
 *
 * The behaviour copies a 55b4 with firmware 10041 as seen in driver logs:
 * no answer to 0x00, an ACK for everything else, a 52-byte ClientHello, the
 * second client flight in one pack per record, and "no config" in every ACK
 * from a restart until the config upload is done. Finger detection follows
 * docs/FDT-55b4.md, reduced to one level per surface state.
 *
 * The framing is written out here instead of using goodix_proto.c, so a
 * mistake there cannot cancel itself out.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <gio/gio.h>
#include <openssl/ssl.h>
#include <string.h>

#include "goodix55b4-sim.h"

#define PSK_LEN 32
#define USB_PACKET 64
#define EP_IN 0x82
#define EP_OUT 0x01

#define PACK_PROTOCOL 0xa0
#define PACK_TLS 0xb0
#define PACK_TLS_DATA 0xb2
#define TLS_DATA_PREFIX 9

/* Channel readings, >> 1 as in the FDT tables, and how far one must move
 * from its threshold to count. */
#define FDT_CLEAR 0xb0
#define FDT_TOUCHED 0x90
#define FDT_DELTA 0x15

struct _Sim
{
  GUsbDevice *usb;
  gboolean    open;
  gboolean    claimed;
  gboolean    gone;
  gboolean    stuck;
  guint       resets;

  GTask      *read;             /* the pending IN transfer, or NULL */
  guint8     *read_buffer;
  gsize       read_length;
  gulong      read_cancel_id;
  GQueue      tx;               /* GBytes, one per IN transfer */
  guint       pump_id;
  GByteArray *rx;               /* an unfinished pack from the host */
  gsize       transfer_size;
  gboolean    coalesce;
  GBytes     *unsent_ack;       /* waiting to share the reply's transfer */

  char       *firmware;
  guint8      chip_id[4];
  guint8      psk[PSK_LEN];
  guint8      psk_hash[PSK_LEN];
  gboolean    has_config;

  SSL_CTX    *ctx;
  SSL        *ssl;
  BIO        *rbio;
  BIO        *wbio;
  gboolean    tls_finished;     /* handshake complete on this side */
  gboolean    tls_up;           /* confirmed by 0xd4 */
  gint64      finished_at;
  guint       min_settle_ms;

  gboolean    finger;
  guint16     frames[2][GOODIX55B4_PIXELS]; /* clear, finger */
  guint8      armed;
  guint8      thresholds[GOODIX55B4_FDT_CHANNELS];

  guint       ignore[256];
  gboolean    hold[256];
  GBytes     *held;
  int         unplug_on;        /* a command, or -1 */
  guint       corrupt_images;
  guint       count[256];
};

/* ---- sensor to host ---- */

/* Takes the pending read, so that the host may submit another one. */
static GTask *
read_take (Sim *sim)
{
  GTask *task = g_steal_pointer (&sim->read);

  if (sim->read_cancel_id)
    g_signal_handler_disconnect (g_task_get_cancellable (task),
                                 sim->read_cancel_id);
  sim->read_cancel_id = 0;
  return task;
}

typedef struct
{
  GTask  *task;
  GError *error;
} FailedRead;

static gboolean
read_fail_cb (gpointer user_data)
{
  g_autofree FailedRead *failed = user_data;

  g_task_return_error (failed->task, failed->error);
  g_object_unref (failed->task);
  return G_SOURCE_REMOVE;
}

/* From the main loop: the host may be inside a call right now. */
static void
read_fail (GTask *task, GQuark domain, gint code, const char *message)
{
  FailedRead *failed = g_new (FailedRead, 1);

  failed->task = task;
  failed->error = g_error_new_literal (domain, code, message);
  g_idle_add_full (G_PRIORITY_DEFAULT, read_fail_cb, failed, NULL);
}

/* One transfer per dispatch, as separate completions on a real bus. */
static gboolean
pump_cb (gpointer user_data)
{
  Sim *sim = user_data;
  g_autoptr(GBytes) chunk = NULL;
  g_autoptr(GTask) task = NULL;
  const guint8 *data;
  gsize length;

  if (!sim->read || g_queue_is_empty (&sim->tx))
    {
      sim->pump_id = 0;
      return G_SOURCE_REMOVE;
    }
  chunk = g_queue_pop_head (&sim->tx);
  data = g_bytes_get_data (chunk, &length);
  g_assert_cmpuint (length, <=, sim->read_length);
  memcpy (sim->read_buffer, data, length);
  task = read_take (sim);
  g_task_return_int (task, length);
  return G_SOURCE_CONTINUE;
}

static void
pump (Sim *sim)
{
  if (!sim->pump_id && sim->read && !g_queue_is_empty (&sim->tx))
    sim->pump_id = g_idle_add_full (G_PRIORITY_DEFAULT, pump_cb, sim, NULL);
}

static void
send_transfer (Sim *sim, GBytes *data)
{
  gsize length = g_bytes_get_size (data);
  gsize step = sim->transfer_size ? sim->transfer_size : length;

  for (gsize i = 0; i < length; i += step)
    g_queue_push_tail (&sim->tx,
                       g_bytes_new_from_bytes (data, i, MIN (step, length - i)));
  pump (sim);
}

static void
flush_ack (Sim *sim)
{
  g_autoptr(GBytes) ack = g_steal_pointer (&sim->unsent_ack);

  if (ack)
    send_transfer (sim, ack);
}

static void
send_reply (Sim *sim, GBytes *pack)
{
  g_autoptr(GBytes) ack = g_steal_pointer (&sim->unsent_ack);
  g_autoptr(GBytes) both = NULL;
  GByteArray *joined;

  if (!ack)
    {
      send_transfer (sim, pack);
      return;
    }
  joined = g_byte_array_new ();
  g_byte_array_append (joined, g_bytes_get_data (ack, NULL),
                       g_bytes_get_size (ack));
  g_byte_array_append (joined, g_bytes_get_data (pack, NULL),
                       g_bytes_get_size (pack));
  both = g_byte_array_free_to_bytes (joined);
  send_transfer (sim, both);
}

static guint8
sum (const guint8 *data, gsize length)
{
  guint8 s = 0;

  for (gsize i = 0; i < length; i++)
    s += data[i];
  return s;
}

/* Type, length, header checksum, then prefix_length zero bytes and body. */
static GBytes *
make_pack (guint8 type, gsize prefix_length, const guint8 *body, gsize length)
{
  gsize payload = prefix_length + length;
  guint8 *p = g_malloc0 (4 + payload);

  g_assert_cmpuint (payload, <=, G_MAXUINT16);
  p[0] = type;
  p[1] = payload & 0xff;
  p[2] = payload >> 8;
  p[3] = sum (p, 3);
  if (length)
    memcpy (p + 4 + prefix_length, body, length);
  return g_bytes_new_take (p, 4 + payload);
}

static GBytes *
make_message (guint8 cmd, const guint8 *body, gsize length)
{
  g_autofree guint8 *m = g_malloc (3 + length + 1);

  m[0] = cmd;
  m[1] = (length + 1) & 0xff;
  m[2] = (length + 1) >> 8;
  if (length)
    memcpy (m + 3, body, length);
  m[3 + length] = 0xaa - sum (m, 3 + length);
  return make_pack (PACK_PROTOCOL, 0, m, 3 + length + 1);
}

/* The answer to cmd: sent now, or kept if the test asked for that. */
static void
answer (Sim *sim, guint8 cmd, GBytes *pack)
{
  if (sim->hold[cmd])
    {
      g_assert_null (sim->held);
      sim->hold[cmd] = FALSE;
      sim->held = g_bytes_ref (pack);
      flush_ack (sim);
      return;
    }
  send_reply (sim, pack);
}

static void
answer_message (Sim *sim, guint8 cmd, const guint8 *body, gsize length)
{
  g_autoptr(GBytes) pack = make_message (cmd, body, length);

  answer (sim, cmd, pack);
}

/* ---- finger detection ---- */

static guint8
fdt_value (Sim *sim)
{
  return sim->finger ? FDT_TOUCHED : FDT_CLEAR;
}

static guint16
touched_channels (Sim *sim)
{
  guint16 touch = 0;

  for (guint i = 0; i < GOODIX55B4_FDT_CHANNELS; i++)
    if (sim->thresholds[i] > fdt_value (sim) + FDT_DELTA)
      touch |= 1u << i;
  return touch;
}

static GBytes *
make_fdt (Sim *sim, guint8 cmd, guint16 irq, guint16 touch)
{
  guint8 d[4 + 2 * GOODIX55B4_FDT_CHANNELS] = { irq & 0xff, irq >> 8,
                                                touch & 0xff, touch >> 8 };

  for (guint i = 0; i < GOODIX55B4_FDT_CHANNELS; i++)
    {
      d[4 + 2 * i] = (fdt_value (sim) << 1) & 0xff;
      d[5 + 2 * i] = fdt_value (sim) >> 7;
    }
  return make_message (cmd, d, sizeof (d));
}

static void
read_thresholds (Sim *sim, guint8 op, const guint8 *payload, gsize length)
{
  g_assert_cmpuint (length, ==, 2 + 2 * GOODIX55B4_FDT_CHANNELS);
  g_assert_cmphex (payload[0], ==, op);
  g_assert_cmphex (payload[1], ==, 0x01);
  for (guint i = 0; i < GOODIX55B4_FDT_CHANNELS; i++)
    {
      g_assert_cmphex (payload[2 + 2 * i], ==, 0x80);
      sim->thresholds[i] = payload[3 + 2 * i];
    }
}

/* Reports the event an armed finger wait is waiting for, if it is there. */
static void
check_finger_event (Sim *sim)
{
  guint8 cmd = sim->armed;
  guint16 touch = touched_channels (sim);
  g_autoptr(GBytes) event = NULL;
  gboolean above = TRUE;        /* every reading has reached its threshold */
  gboolean risen = FALSE;       /* one is well above it */

  for (guint i = 0; i < GOODIX55B4_FDT_CHANNELS; i++)
    {
      above &= fdt_value (sim) >= sim->thresholds[i];
      risen |= fdt_value (sim) > sim->thresholds[i] + FDT_DELTA;
    }
  if (cmd == 0x32 && touch)
    event = make_fdt (sim, cmd, GOODIX55B4_IRQ_TOUCH, touch);
  else if (cmd == 0x32 && risen)
    event = make_fdt (sim, cmd, GOODIX55B4_IRQ_BASELINE, 0);
  else if (cmd == 0x34 && above)
    event = make_fdt (sim, cmd, GOODIX55B4_IRQ_UP, 0);
  if (!event)
    return;
  sim->armed = 0;
  answer (sim, cmd, event);
}

/* ---- TLS client ---- */

static unsigned int
psk_cb (SSL *ssl, const char *hint, char *identity,
        unsigned int max_identity_len, unsigned char *psk,
        unsigned int max_psk_len)
{
  const Sim *sim = SSL_get_app_data (ssl);

  g_assert_cmpuint (max_psk_len, >=, PSK_LEN);
  identity[0] = '\0';
  memcpy (psk, sim->psk, PSK_LEN);
  return PSK_LEN;
}

static void
tls_clear (Sim *sim)
{
  g_clear_pointer (&sim->ssl, SSL_free);
  sim->rbio = sim->wbio = NULL;
  sim->tls_finished = sim->tls_up = FALSE;
}

static void
tls_start (Sim *sim)
{
  tls_clear (sim);
  sim->ssl = SSL_new (sim->ctx);
  g_assert_nonnull (sim->ssl);
  SSL_set_app_data (sim->ssl, sim);
  sim->rbio = BIO_new (BIO_s_mem ());
  sim->wbio = BIO_new (BIO_s_mem ());
  BIO_set_mem_eof_return (sim->rbio, -1);
  SSL_set_bio (sim->ssl, sim->rbio, sim->wbio);
  SSL_set_connect_state (sim->ssl);
}

/* Takes the next record the TLS client wrote, or NULL. */
static GBytes *
tls_take_record (Sim *sim)
{
  guint8 header[5];
  guint8 *record;
  gsize length;

  if (BIO_ctrl_pending (sim->wbio) == 0)
    return NULL;
  g_assert_cmpint (BIO_read (sim->wbio, header, 5), ==, 5);
  length = header[3] << 8 | header[4];
  record = g_malloc (5 + length);
  memcpy (record, header, 5);
  g_assert_cmpint (BIO_read (sim->wbio, record + 5, length), ==, (int) length);
  return g_bytes_new_take (record, 5 + length);
}

/* Advances the handshake and sends each record in a pack of its own. */
static void
tls_step (Sim *sim)
{
  gboolean first = TRUE;
  GBytes *record;

  if (SSL_do_handshake (sim->ssl) == 1)
    {
      sim->tls_finished = TRUE;
      sim->finished_at = g_get_monotonic_time ();
    }
  while ((record = tls_take_record (sim)))
    {
      gsize length;
      const guint8 *data = g_bytes_get_data (record, &length);
      g_autoptr(GBytes) pack = make_pack (PACK_TLS, 0, data, length);

      if (first)
        send_reply (sim, pack);
      else
        send_transfer (sim, pack);
      first = FALSE;
      g_bytes_unref (record);
    }
}

static void
tls_receive (Sim *sim, const guint8 *data, gsize length)
{
  g_assert_nonnull (sim->ssl);
  g_assert_false (sim->tls_finished);
  g_assert_cmpint (BIO_write (sim->rbio, data, length), ==, (int) length);
  tls_step (sim);
}

/* ---- image ---- */

/* The CRC-32/MPEG-2 of the image, bit by bit. */
static guint32
crc32_mpeg2 (const guint8 *data, gsize length)
{
  guint32 crc = 0xffffffffu;

  for (gsize i = 0; i < length; i++)
    {
      crc ^= (guint32) data[i] << 24;
      for (guint b = 0; b < 8; b++)
        crc = crc & 0x80000000u ? crc << 1 ^ 0x04c11db7u : crc << 1;
    }
  return crc;
}

/* 4 pixels in 6 bytes, then the CRC as two halves, low half first. */
static void
pack_image (const guint16 *px, guint8 out[GOODIX55B4_IMAGE_BYTES])
{
  guint8 *t = out + GOODIX55B4_PACKED_BYTES;
  guint32 crc;

  for (guint i = 0; i < GOODIX55B4_PIXELS; i += 4)
    {
      const guint16 *p = px + i;
      guint8 *c = out + i / 4 * 6;

      c[0] = (p[1] & 0x0f) << 4 | p[0] >> 8;
      c[1] = p[0] & 0xff;
      c[2] = p[2] & 0xff;
      c[3] = p[1] >> 4;
      c[4] = p[3] >> 4;
      c[5] = (p[3] & 0x0f) << 4 | p[2] >> 8;
    }
  crc = crc32_mpeg2 (out, GOODIX55B4_PACKED_BYTES);
  t[0] = crc >> 8;
  t[1] = crc;
  t[2] = crc >> 24;
  t[3] = crc >> 16;
}

static void
send_image (Sim *sim)
{
  guint8 plain[GOODIX55B4_IMAGE_BYTES];
  g_autoptr(GBytes) record = NULL;
  g_autoptr(GBytes) pack = NULL;
  gsize written = 0;

  if (!sim->tls_up)
    {
      /* Asks for a new session instead (#17). */
      static const guint8 reason[2] = { 0 };

      pack = make_message (0xd0, reason, sizeof (reason));
      answer (sim, 0x20, pack);
      return;
    }
  pack_image (sim->frames[sim->finger], plain);
  if (sim->corrupt_images)
    {
      sim->corrupt_images--;
      plain[100] ^= 0x01;
    }
  g_assert_true (SSL_write_ex (sim->ssl, plain, sizeof (plain), &written));
  g_assert_cmpuint (written, ==, sizeof (plain));
  record = tls_take_record (sim);
  g_assert_nonnull (record);
  g_assert_cmpuint (BIO_ctrl_pending (sim->wbio), ==, 0);
  pack = make_pack (PACK_TLS_DATA, TLS_DATA_PREFIX,
                    g_bytes_get_data (record, NULL), g_bytes_get_size (record));
  answer (sim, 0x20, pack);
}

/* ---- commands ---- */

static void
unplug (Sim *sim)
{
  sim->gone = TRUE;
  sim->armed = 0;
  g_queue_clear_full (&sim->tx, (GDestroyNotify) g_bytes_unref);
  g_clear_pointer (&sim->unsent_ack, g_bytes_unref);
  if (sim->read)
    read_fail (read_take (sim), G_USB_DEVICE_ERROR,
               G_USB_DEVICE_ERROR_NO_DEVICE, "No such device");
}

static void
check_config (const guint8 *config, gsize length)
{
  guint16 s = 0xa5a5;

  g_assert_cmpuint (length, ==, 256);
  for (gsize i = 0; i < length; i += 2)
    s += config[i] | config[i + 1] << 8;
  g_assert_cmphex (s, ==, 0);
}

static void
send_psk_hash (Sim *sim)
{
  /* status, flags, length, hash */
  guint8 d[9 + PSK_LEN] = { 0x00, 0x07, 0x00, 0x02, 0xbb, PSK_LEN };

  memcpy (d + 9, sim->psk_hash, PSK_LEN);
  answer_message (sim, 0xe4, d, sizeof (d));
}

static void
run_command (Sim *sim, guint8 cmd, const guint8 *payload, gsize length)
{
  static const guint8 ok[2] = { 0x01, 0x00 };

  switch (cmd)
    {
    case 0x20:
      g_assert_cmpmem (payload, length, ok, sizeof (ok));
      send_image (sim);
      break;

    case 0x32:
    case 0x34:
      read_thresholds (sim, cmd == 0x32 ? 0x0c : 0x0e, payload, length);
      sim->armed = cmd;
      check_finger_event (sim);
      break;

    case 0x36:
      {
        g_autoptr(GBytes) reading = NULL;
        guint16 touch;

        read_thresholds (sim, 0x0d, payload, length);
        touch = touched_channels (sim);
        reading = make_fdt (sim, cmd, touch ? 0x0102 : 0x0180, touch);
        answer (sim, cmd, reading);
      }
      break;

    case 0x60:                  /* sleep; also ends a finger wait */
      g_assert_cmpmem (payload, length, ok, sizeof (ok));
      sim->armed = 0;
      break;

    case 0x70:
    case 0x96:
      break;                    /* ACK only */

    case 0x82:
      answer_message (sim, cmd, sim->chip_id, sizeof (sim->chip_id));
      break;

    case 0x90:
      check_config (payload, length);
      sim->has_config = TRUE;
      answer_message (sim, cmd, ok, sizeof (ok));
      break;

    case 0x92:
      g_assert_cmpuint (length, ==, 1);
      g_assert_cmphex (payload[0], ==, 0x6c);
      answer_message (sim, cmd, ok, sizeof (ok));
      break;

    case 0xa2:
      {
        static const guint8 done[3] = { 0x01, GOODIX55B4_RESET_NUMBER & 0xff,
                                        GOODIX55B4_RESET_NUMBER >> 8 };

        answer_message (sim, cmd, done, sizeof (done));
      }
      break;

    case 0xa6:
      {
        /* tcode 0x100, FDT delta 0x14 */
        static const guint8 otp[32] = { [22] = 0xf8, [23] = 0x07 };

        answer_message (sim, cmd, otp, sizeof (otp));
      }
      break;

    case 0xa8:
      answer_message (sim, cmd, (const guint8 *) sim->firmware,
                      strlen (sim->firmware) + 1);
      break;

    case 0xd0:
      tls_start (sim);
      tls_step (sim);
      break;

    case 0xd4:
      g_assert_true (sim->tls_finished);
      sim->tls_up = g_get_monotonic_time () - sim->finished_at >=
                    sim->min_settle_ms * G_TIME_SPAN_MILLISECOND;
      break;

    case 0xe4:
      send_psk_hash (sim);
      break;

    default:
      g_error ("the simulated sensor does not know command 0x%02x", cmd);
    }
}

static void
receive_message (Sim *sim, const guint8 *data, gsize length)
{
  guint8 cmd = data[0];
  guint8 ack[2] = { cmd, 0x01 };

  /* The length field counts the checksum. */
  g_assert_cmpuint (length, >=, 4);
  g_assert_cmpuint (data[1] | data[2] << 8, ==, length - 3);
  if (cmd == 0x00)
    g_assert_cmphex (data[length - 1], ==, 0x88);
  else
    g_assert_cmphex (data[length - 1], ==, (guint8) (0xaa - sum (data, length - 1)));

  sim->count[cmd]++;
  if (cmd == 0x00)
    return;
  if (sim->unplug_on == cmd)
    {
      sim->unplug_on = -1;
      unplug (sim);
      return;
    }
  if (sim->ignore[cmd])
    {
      sim->ignore[cmd]--;
      return;
    }
  if (!sim->has_config)
    ack[1] |= 0x02;
  sim->unsent_ack = make_message (0xb0, ack, sizeof (ack));
  if (!sim->coalesce)
    flush_ack (sim);
  run_command (sim, cmd, data + 3, length - 4);
  flush_ack (sim);              /* nothing followed to share it with */
}

static void
receive_transfer (Sim *sim, const guint8 *data, gsize length)
{
  const guint8 *p;
  gsize payload, used;

  g_byte_array_append (sim->rx, data, length);
  p = sim->rx->data;
  g_assert_cmphex (p[3], ==, sum (p, 3));
  payload = p[1] | p[2] << 8;
  used = 4 + payload;
  if (sim->rx->len < used)
    return;
  /* Padded with zeros to whole USB packets, and no further. */
  g_assert_cmpuint (sim->rx->len - used, <, USB_PACKET);
  for (gsize i = used; i < sim->rx->len; i++)
    g_assert_cmphex (p[i], ==, 0);

  if (p[0] == PACK_PROTOCOL)
    {
      receive_message (sim, p + 4, payload);
    }
  else
    {
      g_assert_cmphex (p[0], ==, PACK_TLS);
      tls_receive (sim, p + 4, payload);
    }
  g_byte_array_set_size (sim->rx, 0);
}

/* ---- GUsb ---- */

static Sim *
sim_of (GUsbDevice *usb)
{
  Sim *sim = g_object_get_data (G_OBJECT (usb), "sim");

  g_assert_nonnull (sim);
  return sim;
}

static gboolean
check_present (Sim *sim, GError **error)
{
  if (!sim->gone)
    return TRUE;
  g_set_error_literal (error, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_NO_DEVICE,
                       "No such device");
  return FALSE;
}

gboolean
g_usb_device_open (GUsbDevice *usb, GError **error)
{
  Sim *sim = sim_of (usb);

  if (sim->open)
    {
      g_set_error_literal (error, G_USB_DEVICE_ERROR,
                           G_USB_DEVICE_ERROR_ALREADY_OPEN,
                           "Device is already open");
      return FALSE;
    }
  if (!check_present (sim, error))
    return FALSE;
  sim->open = TRUE;
  return TRUE;
}

gboolean
g_usb_device_close (GUsbDevice *usb, GError **error)
{
  Sim *sim = sim_of (usb);

  if (!sim->open)
    {
      g_set_error_literal (error, G_USB_DEVICE_ERROR,
                           G_USB_DEVICE_ERROR_NOT_OPEN,
                           "Device has not been opened");
      return FALSE;
    }
  sim->open = sim->claimed = FALSE;
  return TRUE;
}

gboolean
g_usb_device_reset (GUsbDevice *usb, GError **error)
{
  Sim *sim = sim_of (usb);

  g_assert_true (sim->open);
  if (!check_present (sim, error))
    return FALSE;
  sim->resets++;
  sim->stuck = FALSE;
  sim->armed = 0;
  g_queue_clear_full (&sim->tx, (GDestroyNotify) g_bytes_unref);
  g_byte_array_set_size (sim->rx, 0);
  tls_clear (sim);
  return TRUE;
}

gboolean
g_usb_device_claim_interface (GUsbDevice *usb, gint iface,
                              GUsbDeviceClaimInterfaceFlags flags,
                              GError **error)
{
  Sim *sim = sim_of (usb);

  g_assert_true (sim->open);
  g_assert_false (sim->claimed);
  g_assert_cmpint (iface, ==, GOODIX55B4_INTERFACE);
  if (!check_present (sim, error))
    return FALSE;
  sim->claimed = TRUE;
  return TRUE;
}

gboolean
g_usb_device_release_interface (GUsbDevice *usb, gint iface,
                                GUsbDeviceClaimInterfaceFlags flags,
                                GError **error)
{
  Sim *sim = sim_of (usb);

  g_assert_true (sim->claimed);
  g_assert_cmpint (iface, ==, GOODIX55B4_INTERFACE);
  sim->claimed = FALSE;
  return check_present (sim, error);
}

gboolean
g_usb_device_bulk_transfer (GUsbDevice *usb, guint8 endpoint, guint8 *data,
                            gsize length, gsize *actual_length, guint timeout,
                            GCancellable *cancellable, GError **error)
{
  Sim *sim = sim_of (usb);

  g_assert_true (sim->claimed);
  g_assert_cmphex (endpoint, ==, EP_OUT);
  g_assert_cmpuint (length, ==, USB_PACKET);
  *actual_length = 0;
  if (!check_present (sim, error))
    return FALSE;
  if (sim->stuck)
    {
      g_set_error_literal (error, G_USB_DEVICE_ERROR,
                           G_USB_DEVICE_ERROR_TIMED_OUT, "Operation timed out");
      return FALSE;
    }
  *actual_length = length;
  receive_transfer (sim, data, length);
  return TRUE;
}

static void
read_cancelled_cb (GCancellable *cancellable, gpointer user_data)
{
  Sim *sim = user_data;

  read_fail (read_take (sim), G_IO_ERROR, G_IO_ERROR_CANCELLED,
             "Operation was cancelled");
}

void
g_usb_device_bulk_transfer_async (GUsbDevice *usb, guint8 endpoint,
                                  guint8 *data, gsize length, guint timeout,
                                  GCancellable *cancellable,
                                  GAsyncReadyCallback callback,
                                  gpointer user_data)
{
  Sim *sim = sim_of (usb);
  GTask *task = g_task_new (usb, cancellable, callback, user_data);

  g_assert_cmphex (endpoint, ==, EP_IN);
  g_assert_null (sim->read);    /* one read loop */
  g_assert_cmpuint (length % USB_PACKET, ==, 0);
  if (sim->gone)
    {
      read_fail (task, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_NO_DEVICE,
                 "No such device");
      return;
    }
  g_assert_true (sim->claimed);
  sim->read = task;
  sim->read_buffer = data;
  sim->read_length = length;
  if (cancellable)
    sim->read_cancel_id = g_signal_connect (cancellable, "cancelled",
                                            G_CALLBACK (read_cancelled_cb), sim);
  pump (sim);
}

gssize
g_usb_device_bulk_transfer_finish (GUsbDevice *usb, GAsyncResult *result,
                                   GError **error)
{
  g_assert_true (g_task_is_valid (result, usb));
  return g_task_propagate_int (G_TASK (result), error);
}

/* ---- control ---- */

Sim *
sim_new (const guint8 *psk)
{
  static const guint8 chip_id[4] = { 0x0c, 0xa1, 0x00, 0x22 }; /* 0x00220ca1 */
  Sim *sim = g_new0 (Sim, 1);

  sim->usb = g_object_new (G_USB_TYPE_DEVICE, NULL);
  g_object_set_data (G_OBJECT (sim->usb), "sim", sim);
  g_queue_init (&sim->tx);
  sim->rx = g_byte_array_new ();
  sim->unplug_on = -1;
  sim->has_config = TRUE;       /* it survives a close */
  sim_set_firmware (sim, GOODIX55B4_FIRMWARE_PREFIX "10041");
  sim_set_chip_id (sim, chip_id);
  memcpy (sim->psk, psk, PSK_LEN);

  sim->ctx = SSL_CTX_new (TLS_client_method ());
  g_assert_nonnull (sim->ctx);
  g_assert_true (SSL_CTX_set_min_proto_version (sim->ctx, TLS1_2_VERSION));
  g_assert_true (SSL_CTX_set_max_proto_version (sim->ctx, TLS1_2_VERSION));
  g_assert_true (SSL_CTX_set_cipher_list (sim->ctx, "PSK-AES128-CBC-SHA256"));
  SSL_CTX_set_options (sim->ctx, SSL_OP_NO_EXTENDED_MASTER_SECRET |
                       SSL_OP_NO_ENCRYPT_THEN_MAC | SSL_OP_NO_TICKET);
  SSL_CTX_set_psk_client_callback (sim->ctx, psk_cb);
  return sim;
}

void
sim_free (Sim *sim)
{
  g_assert_null (sim->read);
  g_clear_handle_id (&sim->pump_id, g_source_remove);
  g_queue_clear_full (&sim->tx, (GDestroyNotify) g_bytes_unref);
  g_clear_pointer (&sim->unsent_ack, g_bytes_unref);
  g_clear_pointer (&sim->held, g_bytes_unref);
  g_byte_array_unref (sim->rx);
  tls_clear (sim);
  SSL_CTX_free (sim->ctx);
  g_free (sim->firmware);
  g_assert_finalize_object (sim->usb);
  g_free (sim);
}

GUsbDevice *
sim_usb_device (Sim *sim)
{
  return sim->usb;
}

void
sim_set_firmware (Sim *sim, const char *firmware)
{
  g_free (sim->firmware);
  sim->firmware = g_strdup (firmware);
}

void
sim_set_chip_id (Sim *sim, const guint8 *chip_id)
{
  memcpy (sim->chip_id, chip_id, sizeof (sim->chip_id));
}

void
sim_set_psk_hash (Sim *sim, const guint8 *hash)
{
  memcpy (sim->psk_hash, hash, PSK_LEN);
}

void
sim_set_frames (Sim *sim, const guint16 *clear, const guint16 *finger)
{
  memcpy (sim->frames[0], clear, sizeof (sim->frames[0]));
  memcpy (sim->frames[1], finger, sizeof (sim->frames[1]));
}

void
sim_set_finger (Sim *sim, gboolean on)
{
  sim->finger = on;
  if (sim->armed)
    check_finger_event (sim);
}

void
sim_set_transfer_size (Sim *sim, gsize size)
{
  sim->transfer_size = size;
}

void
sim_set_coalesce (Sim *sim, gboolean coalesce)
{
  sim->coalesce = coalesce;
}

void
sim_ignore (Sim *sim, guint8 cmd, guint count)
{
  sim->ignore[cmd] = count;
}

void
sim_hold (Sim *sim, guint8 cmd)
{
  sim->hold[cmd] = TRUE;
}

gboolean
sim_is_holding (Sim *sim)
{
  return sim->held != NULL;
}

void
sim_release (Sim *sim)
{
  g_autoptr(GBytes) held = g_steal_pointer (&sim->held);

  g_assert_nonnull (held);
  send_transfer (sim, held);
}

void
sim_corrupt_images (Sim *sim, guint count)
{
  sim->corrupt_images = count;
}

void
sim_set_min_settle_ms (Sim *sim, guint ms)
{
  sim->min_settle_ms = ms;
}

void
sim_set_stuck (Sim *sim)
{
  sim->stuck = TRUE;
}

void
sim_unplug_on (Sim *sim, guint8 cmd)
{
  sim->unplug_on = cmd;
}

void
sim_replug (Sim *sim)
{
  g_assert_true (sim->gone);
  g_assert_false (sim->open);
  sim->gone = FALSE;
  sim->has_config = FALSE;
  g_byte_array_set_size (sim->rx, 0);
  tls_clear (sim);
}

guint
sim_count (Sim *sim, guint8 cmd)
{
  return sim->count[cmd];
}

void
sim_clear_counts (Sim *sim)
{
  memset (sim->count, 0, sizeof (sim->count));
}

guint
sim_usb_resets (Sim *sim)
{
  return sim->resets;
}

gboolean
sim_usb_is_open (Sim *sim)
{
  return sim->open;
}

gboolean
sim_usb_is_claimed (Sim *sim)
{
  return sim->claimed;
}

guint8
sim_armed (Sim *sim)
{
  return sim->armed;
}
