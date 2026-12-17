/*
 * TLS handshake diagnostics for the goodix55b4 driver (see
 * goodixtls-debug.h).
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#define FP_COMPONENT "goodixtls"

#include <gio/gio.h>
#include <string.h>

#include "fpi-log.h"
#include "goodixtls-debug.h"

#define TLS_RECORD_HEADER (5)
#define TLS_HANDSHAKE_HEADER (4)
#define TLS_RANDOM_LENGTH (32)

enum {
  TLS_CHANGE_CIPHER_SPEC = 20,
  TLS_ALERT = 21,
  TLS_HANDSHAKE = 22,
  TLS_APPLICATION_DATA = 23,
};

typedef struct
{
  guint       value;
  const char *name;
} Name;

static const Name content_types[] = {
  { TLS_CHANGE_CIPHER_SPEC, "ChangeCipherSpec" },
  { TLS_ALERT, "Alert" },
  { TLS_HANDSHAKE, "Handshake" },
  { TLS_APPLICATION_DATA, "ApplicationData" },
  { 0, NULL },
};

static const Name handshake_types[] = {
  { 0, "HelloRequest" },
  { 1, "ClientHello" },
  { 2, "ServerHello" },
  { 4, "NewSessionTicket" },
  { 11, "Certificate" },
  { 12, "ServerKeyExchange" },
  { 13, "CertificateRequest" },
  { 14, "ServerHelloDone" },
  { 15, "CertificateVerify" },
  { 16, "ClientKeyExchange" },
  { 20, "Finished" },
  { 0, NULL },
};

static const Name alert_descriptions[] = {
  { 0, "close_notify" },
  { 10, "unexpected_message" },
  { 20, "bad_record_mac" },
  { 22, "record_overflow" },
  { 40, "handshake_failure" },
  { 47, "illegal_parameter" },
  { 50, "decode_error" },
  { 51, "decrypt_error" },
  { 70, "protocol_version" },
  { 71, "insufficient_security" },
  { 80, "internal_error" },
  { 90, "user_canceled" },
  { 100, "no_renegotiation" },
  { 110, "unsupported_extension" },
  { 115, "unknown_psk_identity" },
  { 0, NULL },
};

static const Name extensions[] = {
  { 0x0000, "server_name" },
  { 0x000a, "supported_groups" },
  { 0x000b, "ec_point_formats" },
  { 0x000d, "signature_algorithms" },
  { 0x000f, "heartbeat" },
  { 0x0015, "padding" },
  { 0x0016, "encrypt_then_mac" },
  { 0x0017, "extended_master_secret" },
  { 0x0023, "session_ticket" },
  { 0x002b, "supported_versions" },
  { 0xff01, "renegotiation_info" },
  { 0, NULL },
};

static const Name cipher_suites[] = {
  { 0x008c, "PSK-AES128-CBC-SHA" },
  { 0x008d, "PSK-AES256-CBC-SHA" },
  { 0x00a8, "PSK-AES128-GCM-SHA256" },
  { 0x00a9, "PSK-AES256-GCM-SHA384" },
  { 0x00ae, "PSK-AES128-CBC-SHA256" },
  { 0x00af, "PSK-AES256-CBC-SHA384" },
  { 0x00ff, "EMPTY_RENEGOTIATION_INFO_SCSV" },
  { 0, NULL },
};

/* Tables end with a NULL name; value 0 is a real entry in some. */
static const char *
lookup (const Name *table, guint value)
{
  for (; table->name; table++)
    if (table->value == value)
      return table->name;
  return NULL;
}

static guint
be16 (const guint8 *p)
{
  return (guint) p[0] << 8 | p[1];
}

static guint
be24 (const guint8 *p)
{
  return (guint) p[0] << 16 | (guint) p[1] << 8 | p[2];
}

/* ---- switches ---------------------------------------------------------- */

