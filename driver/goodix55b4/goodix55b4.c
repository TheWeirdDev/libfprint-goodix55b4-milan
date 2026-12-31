/*
 * Goodix 27c6:55b4, 27c6:5584 and 27c6:55a4 driver for libfprint — native
 * Milan matching
 *
 * Protocol layer: goodix.c / goodix_cmd.c / goodix_proto.c / goodixtls.c from the
 * goodixtls55x4 driver. Matching: the native Milan engine (milan/, vendored
 * from goodix53x5, profile 9 / subtype 12 — same sensor die, chip 0x00220ca1).
 *
 * Copyright (C) 2021 Alireza S.N. <alireza6677@gmail.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#define FP_COMPONENT "goodix55b4"

#include "drivers_api.h"
#include "goodix.h"
#include "goodix_proto.h"
#include "goodix55b4.h"
#include "goodix55b4-baseline.h"
#include "goodix55b4-calib.h"
#include "goodix55b4-secrets.h"
#include "goodix55b4-enroll.h"
#include "goodix55b4-outcome.h"
#include "goodix55b4-state.h"
#include "goodix55b4-study.h"
#include "milan/match/match.h"
#include "milan/print.h"
#include "milan/runtime.h"

#include <string.h>

/* Engine state (calibration, history) survives across actions and fprintd
 * restarts; without it single-attempt acceptance drops from 95% to ~70%
 * (milan-port N3). Override the directory with GOODIX55B4_STATE_DIR. */
#define GOODIX55B4_STATE_DIR_DEFAULT "/var/lib/fprint/goodix55b4"
#define GOODIX55B4_STATE_FILE "engine-state.bin"
/* Studied templates (goodix55b4-study.h); GOODIX55B4_STUDY_POLICY picks
 * native (default), bounded or off (= GOODIX55B4_NO_STUDY=1). */
#define GOODIX55B4_STUDY_SUBDIR "studied"

G_STATIC_ASSERT (GOODIX55B4_BASELINE_CHANNELS == GOODIX55B4_FDT_CHANNELS);
G_STATIC_ASSERT (GOODIX55B4_CALIB_FDT_CHANNELS == GOODIX55B4_FDT_CHANNELS);

struct _FpiDeviceGoodix55b4
{
  FpiDeviceGoodixTls parent;

  guint32            chip_id;
  Goodix55b4Calib    calib;      /* from the OTP of this unit */
  guint8             config[GOODIX55B4_CONFIG_SIZE];
  guint8             fdt_down[GOODIX55B4_FDT_CHANNELS];
  guint8             fdt_up[GOODIX55B4_FDT_CHANNELS];
  guint16           *setup;      /* no-finger frame of this activation */
  /* The open saw a finger the MCU took as untouched (goodix55b4-baseline.h):
   * `setup` is NULL until a clear reading lets a scan capture it. */
  gboolean           setup_stale;
  gboolean           baseline_check;   /* GOODIX55B4_BASELINE_CHECK, per open */
  gboolean           lift_check;       /* GOODIX55B4_LIFT_CHECK, per open */
  gboolean           quality_retry;    /* GOODIX55B4_QUALITY_RETRY, per open */
  gboolean           cancel_guard;     /* GOODIX55B4_CANCEL_GUARD, per open */
  gboolean           in_exchange;      /* inside a libfprint critical section */
  guint              quality_retries_left; /* this open (goodix55b4-outcome.h) */
  gboolean           have_baseline_ref;
  Goodix55b4Baseline baseline_ref;     /* last clear FDT reading of this unit */
  Goodix55b4Writer  *baseline_writer;  /* writes baseline_ref, per open */
  guint16           *frame;      /* last finger frame */
  gboolean           finger_on;  /* last FDT reading said "touched" */
  guint              rearms;
  guint              clear_tries;
  gboolean           usb_reset_tried; /* during the current open */
  FpiSsm            *act_ssm;         /* running activation, or NULL */
  GSource           *act_watchdog;    /* bounds one activation attempt */
  FpiSsm            *close_ssm;       /* running close, or NULL */
  GSource           *close_watchdog;  /* bounds the close */
  FpiSsm            *scan_ssm;
  GSource           *up_watchdog;
  gboolean           up_forced;  /* the watchdog re-armed this finger-up wait */
  gboolean           lift_forced; /* the last lift came from that re-arm */
  guint              bad_images; /* consecutive image CRC mismatches */

  /* Milan engine. Heap-allocated: the state is ~212 KB and GObject
   * instance structs must stay below 64 KB. */
  Goodix55b4EngineState *engine;
  Goodix55b4StateSaver *saver;      /* writes the state file, per open */
  guint64               epoch;
  GTask                *engine_task;
  Goodix55b4Enroll      enroll;
  GPtrArray            *gallery_prints; /* FpPrint per gallery index (identify) */
  GPtrArray            *gallery_keys;   /* study key per gallery index, or NULL */
  GPtrArray            *gallery_templates; /* GBytes matched per index, or NULL */
  Goodix55b4StudyPolicy study_policy;   /* read at open */
  Goodix55b4Writer     *study_writer;   /* writes studied templates, per open */
  GHashTable           *studied;        /* key -> latest studied GBytes */
};

G_DECLARE_FINAL_TYPE (FpiDeviceGoodix55b4, fpi_device_goodix55b4, FPI,
                      DEVICE_GOODIX55B4, FpiDeviceGoodixTls);
G_DEFINE_TYPE (FpiDeviceGoodix55b4, fpi_device_goodix55b4,
               FPI_TYPE_DEVICE_GOODIXTLS);

static const FpIdEntry id_table[] = {
  /* 55b4 and 5584 are the same Milan die (chip ID 0x00220ca1), the same
   * firmware and the same zero-PSK protocol; only the USB PID differs.
   * 55a4 (Lenovo ThinkBook 14/15 G2 ITL, 14/15-IIL) is the third 55x4 part:
   * goodix-fp-dump drives it with the same driver_55x4.py (same IAP
   * MILAN_RTSEC_IAP_10027, GF3268 firmware, config and PSK flags). Its die is
   * not assumed: act_check_chip_id() refuses any chip outside the 0x00220cxx
   * family, so an unexpected die fails activation instead of being driven.
   * Keep this table in step with PIDS in scripts/integrate.py. */
  {.vid = 0x27c6, .pid = 0x55b4},
  {.vid = 0x27c6, .pid = 0x5584},
  {.vid = 0x27c6, .pid = 0x55a4},
  {.vid = 0, .pid = 0, .driver_data = 0},
};

/* ------------------------------------------------------------------------ */
/* Frames                                                                   */

static gboolean
decode_frame (const guint8 *data, guint16 len, guint16 *out)
{
  if (!data || len < GOODIX55B4_PACKED_BYTES)
    return FALSE;

  /* Same 6-bytes -> 4-pixels unpack as goodixtls55x4 decode_frame(). */
  for (guint i = 0, p = 0; i < GOODIX55B4_PACKED_BYTES; i += 6)
    {
      const guint8 *c = data + i;
      out[p++] = ((c[0] & 0x0f) << 8) | c[1];
      out[p++] = (c[3] << 4) | (c[0] >> 4);
      out[p++] = ((c[5] & 0x0f) << 8) | c[2];
      out[p++] = (c[4] << 4) | (c[5] >> 4);
    }
  return TRUE;
}

/* Images failing their CRC are read again this many times. */
#define GOODIX55B4_IMAGE_RETRIES (3)

/* Checks the image CRC (frames were taken without it). Returns TRUE to use
 * the frame; otherwise it has re-requested the image (jump to `retry`) or
 * failed the state machine. */
static gboolean
image_crc_ok (FpiDeviceGoodix55b4 *self, FpiSsm *ssm, const guint8 *data,
              guint16 len, int retry, const char *what)
{
  switch (goodix_image_check_crc (data, len, GOODIX55B4_PACKED_BYTES))
    {
    case GOODIX_IMAGE_CRC_OK:
      self->bad_images = 0;
      return TRUE;

    case GOODIX_IMAGE_CRC_ABSENT:
      fp_dbg ("%s image without CRC (%u bytes)", what, len);
      return TRUE;

    case GOODIX_IMAGE_CRC_MISMATCH:
      break;
    }

  /* Same escape hatch as for pack checksums (goodix.c). */
  if (g_strcmp0 (g_getenv ("GOODIX55B4_LAX_CHECKSUM"), "1") == 0)
    {
      fp_warn ("%s image CRC mismatch, used anyway (GOODIX55B4_LAX_CHECKSUM)",
               what);
      return TRUE;
    }
  if (++self->bad_images <= GOODIX55B4_IMAGE_RETRIES)
    {
      fp_warn ("%s image CRC mismatch, reading it again (%u/%d)", what,
               self->bad_images, GOODIX55B4_IMAGE_RETRIES);
      fpi_ssm_jump_to_state (ssm, retry);
      return FALSE;
    }
  self->bad_images = 0;
  fpi_ssm_mark_failed (ssm, fpi_device_error_new_msg (
                         FP_DEVICE_ERROR_PROTO,
                         "Corrupted %s image (CRC mismatch, %d times)", what,
                         GOODIX55B4_IMAGE_RETRIES + 1));
  return FALSE;
}

static int
cmp_int (const void *a, const void *b)
{
  return *(const int *) a - *(const int *) b;
}

