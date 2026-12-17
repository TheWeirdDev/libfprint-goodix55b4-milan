/*
 * Unit tests for the TLS handshake diagnostics
 * (driver/goodix55b4/goodixtls-debug.c): GOODIX55B4_TLS_DEBUG parsing,
 * record splitting and the record descriptions written to the log.
 * Build and run: scripts/run-tests.sh
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <glib.h>
#include <string.h>

#include "goodixtls-debug.h"

#define DOMAIN "libfprint-goodixtls"

/* ---- builders ---------------------------------------------------------- */

static void
put16 (GByteArray *a, guint v)
{
  guint8 b[2] = { v >> 8, v & 0xff };

  g_byte_array_append (a, b, 2);
}

static void
put8 (GByteArray *a, guint v)
{
  guint8 b = v;

  g_byte_array_append (a, &b, 1);
}

/* A record of the given content type around body. */
static GByteArray *
record (guint type, const guint8 *body, gsize len)
{
  GByteArray *a = g_byte_array_new ();

  put8 (a, type);
  put16 (a, 0x0303);
  put16 (a, len);
  g_byte_array_append (a, body, len);
  return a;
}

/* A ClientHello record like the sensor's: PSK-AES128-CBC-SHA256 and the
 * renegotiation SCSV, an empty session ID, and (with_extensions) the EMS,
 * EtM and session-ticket extensions. */
static GByteArray *
client_hello (gboolean with_extensions)
{
  g_autoptr(GByteArray) body = g_byte_array_new ();
  g_autoptr(GByteArray) msg = g_byte_array_new ();
  guint8 random[32] = { 0 };

  put16 (body, 0x0303);
  g_byte_array_append (body, random, sizeof (random));
  put8 (body, 0);         /* session ID */
  put16 (body, 4);
  put16 (body, 0x00ae);
  put16 (body, 0x00ff);
  put8 (body, 1);         /* compression: null */
  put8 (body, 0);
  if (with_extensions)
    {
      put16 (body, 12);
      put16 (body, 0x0017);
      put16 (body, 0);
      put16 (body, 0x0016);
      put16 (body, 0);
      put16 (body, 0x0023);
      put16 (body, 0);
    }

  put8 (msg, 1);
  put8 (msg, 0);
  put16 (msg, body->len);
  g_byte_array_append (msg, body->data, body->len);
  return record (22, msg->data, msg->len);
}

static gchar *
describe (GByteArray *a, gboolean *encrypted)
{
  /* An exact-size heap copy, so ASan sees any read past the end. */
  g_autofree guint8 *copy = g_memdup2 (a->data, a->len);

  return goodix_tls_describe_records (copy, a->len, encrypted);
}

/* ---- switches ---------------------------------------------------------- */

static GoodixTlsDebug
parse_ok (const char *spec)
{
  g_autoptr(GError) error = NULL;
  GoodixTlsDebug d;

  g_assert_true (goodix_tls_debug_parse (spec, &d, &error));
  g_assert_no_error (error);
  return d;
}

static void
parse_fails (const char *spec)
{
  g_autoptr(GError) error = NULL;
  GoodixTlsDebug d = { 0xffff, 0xffff };

  g_assert_false (goodix_tls_debug_parse (spec, &d, &error));
  g_assert_nonnull (error);
  /* Nothing half-applied. */
  g_assert_cmpuint (d.flags, ==, 0);
  g_assert_cmpuint (d.wait_alert_ms, ==, 0);
}

