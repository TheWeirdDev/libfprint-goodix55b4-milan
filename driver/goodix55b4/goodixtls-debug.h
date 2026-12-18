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

/* ---- settle wait (always on) ---------------------------------------------
 *
 * After our Finished the driver reads from the device for a while before
 * sending 0xd4. 55a4 firmware 10063 drops the session when 0xd4 follows the
 * Finished at once (the next 0x20 gets 0xd0 0000, #17); it sends nothing in
 * that time, so the wait costs no protocol change. The read (rather than a
 * sleep) still catches an alert. GOODIX55B4_TLS_SETTLE_MS overrides the
 * default; 0 sends 0xd4 at once, as before. */

#define GOODIX_TLS_SETTLE_ENV "GOODIX55B4_TLS_SETTLE_MS"
/* Measured on one 55a4 (10063, #17), 64 opens cold and warm: a gap of
 * <= 3 ms between our Finished and 0xd4 fails, >= 4 ms always passed. 50 ms
 * leaves a wide margin for slower hosts and busy buses; the read returns
 * at once if the device sends anything. */
#define GOODIX_TLS_SETTLE_DEFAULT_MS (50)

/* Parses a settle time in ms, 0..GOODIX_TLS_DEBUG_WAIT_ALERT_MAX_MS. NULL or
 * empty gives the default. Returns FALSE with error set (and *ms the
 * default) on anything else. */
gboolean goodix_tls_settle_parse (const char *value,
                                  guint      *ms,
                                  GError    **error);

/* GOODIX55B4_TLS_SETTLE_MS, parsed; warns when it is set, and when it is
 * invalid (then the default applies). */
guint goodix_tls_settle_from_env (void);

/* How long to read after our Finished before 0xd4: an explicit
 * GOODIX55B4_TLS_DEBUG=wait-alert wins, otherwise settle_ms. */
guint goodix_tls_post_finished_wait_ms (const GoodixTlsDebug *debug,
                                        guint                 settle_ms);

/* Lower-case hex of data. */
gchar *goodix_tls_hex (const guint8 *data,
                       gsize         length);
