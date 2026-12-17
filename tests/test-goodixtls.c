/*
 * Unit tests for the memory-BIO TLS server (driver/goodix55b4/goodixtls.c).
 *
 * An OpenSSL client configured like the sensor (TLS 1.2,
 * PSK-AES128-CBC-SHA256, all-zero PSK, no extended master secret, no
 * encrypt-then-MAC) plays the device. Build and run: scripts/run-tests.sh
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <glib.h>
#include <glib/gstdio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <string.h>
#include <unistd.h>

#include "fp-device.h"
#include "goodixtls.h"
#include "goodixtls-debug.h"

#define IMAGE_BYTES (108 * 88 / 4 * 6 + 4) /* GOODIX55B4_IMAGE_BYTES */

typedef struct
{
  SSL_CTX *ctx;
  SSL     *ssl;
  BIO     *rbio;
  BIO     *wbio;
} Device;

static guint8 device_psk_fill;
static const char *device_ciphers = "PSK-AES128-CBC-SHA256";
/* What the sensor's ClientHello leaves out; a test clears it to play a
 * firmware that offers these extensions. */
#define DEVICE_DEFAULT_OPTIONS (SSL_OP_NO_EXTENDED_MASTER_SECRET | \
                                SSL_OP_NO_ENCRYPT_THEN_MAC | SSL_OP_NO_TICKET)
static uint64_t device_options = DEVICE_DEFAULT_OPTIONS;

static unsigned int
device_psk_cb (SSL *ssl, const char *hint, char *identity,
               unsigned int max_identity_len, unsigned char *psk,
               unsigned int max_psk_len)
{
  g_assert_cmpuint (max_psk_len, >=, GOODIX_TLS_PSK_LENGTH);
  identity[0] = '\0';
  memset (psk, device_psk_fill, GOODIX_TLS_PSK_LENGTH);
  return GOODIX_TLS_PSK_LENGTH;
}

static void
device_init (Device *d, guint8 psk_fill)
{
  device_psk_fill = psk_fill;
  d->ctx = SSL_CTX_new (TLS_client_method ());
  g_assert_nonnull (d->ctx);
  g_assert_true (SSL_CTX_set_min_proto_version (d->ctx, TLS1_2_VERSION));
  g_assert_true (SSL_CTX_set_max_proto_version (d->ctx, TLS1_2_VERSION));
  g_assert_true (SSL_CTX_set_cipher_list (d->ctx, device_ciphers));
  SSL_CTX_set_options (d->ctx, device_options);
  SSL_CTX_set_psk_client_callback (d->ctx, device_psk_cb);
  d->ssl = SSL_new (d->ctx);
  d->rbio = BIO_new (BIO_s_mem ());
  d->wbio = BIO_new (BIO_s_mem ());
  BIO_set_mem_eof_return (d->rbio, -1);
  SSL_set_bio (d->ssl, d->rbio, d->wbio);
  SSL_set_connect_state (d->ssl);
}

static void
device_clear (Device *d)
{
  SSL_free (d->ssl);
  SSL_CTX_free (d->ctx);
}

static GBytes *
device_output (Device *d)
{
  size_t n = BIO_ctrl_pending (d->wbio);
  guint8 *buf = g_malloc (n ? n : 1);

  if (n)
    g_assert_cmpint (BIO_read (d->wbio, buf, n), ==, (int) n);
  return g_bytes_new_take (buf, n);
}

static void
device_input (Device *d, GBytes *data)
{
  gsize n;
  const guint8 *p = g_bytes_get_data (data, &n);

  if (n)
    g_assert_cmpint (BIO_write (d->rbio, p, n), ==, (int) n);
}

/* Runs the device's side; returns its flight (possibly empty). */
static GBytes *
device_step (Device *d, GBytes *from_server, gboolean *done)
{
  int ret;

  if (from_server)
    device_input (d, from_server);
  ret = SSL_do_handshake (d->ssl);
  *done = ret == 1;
  if (ret != 1)
    g_assert_cmpint (SSL_get_error (d->ssl, ret), ==, SSL_ERROR_WANT_READ);
  return device_output (d);
}

static GBytes *
device_encrypt (Device *d, const guint8 *plain, gsize len)
{
  gsize written = 0;

  g_assert_true (SSL_write_ex (d->ssl, plain, len, &written));
  g_assert_cmpuint (written, ==, len);
  return device_output (d);
}

/* Feeds `data` to the server in pieces of `chunk` bytes (0: at once), as the
 * device may split a flight over packs. Returns the server's last output. */
