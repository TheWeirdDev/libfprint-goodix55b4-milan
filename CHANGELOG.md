# Changelog

Versions are `<libfprint version>.m<n>`; each `v…` tag is built and published
as a GitHub release with its section below as the release notes.

## Unreleased

- `tools/capture_dataset_55b4.py` also works with a sensor that does not use
  the zero PSK: it reads the driver's key file (`--psk-file` names another).

## v1.94.100.m12 - 2026-12-31

- `tools/provision_random_psk.py` pairs the sensor with a random PSK made on
  this machine, as an alternative to the public all-zero one, and writes the
  key file the driver already reads. Tested on one 27c6:55b4 (firmware
  10041). It checks only unless `--write` is given.
- `tools/probe_55x4.py` also checks whether the sensor hands its stored PSK
  back out (it never prints the key).
- A cancel that arrives while an image or finger reading is in flight now
  takes effect after its reply (normally under 50 ms) instead of dropping it.
  The late reply could be taken for the reply to the next command, and a
  skipped image broke the TLS session until the device was reopened.
  Cancelling while waiting for a finger is still immediate.
  `GOODIX55B4_CANCEL_GUARD=0` turns this off.
- The finger reading after an image (0x36) now times out after 1 s like the
  other commands; without a reply the scan used to wait until cancelled.
- Fixed a 16-byte leak each time an image request was dropped before its
  reply (e.g. when opening the device timed out).
- Log messages of the USB layer now carry the `libfprint-goodixtls` domain
  like the rest of the TLS code; they were logged under the general
  `libfprint` domain, so filtering by `libfprint-goodixtls` missed them.

## v1.94.100.m11 - 2026-12-18

