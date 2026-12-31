#!/usr/bin/env python3
"""Read-only check of a Goodix 55x4 sensor (27c6:55b4, 27c6:5584, 27c6:55a4).

Reports what the driver checks at activation, without writing anything to the
sensor: firmware name, IAP (bootloader) version, PSK state, chip ID and OTP.
Also checks whether the sensor hands its stored PSK back out (the key itself
is never printed).
Run it on a new unit (for example a first 55a4) before provisioning, and
include its output in a bug report.

  sudo systemctl stop fprintd
  sudo python3 tools/probe_55x4.py            # human-readable report
  sudo python3 tools/probe_55x4.py --json     # machine-readable
  sudo python3 tools/probe_55x4.py --no-reset # skip chip ID (see below)
  sudo systemctl start fprintd

Only the commands in READ_ONLY_COMMANDS are ever sent; Probe.send() refuses
anything else, so the tool cannot write a PSK, firmware, config or sensor
register. The one command with an effect is the sensor reset (0xa2, sensor
only, as the driver sends on every activation): the chip-ID register reads
back only after it. It changes no stored state. --no-reset skips it and the
chip ID.

Requires python-pyusb (Debian/Ubuntu: python3-usb).
"""
import argparse
import json
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gx_whitebox import is_whitebox  # noqa: E402

VID = 0x27C6
PIDS = (0x55B4, 0x5584, 0x55A4)

CMD_NOP = 0x00
CMD_READ_SENSOR_REGISTER = 0x82
CMD_RESET = 0xA2
CMD_READ_OTP = 0xA6
CMD_FIRMWARE_VERSION = 0xA8
CMD_ACK = 0xB0
CMD_PRESET_PSK_READ = 0xE4
CMD_GET_IAP_VERSION = 0xF6

# Everything this tool may send. Nothing that writes (0xe0 PSK write, 0xf0
# firmware write, 0xa4 erase, 0x90 config upload, 0x80 register write, ...)
# is in here, and Probe.send() enforces it.
READ_ONLY_COMMANDS = frozenset({
    CMD_NOP, CMD_READ_SENSOR_REGISTER, CMD_RESET, CMD_READ_OTP,
    CMD_FIRMWARE_VERSION, CMD_PRESET_PSK_READ, CMD_GET_IAP_VERSION,
})

FLAGS_MESSAGE_PROTOCOL = 0xA0

# PSK TLVs (as in tools/recover_windows_psk.py)
TLV_PSK_HASH = 0xBB020007   # PMK hash of the PSK; the driver compares it
TLV_PSK_BLOB = 0xBB010002   # PSK sealed by the Windows driver (DPAPI)
TLV_PSK_WHITEBOX = 0xBB010003   # the PSK as written; see gx_whitebox
ZERO_PSK_HASH = bytes.fromhex(
    "81b8ff490612022a121a9449ee3aad2792f32b9f3141182cd01019945ee50361")

# What the driver accepts (driver/goodix55b4/goodix55b4.h)
FIRMWARE_PREFIXES = ("GF3268_RTSEC_APP_", "GF3208_RTSEC_APP_")
CHIP_FAMILY_MASK = 0xFFFFFF00
CHIP_FAMILY = 0x00220C00
RESET_NUMBER = 1024
EXPECTED_IAP = "MILAN_RTSEC_IAP_10027"


class ProtocolError(RuntimeError):
    pass


class RefusedCommand(RuntimeError):
    pass


# ---------------------------------------------------------------------------
# Framing (driver/goodix55b4/goodix_proto.c)

def encode_protocol(cmd, payload):
    body = bytes((cmd,)) + struct.pack("<H", len(payload) + 1) + payload
    return body + bytes(((0xAA - sum(body)) & 0xFF,))


def encode_pack(payload, flags=FLAGS_MESSAGE_PROTOCOL):
    head = bytes((flags,)) + struct.pack("<H", len(payload))
    return head + bytes((sum(head) & 0xFF,)) + payload


def decode_pack(data):
    """Return (flags, payload) of one complete pack; raise on a bad header."""
    if len(data) < 4:
        raise ProtocolError("short pack: %s" % data.hex())
    if sum(data[0:3]) & 0xFF != data[3]:
        raise ProtocolError("bad pack checksum: %s" % data[:8].hex())
    length = struct.unpack_from("<H", data, 1)[0]
    if len(data) < 4 + length:
        raise ProtocolError("truncated pack (%d of %d bytes)"
                            % (len(data) - 4, length))
    return data[0], data[4:4 + length]