static GBytes *
server_feed (GoodixTlsServer *s, GBytes *data, gsize chunk,
             gboolean *established)
{
  gsize n;
  const guint8 *p = g_bytes_get_data (data, &n);
  g_autoptr(GByteArray) out = g_byte_array_new ();
  gsize off = 0;

  *established = FALSE;
  do
    {
      gsize len = chunk ? MIN (chunk, n - off) : n;
      g_autoptr(GBytes) o = NULL;
      g_autoptr(GError) error = NULL;

      g_assert_true (goodix_tls_server_handshake (s, p + off, len, &o,
                                                  established, &error));
      g_assert_no_error (error);
      if (o)
        {
          /* Nothing but the last piece may produce output. */
          g_assert_cmpuint (off + len, ==, n);
          g_byte_array_append (out, g_bytes_get_data (o, NULL),
                               g_bytes_get_size (o));
        }
      off += len;
    }
  while (off < n);
  return g_byte_array_free_to_bytes (g_steal_pointer (&out));
}

/* Completes a handshake between s (taken) and a device using a PSK of
 * psk_fill bytes. */
static GoodixTlsServer *
connect_server (GoodixTlsServer *s, Device *d, gsize chunk, guint8 psk_fill)
{
  g_autoptr(GBytes) hello = NULL;
  g_autoptr(GBytes) server_hello = NULL;
  g_autoptr(GBytes) client_flight = NULL;
  g_autoptr(GBytes) server_finished = NULL;
  g_autoptr(GBytes) rest = NULL;
  gboolean established, done;

  g_assert_nonnull (s);
  device_init (d, psk_fill);

  hello = device_step (d, NULL, &done);
  g_assert_false (done);
  server_hello = server_feed (s, hello, 0, &established);
  g_assert_false (established);
  g_assert_cmpuint (g_bytes_get_size (server_hello), >, 0);
  g_assert_false (goodix_tls_server_is_established (s));

  client_flight = device_step (d, server_hello, &done);
  g_assert_false (done);
  server_finished = server_feed (s, client_flight, chunk, &established);
  g_assert_true (established);
  g_assert_cmpuint (g_bytes_get_size (server_finished), >, 0);

  rest = device_step (d, server_finished, &done);
  g_assert_true (done);
  g_assert_cmpuint (g_bytes_get_size (rest), ==, 0);
  g_assert_true (goodix_tls_server_is_established (s));
  g_assert_cmpstr (SSL_get_cipher_name (d->ssl), ==, "PSK-AES128-CBC-SHA256");
  return s;
}

static GoodixTlsServer *
connect_pair (Device *d, gsize chunk)
{
  g_autoptr(GError) error = NULL;
  GoodixTlsServer *s = goodix_tls_server_new (&error);

  g_assert_no_error (error);
  return connect_server (s, d, chunk, 0x00);
}

static guint8 *
pattern (gsize len)
{
  guint8 *p = g_malloc (len);

  for (gsize i = 0; i < len; i++)
    p[i] = (guint8) (i * 31 + 7);
  return p;
}

static void
check_roundtrip (GoodixTlsServer *s, Device *d, gsize len)
{
  g_autofree guint8 *plain = pattern (len);
  g_autoptr(GBytes) records = device_encrypt (d, plain, len);
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) out = goodix_tls_server_decrypt (
    s, g_bytes_get_data (records, NULL), g_bytes_get_size (records), &error);

  g_assert_no_error (error);
  g_assert_nonnull (out);
  g_assert_cmpmem (g_bytes_get_data (out, NULL), g_bytes_get_size (out),
                   plain, len);
}

static void
test_handshake_and_image (void)
{
  Device d;
  g_autoptr(GoodixTlsServer) s = connect_pair (&d, 0);

  /* A frame fits one record; several frames on one session. */
  check_roundtrip (s, &d, IMAGE_BYTES);
  check_roundtrip (s, &d, IMAGE_BYTES);
  device_clear (&d);
}

static void
test_handshake_fragmented (void)
{
  /* The client flight arriving in many small packs. */
  for (gsize chunk = 1; chunk <= 64; chunk *= 4)
    {
      Device d;
      g_autoptr(GoodixTlsServer) s = connect_pair (&d, chunk);

      check_roundtrip (s, &d, 100);
      device_clear (&d);
    }
}