/* setup - frame, stretched between the 2nd and 98th percentile (capture only;
 * matching uses the raw frames). */
static FpImage *
frame_to_image (const guint16 *setup, const guint16 *frame)
{
  FpImage *img = fp_image_new (GOODIX55B4_WIDTH, GOODIX55B4_HEIGHT);
  g_autofree int *diff = g_new (int, GOODIX55B4_PIXELS);
  g_autofree int *sorted = g_new (int, GOODIX55B4_PIXELS);
  int lo, hi;

  for (int i = 0; i < GOODIX55B4_PIXELS; i++)
    diff[i] = sorted[i] = (int) setup[i] - (int) frame[i];
  qsort (sorted, GOODIX55B4_PIXELS, sizeof (int), cmp_int);
  lo = sorted[GOODIX55B4_PIXELS * 2 / 100];
  hi = sorted[GOODIX55B4_PIXELS * 98 / 100];
  if (hi <= lo)
    hi = lo + 1;
  /* ridges (large diff) dark, valleys light */
  for (int i = 0; i < GOODIX55B4_PIXELS; i++)
    img->data[i] = 255 - CLAMP ((diff[i] - lo) * 255 / (hi - lo), 0, 255);
  img->ppmm = GOODIX55B4_PPMM;
  return img;
}

/* ------------------------------------------------------------------------ */
/* FDT helpers                                                              */

typedef struct
{
  guint16 irq;
  guint16 touch;
  guint8  values[GOODIX55B4_FDT_CHANNELS]; /* raw >> 1 */
} FdtReading;

static gboolean
parse_fdt (const guint8 *data, guint16 len, FdtReading *r)
{
  if (!data || len < 4 + 2 * GOODIX55B4_FDT_CHANNELS)
    return FALSE;
  r->irq = data[0] | (data[1] << 8);
  r->touch = data[2] | (data[3] << 8);
  for (int i = 0; i < GOODIX55B4_FDT_CHANNELS; i++)
    {
      guint v = (data[4 + 2 * i] | (data[5 + 2 * i] << 8)) >> 1;
      r->values[i] = CLAMP (v, 1, 0xfe); /* 0x00 / 0xff are invalid thresholds */
    }
  return TRUE;
}

static guint8 *
fdt_payload (guint8 op, const guint8 *thr, guint16 *len)
{
  guint8 *p = g_malloc (2 + 2 * GOODIX55B4_FDT_CHANNELS);

  p[0] = op;
  p[1] = 0x01;
  for (int i = 0; i < GOODIX55B4_FDT_CHANNELS; i++)
    {
      p[2 + 2 * i] = 0x80;
      p[3 + 2 * i] = thr[i];
    }
  *len = 2 + 2 * GOODIX55B4_FDT_CHANNELS;
  return p;
}

static void
log_fdt (const char *what, const FdtReading *r)
{
  fp_dbg ("%s: irq 0x%04x touch 0x%03x values %02x %02x %02x %02x %02x %02x "
          "%02x %02x %02x %02x %02x %02x", what, r->irq, r->touch,
          r->values[0], r->values[1], r->values[2], r->values[3], r->values[4],
          r->values[5], r->values[6], r->values[7], r->values[8], r->values[9],
          r->values[10], r->values[11]);
}

/* ------------------------------------------------------------------------ */
/* Activation (open)                                                        */

static const char *
state_dir (void)
{
  const char *d = g_getenv ("GOODIX55B4_STATE_DIR");

  return d && *d ? d : GOODIX55B4_STATE_DIR_DEFAULT;
}

enum activate_states {
  ACT_READ_AND_NOP,
  ACT_ENABLE_CHIP,
  ACT_NOP,
  ACT_CHECK_FW,
  ACT_CHECK_PSK,
  ACT_RESET,
  ACT_CHIP_ID,
  ACT_OTP,
  ACT_IDLE,
  ACT_CONFIG,
  ACT_TLS,
  ACT_BASELINE,
  ACT_SETUP_FRAME,
  ACT_NUM_STATES,
};

static void
act_next (FpDevice *dev, gpointer ssm, GError *error)
{
  if (error)
    fpi_ssm_mark_failed (ssm, error);
  else
    fpi_ssm_next_state (ssm);
}

static void
act_check_fw (FpDevice *dev, gchar *firmware, gpointer ssm, GError *error)
{
  if (error)
    {
      fpi_ssm_mark_failed (ssm, error);
      return;
    }
  fp_dbg ("firmware: %s", firmware);
  if (!goodix55b4_firmware_supported (firmware))
    {
      fpi_ssm_mark_failed (ssm, fpi_device_error_new_msg (
                             FP_DEVICE_ERROR_NOT_SUPPORTED,
                             "Unsupported firmware: %s", firmware));
      return;
    }
  fpi_ssm_next_state (ssm);
}

static void
act_check_psk (FpDevice *dev, gboolean success, guint32 flags, guint8 *psk,
               guint16 length, gpointer ssm, GError *error)
{
  if (error)
    {
      fpi_ssm_mark_failed (ssm, error);
      return;
    }
  if (!success || flags != GOODIX55B4_PSK_FLAGS ||
      length != sizeof (goodix55b4_zero_psk_hash) ||
      memcmp (psk, goodix55b4_psk_hash (), length) != 0)
    {
      if (goodix55b4_psk_is_custom ())
        fpi_ssm_mark_failed (ssm, fpi_device_error_new_msg (
                               FP_DEVICE_ERROR_NOT_SUPPORTED,
                               "Sensor PSK hash does not match the key file "
                               "(flags 0x%08x); the file may be for another "
                               "sensor, or Windows re-paired this one", flags));
      else
        fpi_ssm_mark_failed (ssm, fpi_device_error_new_msg (
                               FP_DEVICE_ERROR_NOT_SUPPORTED,
                               "Sensor is not provisioned with the zero PSK "
                               "(flags 0x%08x); provision it or supply a key "
                               "file", flags));
      return;
    }
  fpi_ssm_next_state (ssm);
}

static void
act_check_reset (FpDevice *dev, gboolean success, guint16 number,
                 gpointer ssm, GError *error)
{
  if (error)
    {
      fpi_ssm_mark_failed (ssm, error);
      return;
    }
  if (!success || number != GOODIX55B4_RESET_NUMBER)
    {
      fpi_ssm_mark_failed (ssm, fpi_device_error_new_msg (
                             FP_DEVICE_ERROR_PROTO,
                             "Sensor reset failed (number %u)", number));
      return;
    }
  fpi_ssm_next_state (ssm);
}

static void
act_check_chip_id (FpDevice *dev, guint8 *data, guint16 len, gpointer ssm,
                   GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);

  if (error)
    {
      fpi_ssm_mark_failed (ssm, error);
      return;
    }
  if (len < 4)
    {
      fpi_ssm_mark_failed (ssm, fpi_device_error_new_msg (
                             FP_DEVICE_ERROR_PROTO, "Short chip ID reply"));
      return;
    }
  self->chip_id = data[0] * 0x100u + data[1] + data[2] * 0x1000000u +
                  data[3] * 0x10000u;
  fp_dbg ("chip id 0x%08x", self->chip_id);
  if ((self->chip_id & GOODIX55B4_CHIP_FAMILY_MASK) != GOODIX55B4_CHIP_FAMILY)
    {
      fpi_ssm_mark_failed (ssm, fpi_device_error_new_msg (
                             FP_DEVICE_ERROR_NOT_SUPPORTED,
                             "Unsupported sensor chip 0x%08x", self->chip_id));
      return;
    }
  fpi_ssm_next_state (ssm);
}

static void
act_otp (FpDevice *dev, guint8 *data, guint16 len, gpointer ssm, GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);

  if (error)
    {
      fpi_ssm_mark_failed (ssm, error);
      return;
    }
  /* Windows (Milan_DlCfg) calibrates the config from the OTP: tcode and
   * the finger-detection delta. See goodix55b4-calib.c. */
  goodix55b4_calib_from_otp (data, len, &self->calib);
  if (self->calib.from_otp)
    fp_dbg ("OTP calibration: tcode 0x%x, FDT delta 0x%x", self->calib.tcode,
            self->calib.fdt_delta);
  else
    fp_warn ("No calibration in the sensor OTP (%u bytes), using template "
             "values", len);
  goodix55b4_config_build (&self->calib, self->config);
  fpi_ssm_next_state (ssm);
}

static void
act_check_success (FpDevice *dev, gboolean success, gpointer ssm, GError *error)
{
  if (error)
    fpi_ssm_mark_failed (ssm, error);
  else if (!success)
    fpi_ssm_mark_failed (ssm, fpi_device_error_new_msg (
                           FP_DEVICE_ERROR_PROTO, "Config upload failed"));
  else
    fpi_ssm_next_state (ssm);
}

static gchar *
baseline_path (void)
{
  return g_build_filename (state_dir (), GOODIX55B4_BASELINE_FILE, NULL);
}