def decode_protocol(data):
    """Return (cmd, payload) of a message; raise on a bad checksum."""
    if len(data) < 4:
        raise ProtocolError("short message: %s" % data.hex())
    length = struct.unpack_from("<H", data, 1)[0]
    if length < 1 or len(data) < 3 + length:
        raise ProtocolError("truncated message: %s" % data[:8].hex())
    if (0xAA - sum(data[0:2 + length])) & 0xFF != data[2 + length]:
        raise ProtocolError("bad message checksum for cmd 0x%02x" % data[0])
    return data[0], data[3:2 + length]


# ---------------------------------------------------------------------------
# Probe logic (transport-independent, so it can be tested without hardware)

class Probe:
    """Talks to a sensor through `transport`, which needs write(bytes) and
    read(timeout_ms) -> bytes (one bulk transfer)."""

    def __init__(self, transport, timeout_ms=2000):
        self.t = transport
        self.timeout_ms = timeout_ms
        self.sent = []          # command bytes sent, for the report and tests

    def _read_pack(self, timeout_ms):
        # A pack may arrive over several bulk transfers, even its 4-byte
        # header; read until the length it announces is complete.
        buf = bytes(self.t.read(timeout_ms))
        while len(buf) < 4 or len(buf) < 4 + struct.unpack_from("<H", buf, 1)[0]:
            more = bytes(self.t.read(timeout_ms))
            if not more:
                break
            buf += more
        return decode_pack(buf)

    def send(self, cmd, payload, reply=True, timeout_ms=None):
        """Send one command, check its ACK and return the reply payload (or
        None when `reply` is False)."""
        if cmd not in READ_ONLY_COMMANDS:
            raise RefusedCommand("command 0x%02x is not read-only" % cmd)
        timeout_ms = timeout_ms or self.timeout_ms
        data = encode_pack(encode_protocol(cmd, payload))
        data += b"\0" * (-len(data) % 64)
        self.sent.append(cmd)
        for i in range(0, len(data), 64):
            self.t.write(data[i:i + 64])

        flags, msg = self._read_pack(timeout_ms)
        if flags != FLAGS_MESSAGE_PROTOCOL:
            raise ProtocolError("expected an ACK, got pack 0x%02x" % flags)
        ack_cmd, ack = decode_protocol(msg)
        if ack_cmd != CMD_ACK or len(ack) < 2 or ack[0] != cmd or not ack[1] & 1:
            raise ProtocolError("bad ACK for 0x%02x: %s" % (cmd, msg[:8].hex()))
        if not reply:
            return None

        flags, msg = self._read_pack(timeout_ms)
        if flags != FLAGS_MESSAGE_PROTOCOL:
            raise ProtocolError("expected a reply, got pack 0x%02x" % flags)
        rcmd, rpayload = decode_protocol(msg)
        if rcmd != cmd:
            raise ProtocolError("reply to 0x%02x came as 0x%02x" % (cmd, rcmd))
        return rpayload

    # -- individual reads ---------------------------------------------------

    def nop(self):
        # The NOP is ACKed but some firmware does not; ignore a timeout, and
        # drop a late ACK so it cannot be taken for the next command's.
        try:
            self.send(CMD_NOP, b"\0\0\0\0", reply=False, timeout_ms=500)
        except (ProtocolError, TimeoutError):
            if hasattr(self.t, "drain"):
                self.t.drain()

    def firmware_version(self):
        p = self.send(CMD_FIRMWARE_VERSION, b"\0\0")
        return p.split(b"\0")[0].decode(errors="replace")

    def iap_version(self):
        p = self.send(CMD_GET_IAP_VERSION, struct.pack("<B", 25) + b"\0")
        return p.split(b"\0")[0].decode(errors="replace")

    def psk_read(self, tlv, length=None):
        """Return (ok, flags, data). With `length`, the payload of the
        driver's goodix_send_preset_psk_read() (flags, length, offset 0);
        without, that of tools/recover_windows_psk.py (flags, 0)."""
        if length is None:
            payload = struct.pack("<II", tlv, 0)
        else:
            payload = struct.pack("<III", tlv, length, 0)
        p = self.send(CMD_PRESET_PSK_READ, payload)
        if len(p) < 1 or p[0] != 0:
            return False, None, b""
        if len(p) < 9:
            raise ProtocolError("short PSK read reply: %s" % p.hex())
        flags, n = struct.unpack_from("<II", p, 1)
        if len(p) < 9 + n:
            raise ProtocolError("PSK read reply shorter than its length")
        return True, flags, p[9:9 + n]

    def reset_sensor(self):
        """Sensor-only reset, the driver's goodix_send_reset (dev, TRUE, 20).
        Return the reset number (the driver expects 1024) or None."""
        p = self.send(CMD_RESET, bytes((0x05, 20)))
        if len(p) < 1 or p[0] != 0x01:
            return None
        if len(p) < 3:
            raise ProtocolError("short reset reply: %s" % p.hex())
        return struct.unpack_from("<H", p, 1)[0]

    def chip_id(self):
        p = self.send(CMD_READ_SENSOR_REGISTER, bytes((0, 0, 0, 4, 0)))
        if len(p) < 4:
            raise ProtocolError("short chip ID reply: %s" % p.hex())
        # driver/goodix55b4/goodix55b4.c act_check_chip_id()
        return p[0] * 0x100 + p[1] + p[2] * 0x1000000 + p[3] * 0x10000

    def otp(self):
        return self.send(CMD_READ_OTP, b"\0\0")