static void
test_multi_record (void)
{
  Device d;
  g_autoptr(GoodixTlsServer) s = connect_pair (&d, 0);

  /* > 16 KiB: several records in one pack, all returned (the old code
   * returned the first record only). */
  check_roundtrip (s, &d, 40000);
  device_clear (&d);
}

static void
test_empty_feed (void)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GoodixTlsServer) s = goodix_tls_server_new (&error);
  g_autoptr(GBytes) out = NULL;
  gboolean established = TRUE;

  g_assert_true (goodix_tls_server_handshake (s, NULL, 0, &out, &established,
                                              &error));
  g_assert_no_error (error);
  g_assert_null (out);
  g_assert_false (established);
}

static void
test_decrypt_before_handshake (void)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GoodixTlsServer) s = goodix_tls_server_new (&error);
  static const guint8 junk[16] = { 0x17, 0x03, 0x03, 0x00, 0x0b };

  g_assert_null (goodix_tls_server_decrypt (s, junk, sizeof (junk), &error));
  g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO);
}

static void
test_garbage_hello (void)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GoodixTlsServer) s = goodix_tls_server_new (&error);
  g_autofree guint8 *junk = pattern (300);
  g_autoptr(GBytes) out = NULL;
  g_autoptr(GBytes) again = NULL;
  gboolean established;

  g_assert_false (goodix_tls_server_handshake (s, junk, 300, &out,
                                               &established, &error));
  g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO);
  g_assert_false (established);
  g_clear_error (&error);

  /* The session stays failed. */
  g_assert_false (goodix_tls_server_handshake (s, NULL, 0, &again,
                                               &established, &error));
  g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO);
  g_assert_null (again);
}

static void
test_wrong_psk (void)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GoodixTlsServer) s = goodix_tls_server_new (&error);
  g_autoptr(GBytes) hello = NULL;
  g_autoptr(GBytes) server_hello = NULL;
  g_autoptr(GBytes) flight = NULL;
  g_autoptr(GBytes) alert = NULL;
  gboolean established, done;
  Device d;

  device_init (&d, 0x41);
  hello = device_step (&d, NULL, &done);
  server_hello = server_feed (s, hello, 0, &established);
  flight = device_step (&d, server_hello, &done);

  g_assert_false (goodix_tls_server_handshake (
    s, g_bytes_get_data (flight, NULL), g_bytes_get_size (flight), &alert,
    &established, &error));
  g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO);
  g_assert_false (established);
  g_assert_false (goodix_tls_server_is_established (s));
  /* The alert for the device: one TLS alert record. */
  g_assert_nonnull (alert);
  g_assert_cmpuint (((const guint8 *) g_bytes_get_data (alert, NULL))[0], ==, 21);
  device_clear (&d);
}

/* A sensor that keeps its Windows pairing key: the server uses the PSK it
 * was given, and only that one. */
static void
test_custom_psk (void)
{
  guint8 key[GOODIX_TLS_PSK_LENGTH];
  g_autoptr(GError) error = NULL;
  GoodixTlsServer *raw;
  Device d;

  memset (key, 0x41, sizeof (key));
  raw = goodix_tls_server_new_with_psk (key, &error);
  g_assert_no_error (error);
  /* The server keeps its own copy. */
  memset (key, 0x00, sizeof (key));
  {
    g_autoptr(GoodixTlsServer) s = connect_server (raw, &d, 0, 0x41);
    check_roundtrip (s, &d, IMAGE_BYTES);
    device_clear (&d);
  }
}

static void
test_custom_psk_rejects_zero (void)
{
  guint8 key[GOODIX_TLS_PSK_LENGTH];
  g_autoptr(GError) error = NULL;
  g_autoptr(GoodixTlsServer) s = NULL;
  g_autoptr(GBytes) hello = NULL;
  g_autoptr(GBytes) server_hello = NULL;
  g_autoptr(GBytes) flight = NULL;
  g_autoptr(GBytes) alert = NULL;
  gboolean established, done;
  Device d;

  memset (key, 0x41, sizeof (key));
  s = goodix_tls_server_new_with_psk (key, &error);
  g_assert_no_error (error);
  device_init (&d, 0x00);
  hello = device_step (&d, NULL, &done);
  server_hello = server_feed (s, hello, 0, &established);
  flight = device_step (&d, server_hello, &done);
  g_assert_false (goodix_tls_server_handshake (
    s, g_bytes_get_data (flight, NULL), g_bytes_get_size (flight), &alert,
    &established, &error));
  g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO);
  g_assert_false (goodix_tls_server_is_established (s));
  device_clear (&d);
}