static void
test_parse (void)
{
  GoodixTlsDebug d;

  g_assert_cmpuint (parse_ok (NULL).flags, ==, 0);
  g_assert_cmpuint (parse_ok ("").flags, ==, 0);
  g_assert_cmpuint (parse_ok (" , ,").flags, ==, 0);
  g_assert_cmpuint (parse_ok ("dump").flags, ==, GOODIX_TLS_DEBUG_DUMP);
  g_assert_cmpuint (parse_ok (",dump,split,").flags, ==,
                    GOODIX_TLS_DEBUG_DUMP | GOODIX_TLS_DEBUG_SPLIT);
  g_assert_cmpuint (parse_ok (" no-etm , no-ems,no-ticket ").flags, ==,
                    GOODIX_TLS_DEBUG_NO_ETM | GOODIX_TLS_DEBUG_NO_EMS |
                    GOODIX_TLS_DEBUG_NO_TICKET);

  d = parse_ok ("wait-alert");
  g_assert_cmpuint (d.flags, ==, GOODIX_TLS_DEBUG_WAIT_ALERT);
  g_assert_cmpuint (d.wait_alert_ms, ==,
                    GOODIX_TLS_DEBUG_WAIT_ALERT_DEFAULT_MS);
  d = parse_ok ("dump,wait-alert=750");
  g_assert_cmpuint (d.flags, ==,
                    GOODIX_TLS_DEBUG_DUMP | GOODIX_TLS_DEBUG_WAIT_ALERT);
  g_assert_cmpuint (d.wait_alert_ms, ==, 750);
  d = parse_ok ("wait-alert=5000");
  g_assert_cmpuint (d.wait_alert_ms, ==, GOODIX_TLS_DEBUG_WAIT_ALERT_MAX_MS);
  g_assert_cmpuint (parse_ok ("split,split").flags, ==,
                    GOODIX_TLS_DEBUG_SPLIT);
}

static void
test_parse_errors (void)
{
  parse_fails ("bogus");
  parse_fails ("dump,bogus");
  parse_fails ("Dump");
  parse_fails ("wait-alert=");
  parse_fails ("wait-alert=0");
  parse_fails ("wait-alert=5001");
  parse_fails ("wait-alert=abc");
  parse_fails ("wait-alert=10ms");
  parse_fails ("wait-alert=-5");
  parse_fails ("wait-alert=99999999999999999999999");
  parse_fails ("wait-alerts");
}

static void
test_from_env (void)
{
  GoodixTlsDebug d;

  g_unsetenv (GOODIX_TLS_DEBUG_ENV);
  d = goodix_tls_debug_from_env ();
  g_assert_cmpuint (d.flags, ==, 0);

  g_setenv (GOODIX_TLS_DEBUG_ENV, "dump,no-ems", TRUE);
  g_test_expect_message (DOMAIN, G_LOG_LEVEL_WARNING,
                         "GOODIX55B4_TLS_DEBUG=dump,no-ems is active");
  d = goodix_tls_debug_from_env ();
  g_test_assert_expected_messages ();
  g_assert_cmpuint (d.flags, ==,
                    GOODIX_TLS_DEBUG_DUMP | GOODIX_TLS_DEBUG_NO_EMS);

  /* An invalid value turns everything off, loudly. */
  g_setenv (GOODIX_TLS_DEBUG_ENV, "dump,bogus", TRUE);
  g_test_expect_message (DOMAIN, G_LOG_LEVEL_WARNING,
                         "Ignoring GOODIX55B4_TLS_DEBUG=dump,bogus: unknown "
                         "switch \"bogus\"*");
  d = goodix_tls_debug_from_env ();
  g_test_assert_expected_messages ();
  g_assert_cmpuint (d.flags, ==, 0);
  g_unsetenv (GOODIX_TLS_DEBUG_ENV);
}

/* ---- records ----------------------------------------------------------- */

