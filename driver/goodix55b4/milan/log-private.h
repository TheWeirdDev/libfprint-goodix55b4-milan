/*
 * Logging for the Milan engine.
 *
 * The engine sources do not include libfprint's fpi-log.h, so they log
 * through an explicit domain matching the rest of the 55b4 driver.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#include <glib.h>

#define GOODIX_MILAN_LOG_DOMAIN "libfprint-goodix55b4"

#define milan_dbg(...) \
  g_log (GOODIX_MILAN_LOG_DOMAIN, G_LOG_LEVEL_DEBUG, __VA_ARGS__)
#define milan_warn(...) \
  g_log (GOODIX_MILAN_LOG_DOMAIN, G_LOG_LEVEL_WARNING, __VA_ARGS__)