static void
test_null_psk (void)
{
  g_autoptr(GError) error = NULL;

  g_assert_null (goodix_tls_server_new_with_psk (NULL, &error));
  g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_GENERAL);
}

static void
test_truncated_record (void)
{
  Device d;
  g_autoptr(GoodixTlsServer) s = connect_pair (&d, 0);
  g_autofree guint8 *plain = pattern (IMAGE_BYTES);
  g_autoptr(GBytes) records = device_encrypt (&d, plain, IMAGE_BYTES);
  g_autoptr(GError) error = NULL;

  g_assert_null (goodix_tls_server_decrypt (
    s, g_bytes_get_data (records, NULL), g_bytes_get_size (records) - 10,
    &error));
  g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO);
  g_assert_false (goodix_tls_server_is_established (s));
  device_clear (&d);
}

static void
test_corrupted_record (void)
{
  Device d;
  g_autoptr(GoodixTlsServer) s = connect_pair (&d, 0);
  g_autofree guint8 *plain = pattern (IMAGE_BYTES);
  g_autoptr(GBytes) records = device_encrypt (&d, plain, IMAGE_BYTES);
  gsize n = g_bytes_get_size (records);
  g_autofree guint8 *bad = g_memdup2 (g_bytes_get_data (records, NULL), n);
  g_autoptr(GError) error = NULL;

  bad[n / 2] ^= 0x01;
  g_assert_null (goodix_tls_server_decrypt (s, bad, n, &error));
  g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO);
  /* An empty queue: the error was not left for the next caller. */
  g_assert_cmpuint (ERR_peek_error (), ==, 0);
  device_clear (&d);
}

/* A client offering only another suite: refused by default, accepted when
 * GOODIX55B4_TLS_CIPHERS allows it. */
static gboolean
handshake_with_other_suite (void)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GoodixTlsServer) s = goodix_tls_server_new (&error);
  g_autoptr(GBytes) hello = NULL;
  g_autoptr(GBytes) out = NULL;
  gboolean established, done, ok;
  Device d;

  g_assert_no_error (error);
  device_ciphers = "PSK-AES256-CBC-SHA384";
  device_init (&d, 0x00);
  hello = device_step (&d, NULL, &done);
  ok = goodix_tls_server_handshake (s, g_bytes_get_data (hello, NULL),
                                    g_bytes_get_size (hello), &out,
                                    &established, &error);
  device_clear (&d);
  device_ciphers = "PSK-AES128-CBC-SHA256";
  return ok;
}

static void
test_cipher_restricted (void)
{
  g_unsetenv ("GOODIX55B4_TLS_CIPHERS");
  g_assert_false (handshake_with_other_suite ());

  g_setenv ("GOODIX55B4_TLS_CIPHERS", "PSK-AES256-CBC-SHA384", TRUE);
  g_test_expect_message ("libfprint-goodixtls", G_LOG_LEVEL_WARNING,
                         "GOODIX55B4_TLS_CIPHERS=PSK-AES256-CBC-SHA384 overrides*");
  g_assert_true (handshake_with_other_suite ());
  g_test_assert_expected_messages ();
  g_unsetenv ("GOODIX55B4_TLS_CIPHERS");
}

static void
test_free_null (void)
{
  goodix_tls_server_free (NULL);
}

/* A device offering EMS, EtM and a session ticket (as a newer firmware
 * might) against a server built with debug_flags. Returns the server's
 * flights described, ServerHello flight first. */
typedef struct
{
  gchar *server_hello;
  gchar *server_finished;
} Flights;

static void
flights_clear (Flights *f)
{
  g_free (f->server_hello);
  g_free (f->server_finished);
}