def run(probe, reset=True, iap=True):
    """Collect everything; each step records its own error instead of
    stopping, so a partial report still comes out."""
    r = {"errors": {}}

    def step(name, fn):
        try:
            return fn()
        except (ProtocolError, TimeoutError) as e:
            r["errors"][name] = str(e)
            return None

    probe.nop()
    r["firmware"] = step("firmware", probe.firmware_version)
    if iap:
        r["iap"] = step("iap", probe.iap_version)

    res = step("psk_hash", lambda: probe.psk_read(TLV_PSK_HASH, 32))
    if res is not None:
        ok, flags, data = res
        r["psk_hash"] = data.hex() if ok else None
        r["psk_hash_flags"] = "0x%08x" % flags if ok else None
    res = step("psk_blob", lambda: probe.psk_read(TLV_PSK_BLOB))
    if res is not None:
        ok, _, data = res
        r["windows_blob_len"] = len(data) if ok else 0

    if reset:
        r["reset_number"] = step("reset", probe.reset_sensor)
        cid = step("chip_id", probe.chip_id)
        r["chip_id"] = None if cid is None else "0x%08x" % cid
    otp = step("otp", probe.otp)
    r["otp"] = None if otp is None else otp.hex()
    # Last, because no host is known to read this TLV: if some firmware does
    # not answer, nothing after it is affected. Report only its shape, since
    # the container is as good as the key and reports end up in bug trackers.
    res = step("psk_whitebox", lambda: probe.psk_read(TLV_PSK_WHITEBOX))
    if res is not None:
        ok, _, data = res
        r["psk_whitebox_len"] = len(data) if ok else 0
        r["psk_whitebox_opens"] = ok and is_whitebox(data)
    r["commands_sent"] = ["0x%02x" % c for c in probe.sent]
    r["verdict"] = verdict(r, reset)
    return r