/* Per open: the feature flag, the reference and its writer. */
static void
baseline_open (FpiDeviceGoodix55b4 *self)
{
  g_autoptr(GError) error = NULL;
  g_autofree gchar *path = NULL;

  self->setup_stale = FALSE;
  self->lift_forced = FALSE;
  self->have_baseline_ref = FALSE;
  g_clear_pointer (&self->baseline_writer, goodix55b4_writer_free);
  self->baseline_check = goodix55b4_baseline_check_enabled ();
  if (!self->baseline_check)
    {
      fp_warn ("GOODIX55B4_BASELINE_CHECK=0: finger-on-at-open check disabled");
      return;
    }
  path = baseline_path ();
  self->have_baseline_ref = goodix55b4_baseline_load (path, &self->baseline_ref,
                                                      &error);
  if (!self->have_baseline_ref &&
      !g_error_matches (error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
    fp_warn ("ignoring the clear-baseline reference: %s", error->message);
  self->baseline_writer = goodix55b4_baseline_writer_new (path);
}

/* FALSE when `values` (an FDT reading the MCU calls untouched) is in fact a
 * finger, judged against this unit's last clear reading. A clear reading
 * becomes the new reference when it moved; a reading above the reference
 * always counts as clear, so a reference once taken with a finger on heals
 * at the next clear open. */
static gboolean
baseline_accept (FpiDeviceGoodix55b4 *self, const guint8 *values,
                 const char *when)
{
  Goodix55b4BaselineVerdict verdict;
  guint drop = 0;

  if (!self->baseline_check)
    return TRUE;
  verdict = goodix55b4_baseline_check (
    self->have_baseline_ref ? &self->baseline_ref : NULL, values, &drop);
  if (verdict == GOODIX55B4_BASELINE_FINGER)
    {
      fp_info ("%s: FDT values %u counts below the clear reference: finger on "
               "the sensor", when, drop);
      return FALSE;
    }
  if (self->baseline_writer &&
      goodix55b4_baseline_should_update (
        self->have_baseline_ref ? &self->baseline_ref : NULL, values))
    {
      memcpy (self->baseline_ref.values, values,
              sizeof (self->baseline_ref.values));
      self->have_baseline_ref = TRUE;
      goodix55b4_writer_queue (self->baseline_writer, "baseline",
                               g_memdup2 (&self->baseline_ref,
                                          sizeof (self->baseline_ref)),
                               g_free);
    }
  return TRUE;
}

static void
act_baseline (FpDevice *dev, guint8 *data, guint16 len, gpointer ssm,
              GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  FdtReading r;

  if (error)
    {
      fpi_ssm_mark_failed (ssm, error);
      return;
    }
  if (!parse_fdt (data, len, &r))
    {
      fpi_ssm_mark_failed (ssm, fpi_device_error_new_msg (
                             FP_DEVICE_ERROR_PROTO, "Bad FDT reply"));
      return;
    }
  log_fdt ("baseline", &r);
  if (((r.irq & GOODIX55B4_IRQ_TOUCH) || r.touch) && self->baseline_check)
    {
      /* A finger on the sensor would poison the no-finger frame. Waiting for
       * the lift here could outlast the activation watchdog (USB reset, then
       * a failed Claim), so open now without the frame: the first scan waits
       * for the lift, then captures it (SCAN_REFRESH_SETUP). A touch IRQ
       * without channel bits counts as all channels touched, so the lift
       * cannot be reported before the finger is really gone. */
      fp_info ("open: finger on the sensor; deferring the no-finger frame");
      goodix55b4_fdt_up_table (&self->calib, r.values,
                               r.touch ? r.touch :
                               GOODIX55B4_CALIB_FDT_ALL_CHANNELS,
                               self->fdt_up);
      memcpy (self->fdt_down, r.values, sizeof (self->fdt_down));
      self->finger_on = TRUE;
      self->setup_stale = TRUE;
      g_clear_pointer (&self->setup, g_free);
      fpi_ssm_mark_completed (ssm);
      return;
    }
  if ((r.irq & GOODIX55B4_IRQ_TOUCH) || r.touch)
    {
      /* GOODIX55B4_BASELINE_CHECK=0: the previous behaviour, wait in open. */
      if (++self->clear_tries > 25)
        {
          fpi_ssm_mark_failed (ssm, fpi_device_retry_new_msg (
                                 FP_DEVICE_RETRY_REMOVE_FINGER,
                                 "Remove the finger from the sensor"));
          return;
        }
      fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_PRESENT,
                                               FP_FINGER_STATUS_NONE);
      fpi_ssm_jump_to_state_delayed (ssm, ACT_BASELINE, 200);
      return;
    }
  memcpy (self->fdt_down, r.values, sizeof (self->fdt_down));
  self->finger_on = FALSE;
  if (!baseline_accept (self, r.values, "open"))
    {
      /* Do not capture a setup frame holding the finger, and do not keep the
       * claim waiting for the lift (gnome-shell drops the reader on a failed
       * or slow Claim): open now, recapture once the sensor reads clear.
       * fdt_down holds the finger values, so the lift comes back as a
       * baseline refresh during the first finger-down wait. */
      self->setup_stale = TRUE;
      g_clear_pointer (&self->setup, g_free);
      fpi_ssm_mark_completed (ssm);
      return;
    }
  fpi_ssm_next_state (ssm);
}

static void
act_setup_frame (FpDevice *dev, guint8 *data, guint16 len, gpointer ssm,
                 GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);

  if (error)
    {
      fpi_ssm_mark_failed (ssm, error);
      return;
    }
  if (!image_crc_ok (self, ssm, data, len, ACT_SETUP_FRAME, "setup"))
    return;
  g_clear_pointer (&self->setup, g_free);
  self->setup = g_new (guint16, GOODIX55B4_PIXELS);
  if (!decode_frame (data, len, self->setup))
    {
      fpi_ssm_mark_failed (ssm, fpi_device_error_new_msg (
                             FP_DEVICE_ERROR_PROTO,
                             "Short setup image (%u bytes)", len));
      return;
    }
  fpi_ssm_next_state (ssm);
}

static void
act_tls_done (FpDevice *dev, gpointer ssm, GError *error)
{
  act_next (dev, ssm, error);
}

static void
activate_run_state (FpiSsm *ssm, FpDevice *dev)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  guint16 len;
  guint8 *payload;

  switch (fpi_ssm_get_cur_state (ssm))
    {
    case ACT_READ_AND_NOP:
      goodix_start_read_loop (dev);
      goodix_send_nop (dev, act_next, ssm);
      break;

    case ACT_ENABLE_CHIP:
      goodix_send_enable_chip (dev, TRUE, act_next, ssm);
      break;

    case ACT_NOP:
      goodix_send_nop (dev, act_next, ssm);
      break;

    case ACT_CHECK_FW:
      goodix_send_firmware_version (dev, act_check_fw, ssm);
      break;

    case ACT_CHECK_PSK:
      goodix_send_preset_psk_read (dev, GOODIX55B4_PSK_FLAGS, 32,
                                   act_check_psk, ssm);
      break;

    case ACT_RESET:
      goodix_send_reset (dev, TRUE, 20, act_check_reset, ssm);
      break;

    case ACT_CHIP_ID:
      goodix_send_read_sensor_register (dev, 0x0000, 4, act_check_chip_id, ssm);
      break;

    case ACT_OTP:
      goodix_send_read_otp (dev, act_otp, ssm);
      break;

    case ACT_IDLE:
      goodix_send_mcu_switch_to_idle_mode (dev, 20, act_next, ssm);
      break;

    case ACT_CONFIG:
      goodix_send_upload_config_mcu (dev, self->config, sizeof (self->config),
                                     NULL,
                                     act_check_success, ssm);
      break;

    case ACT_TLS:
      goodix_tls (dev, act_tls_done, ssm);
      break;

    case ACT_BASELINE:
      {
        static const guint8 any[GOODIX55B4_FDT_CHANNELS] = {
          0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80
        };
        payload = fdt_payload (GOODIX55B4_FDT_OP_MODE, any, &len);
        goodix_send_mcu_switch_to_fdt_mode (dev, payload, len, g_free,
                                            act_baseline, ssm);
      }
      break;

    case ACT_SETUP_FRAME:
      goodix_tls_read_image (dev, act_setup_frame, ssm);
      break;
    }
  (void) self;
}

/* The open just captured a fresh no-finger frame, i.e. a new setup
 * generation: load the persisted engine state and apply the generation rule. */