static Flights
handshake_offering_extensions (guint debug_flags)
{
  static const guint8 zero_psk[GOODIX_TLS_PSK_LENGTH] = { 0 };
  g_autoptr(GError) error = NULL;
  g_autoptr(GoodixTlsServer) s = goodix_tls_server_new_full (zero_psk,
                                                             debug_flags,
                                                             &error);
  g_autoptr(GBytes) hello = NULL;
  g_autoptr(GBytes) server_hello = NULL;
  g_autoptr(GBytes) client_flight = NULL;
  g_autoptr(GBytes) server_finished = NULL;
  g_autoptr(GBytes) rest = NULL;
  gboolean established, done, encrypted = FALSE;
  Flights f;
  Device d;

  g_assert_no_error (error);
  device_options = 0;
  device_init (&d, 0x00);
  device_options = DEVICE_DEFAULT_OPTIONS;

  hello = device_step (&d, NULL, &done);
  server_hello = server_feed (s, hello, 0, &established);
  client_flight = device_step (&d, server_hello, &done);
  server_finished = server_feed (s, client_flight, 0, &established);
  g_assert_true (established);
  rest = device_step (&d, server_finished, &done);
  g_assert_true (done);
  g_assert_true (goodix_tls_server_is_established (s));
  /* Whatever was negotiated, images still decrypt. */
  check_roundtrip (s, &d, IMAGE_BYTES);

  f.server_hello = goodix_tls_describe_records (
    g_bytes_get_data (server_hello, NULL), g_bytes_get_size (server_hello),
    &encrypted);
  f.server_finished = goodix_tls_describe_records (
    g_bytes_get_data (server_finished, NULL),
    g_bytes_get_size (server_finished), &encrypted);
  device_clear (&d);
  return f;
}

static void
test_debug_default_accepts_extensions (void)
{
  Flights f = handshake_offering_extensions (0);

  /* OpenSSL's default: echo all three and send a ticket. */
  g_assert_nonnull (strstr (f.server_hello, "encrypt_then_mac"));
  g_assert_nonnull (strstr (f.server_hello, "extended_master_secret"));
  g_assert_nonnull (strstr (f.server_hello, "session_ticket"));
  g_assert_nonnull (strstr (f.server_finished, "NewSessionTicket"));
  g_assert_nonnull (strstr (f.server_finished, "ChangeCipherSpec"));
  flights_clear (&f);
}

static void
test_debug_switches_refuse_extensions (void)
{
  Flights f = handshake_offering_extensions (GOODIX_TLS_DEBUG_NO_ETM |
                                             GOODIX_TLS_DEBUG_NO_EMS |
                                             GOODIX_TLS_DEBUG_NO_TICKET);

  g_assert_nonnull (strstr (f.server_hello, " ServerHello("));
  g_assert_null (strstr (f.server_hello, "encrypt_then_mac"));
  g_assert_null (strstr (f.server_hello, "extended_master_secret"));
  g_assert_null (strstr (f.server_hello, "session_ticket"));
  g_assert_null (strstr (f.server_finished, "NewSessionTicket"));
  /* The final flight is CCS + an encrypted Finished, nothing else: 16 IV
   * + (16 message + 32 MAC, padded to 64) = 80, the 91-byte flight
   * (6 + 85) seen on the sensor. */
  g_assert_cmpstr (f.server_finished, ==,
                   "ChangeCipherSpec v0x0303 len 1\n"
                   "Handshake v0x0303 len 80 (encrypted)");
  flights_clear (&f);
}

static void
test_debug_switches_one_at_a_time (void)
{
  Flights f = handshake_offering_extensions (GOODIX_TLS_DEBUG_NO_ETM);

  g_assert_null (strstr (f.server_hello, "encrypt_then_mac"));
  g_assert_nonnull (strstr (f.server_hello, "extended_master_secret"));
  flights_clear (&f);

  f = handshake_offering_extensions (GOODIX_TLS_DEBUG_NO_EMS);
  g_assert_null (strstr (f.server_hello, "extended_master_secret"));
  g_assert_nonnull (strstr (f.server_hello, "encrypt_then_mac"));
  flights_clear (&f);

  f = handshake_offering_extensions (GOODIX_TLS_DEBUG_NO_TICKET);
  g_assert_null (strstr (f.server_finished, "NewSessionTicket"));
  g_assert_nonnull (strstr (f.server_hello, "encrypt_then_mac"));
  flights_clear (&f);

  /* Flags that are not OpenSSL switches change nothing here. */
  f = handshake_offering_extensions (GOODIX_TLS_DEBUG_DUMP |
                                     GOODIX_TLS_DEBUG_SPLIT |
                                     GOODIX_TLS_DEBUG_WAIT_ALERT);
  g_assert_nonnull (strstr (f.server_finished, "NewSessionTicket"));
  flights_clear (&f);
}

/* The sensor's own flight (no extensions): the switches are harmless, and
 * the server's final flight splits into CCS and Finished (debug "split"). */
