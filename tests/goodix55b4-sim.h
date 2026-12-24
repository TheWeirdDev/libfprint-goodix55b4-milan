/*
 * A simulated 55b4 sensor for driver tests.
 *
 * goodix55b4-sim.c defines the g_usb_device_*() functions the driver and
 * libfprint call, so a program linked with it runs the real driver on
 * libfprint's real USB transfer code, with this sensor at the other end. It
 * speaks the USB protocol and is the TLS client, as the hardware is. No USB
 * device is touched.
 *
 * Replies come from the main loop, never from inside a g_usb_device_*()
 * call. A test places events by holding a reply back (sim_hold), not by
 * timing.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#include <glib.h>
#include <gusb.h>

#include "goodix55b4.h"

typedef struct _Sim Sim;

/* psk: the 32-byte key of its TLS client. */
Sim *sim_new (const guint8 *psk);
void sim_free (Sim *sim);

/* The device to construct the FpDevice with (owned by sim). */
GUsbDevice *sim_usb_device (Sim *sim);

/* ---- identity ---- */

void sim_set_firmware (Sim        *sim,
                       const char *firmware);
/* The four bytes of register 0. */
void sim_set_chip_id (Sim          *sim,
                      const guint8 *chip_id);
/* The 32-byte PMK hash reported by 0xe4. */
void sim_set_psk_hash (Sim          *sim,
                       const guint8 *hash);

/* ---- the surface ---- */

/* What 0x20 returns without and with a finger (GOODIX55B4_PIXELS each). */
void sim_set_frames (Sim           *sim,
                     const guint16 *clear,
                     const guint16 *finger);
void sim_set_finger (Sim     *sim,
                     gboolean on);

/* ---- transport ---- */

/* Splits what the sensor sends into transfers of this size (0: one per
 * pack). */
void sim_set_transfer_size (Sim  *sim,
                            gsize size);
/* Sends an ACK and the reply after it in one transfer. */
void sim_set_coalesce (Sim     *sim,
                       gboolean coalesce);

/* ---- faults ---- */

/* The next `count` times cmd arrives: no ACK and no reply. */
void sim_ignore (Sim   *sim,
                 guint8 cmd,
                 guint  count);
/* The next time cmd arrives: ACK it, but keep the reply. */
void sim_hold (Sim   *sim,
               guint8 cmd);
gboolean sim_is_holding (Sim *sim);
/* Sends the reply kept by sim_hold(). */
void sim_release (Sim *sim);
/* The next `count` images get a wrong CRC. */
void sim_corrupt_images (Sim  *sim,
                         guint count);
/* Drop the TLS session if 0xd4 comes sooner than this after the host's
 * Finished, as 55a4 firmware 10063 does (#17). */
void sim_set_min_settle_ms (Sim  *sim,
                            guint ms);
/* Every OUT transfer times out until the device is reset. */
void sim_set_stuck (Sim *sim);
/* Falls off the bus when cmd arrives, without answering it. */
void sim_unplug_on (Sim   *sim,
                    guint8 cmd);
/* Back on the bus after a restart: config and TLS session are lost. */
void sim_replug (Sim *sim);

/* ---- what the host did ---- */

/* Times cmd arrived since the last sim_clear_counts(). */
guint sim_count (Sim   *sim,
                 guint8 cmd);
void sim_clear_counts (Sim *sim);
guint sim_usb_resets (Sim *sim);
gboolean sim_usb_is_open (Sim *sim);
gboolean sim_usb_is_claimed (Sim *sim);
/* The finger wait (0x32 or 0x34) that is armed, or 0. */
guint8 sim_armed (Sim *sim);