static gboolean
parse_wait_ms (const char *value, guint *ms, GError **error)
{
  char *end = NULL;
  guint64 n;

  if (!value || !*value || !g_ascii_isdigit (*value))
    goto bad;
  n = g_ascii_strtoull (value, &end, 10);
  if (*end || n == 0 || n > GOODIX_TLS_DEBUG_WAIT_ALERT_MAX_MS)
    goto bad;
  *ms = (guint) n;
  return TRUE;

bad:
  g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
               "wait-alert wants 1..%u ms, got \"%s\"",
               GOODIX_TLS_DEBUG_WAIT_ALERT_MAX_MS, value ? value : "");
  return FALSE;
}

gboolean
goodix_tls_debug_parse (const char *spec, GoodixTlsDebug *out, GError **error)
{
  static const Name switches[] = {
    { GOODIX_TLS_DEBUG_DUMP, "dump" },
    { GOODIX_TLS_DEBUG_SPLIT, "split" },
    { GOODIX_TLS_DEBUG_NO_ETM, "no-etm" },
    { GOODIX_TLS_DEBUG_NO_EMS, "no-ems" },
    { GOODIX_TLS_DEBUG_NO_TICKET, "no-ticket" },
    { 0, NULL },
  };
  g_auto(GStrv) tokens = NULL;
  GoodixTlsDebug parsed = { 0, 0 };

  g_return_val_if_fail (out != NULL, FALSE);

  *out = parsed;
  if (!spec)
    return TRUE;

  tokens = g_strsplit (spec, ",", -1);
  for (char **t = tokens; *t; t++)
    {
      char *token = g_strstrip (*t);
      const Name *s;

      if (!*token)
        continue;
      if (g_str_equal (token, "wait-alert") ||
          g_str_has_prefix (token, "wait-alert="))
        {
          parsed.flags |= GOODIX_TLS_DEBUG_WAIT_ALERT;
          parsed.wait_alert_ms = GOODIX_TLS_DEBUG_WAIT_ALERT_DEFAULT_MS;
          if (token[strlen ("wait-alert")] == '=' &&
              !parse_wait_ms (token + strlen ("wait-alert="),
                              &parsed.wait_alert_ms, error))
            return FALSE;
          continue;
        }
      for (s = switches; s->name; s++)
        if (g_str_equal (token, s->name))
          break;
      if (!s->name)
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                       "unknown switch \"%s\" (known: dump, split, no-etm, "
                       "no-ems, no-ticket, wait-alert[=ms])", token);
          return FALSE;
        }
      parsed.flags |= s->value;
    }
  *out = parsed;
  return TRUE;
}

GoodixTlsDebug
goodix_tls_debug_from_env (void)
{
  const char *spec = g_getenv (GOODIX_TLS_DEBUG_ENV);
  g_autoptr(GError) error = NULL;
  GoodixTlsDebug debug;

  if (!goodix_tls_debug_parse (spec, &debug, &error))
    {
      fp_warn ("Ignoring %s=%s: %s", GOODIX_TLS_DEBUG_ENV, spec,
               error->message);
      return debug; /* all off */
    }
  if (debug.flags)
    fp_warn ("%s=%s is active", GOODIX_TLS_DEBUG_ENV, spec);
  return debug;
}

/* ---- settle wait ------------------------------------------------------- */

gboolean
goodix_tls_settle_parse (const char *value, guint *ms, GError **error)
{
  char *end = NULL;
  guint64 n;

  g_return_val_if_fail (ms != NULL, FALSE);

  *ms = GOODIX_TLS_SETTLE_DEFAULT_MS;
  if (!value || !*value)
    return TRUE;
  if (!g_ascii_isdigit (*value))
    goto bad;
  n = g_ascii_strtoull (value, &end, 10);
  if (*end || n > GOODIX_TLS_DEBUG_WAIT_ALERT_MAX_MS)
    goto bad;
  *ms = (guint) n;
  return TRUE;

bad:
  g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
               "%s wants 0..%u ms, got \"%s\"", GOODIX_TLS_SETTLE_ENV,
               GOODIX_TLS_DEBUG_WAIT_ALERT_MAX_MS, value);
  return FALSE;
}