static void
test_split (void)
{
  static const guint8 ccs_body[] = { 0x01 };
  static const guint8 fin_body[40] = { 0x42 };
  g_autoptr(GByteArray) ccs = record (20, ccs_body, sizeof (ccs_body));
  g_autoptr(GByteArray) fin = record (22, fin_body, sizeof (fin_body));
  g_autoptr(GByteArray) flight = g_byte_array_new ();
  g_autoptr(GPtrArray) records = NULL;
  g_autoptr(GError) error = NULL;

  g_byte_array_append (flight, ccs->data, ccs->len);
  g_byte_array_append (flight, fin->data, fin->len);
  records = goodix_tls_split_records (flight->data, flight->len, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (records->len, ==, 2);
  g_assert_cmpmem (g_bytes_get_data (records->pdata[0], NULL),
                   g_bytes_get_size (records->pdata[0]), ccs->data, ccs->len);
  g_assert_cmpmem (g_bytes_get_data (records->pdata[1], NULL),
                   g_bytes_get_size (records->pdata[1]), fin->data, fin->len);
  g_clear_pointer (&records, g_ptr_array_unref);

  /* No bytes: no records. */
  records = goodix_tls_split_records (NULL, 0, &error);
  g_assert_no_error (error);
  g_assert_cmpuint (records->len, ==, 0);
}

static void
test_split_truncated (void)
{
  static const guint8 body[16] = { 0 };
  g_autoptr(GByteArray) rec = record (22, body, sizeof (body));

  /* Every cut inside the record fails: header or body short. */
  for (guint cut = 1; cut < rec->len; cut++)
    {
      g_autofree guint8 *copy = g_memdup2 (rec->data, cut);
      g_autoptr(GError) error = NULL;

      g_assert_null (goodix_tls_split_records (copy, cut, &error));
      g_assert_nonnull (error);
    }
}

static void
test_describe_client_hello (void)
{
  g_autoptr(GByteArray) hello = client_hello (TRUE);
  gboolean encrypted = FALSE;
  g_autofree gchar *s = describe (hello, &encrypted);

  g_assert_nonnull (strstr (s, "Handshake v0x0303 len "));
  g_assert_nonnull (strstr (s, " ClientHello("));
  g_assert_nonnull (strstr (s, " version=0x0303"));
  g_assert_nonnull (strstr (s, " session_id=0:-"));
  g_assert_nonnull (strstr (s,
                            " ciphers=[PSK-AES128-CBC-SHA256,"
                            "EMPTY_RENEGOTIATION_INFO_SCSV]"));
  g_assert_nonnull (strstr (s, " compression=1"));
  g_assert_nonnull (strstr (s,
                            " extensions=[extended_master_secret,"
                            "encrypt_then_mac,session_ticket]"));
  g_assert_false (encrypted);
}

static void
test_describe_no_extensions (void)
{
  g_autoptr(GByteArray) hello = client_hello (FALSE);
  g_autofree gchar *s = describe (hello, NULL);

  g_assert_nonnull (strstr (s, " extensions=none"));
}

static void
test_describe_server_hello (void)
{
  g_autoptr(GByteArray) body = g_byte_array_new ();
  g_autoptr(GByteArray) msg = g_byte_array_new ();
  g_autoptr(GByteArray) rec = NULL;
  g_autofree gchar *s = NULL;
  guint8 random[32] = { 0 };
  static const guint8 sid[] = { 0xab, 0xcd };

  put16 (body, 0x0303);
  g_byte_array_append (body, random, sizeof (random));
  put8 (body, sizeof (sid));
  g_byte_array_append (body, sid, sizeof (sid));
  put16 (body, 0x00ae);
  put8 (body, 0);
  put16 (body, 5);
  put16 (body, 0xff01);
  put16 (body, 1);
  put8 (body, 0);
  put8 (msg, 2);
  put8 (msg, 0);
  put16 (msg, body->len);
  g_byte_array_append (msg, body->data, body->len);
  /* ServerHelloDone in the same record. */
  put8 (msg, 14);
  put8 (msg, 0);
  put16 (msg, 0);
  rec = record (22, msg->data, msg->len);
  s = describe (rec, NULL);

  g_assert_nonnull (strstr (s, " ServerHello("));
  g_assert_nonnull (strstr (s, " session_id=2:abcd"));
  g_assert_nonnull (strstr (s, " cipher=PSK-AES128-CBC-SHA256"));
  g_assert_nonnull (strstr (s, " compression=0"));
  g_assert_nonnull (strstr (s, " extensions=[renegotiation_info]"));
  g_assert_nonnull (strstr (s, "; ServerHelloDone(0)"));
}

static void
test_describe_encrypted (void)
{
  static const guint8 ccs_body[] = { 0x01 };
  static const guint8 fin_body[64] = { 0x14 };
  g_autoptr(GByteArray) flight = g_byte_array_new ();
  g_autoptr(GByteArray) ccs = record (20, ccs_body, sizeof (ccs_body));
  g_autoptr(GByteArray) fin = record (22, fin_body, sizeof (fin_body));
  g_autofree gchar *s = NULL;
  g_autofree gchar *again = NULL;
  gboolean encrypted = FALSE;

  g_byte_array_append (flight, ccs->data, ccs->len);
  g_byte_array_append (flight, fin->data, fin->len);
  s = describe (flight, &encrypted);
  g_assert_cmpstr (s, ==,
                   "ChangeCipherSpec v0x0303 len 1\n"
                   "Handshake v0x0303 len 64 (encrypted)");
  g_assert_true (encrypted);

  /* The state carries over to the next buffer from the same sender. */
  again = describe (fin, &encrypted);
  g_assert_cmpstr (again, ==, "Handshake v0x0303 len 64 (encrypted)");
}

static void
test_describe_alert (void)
{
  static const guint8 bad_mac[] = { 2, 20 };
  static const guint8 unknown[] = { 1, 200 };
  g_autoptr(GByteArray) a = record (21, bad_mac, sizeof (bad_mac));
  g_autoptr(GByteArray) b = record (21, unknown, sizeof (unknown));
  g_autofree gchar *s = describe (a, NULL);
  g_autofree gchar *t = describe (b, NULL);

  g_assert_cmpstr (s, ==, "Alert v0x0303 len 2 level 2 bad_record_mac");
  g_assert_cmpstr (t, ==, "Alert v0x0303 len 2 level 1 description 200");
}

static void
test_describe_unknown (void)
{
  static const guint8 body[] = { 99, 0, 0, 0 };
  g_autoptr(GByteArray) a = record (30, body, sizeof (body));
  g_autoptr(GByteArray) b = record (22, body, sizeof (body));
  g_autofree gchar *s = describe (a, NULL);
  g_autofree gchar *t = describe (b, NULL);
  g_autofree gchar *none = goodix_tls_describe_records (NULL, 0, NULL);

  g_assert_cmpstr (s, ==, "content type 30 v0x0303 len 4");
  g_assert_cmpstr (t, ==, "Handshake v0x0303 len 4 type 99(0)");
  g_assert_cmpstr (none, ==, "(no records)");
}

/* Cut anywhere, or with lying inner lengths, the description stays inside
 * the buffer (ASan) and says so. */
static void
test_describe_malformed (void)
{
  g_autoptr(GByteArray) hello = client_hello (TRUE);
  gsize cipher_len_at = 5 + 4 + 2 + 32 + 1;

  for (guint cut = 0; cut < hello->len; cut++)
    {
      g_autofree guint8 *copy = g_memdup2 (hello->data, MAX (cut, 1));
      g_autofree gchar *s = goodix_tls_describe_records (copy, cut, NULL);

      g_assert_nonnull (s);
      if (cut > 0 && cut < 5)
        g_assert_nonnull (strstr (s, "trailing bytes, not a record"));
      else if (cut >= 5)
        g_assert_nonnull (strstr (s, "<cut short"));
    }

  /* Cipher list longer than the hello. */
  hello->data[cipher_len_at] = 0xff;
  {
    g_autofree gchar *s = describe (hello, NULL);

    g_assert_nonnull (strstr (s, "<truncated hello>"));
  }
  /* Handshake message longer than the record. */
  hello->data[cipher_len_at] = 0x00;
  hello->data[5 + 1] = 0x7f;
  {
    g_autofree gchar *s = describe (hello, NULL);

    g_assert_nonnull (strstr (s, "<truncated handshake message>"));
  }
}

/* ---- settle wait ------------------------------------------------------- */

static guint
settle_ok (const char *value)
{
  g_autoptr(GError) error = NULL;
  guint ms = 12345;

  g_assert_true (goodix_tls_settle_parse (value, &ms, &error));
  g_assert_no_error (error);
  return ms;
}

static void
test_settle_parse (void)
{
  g_assert_cmpuint (settle_ok (NULL), ==, GOODIX_TLS_SETTLE_DEFAULT_MS);
  g_assert_cmpuint (settle_ok (""), ==, GOODIX_TLS_SETTLE_DEFAULT_MS);
  /* 0 is valid: the old behaviour, 0xd4 at once. */
  g_assert_cmpuint (settle_ok ("0"), ==, 0);
  g_assert_cmpuint (settle_ok ("150"), ==, 150);
  g_assert_cmpuint (settle_ok ("5000"), ==, GOODIX_TLS_DEBUG_WAIT_ALERT_MAX_MS);

  for (guint i = 0; i < 6; i++)
    {
      static const char *bad[] = { "-1", "abc", "5001", "10ms", " 10",
                                   "99999999999999999999999" };
      g_autoptr(GError) error = NULL;
      guint ms = 12345;

      g_assert_false (goodix_tls_settle_parse (bad[i], &ms, &error));
      g_assert_nonnull (error);
      g_assert_cmpuint (ms, ==, GOODIX_TLS_SETTLE_DEFAULT_MS);
    }
}

static void
test_settle_from_env (void)
{
  g_unsetenv (GOODIX_TLS_SETTLE_ENV);
  g_assert_cmpuint (goodix_tls_settle_from_env (), ==,
                    GOODIX_TLS_SETTLE_DEFAULT_MS);

  g_setenv (GOODIX_TLS_SETTLE_ENV, "0", TRUE);
  g_test_expect_message (DOMAIN, G_LOG_LEVEL_WARNING,
                         "GOODIX55B4_TLS_SETTLE_MS=0 overrides the default*");
  g_assert_cmpuint (goodix_tls_settle_from_env (), ==, 0);
  g_test_assert_expected_messages ();

  g_setenv (GOODIX_TLS_SETTLE_ENV, "fast", TRUE);
  g_test_expect_message (DOMAIN, G_LOG_LEVEL_WARNING,
                         "Ignoring GOODIX55B4_TLS_SETTLE_MS:*");
  g_assert_cmpuint (goodix_tls_settle_from_env (), ==,
                    GOODIX_TLS_SETTLE_DEFAULT_MS);
  g_test_assert_expected_messages ();
  g_unsetenv (GOODIX_TLS_SETTLE_ENV);
}

static void
test_post_finished_wait (void)
{
  GoodixTlsDebug off = { 0, 0 };
  GoodixTlsDebug dump = { GOODIX_TLS_DEBUG_DUMP, 0 };
  GoodixTlsDebug wait = { GOODIX_TLS_DEBUG_WAIT_ALERT, 50 };

  /* By default the settle time applies, including 0 (no wait). */
  g_assert_cmpuint (goodix_tls_post_finished_wait_ms (&off, 300), ==, 300);
  g_assert_cmpuint (goodix_tls_post_finished_wait_ms (&off, 0), ==, 0);
  g_assert_cmpuint (goodix_tls_post_finished_wait_ms (&dump, 120), ==, 120);
  g_assert_cmpuint (goodix_tls_post_finished_wait_ms (NULL, 80), ==, 80);
  /* An explicit wait-alert wins, both ways. */
  g_assert_cmpuint (goodix_tls_post_finished_wait_ms (&wait, 300), ==, 50);
  g_assert_cmpuint (goodix_tls_post_finished_wait_ms (&wait, 0), ==, 50);
}

static void
test_hex (void)
{
  static const guint8 data[] = { 0x00, 0xff, 0x10, 0xa6 };
  g_autofree gchar *hex = goodix_tls_hex (data, sizeof (data));
  g_autofree gchar *empty = goodix_tls_hex (NULL, 0);

  g_assert_cmpstr (hex, ==, "00ff10a6");
  g_assert_cmpstr (empty, ==, "");
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/goodixtls-debug/parse", test_parse);
  g_test_add_func ("/goodixtls-debug/parse-errors", test_parse_errors);
  g_test_add_func ("/goodixtls-debug/from-env", test_from_env);
  g_test_add_func ("/goodixtls-debug/split", test_split);
  g_test_add_func ("/goodixtls-debug/split-truncated", test_split_truncated);
  g_test_add_func ("/goodixtls-debug/describe-client-hello",
                   test_describe_client_hello);
  g_test_add_func ("/goodixtls-debug/describe-no-extensions",
                   test_describe_no_extensions);
  g_test_add_func ("/goodixtls-debug/describe-server-hello",
                   test_describe_server_hello);
  g_test_add_func ("/goodixtls-debug/describe-encrypted",
                   test_describe_encrypted);
  g_test_add_func ("/goodixtls-debug/describe-alert", test_describe_alert);
  g_test_add_func ("/goodixtls-debug/describe-unknown",
                   test_describe_unknown);
  g_test_add_func ("/goodixtls-debug/describe-malformed",
                   test_describe_malformed);
  g_test_add_func ("/goodixtls-debug/hex", test_hex);
  g_test_add_func ("/goodixtls-debug/settle-parse", test_settle_parse);
  g_test_add_func ("/goodixtls-debug/settle-from-env", test_settle_from_env);
  g_test_add_func ("/goodixtls-debug/post-finished-wait",
                   test_post_finished_wait);
  return g_test_run ();
}