static void
engine_state_open (FpiDeviceGoodix55b4 *self)
{
  g_autoptr(GError) error = NULL;
  g_autofree gchar *path = g_build_filename (state_dir (), GOODIX55B4_STATE_FILE,
                                             NULL);

  g_clear_pointer (&self->saver, goodix55b4_state_saver_free);
  self->saver = goodix55b4_state_saver_new (path, GOODIX55B4_SENSOR_SUBTYPE);
  if (goodix55b4_state_load (self->engine, path, GOODIX55B4_SENSOR_SUBTYPE,
                             &error))
    {
      fp_dbg ("restored engine state (%u calibration samples)",
              self->engine->state.sample_count);
      /* Already on disk: not rewritten until it changes. */
      goodix55b4_state_saver_mark_saved (self->saver, self->engine);
      goodix55b4_state_new_generation (self->engine);
      return;
    }
  if (!g_error_matches (error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
    fp_warn ("ignoring engine state: %s", error->message);
  goodix55b4_state_init (self->engine);
}

/* Queued: written by the saver's thread, never on the main loop. */
static void
engine_state_save (FpiDeviceGoodix55b4 *self)
{
  if (self->saver)
    goodix55b4_state_saver_queue (self->saver, self->engine);
}

/* Unusable prints leave NULL entries in the per-gallery arrays. */
static void
bytes_unref_nullable (gpointer bytes)
{
  if (bytes)
    g_bytes_unref (bytes);
}

static gchar *
study_dir (void)
{
  return g_build_filename (state_dir (), GOODIX55B4_STUDY_SUBDIR, NULL);
}

static void
study_open (FpiDeviceGoodix55b4 *self)
{
  g_autofree gchar *dir = study_dir ();

  self->study_policy = goodix55b4_study_policy_from_env ();
  fp_dbg ("study policy: %s", goodix55b4_study_policy_name (self->study_policy));
  g_clear_pointer (&self->study_writer, goodix55b4_writer_free);
  self->study_writer = goodix55b4_study_writer_new (dir);
  g_clear_pointer (&self->studied, g_hash_table_unref);
  self->studied = g_hash_table_new_full (g_str_hash, g_str_equal, g_free,
                                         (GDestroyNotify) g_bytes_unref);
}

/* The studied template for key: the latest one of this open (possibly
 * still being written), else the stored one, else NULL. */
static GBytes *
study_lookup (FpiDeviceGoodix55b4 *self, const char *key)
{
  g_autoptr(GError) error = NULL;
  g_autofree gchar *dir = NULL;
  GBytes *studied;

  if ((studied = g_hash_table_lookup (self->studied, key)))
    return g_bytes_ref (studied);
  dir = study_dir ();
  studied = goodix55b4_study_load (dir, key, &error);
  if (!studied)
    {
      if (!g_error_matches (error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
        fp_warn ("ignoring studied template: %s", error->message);
      return NULL;
    }
  g_hash_table_insert (self->studied, g_strdup (key), g_bytes_ref (studied));
  return studied;
}

/* Upper bounds, so that no open or close can hang whatever the device
 * does (a hung one keeps fprintd's claim forever). A healthy activation
 * takes well under a second. */
#define ACTIVATE_ATTEMPT_TIMEOUT_MS (5000)
#define CLOSE_TIMEOUT_MS (3000)

static void activate_complete (FpiSsm  *ssm,
                               FpDevice *dev,
                               GError   *error);

/* Fails the running state machine with a timeout. Whatever command it is
 * waiting for is dropped first, so no late callback reaches the failed
 * machine. */
static void
fail_ssm_timed_out (FpDevice *dev, FpiSsm *ssm, const char *what)
{
  if (!ssm)
    return;
  fp_warn ("%s did not finish in time; aborting it", what);
  goodix_abort_command (dev);
  fpi_ssm_mark_failed (ssm, g_error_new (G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                                         "%s timed out", what));
}

static void
activate_watchdog_cb (FpDevice *dev, gpointer user_data)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);

  /* The source is being dispatched and goes away on return. */
  self->act_watchdog = NULL;
  fail_ssm_timed_out (dev, self->act_ssm, "Activation");
}

static void
activate_start (FpDevice *dev)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);

  g_clear_pointer (&self->act_watchdog, g_source_destroy);
  self->act_ssm = fpi_ssm_new (dev, activate_run_state, ACT_NUM_STATES);
  self->act_watchdog = fpi_device_add_timeout (
    dev, ACTIVATE_ATTEMPT_TIMEOUT_MS, activate_watchdog_cb, NULL, NULL);
  /* fpi_device_add_timeout() counts from the main loop's cached time;
   * see goodix_send_protocol_full(). */
  g_source_set_ready_time (self->act_watchdog, g_get_monotonic_time () +
                           (gint64) ACTIVATE_ATTEMPT_TIMEOUT_MS * 1000);
  fpi_ssm_start (self->act_ssm, activate_complete);
}

static gboolean
is_timeout_error (GError *error)
{
  return g_error_matches (error, G_USB_DEVICE_ERROR,
                          G_USB_DEVICE_ERROR_TIMED_OUT) ||
         g_error_matches (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
}

/* An operation cut short (e.g. an open racing system suspend) can leave the
 * MCU NAKing every OUT transfer, and the kernel does not reset it on resume.
 * A port reset recovers it, as in goodixmoc/synaptics. Only done when an
 * activation times out, so normal opens stay fast. */
static gboolean
activate_retry_after_usb_reset (FpDevice *dev, GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  GError *local_error = NULL;

  if (self->usb_reset_tried || !is_timeout_error (error))
    return FALSE;
  self->usb_reset_tried = TRUE;

  fp_warn ("activation failed: %s; resetting the USB device and retrying",
           error->message);

  goodix_dev_deinit (dev, &local_error);
  g_clear_error (&local_error);

  if (!g_usb_device_reset (fpi_device_get_usb_device (dev), &local_error) ||
      !goodix_dev_init (dev, &local_error))
    {
      fp_warn ("USB reset failed: %s", local_error->message);
      g_clear_error (&local_error);
      return FALSE;
    }

  activate_start (dev);
  return TRUE;
}

/* libfprint opens the USB handle before it calls dev_open, but closes it
 * only in fpi_device_close_complete. A failed open thus leaves the handle
 * open, and every later open fails with "already open" until the daemon
 * restarts. Not used on the USB-reset retry path, which keeps the handle. */
static void
open_failed (FpDevice *dev, GError *error)
{
  g_usb_device_close (fpi_device_get_usb_device (dev), NULL);
  fpi_device_open_complete (dev, error);
}

static void
activate_complete (FpiSsm *ssm, FpDevice *dev, GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);

  g_clear_pointer (&self->act_watchdog, g_source_destroy);
  self->act_ssm = NULL;
  if (activate_retry_after_usb_reset (dev, error))
    {
      g_error_free (error);
      return;
    }

  if (error)
    {
      GError *deinit_error = NULL;

      fp_warn ("activation failed: %s", error->message);
      g_clear_pointer (&self->baseline_writer, goodix55b4_writer_free);
      goodix_dev_deinit (dev, &deinit_error);
      g_clear_error (&deinit_error);
    }
  else
    {
      if (self->usb_reset_tried)
        fp_warn ("activation succeeded after USB reset");
      engine_state_open (self);
      study_open (self);
      fpi_device_open_complete (dev, NULL);
      return;
    }
  open_failed (dev, error);
}

static void
dev_open (FpDevice *dev)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  GError *error = NULL;

  if (!goodix_dev_init (dev, &error))
    {
      open_failed (dev, error);
      return;
    }
  self->clear_tries = 0;
  self->bad_images = 0;
  self->usb_reset_tried = FALSE;
  self->lift_check = goodix55b4_lift_check_enabled ();
  if (!self->lift_check)
    fp_warn ("GOODIX55B4_LIFT_CHECK=0: frames read after the lift go to "
             "the engine");
  self->quality_retry = goodix55b4_quality_retry_enabled ();
  self->quality_retries_left = GOODIX55B4_QUALITY_RETRIES_PER_OPEN;
  if (!self->quality_retry)
    fp_warn ("GOODIX55B4_QUALITY_RETRY=0: no-matches on poor images are "
             "reported as no-matches");
  self->cancel_guard = goodix55b4_cancel_guard_enabled ();
  if (!self->cancel_guard)
    fp_warn ("GOODIX55B4_CANCEL_GUARD=0: a cancel drops readings in flight");
  baseline_open (self);
  activate_start (dev);
}

/* ------------------------------------------------------------------------ */
/* Scan: wait finger down (dynamic FDT) -> image -> pressed reading.        */
/* The lift is awaited at the start of the next scan if the finger is still */
/* on, so results are reported without waiting for the user to lift.       */

enum scan_states {
  SCAN_WAIT_UP,
  SCAN_REFRESH_SETUP, /* only while setup_stale */
  SCAN_WAIT_DOWN,
  SCAN_IMAGE,
  SCAN_PRESSED,
  SCAN_NUM_STATES,
};

static void scan_up_cb (FpDevice *dev, guint8 *data, guint16 len,
                        gpointer ssm, GError *error);

static void up_watchdog_cb (FpDevice *dev,
                            gpointer  user_data);

static void
arm_up_watchdog (FpiDeviceGoodix55b4 *self)
{
  g_clear_pointer (&self->up_watchdog, g_source_destroy);
  self->up_watchdog = fpi_device_add_timeout (FP_DEVICE (self),
                                              GOODIX55B4_FDT_UP_WATCHDOG_MS,
                                              up_watchdog_cb, NULL, NULL);
  /* count from now, not from the main loop's cached time */
  g_source_set_ready_time (self->up_watchdog, g_get_monotonic_time () +
                           GOODIX55B4_FDT_UP_WATCHDOG_MS * G_GINT64_CONSTANT (1000));
}

static void
up_watchdog_cb (FpDevice *dev, gpointer user_data)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  guint16 len;
  guint8 *payload;

  self->up_watchdog = NULL;
  if (!self->scan_ssm || fpi_ssm_get_cur_state (self->scan_ssm) != SCAN_WAIT_UP)
    return;

  /* Was armed once per wait: had the forced re-arm below gone unanswered
   * too, the scan would have waited forever. */
  if (self->up_forced)
    {
      fp_warn ("No reply to the forced finger-up either; giving up");
      goodix_abort_command (dev);
      fpi_ssm_mark_failed (self->scan_ssm, fpi_device_error_new_msg (
                             FP_DEVICE_ERROR_PROTO,
                             "Finger-up detection is not responding"));
      return;
    }
  self->up_forced = TRUE;

  /* Safety net: no lift event although the finger should be long gone.
   * Re-arm finger-up with all thresholds at the "untouched" level, which the
   * MCU reports at once; Windows also re-sends 0x34 while one is armed. If a
   * finger is in fact still resting, its values become the DOWN table and
   * the lift shows up later as IRQ 0x0080 (baseline refresh). */
  fp_warn ("No finger-up event in %d ms, forcing it", GOODIX55B4_FDT_UP_WATCHDOG_MS);
  goodix_abort_command (dev);
  memset (self->fdt_up, self->calib.fdt_delta - 2, sizeof (self->fdt_up));
  payload = fdt_payload (GOODIX55B4_FDT_OP_UP, self->fdt_up, &len);
  goodix_send_mcu_switch_to_fdt_up (dev, payload, len, g_free, scan_up_cb,
                                    self->scan_ssm);
  arm_up_watchdog (self);
}