guint
goodix_tls_settle_from_env (void)
{
  const char *value = g_getenv (GOODIX_TLS_SETTLE_ENV);
  g_autoptr(GError) error = NULL;
  guint ms;

  if (!goodix_tls_settle_parse (value, &ms, &error))
    {
      fp_warn ("Ignoring %s: %s; using %u ms", GOODIX_TLS_SETTLE_ENV,
               error->message, ms);
      return ms;
    }
  if (value && *value)
    fp_warn ("%s=%u overrides the default %u ms", GOODIX_TLS_SETTLE_ENV, ms,
             GOODIX_TLS_SETTLE_DEFAULT_MS);
  return ms;
}

guint
goodix_tls_post_finished_wait_ms (const GoodixTlsDebug *debug, guint settle_ms)
{
  if (debug && (debug->flags & GOODIX_TLS_DEBUG_WAIT_ALERT))
    return debug->wait_alert_ms;
  return settle_ms;
}

/* ---- records ----------------------------------------------------------- */

GPtrArray *
goodix_tls_split_records (const guint8 *data, gsize length, GError **error)
{
  g_autoptr(GPtrArray) records = g_ptr_array_new_with_free_func (
    (GDestroyNotify) g_bytes_unref);
  gsize off = 0;

  g_return_val_if_fail (data != NULL || length == 0, NULL);

  while (off < length)
    {
      gsize size;

      if (length - off < TLS_RECORD_HEADER)
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                       "TLS record header cut short at byte %zu of %zu",
                       off, length);
          return NULL;
        }
      size = TLS_RECORD_HEADER + be16 (data + off + 3);
      if (length - off < size)
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                       "TLS record at byte %zu wants %zu bytes, %zu left",
                       off, size, length - off);
          return NULL;
        }
      g_ptr_array_add (records, g_bytes_new (data + off, size));
      off += size;
    }
  return g_steal_pointer (&records);
}

/* The name of value, or "<prefix><value>" (hex: 0x%04x) when unknown. */
static void
append_name (GString *s, const Name *table, guint value, const char *prefix,
             gboolean hex)
{
  const char *name = lookup (table, value);

  if (name)
    g_string_append (s, name);
  else if (hex)
    g_string_append_printf (s, "%s0x%04x", prefix, value);
  else
    g_string_append_printf (s, "%s%u", prefix, value);
}

/* Extensions block of a hello: names, comma-separated. */
static void
describe_extensions (GString *s, const guint8 *p, gsize n)
{
  gsize off = 0;

  g_string_append (s, " extensions=[");
  while (off + 4 <= n)
    {
      guint type = be16 (p + off);
      guint len = be16 (p + off + 2);

      if (off + 4 + len > n)
        break;
      if (off)
        g_string_append (s, ",");
      append_name (s, extensions, type, "", TRUE);
      off += 4 + len;
    }
  if (off != n)
    g_string_append (s, ",<truncated>");
  g_string_append (s, "]");
}

static void
describe_session_id (GString *s, const guint8 *p, guint len)
{
  g_autofree gchar *hex = goodix_tls_hex (p, len);

  g_string_append_printf (s, " session_id=%u:%s", len, len ? hex : "-");
}

/* Fields of a ClientHello or ServerHello body. */
static void
describe_hello (GString *s, guint type, const guint8 *p, gsize n)
{
  gsize off = 2 + TLS_RANDOM_LENGTH;
  guint sid;

  if (n < off + 1)
    goto truncated;
  g_string_append_printf (s, " version=0x%04x", be16 (p));
  sid = p[off++];
  if (n < off + sid)
    goto truncated;
  describe_session_id (s, p + off, sid);
  off += sid;

  if (type == 1)
    {
      guint cs_len, comp_len;

      if (n < off + 2)
        goto truncated;
      cs_len = be16 (p + off);
      off += 2;
      if (n < off + cs_len || cs_len % 2)
        goto truncated;
      g_string_append (s, " ciphers=[");
      for (guint i = 0; i < cs_len; i += 2)
        {
          if (i)
            g_string_append (s, ",");
          append_name (s, cipher_suites, be16 (p + off + i), "", TRUE);
        }
      g_string_append (s, "]");
      off += cs_len;
      if (n < off + 1)
        goto truncated;
      comp_len = p[off++];
      if (n < off + comp_len)
        goto truncated;
      g_string_append_printf (s, " compression=%u", comp_len);
      off += comp_len;
    }
  else
    {
      if (n < off + 3)
        goto truncated;
      g_string_append (s, " cipher=");
      append_name (s, cipher_suites, be16 (p + off), "", TRUE);
      g_string_append_printf (s, " compression=%u", p[off + 2]);
      off += 3;
    }

  if (off == n)
    {
      g_string_append (s, " extensions=none");
      return;
    }
  if (n < off + 2 || n < off + 2 + be16 (p + off))
    goto truncated;
  describe_extensions (s, p + off + 2, be16 (p + off));
  return;

truncated:
  g_string_append (s, " <truncated hello>");
}

