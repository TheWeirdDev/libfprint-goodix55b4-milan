#!/usr/bin/env python3
"""Pair a Goodix 27c6:55b4/5584/55a4 with a random PSK made on this machine.

An alternative to the all-zero PSK: images on the USB bus are then encrypted
with a key only this machine has, and another device cannot pose as the
sensor. The driver reads the key from /etc/goodix55b4/psk.hex.

Without --write this only reads the sensor and says what it would do.

  sudo systemctl stop fprintd
  sudo python3 tools/provision_random_psk.py            # check only
  sudo python3 tools/provision_random_psk.py --write
  sudo systemctl start fprintd

THIS REPLACES THE KEY STORED ON THE SENSOR. A Windows pairing is lost
(refused unless --replace-pairing is given). Enrolled prints are not affected.

The key is saved to <out>.pending before the sensor is touched, and becomes
<out> only after a TLS handshake proved that the sensor uses it. If anything
interrupts that, run the same command again: it picks up the pending key.

To go back to the zero PSK, delete the key file and use
capture_dataset_55b4.py --write-zero-psk.

Requires python-pyusb and python-cryptography.
"""
import argparse
import os
import secrets
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import usb.core  # noqa: E402
from capture_dataset_55b4 import ZERO_PSK_HASH, Device  # noqa: E402
from gx_tls import TlsError  # noqa: E402
from gx_whitebox import PSK_LEN, is_whitebox, wrap  # noqa: E402

CMD_NOP, CMD_FIRMWARE_VERSION, CMD_ACK = 0x00, 0xA8, 0xB0
CMD_PSK_WRITE, CMD_PSK_READ = 0xE0, 0xE4
TLV_PSK_BLOB = 0xBB010002      # host's own sealed copy; readable by anyone
TLV_PSK_WHITEBOX = 0xBB010003  # the PSK for the sensor (gx_whitebox)
TLV_PSK_HASH = 0xBB020007      # what the driver compares

# Goes where Windows keeps its sealed copy of the key. Never put anything
# secret here. Same bytes as the zero-PSK provisioning, known to be accepted.
BLOB_MARKER = b"AAAABBBBCCCCDD"

FIRMWARE_PREFIXES = ("GF3268_RTSEC_APP_", "GF3208_RTSEC_APP_")
TESTED_FIRMWARE = ("GF3268_RTSEC_APP_10041",)
DEFAULT_OUT = "/etc/goodix55b4/psk.hex"


class ProvisionError(RuntimeError):
    pass


# ---------------------------------------------------------------------------
# Sensor

def request(dev, cmd, data):
    """Send cmd, check its ACK and return the reply payload."""
    try:
        ack, rsp = dev.send(cmd, data, 2)
    except usb.core.USBTimeoutError as e:
        raise ProvisionError("the sensor did not complete command 0x%02x" % cmd) from e
    a = dev.payload(ack)
    if ack[4] != CMD_ACK or len(a) < 2 or a[0] != cmd or not a[1] & 1:
        raise ProvisionError("bad ACK for command 0x%02x: %s" % (cmd, a.hex()))
    if len(rsp) < 5 or rsp[4] != cmd:
        raise ProvisionError("unexpected reply to command 0x%02x" % cmd)
    return dev.payload(rsp)


def read_tlv(dev, tlv):
    """One TLV, or None if the sensor refuses to return it."""
    p = request(dev, CMD_PSK_READ, struct.pack("<II", tlv, 0))
    if not p or p[0] != 0:
        return None
    if len(p) < 9:
        raise ProvisionError("short reply reading TLV 0x%08x" % tlv)
    rtlv, length = struct.unpack_from("<II", p, 1)
    if rtlv != tlv or len(p) < 9 + length:
        raise ProvisionError("malformed reply reading TLV 0x%08x" % tlv)
    return p[9:9 + length]


