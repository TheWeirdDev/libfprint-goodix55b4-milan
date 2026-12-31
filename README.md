# libfprint-goodix55b4-milan

Fingerprint driver for the **Goodix 27c6:55b4**, **27c6:5584** and
**27c6:55a4** sensors (108×88) for libfprint, with Goodix's Milan matcher ported to native C (no
Windows DLL). In testing, identification succeeds on the first
attempt 95% of the time, against 71% for the SIGFM matcher, with no false
accepts on the test set.


The USB/TLS protocol layer is based on the goodixtls55x4 driver. The image
preprocessing and matching code in `driver/goodix55b4/milan/` comes from the
Milan port in the goodix53x5 (goodix-fp-linux-dev)
libfprint work (commit in `driver/goodix55b4/milan/UPSTREAM_COMMIT`). The
55b4 uses the same die as the Dell 53x5. All code is LGPL-2.1-or-later.

## Install (Arch Linux)

The package is a drop-in replacement for `libfprint`. It builds upstream
libfprint 1.94.100 with every normal driver plus this one. It is on the AUR as
[`libfprint-goodix55b4`](https://aur.archlinux.org/packages/libfprint-goodix55b4):

    yay -S libfprint-goodix55b4      # or paru, or any AUR helper
    sudo systemctl restart fprintd
    fprintd-enroll

To build it from this repo instead:

    git clone https://github.com/TheWeirdDev/libfprint-goodix55b4-milan.git
    cd libfprint-goodix55b4-milan/packaging/arch
    makepkg -si

Each GitHub release also has the prebuilt package
(`libfprint-goodix55b4-<version>-1-x86_64.pkg.tar.zst`) for
`sudo pacman -U`, but the AUR package is the one that updates with your
system.

## Install (Debian, Ubuntu, Fedora)

Ready-made packages are attached to every
[GitHub release](https://github.com/TheWeirdDev/libfprint-goodix55b4-milan/releases/latest).
Like the Arch package, each one replaces the distribution's libfprint
(`libfprint-2-2`, `libfprint-2-dev`, `gir1.2-fprint-2.0` on Debian/Ubuntu;
`libfprint` on Fedora). fprintd keeps working.

**1. Find the file for your release.** A package only works on the release
it was built for, so pick the matching one (x86_64 only):

| Distribution | File name ends with |
|---|---|
| Debian 12 (bookworm) | `_debian12_amd64.deb` |
| Debian 13 (trixie) | `_debian13_amd64.deb` |
| Ubuntu 24.04 LTS | `_ubuntu24.04_amd64.deb` |
| Ubuntu 26.04 LTS | `_ubuntu26.04_amd64.deb` |
| Fedora 43 | `.fc43.x86_64.rpm` |
| Fedora 44 | `.fc44.x86_64.rpm` |
| Fedora 45 | `.fc45.x86_64.rpm` |

Other releases (e.g. Ubuntu 22.04, Linux Mint, Pop!_OS) are not built; on a
derivative, use the file of the release it is based on at your own risk,
or build the package yourself (below).

**2. Download it**, either from the
[latest release page](https://github.com/TheWeirdDev/libfprint-goodix55b4-milan/releases/latest)
in a browser (under "Assets", together with `SHA256SUMS`), or in a
terminal. These commands (bash) detect your release and fetch the matching
file of the latest release. They need `curl` (`sudo apt install curl` on
Debian/Ubuntu if it is missing):

    mkdir -p ~/goodix55b4 && cd ~/goodix55b4
    . /etc/os-release
    case $ID in fedora) suffix=".fc${VERSION_ID}.x86_64.rpm" ;;
                *)      suffix="_${ID}${VERSION_ID}_amd64.deb" ;; esac
    base=https://github.com/TheWeirdDev/libfprint-goodix55b4-milan/releases/latest/download
    curl -fLO "$base/SHA256SUMS"
    file=$(grep -o "libfprint-goodix55b4[-_][0-9][^ ]*$suffix" SHA256SUMS) &&
        curl -fLO "$base/$file" && echo "downloaded $file"

If it prints nothing after `SHA256SUMS`, there is no package for your
release.

**3. Check the download** (prints `OK` for the file you have):

    sha256sum --ignore-missing -c SHA256SUMS

**4. Install it** from the download folder (the `./` matters):

    # Debian/Ubuntu
    sudo apt install ./libfprint-goodix55b4_*.deb
    # Fedora
    sudo dnf install --allowerasing ./libfprint-goodix55b4-[0-9]*.rpm

apt lists `libfprint-2-2` under "will be REMOVED" and dnf replaces
`libfprint`; that is expected. Then provision the sensor if needed (see
[Sensor provisioning](#sensor-provisioning-one-time)) and enroll:

    sudo systemctl restart fprintd
    fprintd-enroll

To update, repeat steps 2–4 with a newer release. The packages do not
update themselves through apt or dnf.

On Ubuntu this also replaces Ubuntu's TOD-enabled libfprint, so
proprietary `libfprint-2-tod1-*` drivers for other sensors stop working.

To go back to the distribution's library, reinstall it (`sudo apt install
libfprint-2-2`, or `sudo dnf swap libfprint-goodix55b4 libfprint`).

To build a package yourself, run the script on the release you build for
(it reads the versions from `packaging/arch/PKGBUILD`):

    # Debian/Ubuntu
    sudo apt install --no-install-recommends $(grep -v '^#' packaging/debian/build-deps)
    packaging/debian/build-deb.sh          # .deb in .build/deb
    # Fedora
    sudo dnf install rpm-build git 'dnf-command(builddep)'
    sudo dnf builddep packaging/fedora/libfprint-goodix55b4.spec
    packaging/fedora/build-rpm.sh          # .rpm in .build/rpm

On Fedora this also builds `libfprint-goodix55b4-devel` (headers and
`libfprint-2.pc`, replacing `libfprint-devel`). It is not attached to the
releases; install it only to build software against libfprint, as it pulls
in `glib2-devel` and its dependencies.

## Notes for all packages

The package also installs the libfprint examples as
`goodix55b4-{img-capture,enroll,verify,identify,manage-prints}`. Stop fprintd
before using them; they need root for USB access.

Prints from other 55b4 drivers are not compatible. Delete them and re-enroll.

## Sensor provisioning (one time)

The driver talks to the sensor with the all-zero pre-shared key (PSK) and
refuses to start otherwise. Sensors that were last used with the Windows
driver hold a sealed random PSK. Writing the zero PSK needs firmware that
allows PSK rewrite (`GF3268_RTSEC_APP_10041`). Some units name their firmware
`GF3208_RTSEC_APP_*` instead (same chip, e.g. `GF3208_RTSEC_APP_10042`); the
driver accepts both names. One user reported that the zero-PSK write was also
accepted on 10042; this is a single report, not a tested guarantee. On
`GF3268_RTSEC_APP_10037` the write timed out and left the sensor unchanged
(one report, #20); [flashing 10041](#flashing-firmware-10041) worked there. **This overwrites the
sensor's existing PSK, so Windows will no longer pair with it.**

    sudo systemctl stop fprintd
    sudo python3 tools/capture_dataset_55b4.py /tmp/out --finger test --touches 1 --write-zero-psk

(It finds `27c6:55b4`, `27c6:5584` or `27c6:55a4`.)

**27c6:55a4** (Lenovo ThinkBook 14/15 G2 ITL, 14/15-IIL) is the same 55x4
part as far as goodix-fp-dump knows (same IAP, firmware, config and PSK
flags), and one ThinkBook 14 G2 ITL reads the 55b4's chip ID
(`0x00220ca1`). On that unit (firmware `..._10063`, Windows PSK) capture,
enroll and verify work. That firmware needs a short wait after the TLS
handshake before the session is confirmed; the driver waits 50 ms by
default (`GOODIX55B4_TLS_SETTLE_MS`, #17), and with no wait the image
request fails with 0xd0. The driver checks the chip ID and refuses a die
other than the 55b4's, so a mismatch fails with "Unsupported sensor chip"
rather than misbehaving.
Before writing anything, read the sensor with `tools/probe_55x4.py`
(read-only) and report its output.

Requires `python-pyusb` and `python-cryptography`. The script is the same
tool used to record the evaluation dataset.

### Alternative: a random PSK made on this machine

The zero PSK is public, so anyone who can record the USB traffic can decrypt
the fingerprint images, and any device can pose as the sensor.
`provision_random_psk.py` gives the sensor a random key instead, and writes
it to `/etc/goodix55b4/psk.hex` for the driver:

    sudo systemctl stop fprintd
    sudo python3 tools/provision_random_psk.py           # check only, writes nothing
    sudo python3 tools/provision_random_psk.py --write
    sudo systemctl start fprintd

> [!WARNING]
> This is new: tested on one 27c6:55b4 so far (write, then verify through
> fprintd). Like the zero-PSK write, it **overwrites the key on the sensor, so a
> Windows pairing is lost** (it refuses to do that without
> `--replace-pairing`). It needs firmware `GF3268_RTSEC_APP_10041`;
> `--any-firmware` tries others.

If it is interrupted, run it again: the key is saved to `psk.hex.pending`
before the sensor is written, and becomes `psk.hex` once a TLS handshake
proved that the sensor uses it. If you lose the key file, provision again;
enrolled prints do not depend on the key. To go back to the zero PSK, delete
the key file and run the `--write-zero-psk` command above.

What it does not protect against: root on this machine can read the key
file, and someone recording the USB traffic *during provisioning* gets the
key, because the sensor only accepts it in an obfuscated form that anyone can
open. A 55b4 on firmware 10041 refuses to hand its stored key back out;
`tools/probe_55x4.py` (read-only) checks that on yours.

### Alternative: keep the Windows PSK (no reprovisioning)

Instead of writing the zero PSK, the driver can use the random PSK the
Windows driver already paired the sensor with. Nothing on the sensor
changes, so it keeps working in both Windows and Linux (handy when
dual-booting). This is opt-in; without a key file the driver uses the zero
PSK exactly as above.

Windows stores its PSK on the sensor, sealed with DPAPI. `recover_windows_psk.py`
reads it from the sensor and unseals it offline from the files of the Windows
installation that paired the sensor, then writes `/etc/goodix55b4/psk.hex`.
Windows does not have to run, and nothing is written to the sensor or to
Windows:

    sudo systemctl stop fprintd
    sudo mount -o ro /dev/nvme0n1p3 /mnt/win   # your Windows partition
    sudo python3 tools/recover_windows_psk.py --windows /mnt/win
    sudo umount /mnt/win
    sudo systemctl start fprintd

Requires `python-pyusb` and impacket (Arch: `impacket`, Debian/Fedora:
`python3-impacket`). A BitLocker-encrypted Windows partition has to be
unlocked first (for example with `dislocker` and the recovery key).

The key file is two lines of hex: the 32-byte PSK, then its PMK hash (TLV
`0xbb020007`). `GOODIX55B4_PSK_FILE` points the driver at another path. A
missing or malformed file falls back to the zero PSK.

> [!NOTE]
> The recommended path remains the zero PSK above. If you dual-boot, Windows
> may re-pair the sensor and change its PSK; run the script again if that
> happens.

### Flashing firmware 10041

The command above only works if the sensor already runs
`GF3268_RTSEC_APP_10041`. For a sensor with other firmware, or if you are not
sure, use `run_55b4.py` from
[goodix-fp-dump](https://github.com/mpi3d/goodix-fp-dump). It flashes 10041
when needed and writes the zero PSK. On a sensor that already runs 10041 it
only writes the PSK. Adapted from
[d-k-bo's guide](https://gist.github.com/d-k-bo/15e53eab53e2845e97746f5f8661b224).

> [!WARNING]
> Flashing can break the sensor. Everything here is at your own risk. Read
> the script before running it.
>
> - Run it by hand, once. Never run it at startup or on a schedule: flashing
>   the sensor too often breaks it.
> - If you dual-boot, disable the Windows fingerprint driver completely.
>   Otherwise Windows reflashes the sensor and pairs it with a new PSK.

    sudo pacman -S --needed git python openssl
    git clone --recurse-submodules https://github.com/mpi3d/goodix-fp-dump.git
    git -C goodix-fp-dump checkout cc43bb3b3154a0bccc0412ae024013c7e1923139
    python -m venv goodix-fp-dump/.venv
    goodix-fp-dump/.venv/bin/pip install -r goodix-fp-dump/requirements.txt
    sudo systemctl stop fprintd
    cd goodix-fp-dump
    sudo .venv/bin/python run_55b4.py

The tested commit is pinned above. The venv is needed because some of the
tool's dependencies (`python-periphery`, `spidev`) are not in the Arch repos.
The script runs `openssl s_server` for the TLS session it uses to read
the image. The script prints a warning and
asks you to type a number to continue. It then prints the firmware and PSK
status, flashes if needed, and waits for a finger. It saves the image as
`fingerprint.pgm`, which should look like a fingerprint. Then restart fprintd
(`sudo systemctl start fprintd`) and enroll.

## Fingerprint for login, lock screen and sudo (PAM)

Enrolling a finger only makes it available to `fprintd`. To use it for login,
the lock screen and `sudo`, PAM has to try it first. `pam_fprintd.so` makes the
fingerprint optional: a match authenticates immediately, and a failed or
missing finger falls through to the password.

**GNOME / GDM note:** GDM and the `gnome-shell` lock screen use the separate
`gdm-fingerprint` PAM service and work out of the box without any PAM edits.
Adding `pam_fprintd.so` to `system-auth` on GNOME can cause duplicate or stalled
prompts. The `system-auth` / per-service edits below are for SDDM, LightDM,
`sudo`, and lockers that authenticate through `login`/`system-auth`.

### Fedora

`/etc/pam.d/system-auth` is managed by `authselect` (hand edits are overwritten
when a profile is applied and flagged by `authselect check`). Enable fingerprint
support through `authselect` instead. The PAM module is packaged separately:

    sudo dnf install fprintd-pam
    sudo authselect enable-feature with-fingerprint

### Debian and Ubuntu

`/etc/pam.d/common-auth` is managed by `pam-auth-update`, and `libpam-fprintd`
already ships a profile for it (hand edits break later `pam-auth-update` runs).
Install it if missing and enable it with:

    sudo apt install libpam-fprintd
    sudo pam-auth-update --enable fprintd

On GNOME with GDM this is only needed for `sudo` and other services that use
`common-auth` (see the GNOME / GDM note above). If it causes duplicate or
stalled prompts, undo it with `sudo pam-auth-update --disable fprintd`.

### Arch Linux

Two approaches work on Arch:

- **Per-service (recommended by the Arch Wiki):** add `pam_fprintd.so` at the
  top of specific service files such as `/etc/pam.d/sudo`,
  `/etc/pam.d/system-local-login`, or your display manager's PAM file:

      auth       sufficient                  pam_fprintd.so max-tries=2 timeout=15

  This is easy to scope and revert, and avoids bypassing `pam_faillock.so authsucc`
  when a fingerprint matches.

- **Shared (`/etc/pam.d/system-auth`):** included by `login`, `sudo`, and
  SDDM/LightDM. Add the line right after `pam_faillock.so preauth`:

      auth       required                    pam_faillock.so      preauth
      auth       sufficient                  pam_fprintd.so max-tries=2 timeout=15
      -auth      [success=2 default=ignore]  pam_systemd_home.so
      ...

  Placing it right after `preauth` is important: if it were placed between
  `pam_systemd_home.so` and `pam_unix.so`, the `success=2` jump would skip
  `pam_unix.so` and land on `pam_faillock.so authfail`. Without a faillock
  line, put it before `pam_systemd_home.so` (or before `pam_unix.so` if that
  line is absent). Note that because `sufficient` returns
  before `pam_faillock.so authsucc` runs, a fingerprint match will not reset
  earlier failed password attempt counters.

`max-tries=2` and `timeout=15` keep the fallback wait short: after two
unreadable touches or 15 seconds, the password prompt takes over. Tuning
`timeout` is especially useful on SDDM, where the password input field blocks
until `fprintd` times out. Raise `timeout` if the sensor is slow to reach.

Back up any file you edit by hand first, and verify with `sudo -k && sudo true`
in a separate terminal before logging out. To revert a manual edit, remove the
`pam_fprintd.so` line and restore the backup if needed.

## Build and test without installing

    scripts/build-local.sh

Builds a libfprint with only this driver in `.build/libfprint` and prints the
paths of the example programs.

    scripts/run-tests.sh                              # unit tests, ASan + UBSan
    GOODIX55B4_DATASET=~/55b4-set scripts/run-tests.sh  # + tests on real frames
    scripts/run-tsan.sh                               # threaded code, TSan

The `goodix55b4-sim` suite runs the whole driver, from open to close, against
a simulated sensor (`tests/goodix55b4-sim.c`): USB framing, TLS, finger
detection, enrolling and identifying generated fingerprints, and faults such
as a missing reply or a sensor restart. It needs no hardware.

The real-frame tests replay captures made with `tools/capture_dataset_55b4.py`
(enroll, verify, identify, impostors, study policies). Fingerprints are
personal data: keep the dataset outside the repository.

## Layout

- `driver/goodix55b4/`: the libfprint driver (`goodix55b4.c`, USB/TLS in
  `goodix*.c`, per-unit config from OTP in `goodix55b4-calib.c`, matcher in `milan/`)
- `scripts/integrate.py`: adds the driver to a libfprint source tree
- `packaging/arch/PKGBUILD`: Arch package
- `tools/`: provisioning and capture tool
- `docs/FDT-55b4.md`: notes on finger detection

## State

The matcher keeps preprocessing state between scans. It is stored in
`/var/lib/fprint/goodix55b4/engine-state.bin` (override with
`GOODIX55B4_STATE_DIR`). Deleting it hurts match rates until it is rebuilt.


After each successful match the engine updates the matched template with the
new touch (adaptive learning, as on Windows), so a print follows the finger
over time, e.g. damp skin after washing. fprintd cannot store updated prints,
so the driver keeps them in `/var/lib/fprint/goodix55b4/studied/`, one file per
enrolled print, and matches against them instead of the enrolled template.
Re-enrolling a finger starts from scratch. Deleting the directory goes back to
the enrolled templates; `GOODIX55B4_NO_STUDY=1` turns learning off. Offline on
the 3-finger set this raised single-attempt identify from 95% to 97% (12-touch
enrolment) and from 78% to 88% (6 touches), with no false accepts.

Learned templates are written in the background, and only when they changed.

The driver also keeps the sensor's last finger-free reading in
`/var/lib/fprint/goodix55b4/clear-baseline.bin`. When the device opens, it
takes a reference picture of the empty sensor, and every touch is compared
against it. If a finger is already resting on the sensor at that moment (for
example, you touched it to wake the lock screen), the sensor's own touch
detection can miss it, and every attempt of that session would be rejected.
Comparing with the stored reading catches that case: the driver retakes the
reference picture once you lift your finger, and asks you to lift and touch
again if needed. Deleting the file is harmless; it is relearned at the next
open with a clear sensor.

`GOODIX55B4_STUDY_POLICY` chooses what is learned:

- `native` (default): as the Windows driver. Each match adds the touch to the
  template until it holds 40 features, then replaces the feature it improves
  on most, which can be one of the enrolled ones. Adapts indefinitely.
- `bounded`: learns only from confident matches (score 30 or more) and only
  by adding features. Enrolled features are never replaced and the template
  stops changing once full (after about 28 confident matches). This bounds
  what a wrong-finger accept could ever add, but stops adapting once full.
- `off`: matches the enrolled templates only (same as `GOODIX55B4_NO_STUDY=1`).

fprintd does not see your shell's environment; set it with
`sudo systemctl edit fprintd`:

    [Service]
    Environment=GOODIX55B4_STUDY_POLICY=bounded

Switching policy keeps the learned templates; delete
`/var/lib/fprint/goodix55b4/studied/` to start the new policy from the enrolled
prints.

## Troubleshooting switches

Set like `GOODIX55B4_STUDY_POLICY` above (for fprintd, with
`sudo systemctl edit fprintd`). All are logged as warnings when active.

- `GOODIX55B4_BASELINE_CHECK=0`: turn off the finger-on-at-open check above
  and rely on the sensor's touch flags alone, as before v1.94.100.m9.
- `GOODIX55B4_LIFT_CHECK=0`: match images even when the finger had already
  left the sensor as the image was read. By default such a touch gets a
  "touch too short" retry, which does not use up one of PAM's tries.
- `GOODIX55B4_QUALITY_RETRY=0`: report a no-match on a poor image (engine
  quality below 60) as a no-match. By default the first two of these per
  fprintd claim are retries, which do not use up one of PAM's tries.
- `GOODIX55B4_CANCEL_GUARD=0`: let a cancel interrupt an image or finger
  reading that is in flight. By default the driver first waits for the reply
  (normally under 50 ms, at most 1 s), so that it is not taken for the reply
  to the next command. Cancelling while waiting for a finger is immediate
  either way.
- `GOODIX55B4_LAX_CHECKSUM=1`: accept USB packs with a bad header checksum and
  images whose CRC does not match. By default such data is dropped (packs) or
  read again (images, up to 3 times), as all known firmware sets both.
- `GOODIX55B4_TLS_CIPHERS=<OpenSSL cipher string>`: the TLS suites offered to
  the sensor. The default is the one the 55b4/5584 firmware uses,
  `PSK-AES128-CBC-SHA256`; if a firmware fails the handshake with
  "no shared cipher", try `PSK`.
- `GOODIX55B4_TLS_SETTLE_MS=<0..5000>`: how long the driver reads from the
  sensor after its TLS Finished before confirming the session with 0xd4
  (default 50). Firmware 10063 (27c6:55a4) drops the session when 0xd4
  comes within about 3 ms (#17). `0` sends 0xd4 at once, as before this setting
  existed. `GOODIX55B4_TLS_DEBUG=wait-alert=<ms>` takes precedence.
- `GOODIX55B4_TLS_DEBUG=<switch>,<switch>,...`: TLS handshake diagnostics
  for firmware whose handshake does not behave like the 55b4's (#17). Off by
  default; an unknown switch turns the whole variable off with a warning.
  - `dump`: log every handshake record in both directions, decoded
    (ClientHello/ServerHello cipher suites, session ID and extensions;
    alerts) and as hex. The PSK is never sent, so the log holds no secret.
  - `split`: send each record of our flights in its own USB pack
    (ServerHello and ServerHelloDone, then ChangeCipherSpec and Finished)
    instead of one pack per flight.
  - `no-etm`, `no-ems`, `no-ticket`: refuse encrypt-then-MAC, the extended
    master secret and session tickets if the firmware offers them.
  - `wait-alert` or `wait-alert=<ms>` (1–5000, default 300): after our
    Finished, wait for a TLS record from the device before sending 0xd4.
    Nothing arriving is the normal case; an alert there means the firmware
    rejected our Finished, and activation fails with its reason.

  Example: `GOODIX55B4_TLS_DEBUG=dump,wait-alert G_MESSAGES_DEBUG=all
  img-capture`.