def verdict(r, reset=True):
    """Lines saying what the driver will think of this sensor."""
    out = []
    fw = r.get("firmware")
    if fw is None:
        out.append("FAIL firmware: no answer")
    elif fw.startswith(FIRMWARE_PREFIXES):
        out.append("OK   firmware %s is accepted by the driver" % fw)
    else:
        out.append("FAIL firmware %s is not one the driver accepts "
                   "(GF3268/GF3208_RTSEC_APP_*)" % fw)

    if "iap" in r:
        iap = r["iap"]
        if iap == EXPECTED_IAP:
            out.append("OK   bootloader %s (as on the 55b4)" % iap)
        else:
            out.append("NOTE bootloader %s differs from the 55b4's %s"
                       % (iap, EXPECTED_IAP))

    h = r.get("psk_hash")
    if h is None:
        out.append("FAIL PSK: could not read its hash")
    elif bytes.fromhex(h) == ZERO_PSK_HASH:
        out.append("OK   PSK is the all-zero key: ready for the driver")
    elif r.get("windows_blob_len"):
        out.append("NOTE PSK is paired with Windows (sealed key present, "
                   "%d bytes): run tools/recover_windows_psk.py to use it "
                   "on Linux too, without changing the sensor"
                   % r["windows_blob_len"])
    else:
        out.append("NOTE PSK is not the zero key and no Windows-sealed copy "
                   "was found")

    if r.get("psk_whitebox_opens"):
        out.append("NOTE the sensor returns its stored PSK to anyone with USB "
                   "access, so a random PSK adds little protection")
    elif r.get("psk_whitebox_len"):
        out.append("NOTE the sensor returns %d bytes of unknown format for the "
                   "stored PSK" % r["psk_whitebox_len"])
    elif r.get("psk_whitebox_len") == 0:
        out.append("OK   the sensor does not return its stored PSK")
    else:
        out.append("NOTE could not check whether the stored PSK can be read back")

    if reset:
        cid = r.get("chip_id")
        if cid is None:
            out.append("FAIL chip ID: no answer")
        elif int(cid, 16) & CHIP_FAMILY_MASK == CHIP_FAMILY:
            out.append("OK   chip %s is the 55b4's die family (0x00220cxx)" % cid)
        else:
            out.append("FAIL chip %s is NOT the 55b4's die: the driver will "
                       "refuse it" % cid)
        rn = r.get("reset_number")
        if rn is not None and rn != RESET_NUMBER:
            out.append("NOTE reset number %d (the driver expects %d)"
                       % (rn, RESET_NUMBER))
    else:
        out.append("SKIP chip ID (--no-reset)")
    return out


# ---------------------------------------------------------------------------
# USB

class UsbTransport:
    def __init__(self):
        import usb.core
        import usb.util
        self.usb = usb
        self.dev = None
        for pid in PIDS:
            self.dev = usb.core.find(idVendor=VID, idProduct=pid)
            if self.dev is not None:
                self.pid = pid
                break
        if self.dev is None:
            sys.exit("no 27c6:55b4, 27c6:5584 or 27c6:55a4 sensor found")
        if self.dev.is_kernel_driver_active(0):
            self.dev.detach_kernel_driver(0)
        self.dev.set_configuration()
        intf = self.dev.get_active_configuration()[(0, 0)]
        usb.util.claim_interface(self.dev, intf.bInterfaceNumber)
        self.out = usb.util.find_descriptor(intf, custom_match=lambda e:
            usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_OUT)
        self.inp = usb.util.find_descriptor(intf, custom_match=lambda e:
            usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_IN)
        self.drain()

    def drain(self):
        """Drop replies left over from an interrupted session."""
        while True:
            try:
                self.inp.read(0x10000, timeout=100)
            except self.usb.core.USBTimeoutError:
                return

    def write(self, data):
        self.out.write(data, timeout=2000)

    def read(self, timeout_ms):
        try:
            return bytes(self.inp.read(0x10000, timeout=timeout_ms))
        except self.usb.core.USBTimeoutError as e:
            raise TimeoutError("no reply within %d ms" % timeout_ms) from e

    def close(self):
        self.usb.util.dispose_resources(self.dev)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--json", action="store_true", help="print JSON")
    ap.add_argument("--no-reset", action="store_true",
                    help="skip the sensor reset and the chip ID")
    ap.add_argument("--no-iap", action="store_true",
                    help="skip the bootloader version query")
    a = ap.parse_args(argv)

    t = UsbTransport()
    try:
        r = run(Probe(t), reset=not a.no_reset, iap=not a.no_iap)
    finally:
        t.close()
    r["usb_id"] = "27c6:%04x" % t.pid
    if a.json:
        print(json.dumps(r, indent=2))
    else:
        print("Sensor %s" % r["usb_id"])
        for line in r["verdict"]:
            print("  " + line)
        for k in ("firmware", "iap", "psk_hash", "chip_id", "otp"):
            if k in r:
                print("  %-9s %s" % (k, r[k]))
        for k, v in r["errors"].items():
            print("  error in %s: %s" % (k, v))
        print("  sent     %s" % " ".join(r["commands_sent"]))
    return 1 if any(l.startswith("FAIL") for l in r["verdict"]) else 0


if __name__ == "__main__":
    sys.exit(main())