static void
test_debug_switches_with_sensor_hello (void)
{
  static const guint8 zero_psk[GOODIX_TLS_PSK_LENGTH] = { 0 };
  g_autoptr(GError) error = NULL;
  GoodixTlsServer *s = goodix_tls_server_new_full (
    zero_psk, GOODIX_TLS_DEBUG_NO_ETM | GOODIX_TLS_DEBUG_NO_EMS |
    GOODIX_TLS_DEBUG_NO_TICKET, &error);
  g_autoptr(GoodixTlsServer) connected = NULL;
  Device d;

  g_assert_no_error (error);
  connected = connect_server (s, &d, 0, 0x00);
  check_roundtrip (connected, &d, IMAGE_BYTES);
  device_clear (&d);
}

/* What the driver sees with wait-alert when the device drops the session
 * after our Finished: an encrypted alert that decrypt() reports. */
static void
test_alert_after_finished (void)
{
  Device d;
  g_autoptr(GoodixTlsServer) s = connect_pair (&d, 0);
  g_autoptr(GBytes) alert = NULL;
  g_autoptr(GError) error = NULL;
  g_autofree gchar *described = NULL;
  gboolean encrypted = TRUE;

  g_assert_cmpint (SSL_shutdown (d.ssl), >=, 0);
  alert = device_output (&d);
  described = goodix_tls_describe_records (g_bytes_get_data (alert, NULL),
                                           g_bytes_get_size (alert),
                                           &encrypted);
  g_assert_true (g_str_has_prefix (described, "Alert v0x0303 len "));
  g_assert_nonnull (strstr (described, "(encrypted)"));
  g_assert_null (goodix_tls_server_decrypt (s, g_bytes_get_data (alert, NULL),
                                            g_bytes_get_size (alert),
                                            &error));
  g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO);
  g_assert_false (goodix_tls_server_is_established (s));
  device_clear (&d);
}

int
main (int argc, char **argv)
{
  g_autoptr(GError) error = NULL;
  g_autofree char *key_file = NULL;
  int fd, ret;

  g_test_init (&argc, &argv, NULL);
  /* The TLS layer uses only the PSK it is given, never the driver's key
   * file: with a non-zero key file in place every zero-PSK test above must
   * still pass, whatever /etc/goodix55b4/psk.hex holds on this machine. */
  fd = g_file_open_tmp ("goodixtls-psk-XXXXXX", &key_file, &error);
  g_assert_no_error (error);
  close (fd);
  g_file_set_contents (key_file,
                       "4141414141414141414141414141414141414141414141414141414141414141\n"
                       "4242424242424242424242424242424242424242424242424242424242424242\n",
                       -1, &error);
  g_assert_no_error (error);
  g_setenv ("GOODIX55B4_PSK_FILE", key_file, TRUE);
  g_test_add_func ("/goodixtls/handshake-and-image", test_handshake_and_image);
  g_test_add_func ("/goodixtls/handshake-fragmented", test_handshake_fragmented);
  g_test_add_func ("/goodixtls/multi-record", test_multi_record);
  g_test_add_func ("/goodixtls/empty-feed", test_empty_feed);
  g_test_add_func ("/goodixtls/decrypt-before-handshake",
                   test_decrypt_before_handshake);
  g_test_add_func ("/goodixtls/garbage-hello", test_garbage_hello);
  g_test_add_func ("/goodixtls/wrong-psk", test_wrong_psk);
  g_test_add_func ("/goodixtls/custom-psk", test_custom_psk);
  g_test_add_func ("/goodixtls/custom-psk-rejects-zero",
                   test_custom_psk_rejects_zero);
  g_test_add_func ("/goodixtls/null-psk", test_null_psk);
  g_test_add_func ("/goodixtls/truncated-record", test_truncated_record);
  g_test_add_func ("/goodixtls/corrupted-record", test_corrupted_record);
  g_test_add_func ("/goodixtls/free-null", test_free_null);
  g_test_add_func ("/goodixtls/cipher-restricted", test_cipher_restricted);
  g_test_add_func ("/goodixtls/debug-default-accepts-extensions",
                   test_debug_default_accepts_extensions);
  g_test_add_func ("/goodixtls/debug-switches-refuse-extensions",
                   test_debug_switches_refuse_extensions);
  g_test_add_func ("/goodixtls/debug-switches-one-at-a-time",
                   test_debug_switches_one_at_a_time);
  g_test_add_func ("/goodixtls/debug-switches-with-sensor-hello",
                   test_debug_switches_with_sensor_hello);
  g_test_add_func ("/goodixtls/alert-after-finished",
                   test_alert_after_finished);
  ret = g_test_run ();
  g_unlink (key_file);
  return ret;
}