static void
scan_up_cb (FpDevice *dev, guint8 *data, guint16 len, gpointer ssm,
            GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  FdtReading r;
  gboolean forced = self->up_forced;

  g_clear_pointer (&self->up_watchdog, g_source_destroy);
  self->up_forced = FALSE; /* the device answered */
  if (error)
    {
      fpi_ssm_mark_failed (ssm, error);
      return;
    }
  if (!parse_fdt (data, len, &r))
    {
      fpi_ssm_mark_failed (ssm, fpi_device_error_new (FP_DEVICE_ERROR_PROTO));
      return;
    }
  log_fdt ("up", &r);
  if (r.irq & GOODIX55B4_IRQ_UP)
    {
      /* Windows: the lift reading is the next DOWN baseline. */
      memcpy (self->fdt_down, r.values, sizeof (self->fdt_down));
      self->finger_on = FALSE;
      self->lift_forced = forced;
      fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_NONE,
                                               FP_FINGER_STATUS_PRESENT);
      fpi_ssm_next_state (ssm);
      return;
    }
  if (++self->rearms > GOODIX55B4_FDT_MAX_REARMS)
    {
      fpi_ssm_mark_failed (ssm, fpi_device_error_new_msg (
                             FP_DEVICE_ERROR_PROTO, "No finger-up event"));
      return;
    }
  fpi_ssm_jump_to_state (ssm, SCAN_WAIT_UP);
}

static void
scan_down_cb (FpDevice *dev, guint8 *data, guint16 len, gpointer ssm,
              GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  FdtReading r;

  if (error)
    {
      fpi_ssm_mark_failed (ssm, error);
      return;
    }
  if (!parse_fdt (data, len, &r))
    {
      fpi_ssm_mark_failed (ssm, fpi_device_error_new (FP_DEVICE_ERROR_PROTO));
      return;
    }
  log_fdt ("down", &r);
  if (r.irq & GOODIX55B4_IRQ_TOUCH)
    {
      /* Up table from this event; delta is the unit's OTP calibration. */
      goodix55b4_fdt_up_table (&self->calib, r.values, r.touch, self->fdt_up);
      fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_PRESENT,
                                               FP_FINGER_STATUS_NEEDED);
      fpi_ssm_next_state (ssm);
      return;
    }
  if (r.irq & GOODIX55B4_IRQ_BASELINE)
    {
      /* Baseline drift, no finger: refresh DOWN from this event and re-arm
       * (OEM behaviour; see FDT-55b4.md). It is also how a finger resting
       * since the open reports its lift. */
      memcpy (self->fdt_down, r.values, sizeof (self->fdt_down));
      self->lift_forced = FALSE;
    }

  if (++self->rearms > GOODIX55B4_FDT_MAX_REARMS)
    {
      fpi_ssm_mark_failed (ssm, fpi_device_error_new_msg (
                             FP_DEVICE_ERROR_PROTO, "Finger detection keeps "
                             "re-arming without a touch"));
      return;
    }
  fpi_ssm_jump_to_state (ssm, self->setup_stale ? SCAN_REFRESH_SETUP :
                         SCAN_WAIT_DOWN);
}

static GError *
cancelled_error (void)
{
  return g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                              "Operation cancelled");
}

/* An image or "pressed" reading, from its request to its reply (~40 and
 * ~20 ms, at most GOODIX_TIMEOUT). libfprint holds a cancel back meanwhile:
 * dropped half way, the late reply would complete whatever command runs
 * next, and a skipped image record breaks the TLS session for good. The
 * finger waits stay outside, so cancelling those remains immediate. */
static void
scan_exchange_begin (FpDevice *dev)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);

  if (!self->cancel_guard)
    return;
  g_assert (!self->in_exchange);
  self->in_exchange = TRUE;
  fpi_device_critical_enter (dev);
}

/* First thing in the reply callback. Returns TRUE if the scan is over: the
 * exchange failed (consumes error) or was cancelled in the meantime. */
static gboolean
scan_exchange_ended (FpDevice *dev, FpiSsm *ssm, GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  gboolean guarded = self->in_exchange;

  if (guarded)
    {
      self->in_exchange = FALSE;
      fpi_device_critical_leave (dev);
    }
  if (!error && guarded &&
      g_cancellable_is_cancelled (fpi_device_get_cancellable (dev)))
    {
      fp_dbg ("cancelled during an exchange, stopping after its reply");
      error = cancelled_error ();
    }
  if (!error)
    return FALSE;
  fpi_ssm_mark_failed (ssm, error);
  return TRUE;
}

static void
scan_image_cb (FpDevice *dev, guint8 *data, guint16 len, gpointer ssm,
               GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);

  if (scan_exchange_ended (dev, ssm, error))
    return;
  if (!image_crc_ok (self, ssm, data, len, SCAN_IMAGE, "finger"))
    return;
  g_clear_pointer (&self->frame, g_free);
  self->frame = g_new (guint16, GOODIX55B4_PIXELS);
  if (!decode_frame (data, len, self->frame))
    {
      fpi_ssm_mark_failed (ssm, fpi_device_error_new_msg (
                             FP_DEVICE_ERROR_PROTO,
                             "Short image (%u bytes)", len));
      return;
    }
  fpi_ssm_next_state (ssm);
}

static void
scan_pressed_cb (FpDevice *dev, guint8 *data, guint16 len, gpointer ssm,
                 GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  FdtReading r;

  if (scan_exchange_ended (dev, ssm, error))
    return;
  if (!parse_fdt (data, len, &r))
    {
      fpi_ssm_mark_failed (ssm, fpi_device_error_new (FP_DEVICE_ERROR_PROTO));
      return;
    }
  log_fdt ("pressed", &r);
  if ((r.irq & GOODIX55B4_IRQ_TOUCH) && r.touch)
    {
      self->finger_on = TRUE;
    }
  else
    {
      /* Finger already gone: this reading is a fresh baseline. */
      memcpy (self->fdt_down, r.values, sizeof (self->fdt_down));
      self->finger_on = FALSE;
    }

  /* No channel touched any more: the image was read after the lift
   * (goodix55b4-outcome.h). Capture keeps the frame for diagnostics. */
  if (fpi_device_get_current_action (dev) != FPI_DEVICE_ACTION_CAPTURE)
    {
      GError *retry = goodix55b4_pressed_retry (self->lift_check, r.touch);

      if (retry)
        {
          fp_info ("finger lifted before the image was read (irq 0x%04x), "
                   "asking for another touch", r.irq);
          fpi_ssm_mark_failed (ssm, retry);
          return;
        }
    }
  fpi_ssm_next_state (ssm);
}

static void
scan_setup_cb (FpDevice *dev, guint8 *data, guint16 len, gpointer ssm,
               GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  g_autofree guint16 *setup = NULL;

  if (scan_exchange_ended (dev, ssm, error))
    return;
  if (!image_crc_ok (self, ssm, data, len, SCAN_REFRESH_SETUP, "setup"))
    return;
  setup = g_new (guint16, GOODIX55B4_PIXELS);
  if (!decode_frame (data, len, setup))
    {
      fpi_ssm_mark_failed (ssm, fpi_device_error_new_msg (
                             FP_DEVICE_ERROR_PROTO,
                             "Short setup image (%u bytes)", len));
      return;
    }
  g_clear_pointer (&self->setup, g_free);
  self->setup = g_steal_pointer (&setup);
  self->setup_stale = FALSE;
  fp_info ("sensor clear: recaptured the no-finger frame");
  fpi_ssm_next_state (ssm);
}