/* The handshake messages of one plaintext record. */
static void
describe_handshake (GString *s, const guint8 *p, gsize n)
{
  gsize off = 0;

  while (off < n)
    {
      guint type, len;

      if (n - off < TLS_HANDSHAKE_HEADER)
        {
          g_string_append (s, " <truncated handshake header>");
          return;
        }
      type = p[off];
      len = be24 (p + off + 1);
      g_string_append (s, off ? "; " : " ");
      append_name (s, handshake_types, type, "type ", FALSE);
      g_string_append_printf (s, "(%u)", len);
      if (n - off - TLS_HANDSHAKE_HEADER < len)
        {
          g_string_append (s, " <truncated handshake message>");
          return;
        }
      if (type == 1 || type == 2)
        describe_hello (s, type, p + off + TLS_HANDSHAKE_HEADER, len);
      off += TLS_HANDSHAKE_HEADER + len;
    }
}

gchar *
goodix_tls_describe_records (const guint8 *data, gsize length,
                             gboolean *encrypted)
{
  GString *s;
  gboolean enc = encrypted ? *encrypted : FALSE;
  gsize off = 0;

  g_return_val_if_fail (data != NULL || length == 0, g_strdup ("<no data>"));

  s = g_string_new (NULL);

  if (length == 0)
    g_string_append (s, "(no records)");
  while (off < length)
    {
      guint type, size;
      const guint8 *body;

      if (s->len)
        g_string_append (s, "\n");
      if (length - off < TLS_RECORD_HEADER)
        {
          g_string_append_printf (s, "<%zu trailing bytes, not a record>",
                                  length - off);
          break;
        }
      type = data[off];
      size = be16 (data + off + 3);
      append_name (s, content_types, type, "content type ", FALSE);
      g_string_append_printf (s, " v0x%04x len %u", be16 (data + off + 1),
                              size);
      if (length - off - TLS_RECORD_HEADER < size)
        {
          g_string_append_printf (s, " <cut short: %zu bytes present>",
                                  length - off - TLS_RECORD_HEADER);
          break;
        }
      body = data + off + TLS_RECORD_HEADER;
      if (type == TLS_CHANGE_CIPHER_SPEC)
        enc = TRUE;
      else if (enc)
        g_string_append (s, " (encrypted)");
      else if (type == TLS_HANDSHAKE)
        describe_handshake (s, body, size);
      else if (type == TLS_ALERT && size == 2)
        {
          g_string_append_printf (s, " level %u ", body[0]);
          append_name (s, alert_descriptions, body[1], "description ", FALSE);
        }
      off += TLS_RECORD_HEADER + size;
    }
  if (encrypted)
    *encrypted = enc;
  return g_string_free (s, FALSE);
}

gchar *
goodix_tls_hex (const guint8 *data, gsize length)
{
  static const char digits[] = "0123456789abcdef";
  gchar *hex;

  g_return_val_if_fail (data != NULL || length == 0, g_strdup (""));
  if (length > (G_MAXSIZE - 1) / 2)
    {
      fp_warn ("Hex dump of %zu bytes refused", length);
      return g_strdup ("");
    }
  hex = g_malloc (length * 2 + 1);
  for (gsize i = 0; i < length; i++)
    {
      hex[i * 2] = digits[data[i] >> 4];
      hex[i * 2 + 1] = digits[data[i] & 0x0f];
    }
  hex[length * 2] = '\0';
  return hex;
}