- Support for the Goodix 27c6:55a4 (Lenovo ThinkBook 14/15 G2 ITL and
  14/15-IIL), the third 55x4 part: goodix-fp-dump drives it with the same
  code as the 55b4 (same IAP, firmware, config and PSK flags). Tested on one
  ThinkBook 14 G2 ITL (firmware `GF3208/GF3268_RTSEC_APP_10063`, chip
  `0x00220ca1`, Windows PSK): capture, and enroll and verify through
  fprintd, work with the settle wait after our TLS Finished (#17). Without
  that wait this firmware answers the first image request with 0xd0. The
  driver's chip-ID check still refuses any die outside the 55b4's family.
  `integrate.py` now takes the device IDs from one list (`PIDS`), and the
  packaging checks and the capture and PSK-recovery tools include 55a4
  (@adityaseshasai-samineni, #18).
- After the TLS handshake the driver now waits for the sensor (50 ms,
  reading in case it sends an alert) before confirming the session with
  0xd4. Firmware 10063 on the 27c6:55a4 drops the session when 0xd4 follows
  our Finished within about 3 ms, and every image request then fails (#17).
  `GOODIX55B4_TLS_SETTLE_MS` changes the wait; `0` restores the old
  behaviour. Opening the device takes that much longer.
- A rejected touch with a poor image (engine quality below 60) now gets a
  "try again" retry instead of a no-match, for up to two such touches per
  PAM conversation. In use, about 6 in 10 touches below that quality were
  rejected, against 6 in 100 above it, so these rejections were mostly bad
  touches that used up one of PAM's tries. Matches are never changed, and
  the limit of two keeps the number of attempts bounded.
  `GOODIX55B4_QUALITY_RETRY=0` turns this off.
- `GOODIX55B4_TLS_DEBUG` turns on TLS handshake diagnostics for firmware
  that completes the handshake and then asks for a new one (27c6:55a4 on
  firmware 10063, #17): `dump` logs every handshake record decoded and as
  hex, `split` sends one record per USB pack, `no-etm`/`no-ems`/`no-ticket`
  refuse those TLS extensions, and `wait-alert[=ms]` reads what the device
  sends after our Finished before 0xd4. Off by default; nothing changes
  without the variable.
- An unexpected reply (for example an unsolicited 0xd0) is now logged with
  the command that was waited for and the reply's payload.
- `tools/recover_windows_psk.py` works on the read-only mount its own
  instructions use. impacket opens registry hives for writing, so it failed
  with "Read-only file system"; it now parses private copies of the SYSTEM
  and SECURITY hives in a temporary directory that is removed afterwards
  (@adityaseshasai-samineni, #18).
- `tools/probe_55x4.py` reads a sensor's firmware version, IAP version,
  chip ID and PSK state without writing anything, to check a new unit
  before provisioning it (@adityaseshasai-samineni, #18).
- `tests/test_integrate.py` checks what `integrate.py` does to libfprint's
  hwdb and unsupported-device list, and `tests/test_usb_ids.py` checks under
  umockdev, with the sysfs record of a real 55a4, that libfprint binds 55a4,
  55b4 and 5584 to this driver and leaves 27c6:55a2 alone. Both run with
  `scripts/run-tests.sh` (@adityaseshasai-samineni, #18).

## v1.94.100.m10 - 2026-12-11

- A touch where the finger left the sensor before the image was read (a
  brush, or a tap too short for the sensor) now gets a "touch too short"
  retry instead of a no-match. Before, such a touch was matched against a
  near-empty image, rejected, and used up one of PAM's tries.
  `GOODIX55B4_LIFT_CHECK=0` turns this off.
- The README now explains how to set up PAM for login, the lock screen and
  sudo on Arch, Fedora and Debian/Ubuntu (@ziuus, #11).
- An enrolled print whose stored template is corrupt and lists more than
  40 features is now rejected with a warning instead of being matched. Before,
  such a template made the matcher read past the end of an internal table.
  Templates enrolled by the driver never have more than 40 features.
- The debug log now says why a feature of an enrolled print was skipped
  during matching (a feature that does not parse, records that do not
  unpack, live records that do not agree with the template).
- Running out of memory while extracting features from a scan is now an
  error with a warning in the log. Before, it looked like a scan with no
  features and was answered with a retry.
- The debug log now names the step that failed when enrollment, template
  updates after a match, template normalization, image preprocessing or
  feature extraction fail.
- For a rejected touch, the `engine:` debug log line now shows the best
  score over the enrolled fingers. Before, it showed the score of the last
  finger tried.
- A command reply with a bad checksum is now logged as a warning. It is
  still accepted, as before.

## v1.94.100.m9 - 2026-11-28

- Fixed sessions where every fingerprint attempt was rejected (typically on
  the lock screen) while `fprintd-verify` worked right after. If a finger
  was resting on the sensor as the device opened, the sensor counted it as
  "no finger", so the empty-sensor reference image contained the finger and
  all matches of that session failed (engine score -4). The driver now
  compares the open-time reading with the last finger-free reading of the
  unit (`clear-baseline.bin` in the state directory). If a finger is on, the
  open still completes immediately, the reference image is retaken once the
  sensor reads clear, and a touch that comes before that gets a "remove
  finger" retry instead of a rejection. `GOODIX55B4_BASELINE_CHECK=0`
  turns the check off.
- A finger the sensor does report as touching at open no longer makes the
  open wait for the lift. That wait could last up to 5 s, as long as the
  open's own time limit, so a held finger could trigger a USB reset and a
  failed open (and fprintd Claim). The open now completes at once and the
  first scan waits for the lift before taking the reference image.
- Scan retries during enroll, verify and identify are reported as retries
  instead of ending the action.
- With several enrolled prints, the debug log lists each print's score.

## v1.94.100.m8 - 2026-11-23

- Sensors paired by Windows can keep their Windows pairing key instead of
  being reprovisioned with the zero PSK, so the same sensor keeps working in
  both Windows and Linux when dual-booting. `tools/recover_windows_psk.py`
  reads the sealed key from the sensor and unseals it offline from the
  Windows partition (mounted read-only; nothing is written to the sensor or
  to Windows), then writes `/etc/goodix55b4/psk.hex`, which the driver uses
  when present (`GOODIX55B4_PSK_FILE` overrides the path). Opt-in: without
  the file nothing changes, and the zero PSK remains the recommended setup.
  See the README. Thanks @AugusDogus (#7).
- The TLS layer receives the PSK from the driver instead of reading the key
  file itself, and the key-file parser has its own test suite (#8).

## v1.94.100.m7 - 2026-11-16

- Open and close can no longer hang. Each activation attempt is bounded to
  5 s: on expiry the pending command is dropped, the USB device is reset and
  activation retried once; if that also stalls, the open fails with an error
  and the claim is released. Close is bounded to 3 s and always completes.
  Fixes fprintd keeping the device claimed forever (every later unlock
  failing with "Device was already claimed") when the sensor stopped
  answering at open, e.g. after a long suspend.

## v1.94.100.m6 - 2026-11-14

- Sensors whose firmware is named `GF3208_RTSEC_APP_*` (e.g.
  `GF3208_RTSEC_APP_10042`, seen on a Lenovo IdeaPad Flex-15IWL) are no
  longer rejected with "Unsupported firmware". The chip-ID check still
  guards the die. Thanks to @kwollaston (#6).
- README: documents the GF3208 firmware name and the report that the
  zero-PSK write was accepted on 10042 (single report, untested here).
- Internal: the firmware-name check is a separate function with unit tests.

## v1.94.100.m5 - 2026-11-03

- New package for Fedora 45.
- Fedora: the package no longer pulls in ~25 development packages
  (`glib2-devel`, `python3`, ...). The headers and `libfprint-2.pc` moved to
  a separate `libfprint-goodix55b4-devel` package, as in Fedora's own
  libfprint. It is not attached to the release; `packaging/fedora/build-rpm.sh`
  builds it for those who build software against libfprint.
- Internal: the protocol command wrappers share one helper (in the new
  `goodix_cmd.c`) and are covered by unit tests that pin every command's
  bytes; a protocol length field of 0 is rejected explicitly. The commands
  sent to the sensor are unchanged.
- Fixed the unused preset-PSK write (0xe0) encoder, which sent 4
  uninitialized bytes and dropped the end of the data.

## v1.94.100.m4 - 2026-10-27

- Package builds no longer fail at random: libfprint's `egis_etu905` test (a
  different driver's replay test, flaky on CI runners) is no longer run
  while building the packages. The driver itself is unchanged.

## v1.94.100.m3 - 2026-10-26

Reliability and security fixes from a full review of the driver. Prints,
engine state and learned templates from earlier versions keep working.

- fprintd no longer hangs if the TLS handshake with the sensor stalls or
  fails: TLS now runs without a helper thread or blocking reads, a failed
  handshake is reported as an error, and closing the device during one is
  safe.
- Malformed data from the sensor is rejected instead of being read past its
  end, and corrupted USB packets and images are detected by their checksums
  (images are read again, up to 3 times).
- No more 100% CPU loop when the sensor disappears (e.g. unplugged or on
  resume): the driver stops and reports an error.
- Operations that previously could wait forever (a busy device, an
  unanswered finger-up detection) now end with an error.
- Matching is smoother: the engine state and learned templates (up to
  ~0.5 MB) are saved in the background and only when they changed, instead
  of on fprintd's main thread after every match.
- New `GOODIX55B4_STUDY_POLICY`: `native` (default, unchanged behaviour),
  `bounded` (learns only from confident matches and never replaces the
  enrolled features) or `off`. See the README for how to set it.
- New troubleshooting switches `GOODIX55B4_LAX_CHECKSUM=1` and
  `GOODIX55B4_TLS_CIPHERS`; TLS now offers only the suite the sensor uses.
- Unit tests (with sanitizers) run on every push and before every release.

## v1.94.100.m2 - 2026-10-26

- Packages for Debian 12 and 13, Ubuntu 24.04 and 26.04, and Fedora 43 and
  44, attached to each GitHub release next to the Arch package. Built by
  `packaging/debian/build-deb.sh` and `packaging/fedora/build-rpm.sh`
  (spec in `packaging/fedora/`); like the Arch package they replace the
  distribution's libfprint.
- The release workflow builds all packages in parallel. A manual run with
  an empty tag builds the branch without publishing.
- All packages, Arch included, are now built like the distributions' own
  libfprint: with `-Ddrivers=all` (adds the virtual drivers that fprintd's
  tests use) and with upstream's test suite run during the build.

## v1.94.100.m1 - 2026-10-26

- Rebased on upstream libfprint 1.94.100 (was 1.94.10). The driver itself is
  unchanged; `integrate.py` now also handles 1.94.100's new driver table in
  `meson.build`. Prints enrolled with earlier versions keep working.

## v1.94.10.m5 - 2026-10-26

- Support for the Goodix 27c6:5584 sensor: the same Milan die and protocol as
  the 55b4, so it only needed a USB ID. `integrate.py` adds both IDs to the
  autosuspend hwdb and drops them from libfprint's unsupported list, and
  `tools/capture_dataset_55b4.py` finds either sensor. The device is now named
  "Goodix 55x4 Fingerprint Sensor (Milan)". Thanks to @V-Conet (#2).
- CI: a GitHub Actions workflow builds the Arch package for every release tag
  and attaches it, with `SHA256SUMS`, to the GitHub release, using this
  changelog for the release notes.

## v1.94.10.m4 - 2026-10-26

- The USB device is no longer reset on every open. A normal open just claims
  the interface; only when activation times out (an MCU left stuck by an open
  cut short by suspend) is the device reset and activation retried once.
  Opens are faster, which avoids a race with the GNOME lock screen restarting
  verification ("Device was already claimed") after resume.
- The reset and its outcome are logged as warnings, so they show up in
  `journalctl -u fprintd`: `activation failed: …; resetting the USB device and
  retrying`, then `activation succeeded after USB reset` or `USB reset failed`.
- Fixed a cancelled read transfer being able to start a second read loop when
  the device is re-initialized.

## v1.94.10.m3 - 2026-10-24

- Reset the USB device on open, to recover an MCU that NAKs every transfer
  after an open was interrupted by system suspend ("transfer timed out").
- README: guide for flashing firmware 10041.
- PKGBUILD: `url` points at this repository, `replaces` dropped, added the
  `glib2-devel` makedepend.

## v1.94.10.m2 - 2026-10-22

- Adaptive learning: after each successful match the matched template is
  updated with the new touch (Milan study), as the Windows driver does.

## v1.94.10.m1 - 2026-10-21

- Initial release: libfprint 1.94.10 with the goodix55b4 driver for the
  Goodix 27c6:55b4 sensor, using Goodix's Milan matcher ported to native C.