def write_tlv(dev, tlv, data):
    p = request(dev, CMD_PSK_WRITE, struct.pack("<II", tlv, len(data)) + data)
    if p[:1] != b"\0":
        raise ProvisionError("the sensor rejected the write of TLV 0x%08x (status %s)"
                             % (tlv, p[:1].hex() or "missing"))


def read_state(dev):
    """(firmware name, PSK hash)"""
    dev.send(CMD_NOP, b"\0\0\0\0", 1)
    fw = request(dev, CMD_FIRMWARE_VERSION, b"\0\0")
    psk_hash = read_tlv(dev, TLV_PSK_HASH)
    if psk_hash is None or len(psk_hash) != PSK_LEN:
        raise ProvisionError("could not read the sensor's PSK hash")
    return fw.split(b"\0")[0].decode(errors="replace"), psk_hash


# ---------------------------------------------------------------------------
# Key files

def _write_private(path, text):
    """Create path (0600, must not exist) and make it survive a power cut."""
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "w") as f:
        f.write(text)
        f.flush()
        os.fsync(f.fileno())
    _sync_dir(path)


def _sync_dir(path):
    fd = os.open(os.path.dirname(path) or ".", os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def load_pending(path):
    """The key of an interrupted run, or None."""
    try:
        with open(path) as f:
            psk = bytes.fromhex(f.read())
    except FileNotFoundError:
        return None
    except ValueError:
        psk = b""
    if len(psk) != PSK_LEN:
        raise ProvisionError("%s is damaged. If the driver still works, the sensor "
                             "never got that key: delete the file and retry" % path)
    return psk


def create_pending(path):
    psk = secrets.token_bytes(PSK_LEN)
    os.makedirs(os.path.dirname(path) or ".", mode=0o755, exist_ok=True)
    _write_private(path, psk.hex() + "\n")
    return psk


def install_key(out, pending, psk, psk_hash):
    """Publish the key file the driver reads, then drop the pending one."""
    tmp = out + ".tmp"
    if os.path.lexists(tmp):
        os.unlink(tmp)
    _write_private(tmp, "%s\n%s\n" % (psk.hex(), psk_hash.hex()))
    os.replace(tmp, out)
    os.unlink(pending)
    _sync_dir(out)


# ---------------------------------------------------------------------------
# Provisioning

def refusal(firmware, psk_hash, any_firmware, replace_pairing, known_hash=None):
    """Why the sensor should not be written, or None."""
    if not firmware.startswith(FIRMWARE_PREFIXES):
        return "firmware %s is not one the driver supports" % firmware
    if firmware not in TESTED_FIRMWARE and not any_firmware:
        return ("the PSK write is only known to work on %s, not %s; "
                "pass --any-firmware to try anyway" % (", ".join(TESTED_FIRMWARE), firmware))
    if psk_hash not in (ZERO_PSK_HASH, known_hash) and not replace_pairing:
        return ("the sensor holds a key this tool does not know, probably its Windows "
                "pairing (tools/recover_windows_psk.py can keep that one); "
                "pass --replace-pairing to overwrite it")
    return None


def load_key_file(out):
    """(PSK, hash) of an existing key file, or (None, None)."""
    try:
        with open(out) as f:
            psk, psk_hash = f.read().split("\n")[:2]
        return bytes.fromhex(psk), bytes.fromhex(psk_hash)
    except (FileNotFoundError, ValueError):
        return None, None


def proves_key(dev, psk):
    """True if the sensor completes a TLS handshake with psk."""
    try:
        dev.bring_up(psk)
    except TlsError:
        return False
    return True


def report_whitebox(dev, say):
    """Tell whether the sensor hands the key back out (never print it)."""
    try:
        blob = read_tlv(dev, TLV_PSK_WHITEBOX)
    except (ProvisionError, RuntimeError, usb.core.USBError) as e:
        say("could not check whether the key can be read back (%s); "
            "run tools/probe_55x4.py" % e)
        return
    if blob and is_whitebox(blob):
        say("WARNING: this sensor returns its stored key to anyone with USB access, "
            "so the random key adds little protection")
    elif blob:
        say("NOTE: the sensor returns %d bytes of unknown format for the stored key"
            % len(blob))
    else:
        say("the sensor does not return the stored key")


def provision(open_device, out, write=False, force=False, any_firmware=False,
              replace_pairing=False, say=print):
    """Returns True if the sensor and out now hold a proven random key, False
    after a check-only run. open_device() returns a freshly reset Device."""
    pending = out + ".pending"
    psk = load_pending(pending)
    installed, known = load_key_file(out)
    if write and psk is not None and psk == installed:
        os.unlink(pending)  # interrupted right after installing it
        psk = None
    if os.path.exists(out) and not force:
        raise ProvisionError("%s already exists; pass --force to replace that key" % out)

    dev = open_device()
    try:
        firmware, before = read_state(dev)
        say("firmware %s, PSK hash %s%s" % (
            firmware, before.hex(), " (zero PSK)" if before == ZERO_PSK_HASH else ""))

        # An interrupted run may have written the pending key already.
        if psk is not None and before not in (ZERO_PSK_HASH, known):
            if not write:
                say("check only: the sensor may already use the pending key of an "
                    "interrupted run; --write would test that first")
                return False
            if proves_key(dev, psk):
                install_key(out, pending, psk, before)
                say("the sensor already uses the pending key; wrote %s" % out)
                return True
            say("the sensor does not use the pending key")
            dev.close()
            dev = open_device()  # the failed handshake left it mid-session
            firmware, before = read_state(dev)

        why = refusal(firmware, before, any_firmware, replace_pairing, known)
        if why:
            raise ProvisionError(why)
        if not write:
            say("check only: --write would replace the sensor's key with a %s"
                % ("pending key from an interrupted run" if psk else "new random one"))
            return False

        if psk is None:
            psk = create_pending(pending)
        write_tlv(dev, TLV_PSK_BLOB, BLOB_MARKER)
        write_tlv(dev, TLV_PSK_WHITEBOX, wrap(psk))
        after = read_tlv(dev, TLV_PSK_HASH)
        if after is None or len(after) != PSK_LEN or after in (before, ZERO_PSK_HASH):
            raise ProvisionError("the sensor accepted the write but its PSK hash did "
                                 "not change")
        if not proves_key(dev, psk):
            raise ProvisionError("the TLS handshake with the new key failed")
        install_key(out, pending, psk, after)
        say("the sensor uses the new key; wrote %s" % out)
        report_whitebox(dev, say)
        return True
    finally:
        dev.close()


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--write", action="store_true",
                    help="replace the key on the sensor (default: check only)")
    ap.add_argument("--out", default=DEFAULT_OUT,
                    help="key file to write (default %(default)s)")
    ap.add_argument("--force", action="store_true",
                    help="replace an existing key file (to change the key)")
    ap.add_argument("--replace-pairing", action="store_true",
                    help="overwrite an unknown key, such as the Windows pairing")
    ap.add_argument("--any-firmware", action="store_true",
                    help="also try firmware the write was not tested on")
    a = ap.parse_args(argv)
    try:
        with open(os.devnull, "w") as events:
            done = provision(lambda: Device(events), a.out, a.write, a.force,
                             a.any_firmware, a.replace_pairing)
    except (RuntimeError, TlsError, usb.core.USBError, OSError,
            KeyboardInterrupt) as e:
        msg = "error: %s" % (str(e) or type(e).__name__)
        if os.path.exists(a.out + ".pending"):
            msg += ("\n%s.pending holds a key the sensor may already use. Keep it and "
                    "run this command again." % a.out)
        sys.exit(msg)
    if done:
        print("restart fprintd to use the key")


if __name__ == "__main__":
    main()