static void
scan_run_state (FpiSsm *ssm, FpDevice *dev)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  guint16 len;
  guint8 *payload;

  switch (fpi_ssm_get_cur_state (ssm))
    {
    case SCAN_WAIT_UP:
      if (!self->finger_on)
        {
          fpi_ssm_next_state (ssm);
          break;
        }
      fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_PRESENT,
                                               FP_FINGER_STATUS_NONE);
      payload = fdt_payload (GOODIX55B4_FDT_OP_UP, self->fdt_up, &len);
      goodix_send_mcu_switch_to_fdt_up (dev, payload, len, g_free, scan_up_cb,
                                        ssm);
      arm_up_watchdog (self);
      break;

    case SCAN_REFRESH_SETUP:
      /* fdt_down is the latest untouched reading (open, lift or refresh).
       * A lift forced by the up watchdog may be a finger still resting;
       * without a reference to tell, wait for a real refresh or lift. */
      if (self->setup_stale &&
          !(self->lift_forced && !self->have_baseline_ref) &&
          baseline_accept (self, self->fdt_down, "scan"))
        {
          scan_exchange_begin (dev);
          goodix_tls_read_image (dev, scan_setup_cb, ssm);
        }
      else
        fpi_ssm_next_state (ssm);
      break;

    case SCAN_WAIT_DOWN:
      fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_NEEDED,
                                               FP_FINGER_STATUS_NONE);
      payload = fdt_payload (GOODIX55B4_FDT_OP_DOWN, self->fdt_down, &len);
      goodix_send_mcu_switch_to_fdt_down (dev, payload, len, g_free,
                                          scan_down_cb, ssm);
      break;

    case SCAN_IMAGE:
      if (self->setup_stale)
        {
          /* The finger never left since the open: without a clean setup
           * frame the engine would only reject it (and learn from a bad
           * frame). Ask for a lift; the next scan waits for it (fdt_up was
           * set by this touch) and recaptures the frame. */
          self->finger_on = TRUE;
          fpi_ssm_mark_failed (ssm, fpi_device_retry_new_msg (
                                 FP_DEVICE_RETRY_REMOVE_FINGER,
                                 "Lift the finger and touch the sensor again"));
          break;
        }
      scan_exchange_begin (dev);
      goodix_tls_read_image (dev, scan_image_cb, ssm);
      break;

    case SCAN_PRESSED:
      payload = fdt_payload (GOODIX55B4_FDT_OP_MODE, self->fdt_down, &len);
      scan_exchange_begin (dev);
      goodix_send_mcu_switch_to_fdt_mode (dev, payload, len, g_free,
                                          scan_pressed_cb, ssm);
      break;
    }
}

typedef void (*ScanDoneFunc) (FpDevice *dev, GError *error);

static void
scan_start (FpDevice *dev, FpiSsmCompletedCallback done)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);

  g_assert (self->scan_ssm == NULL);
  self->rearms = 0;
  self->up_forced = FALSE;
  self->bad_images = 0;
  self->scan_ssm = fpi_ssm_new (dev, scan_run_state, SCAN_NUM_STATES);
  fpi_ssm_start (self->scan_ssm, done);
}

/* ------------------------------------------------------------------------ */
/* Capture (diagnostic: setup - frame as an 8-bit image)                    */

static void
capture_done (FpiSsm *ssm, FpDevice *dev, GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);

  self->scan_ssm = NULL;
  if (error)
    {
      fpi_device_capture_complete (dev, NULL, error);
      return;
    }
  fpi_device_capture_complete (dev, frame_to_image (self->setup, self->frame),
                               NULL);
}

static void
dev_capture (FpDevice *dev)
{
  scan_start (dev, capture_done);
}

/* ------------------------------------------------------------------------ */
/* Milan engine: runs in a worker thread on copies of the frames/state.     */

typedef void (*EngineDone) (FpDevice                 *dev,
                            GoodixMilanRuntimeOutput *out,
                            GError                   *error);

typedef struct
{
  GoodixMilanRuntimeInput *input;
  EngineDone               done;
} EngineJob;

static void
engine_job_free (EngineJob *job)
{
  g_clear_pointer (&job->input, goodix_milan_runtime_input_free);
  g_free (job);
}

static gboolean
engine_cancel_check (GoodixMilanRuntimeCheckpoint checkpoint,
                     gsize gallery_position, gpointer user_data)
{
  return g_cancellable_is_cancelled (G_CANCELLABLE (user_data));
}

static void
engine_worker (GTask *task, gpointer source, gpointer task_data,
               GCancellable *cancellable)
{
  EngineJob *job = task_data;
  GoodixMilanRuntimeOutput *out = goodix_milan_runtime_run (job->input);

  if (out)
    g_task_return_pointer (task, out,
                           (GDestroyNotify) goodix_milan_runtime_output_free);
  else
    g_task_return_new_error (task, FP_DEVICE_ERROR, FP_DEVICE_ERROR_GENERAL,
                             "Milan engine returned no result");
}

/* "score" in the engine log is the last gallery entry's; with several
 * prints, list each entry so a no-match can be read from the log. */
static void
log_gallery_scores (const GoodixMilanRuntimeOutput *out)
{
  g_autoptr(GString) line = NULL;

  if (!out->gallery_results || out->gallery_results->len < 2)
    return;
  line = g_string_new ("engine: gallery scores");
  for (guint i = 0; i < out->gallery_results->len; i++)
    {
      const GoodixMilanRuntimeGalleryResult *r =
        g_ptr_array_index (out->gallery_results, i);

      if (r->valid && r->evaluated)
        g_string_append_printf (line, " [%u]=%d", r->gallery_index, r->score);
      else
        g_string_append_printf (line, " [%u]=invalid", r->gallery_index);
    }
  fp_dbg ("%s", line->str);
}

static void
engine_task_done (GObject *source, GAsyncResult *res, gpointer user_data)
{
  FpDevice *dev = FP_DEVICE (source);
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  EngineJob *job = g_task_get_task_data (G_TASK (res));
  EngineDone done = job->done;
  GError *error = NULL;
  GoodixMilanRuntimeOutput *out;

  out = g_task_propagate_pointer (G_TASK (res), &error);
  g_clear_object (&self->engine_task);

  if (out && out->action_epoch == self->epoch)
    {
      gint32 score = out->score;

      /* For a no-match, out->score is the last entry's, not the best. */
      goodix55b4_best_gallery_score (out, &score);
      goodix55b4_state_apply_output (self->engine, out);
      engine_state_save (self);
      fp_dbg ("engine: status %d score %d winner %d quality %d coverage %d%s%s",
              out->status, score,
              out->status == GOODIX_MILAN_RUNTIME_MATCH ? (int) out->winner_index : -1,
              out->quality, out->coverage, out->error ? " error: " : "",
              out->error ? out->error->message : "");
      log_gallery_scores (out);
    }
  done (dev, out, error);
}

/* The runtime copies `gallery`; the caller keeps ownership. */
static void
engine_run (FpDevice *dev, GoodixMilanPreprocessPurpose purpose,
            GPtrArray *gallery, EngineDone done)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  GCancellable *cancellable = fpi_device_get_cancellable (dev);
  EngineJob *job = g_new0 (EngineJob, 1);

  g_assert (self->engine_task == NULL);
  job->done = done;
  job->input = goodix_milan_runtime_input_new (
    ++self->epoch, 1, purpose, &self->engine->state, &self->engine->profile,
    self->setup, self->frame, GOODIX55B4_TCODE, GOODIX55B4_DAC_HIGH,
    GOODIX55B4_DAC_LOW, GOODIX55B4_SENSOR_SUBTYPE,
    gallery ? (GoodixMilanRuntimeGalleryInput **) gallery->pdata : NULL,
    gallery ? gallery->len : 0);
  if (!job->input)
    {
      engine_job_free (job);
      done (dev, NULL, fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL,
                                                 "Cannot build engine input"));
      return;
    }
  if (cancellable)
    goodix_milan_runtime_input_set_cancel_check (job->input, engine_cancel_check,
                                                 g_object_ref (cancellable),
                                                 g_object_unref);
  self->engine_task = g_task_new (dev, cancellable, engine_task_done, NULL);
  g_task_set_check_cancellable (self->engine_task, FALSE);
  g_task_set_task_data (self->engine_task, job, (GDestroyNotify) engine_job_free);
  g_task_run_in_thread (self->engine_task, engine_worker);
}

static GError *
retry_for (const GoodixMilanRuntimeOutput *out)
{
  /* Low coverage means a partial touch; otherwise ask for another press. */
  if (out->coverage < GOODIX_MILAN_ENROLL_MIN_COVERAGE)
    return fpi_device_retry_new (FP_DEVICE_RETRY_CENTER_FINGER);
  return fpi_device_retry_new (FP_DEVICE_RETRY_GENERAL);
}

/* ------------------------------------------------------------------------ */
/* Enroll                                                                   */

static void enroll_scan_done (FpiSsm *ssm, FpDevice *dev, GError *error);

static void
enroll_finish (FpDevice *dev, GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  g_autoptr(GBytes) tpl = NULL;
  GVariant *data;
  FpPrint *print = NULL;

  if (error)
    {
      goodix55b4_enroll_clear (&self->enroll);
      fpi_device_enroll_complete (dev, NULL, error);
      return;
    }

  tpl = goodix55b4_enroll_publish (&self->enroll);
  goodix55b4_enroll_clear (&self->enroll);
  data = tpl ? goodix_milan_print_build_data (tpl, &error) : NULL;
  if (!data)
    {
      fpi_device_enroll_complete (dev, NULL, error ? error :
                                  fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL,
                                                            "Failed to build the Milan template"));
      return;
    }
  fpi_device_get_enroll_data (dev, &print);
  fpi_print_set_type (print, FPI_PRINT_RAW);
  g_object_set (print, "fpi-data", data, NULL);
  g_variant_unref (data); /* build_data returns an owned reference */
  fp_info ("enrolled Milan template (%zu bytes)", g_bytes_get_size (tpl));
  fpi_device_enroll_complete (dev, g_object_ref (print), NULL);
}

