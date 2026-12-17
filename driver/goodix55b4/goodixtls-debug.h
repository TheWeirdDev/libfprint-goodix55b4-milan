/*
 * TLS handshake diagnostics for the goodix55b4 driver (off by default).
 *
 * GOODIX55B4_TLS_DEBUG takes a comma-separated list of switches, meant for
 * bringing up firmware whose handshake does not behave like the 55b4's
 * (issue #17: 55a4 firmware 10063 completes the handshake and then asks for
 * a new one):
 *
 *   dump            log every handshake record in both directions, decoded
 *                   (ClientHello/ServerHello fields, alerts) and as hex
 *   split           send each TLS record of a server flight in its own pack
 *   no-etm          refuse encrypt-then-MAC (SSL_OP_NO_ENCRYPT_THEN_MAC)
 *   no-ems          refuse extended master secret
 *                   (SSL_OP_NO_EXTENDED_MASTER_SECRET)
 *   no-ticket       send no session ticket (SSL_OP_NO_TICKET)
 *   wait-alert[=ms] after our Finished, wait for a TLS record from the
 *                   device (an alert) before sending 0xd4; default 300 ms
 *
 * Only glib is used here, so the module is unit-tested without a device.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#include <glib.h>

#define GOODIX_TLS_DEBUG_ENV "GOODIX55B4_TLS_DEBUG"
#define GOODIX_TLS_DEBUG_WAIT_ALERT_DEFAULT_MS (300)
#define GOODIX_TLS_DEBUG_WAIT_ALERT_MAX_MS (5000)

typedef enum {
  GOODIX_TLS_DEBUG_DUMP       = 1 << 0,
  GOODIX_TLS_DEBUG_SPLIT      = 1 << 1,
  GOODIX_TLS_DEBUG_NO_ETM     = 1 << 2,
  GOODIX_TLS_DEBUG_NO_EMS     = 1 << 3,
  GOODIX_TLS_DEBUG_NO_TICKET  = 1 << 4,
  GOODIX_TLS_DEBUG_WAIT_ALERT = 1 << 5,
} GoodixTlsDebugFlags;

typedef struct
{
  guint flags;          /* GoodixTlsDebugFlags */
  guint wait_alert_ms;  /* meaningful with GOODIX_TLS_DEBUG_WAIT_ALERT */
} GoodixTlsDebug;

/* Parses a switch list (NULL or empty: all off). On an unknown switch or a
 * bad value, returns FALSE with error set and *out all off. */
gboolean goodix_tls_debug_parse (const char     *spec,
                                 GoodixTlsDebug *out,
                                 GError        **error);

/* GOODIX55B4_TLS_DEBUG, parsed. Warns when switches are active, and when
 * the variable is invalid (then everything stays off). */
GoodixTlsDebug goodix_tls_debug_from_env (void);

/* Splits data into whole TLS records (GBytes each). Returns NULL with error
 * set if data is not a sequence of whole records. */
GPtrArray *goodix_tls_split_records (const guint8 *data,
                                     gsize         length,
                                     GError      **error);

/* One line per record, for the log. *encrypted says whether the sender has
 * already sent ChangeCipherSpec (records are then shown as encrypted); a
 * ChangeCipherSpec in data sets it. Malformed input is described as such,
 * never read past. */
gchar *goodix_tls_describe_records (const guint8 *data,
                                    gsize         length,
                                    gboolean     *encrypted);

/* Lower-case hex of data. */
gchar *goodix_tls_hex (const guint8 *data,
                       gsize         length);