static void
enroll_engine_done (FpDevice *dev, GoodixMilanRuntimeOutput *out, GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  guint stages = FP_DEVICE_GET_CLASS (dev)->nr_enroll_stages;
  Goodix55b4EnrollStep step;
  guint done;

  if (error)
    {
      g_clear_pointer (&out, goodix_milan_runtime_output_free);
      enroll_finish (dev, error);
      return;
    }
  if (out->status == GOODIX_MILAN_RUNTIME_CANCELLED)
    {
      goodix_milan_runtime_output_free (out);
      enroll_finish (dev, cancelled_error ());
      return;
    }

  step = goodix55b4_enroll_step (&self->enroll, out);
  done = goodix55b4_enroll_count (&self->enroll);
  if (step == GOODIX55B4_ENROLL_REJECTED)
    {
      fp_dbg ("enroll sample rejected (quality %d, coverage %d)",
              out->quality, out->coverage);
      fpi_device_enroll_progress (dev, done, NULL, retry_for (out));
      goodix_milan_runtime_output_free (out);
      scan_start (dev, enroll_scan_done);
      return;
    }
  goodix_milan_runtime_output_free (out);

  if (step == GOODIX55B4_ENROLL_ACCEPTED)
    {
      fpi_device_enroll_progress (dev, done, NULL, NULL);
      if (done >= stages)
        {
          enroll_finish (dev, NULL);
          return;
        }
    }
  else
    {
      fpi_device_enroll_progress (dev, done, NULL, fpi_device_retry_new (
                                    step == GOODIX55B4_ENROLL_RETRY_CENTER ?
                                    FP_DEVICE_RETRY_CENTER_FINGER :
                                    FP_DEVICE_RETRY_REMOVE_FINGER));
    }
  scan_start (dev, enroll_scan_done);
}

static void
enroll_scan_done (FpiSsm *ssm, FpDevice *dev, GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);

  self->scan_ssm = NULL;
  if (error && error->domain == FP_DEVICE_RETRY)
    {
      /* A retry is a progress report, not the end of the enrollment. */
      fpi_device_enroll_progress (dev, goodix55b4_enroll_count (&self->enroll),
                                  NULL, error);
      scan_start (dev, enroll_scan_done);
      return;
    }
  if (error)
    {
      enroll_finish (dev, error);
      return;
    }
  engine_run (dev, GOODIX_MILAN_PURPOSE_ENROLL, NULL, enroll_engine_done);
}

static void
dev_enroll (FpDevice *dev)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);

  goodix55b4_enroll_start (&self->enroll);
  scan_start (dev, enroll_scan_done);
}

/* ------------------------------------------------------------------------ */
/* Verify / identify                                                        */

static GBytes *
print_template (FpPrint *print)
{
  g_autoptr(GVariant) data = NULL;
  g_autoptr(GError) error = NULL;
  GBytes *tpl = NULL;

  g_object_get (print, "fpi-data", &data, NULL);
  if (!data || !goodix_milan_print_parse_data (data, &tpl, &error))
    {
      fp_warn ("unusable print: %s", error ? error->message : "no data");
      return NULL;
    }
  return tpl;
}

/* Keep the winner template with this probe studied into it, so the print
 * follows the finger over time (e.g. damp skin after washing). Stock
 * fprintd cannot store an updated print, hence the driver-side store.
 * Was written on the main loop (up to ~0.5 MB with fsync) after every
 * match; now queued, and only when the policy keeps a changed template. */
static void
study_store (FpiDeviceGoodix55b4 *self, const GoodixMilanRuntimeOutput *out,
             GPtrArray *keys, GPtrArray *templates)
{
  const char *key;
  GBytes *matched;

  if (out->learning_error)
    fp_dbg ("study: %s", out->learning_error->message);
  if (!self->study_writer || !keys || !templates ||
      out->winner_index >= keys->len || out->winner_index >= templates->len)
    return;
  key = g_ptr_array_index (keys, out->winner_index);
  matched = g_ptr_array_index (templates, out->winner_index);
  if (!key)
    return;
  if (!goodix55b4_study_should_store (self->study_policy, out, matched))
    {
      fp_dbg ("study: action %d, score %d: not kept (%s policy)",
              (int) out->study_action, out->score,
              goodix55b4_study_policy_name (self->study_policy));
      return;
    }
  g_hash_table_insert (self->studied, g_strdup (key),
                       g_bytes_ref (out->final_candidate));
  goodix55b4_writer_queue (self->study_writer, key,
                           g_bytes_ref (out->final_candidate),
                           (GDestroyNotify) g_bytes_unref);
  fp_dbg ("study: action %d, score %d, template now %u features",
          (int) out->study_action, out->score,
          out->final_candidate_info.feature_count);
}

static void
match_engine_done (FpDevice *dev, GoodixMilanRuntimeOutput *out, GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  gboolean identify = fpi_device_get_current_action (dev) ==
                      FPI_DEVICE_ACTION_IDENTIFY;
  g_autoptr(GPtrArray) prints = g_steal_pointer (&self->gallery_prints);
  g_autoptr(GPtrArray) keys = g_steal_pointer (&self->gallery_keys);
  g_autoptr(GPtrArray) templates = g_steal_pointer (&self->gallery_templates);

  if (!error && out->status == GOODIX_MILAN_RUNTIME_CANCELLED)
    error = cancelled_error ();
  else if (!error && out->status == GOODIX_MILAN_RUNTIME_INVALID_DATA)
    error = fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_INVALID, "%s",
                                      out->error ? out->error->message :
                                      "Milan engine rejected the input");
  if (error)
    {
      g_clear_pointer (&out, goodix_milan_runtime_output_free);
      fpi_device_action_error (dev, error);
      return;
    }

  if (out->status == GOODIX_MILAN_RUNTIME_MATCH)
    study_store (self, out, keys, templates);

  if (goodix55b4_quality_retry (self->quality_retry, out->status, out->quality,
                                &self->quality_retries_left))
    {
      fp_info ("no match on a poor image (quality %d < %d), asking for "
               "another touch (%u left this open)", out->quality,
               GOODIX55B4_QUALITY_RETRY_BELOW, self->quality_retries_left);
      out->status = GOODIX_MILAN_RUNTIME_RETRY;
    }

  if (out->status == GOODIX_MILAN_RUNTIME_RETRY)
    {
      if (identify)
        fpi_device_identify_report (dev, NULL, NULL, retry_for (out));
      else
        fpi_device_verify_report (dev, FPI_MATCH_ERROR, NULL, retry_for (out));
    }
  else if (identify)
    {
      FpPrint *match = NULL;

      if (out->status == GOODIX_MILAN_RUNTIME_MATCH &&
          out->winner_index < prints->len)
        match = g_ptr_array_index (prints, out->winner_index);
      fpi_device_identify_report (dev, match, NULL, NULL);
    }
  else
    {
      fpi_device_verify_report (dev, out->status == GOODIX_MILAN_RUNTIME_MATCH ?
                                FPI_MATCH_SUCCESS : FPI_MATCH_FAIL, NULL, NULL);
    }
  goodix_milan_runtime_output_free (out);

  if (identify)
    fpi_device_identify_complete (dev, NULL);
  else
    fpi_device_verify_complete (dev, NULL);
}

static void
match_scan_done (FpiSsm *ssm, FpDevice *dev, GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  g_autoptr(GPtrArray) gallery = NULL;

  self->scan_ssm = NULL;
  if (error)
    {
      g_clear_pointer (&self->gallery_prints, g_ptr_array_unref);
      g_clear_pointer (&self->gallery_keys, g_ptr_array_unref);
      g_clear_pointer (&self->gallery_templates, g_ptr_array_unref);
      if (error->domain != FP_DEVICE_RETRY)
        {
          fpi_device_action_error (dev, error);
          return;
        }
      /* libfprint wants a retry reported as the result, then a clean
       * completion; fprintd then asks for another touch. */
      if (fpi_device_get_current_action (dev) == FPI_DEVICE_ACTION_IDENTIFY)
        {
          fpi_device_identify_report (dev, NULL, NULL, error);
          fpi_device_identify_complete (dev, NULL);
        }
      else
        {
          fpi_device_verify_report (dev, FPI_MATCH_ERROR, NULL, error);
          fpi_device_verify_complete (dev, NULL);
        }
      return;
    }

  gallery = g_ptr_array_new_with_free_func (
    (GDestroyNotify) goodix_milan_runtime_gallery_input_free);
  g_clear_pointer (&self->gallery_keys, g_ptr_array_unref);
  self->gallery_keys = g_ptr_array_new_with_free_func (g_free);
  g_clear_pointer (&self->gallery_templates, g_ptr_array_unref);
  self->gallery_templates = g_ptr_array_new_with_free_func (bytes_unref_nullable);
  for (guint i = 0; i < self->gallery_prints->len; i++)
    {
      g_autoptr(GBytes) tpl = print_template (g_ptr_array_index (self->gallery_prints, i));
      g_autoptr(GBytes) studied = NULL;
      gchar *key = NULL;

      if (tpl && self->study_policy != GOODIX55B4_STUDY_OFF)
        {
          key = goodix55b4_study_key (tpl);
          studied = study_lookup (self, key);
        }
      g_ptr_array_add (self->gallery_keys, key);
      g_ptr_array_add (self->gallery_templates,
                       studied ? g_bytes_ref (studied) :
                       tpl ? g_bytes_ref (tpl) : NULL);

      /* Index i keeps the winner index aligned with gallery_prints; an
       * unusable print simply never matches. */
      if (tpl)
        g_ptr_array_add (gallery, goodix_milan_runtime_gallery_input_new (
                           i, studied ? studied : tpl));
    }
  if (gallery->len == 0)
    {
      g_clear_pointer (&self->gallery_prints, g_ptr_array_unref);
      g_clear_pointer (&self->gallery_keys, g_ptr_array_unref);
      g_clear_pointer (&self->gallery_templates, g_ptr_array_unref);
      if (fpi_device_get_current_action (dev) == FPI_DEVICE_ACTION_IDENTIFY)
        {
          /* Empty gallery (or only foreign prints): nothing can match. */
          fpi_device_identify_report (dev, NULL, NULL, NULL);
          fpi_device_identify_complete (dev, NULL);
        }
      else
        {
          fpi_device_action_error (dev, fpi_device_error_new_msg (
                                     FP_DEVICE_ERROR_DATA_INVALID,
                                     "Not a Milan template"));
        }
      return;
    }
  engine_run (dev, GOODIX_MILAN_PURPOSE_IDENTIFY, gallery, match_engine_done);
}

static void
dev_verify (FpDevice *dev)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  FpPrint *print = NULL;

  fpi_device_get_verify_data (dev, &print);
  g_clear_pointer (&self->gallery_prints, g_ptr_array_unref);
  self->gallery_prints = g_ptr_array_new_with_free_func (g_object_unref);
  g_ptr_array_add (self->gallery_prints, g_object_ref (print));
  scan_start (dev, match_scan_done);
}

static void
dev_identify (FpDevice *dev)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  GPtrArray *prints = NULL;

  fpi_device_get_identify_data (dev, &prints);
  g_clear_pointer (&self->gallery_prints, g_ptr_array_unref);
  self->gallery_prints = g_ptr_array_new_with_free_func (g_object_unref);
  for (guint i = 0; i < prints->len; i++)
    g_ptr_array_add (self->gallery_prints,
                     g_object_ref (g_ptr_array_index (prints, i)));
  /* Scan even with nothing to match: fprintd's duplicate check before an
   * enrollment counts this touch as the first enroll stage. */
  scan_start (dev, match_scan_done);
}

/* ------------------------------------------------------------------------ */
/* Close. From the Windows captures (55b4_init_login, _lock_unlock, ...):   */
/*  - 0x60 "01 00" ends an operation (MCU sleep mode; ACK only). The old    */
/*    goodixtls55x4 driver sent "14 00" (the 0x70 idle payload) instead.    */
/*  - 0x92 "6c" (Realtek, ACK + "01 00") is sent ~4-6 s after the last      */
/*    activity, right before WinUSB selective suspend. After close the      */
/*    device is idle and Linux autosuspends it, so it is sent here.         */

enum close_states {
  CLOSE_SLEEP,
  CLOSE_SLEEP_REALTEK,
  CLOSE_NUM_STATES,
};

static void
close_next (FpDevice *dev, gpointer ssm, GError *error)
{
  if (error)
    {
      /* A late reply to this command must not be taken for the next one's:
       * give it time to arrive (and be discarded) before continuing. */
      fp_warn ("sleep command failed: %s", error->message);
      g_clear_error (&error);
      fpi_ssm_next_state_delayed (ssm, 100);
      return;
    }
  fpi_ssm_next_state (ssm);
}

static void
close_realtek_cb (FpDevice *dev, gboolean success, gpointer ssm, GError *error)
{
  close_next (dev, ssm, error);
}

static void
close_run_state (FpiSsm *ssm, FpDevice *dev)
{
  switch (fpi_ssm_get_cur_state (ssm))
    {
    case CLOSE_SLEEP:
      goodix_abort_command (dev);
      /* the helper's "sleep_time" byte is the first payload byte: 01 00 */
      goodix_send_mcu_switch_to_sleep_mode (dev, 0x01, close_next, ssm);
      break;

    case CLOSE_SLEEP_REALTEK:
      goodix_send_mcu_switch_to_sleep_mode_realtek (dev, 0x6c, close_realtek_cb,
                                                    ssm);
      break;
    }
}

static void
close_complete (FpiSsm *ssm, FpDevice *dev, GError *error)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);
  GError *deinit_error = NULL;

  g_clear_pointer (&self->close_watchdog, g_source_destroy);
  self->close_ssm = NULL;
  if (error)
    fp_warn ("close: %s", error->message);
  g_clear_error (&error);
  /* Waits for a write in progress (milliseconds), so fprintd exiting after
   * close never loses the last state. */
  g_clear_pointer (&self->saver, goodix55b4_state_saver_free);
  g_clear_pointer (&self->up_watchdog, g_source_destroy);
  g_clear_pointer (&self->setup, g_free);
  g_clear_pointer (&self->frame, g_free);
  goodix55b4_enroll_clear (&self->enroll);
  g_clear_pointer (&self->gallery_prints, g_ptr_array_unref);
  g_clear_pointer (&self->gallery_keys, g_ptr_array_unref);
  g_clear_pointer (&self->gallery_templates, g_ptr_array_unref);
  /* Waits for queued studied templates, as for the engine state. */
  g_clear_pointer (&self->study_writer, goodix55b4_writer_free);
  g_clear_pointer (&self->studied, g_hash_table_unref);
  g_clear_pointer (&self->baseline_writer, goodix55b4_writer_free);
  self->setup_stale = FALSE;
  goodix_dev_deinit (dev, &deinit_error);
  fpi_device_close_complete (dev, deinit_error);
}

static void
close_watchdog_cb (FpDevice *dev, gpointer user_data)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);

  self->close_watchdog = NULL;
  /* close_complete() ignores the error and finishes the close anyway. */
  fail_ssm_timed_out (dev, self->close_ssm, "Close");
}

static void
dev_close (FpDevice *dev)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);

  g_clear_pointer (&self->close_watchdog, g_source_destroy);
  self->close_ssm = fpi_ssm_new (dev, close_run_state, CLOSE_NUM_STATES);
  self->close_watchdog = fpi_device_add_timeout (
    dev, CLOSE_TIMEOUT_MS, close_watchdog_cb, NULL, NULL);
  g_source_set_ready_time (self->close_watchdog, g_get_monotonic_time () +
                           (gint64) CLOSE_TIMEOUT_MS * 1000);
  fpi_ssm_start (self->close_ssm, close_complete);
}

/* ------------------------------------------------------------------------ */
/* Cancel                                                                   */

static void
dev_cancel (FpDevice *dev)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (dev);

  /* Drop the pending FDT wait (its reply will be ignored) and fail the scan;
   * the scan's completion reports the cancellation to libfprint. Not called
   * during an image or "pressed" reading (scan_exchange_begin). */
  g_clear_pointer (&self->up_watchdog, g_source_destroy);
  goodix_abort_command (dev);
  if (self->scan_ssm)
    fpi_ssm_mark_failed (self->scan_ssm, cancelled_error ());
}

/* ------------------------------------------------------------------------ */

static void
fpi_device_goodix55b4_init (FpiDeviceGoodix55b4 *self)
{
  self->engine = g_new0 (Goodix55b4EngineState, 1);
  goodix55b4_state_init (self->engine);
}

static void
dev_finalize (GObject *object)
{
  FpiDeviceGoodix55b4 *self = FPI_DEVICE_GOODIX55B4 (object);

  g_clear_pointer (&self->act_watchdog, g_source_destroy);
  g_clear_pointer (&self->close_watchdog, g_source_destroy);
  g_clear_pointer (&self->setup, g_free);
  g_clear_pointer (&self->frame, g_free);
  g_clear_pointer (&self->saver, goodix55b4_state_saver_free);
  g_clear_pointer (&self->engine, g_free);
  goodix55b4_enroll_clear (&self->enroll);
  g_clear_pointer (&self->gallery_prints, g_ptr_array_unref);
  g_clear_pointer (&self->gallery_keys, g_ptr_array_unref);
  g_clear_pointer (&self->gallery_templates, g_ptr_array_unref);
  g_clear_pointer (&self->study_writer, goodix55b4_writer_free);
  g_clear_pointer (&self->studied, g_hash_table_unref);
  g_clear_pointer (&self->baseline_writer, goodix55b4_writer_free);
  G_OBJECT_CLASS (fpi_device_goodix55b4_parent_class)->finalize (object);
}

static void
fpi_device_goodix55b4_class_init (FpiDeviceGoodix55b4Class *klass)
{
  FpiDeviceGoodixTlsClass *gx_class = FPI_DEVICE_GOODIXTLS_CLASS (klass);
  FpDeviceClass *dev_class = FP_DEVICE_CLASS (klass);

  G_OBJECT_CLASS (klass)->finalize = dev_finalize;

  gx_class->interface = GOODIX55B4_INTERFACE;
  gx_class->ep_in = GOODIX55B4_EP_IN;
  gx_class->ep_out = GOODIX55B4_EP_OUT;

  dev_class->id = "goodix55b4";
  dev_class->full_name = "Goodix 55x4 Fingerprint Sensor (Milan)";
  dev_class->type = FP_DEVICE_TYPE_USB;
  dev_class->scan_type = FP_SCAN_TYPE_PRESS;
  dev_class->id_table = id_table;
  dev_class->nr_enroll_stages = 12; /* upstream GOODIX_ENROLL_SAMPLES */
  dev_class->temp_hot_seconds = -1;

  dev_class->open = dev_open;
  dev_class->close = dev_close;
  dev_class->enroll = dev_enroll;
  dev_class->verify = dev_verify;
  dev_class->identify = dev_identify;
  dev_class->capture = dev_capture;
  dev_class->cancel = dev_cancel;

  fpi_device_class_auto_initialize_features (dev_class);
}
