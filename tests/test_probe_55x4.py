#!/usr/bin/env python3
"""Tests for tools/probe_55x4.py against a simulated sensor (no hardware).

The simulator answers like the 55x4 firmware (ACK, then a reply, each in its
own 0xa0 pack, optionally split over several bulk transfers) and records
every command it receives, so the tests can also check that the probe never
sends anything outside its read-only set.
"""
import json
import os
import struct
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "tools"))
import probe_55x4 as P  # noqa: E402

# The all-zero PSK as written to the sensor (tools/capture_dataset_55b4.py)
ZERO_PSK_WB = bytes.fromhex(
    "ec35ae3abb45ed3f12c4751f1e5c2cc05b3c5452e9104d9f2a3118644f37a04b"
    "6fd66b1d97cf80f1345f76c84f03ff30bb51bf308f2a9875c41e6592cd2a2f9e"
    "60809b17b5316037b69bb2fa5d4c8ac31edb3394046ec06bbdacc57da6a756c5")
WRITE_COMMANDS = {0x80, 0x90, 0x96, 0xA4, 0xE0, 0xF0, 0xF4}


def pack(payload, flags=0xA0):
    return P.encode_pack(payload, flags)


def reply(cmd, payload):
    return pack(P.encode_protocol(cmd, payload))


def ack(cmd):
    return reply(P.CMD_ACK, bytes((cmd, 0x01)))


class FakeSensor:
    """A 55x4 as seen over USB. `chunk` splits each pack over bulk transfers
    of that size; `corrupt` damages the reply to one command."""

    def __init__(self, firmware="GF3268_RTSEC_APP_10041",
                 iap="MILAN_RTSEC_IAP_10027", psk_hash=P.ZERO_PSK_HASH,
                 blob=b"", whitebox=b"", chip=bytes.fromhex("0ca10022"), reset_number=1024,
                 otp=bytes(range(32)), chunk=None, corrupt=None,
                 silent=(), nop_ack=True):
        self.firmware, self.iap = firmware, iap
        self.psk_hash, self.blob, self.whitebox = psk_hash, blob, whitebox
        self.chip, self.reset_number, self.otp = chip, reset_number, otp
        self.chunk, self.corrupt, self.silent = chunk, corrupt, set(silent)
        self.nop_ack = nop_ack
        self.rx = b""
        self.queue = []
        self.received = []      # (cmd, payload)
        self.sensor_was_reset = False

    # -- transport API --
    def write(self, data):
        assert len(data) == 64, "the host writes 64-byte chunks"
        self.rx += data
        flags, plen = self.rx[0], struct.unpack_from("<H", self.rx, 1)[0]
        if len(self.rx) < 4 + plen:
            return
        assert flags == 0xA0
        _, msg = P.decode_pack(self.rx[:4 + plen])
        self.rx = b""
        cmd, payload = P.decode_protocol(msg)
        self.received.append((cmd, payload))
        self._answer(cmd, payload)

    def read(self, timeout_ms):
        if not self.queue:
            raise TimeoutError("nothing to read")
        return self.queue.pop(0)

    def drain(self):
        self.queue.clear()

    # -- firmware behaviour --
    def _emit(self, data):
        if self.chunk:
            self.queue += [data[i:i + self.chunk]
                           for i in range(0, len(data), self.chunk)]
        else:
            self.queue.append(data)

    def _answer(self, cmd, payload):
        assert cmd not in WRITE_COMMANDS, "probe sent write command 0x%02x" % cmd
        if cmd in self.silent:
            return
        if cmd == P.CMD_NOP:
            if self.nop_ack:
                self._emit(ack(cmd))
            return
        self._emit(ack(cmd))
        if cmd == P.CMD_FIRMWARE_VERSION:
            body = self.firmware.encode() + b"\0"
        elif cmd == P.CMD_GET_IAP_VERSION:
            body = self.iap.encode().ljust(payload[0], b"\0")
        elif cmd == P.CMD_PRESET_PSK_READ:
            tlv = struct.unpack_from("<I", payload)[0]
            data = {P.TLV_PSK_HASH: self.psk_hash, P.TLV_PSK_BLOB: self.blob,
                    P.TLV_PSK_WHITEBOX: self.whitebox}[tlv]
            body = (bytes((0,)) + struct.pack("<II", tlv, len(data)) + data
                    if data else b"\x01")
        elif cmd == P.CMD_RESET:
            assert payload == bytes((0x05, 20)), "sensor-only reset expected"
            self.sensor_was_reset = True
            body = b"\x01" + struct.pack("<H", self.reset_number)
        elif cmd == P.CMD_READ_SENSOR_REGISTER:
            assert payload == bytes((0, 0, 0, 4, 0)), payload.hex()
            body = self.chip
        elif cmd == P.CMD_READ_OTP:
            body = self.otp
        else:
            raise AssertionError("unexpected command 0x%02x" % cmd)
        data = reply(cmd, body)
        if self.corrupt == cmd:
            data = data[:-1] + bytes(((data[-1] + 1) & 0xFF,))
        self._emit(data)


class Framing(unittest.TestCase):
    def test_same_bytes_as_c_driver(self):
        # tests/test-goodix-proto.c fw_request
        self.assertEqual(P.encode_pack(P.encode_protocol(0xA8, b"\0\0")),
                         bytes.fromhex("a00600a6a80300 0000ff".replace(" ", "")))

    def test_round_trip(self):
        for payload in (b"", b"\x01", bytes(range(200))):
            flags, msg = P.decode_pack(reply(0x82, payload))
            self.assertEqual(flags, 0xA0)
            self.assertEqual(P.decode_protocol(msg), (0x82, payload))

    def test_bad_checksums_rejected(self):
        good = reply(0x82, b"\x01\x02")
        bad_pack = good[:3] + bytes(((good[3] + 1) & 0xFF,)) + good[4:]
        with self.assertRaises(P.ProtocolError):
            P.decode_pack(bad_pack)
        bad_msg = good[:-1] + bytes(((good[-1] + 1) & 0xFF,))
        _, msg = P.decode_pack(bad_msg)
        with self.assertRaises(P.ProtocolError):
            P.decode_protocol(msg)

    def test_truncated_rejected(self):
        with self.assertRaises(P.ProtocolError):
            P.decode_pack(reply(0x82, b"\x01\x02\x03")[:-2])
        with self.assertRaises(P.ProtocolError):
            P.decode_protocol(b"\x82\x00\x00\x00")   # length 0


class ReadOnly(unittest.TestCase):
    def test_refuses_write_commands(self):
        probe = P.Probe(FakeSensor())
        for cmd in sorted(WRITE_COMMANDS):
            with self.assertRaises(P.RefusedCommand):
                probe.send(cmd, b"\0\0")
        self.assertEqual(probe.sent, [])

    def test_allow_list_has_no_writer(self):
        self.assertFalse(P.READ_ONLY_COMMANDS & WRITE_COMMANDS)

    def test_full_run_sends_only_reads(self):
        s = FakeSensor()
        P.run(P.Probe(s))
        self.assertTrue(s.received)
        self.assertTrue({c for c, _ in s.received} <= P.READ_ONLY_COMMANDS)

    def test_no_reset_sends_no_reset(self):
        s = FakeSensor()
        r = P.run(P.Probe(s), reset=False)
        self.assertFalse(s.sensor_was_reset)
        self.assertNotIn(P.CMD_RESET, {c for c, _ in s.received})
        self.assertNotIn(P.CMD_READ_SENSOR_REGISTER, {c for c, _ in s.received})
        self.assertIn("SKIP chip ID (--no-reset)", r["verdict"])


class Reports(unittest.TestCase):
    def verdict(self, **kw):
        return P.run(P.Probe(FakeSensor(**kw)))

    def assertLine(self, r, prefix, text):
        lines = [l for l in r["verdict"] if l.startswith(prefix) and text in l]
        self.assertTrue(lines, "no %r line with %r in %r" % (prefix, text, r["verdict"]))

    def test_provisioned_55b4_like_unit(self):
        r = self.verdict()
        self.assertEqual(r["errors"], {})
        self.assertEqual(r["firmware"], "GF3268_RTSEC_APP_10041")
        self.assertEqual(r["chip_id"], "0x00220ca1")
        self.assertEqual(r["reset_number"], 1024)
        self.assertFalse([l for l in r["verdict"] if l.startswith("FAIL")])
        self.assertLine(r, "OK", "all-zero key")

    def test_gf3208_firmware_accepted(self):
        self.assertLine(self.verdict(firmware="GF3208_RTSEC_APP_10042"),
                        "OK", "GF3208_RTSEC_APP_10042")

    def test_other_firmware_fails(self):
        self.assertLine(self.verdict(firmware="GF5288_HTSEC_APP_10020"),
                        "FAIL", "GF5288")

    def test_other_die_fails(self):
        # chip 0x00230ba1: outside the 0x00220cxx family
        self.assertLine(self.verdict(chip=bytes.fromhex("0ba10023")),
                        "FAIL", "NOT the 55b4's die")

    def test_chip_id_decoding_matches_driver(self):
        # act_check_chip_id(): b0*0x100 + b1 + b2*0x1000000 + b3*0x10000
        r = self.verdict(chip=bytes((0x0c, 0xa1, 0x00, 0x22)))
        self.assertEqual(r["chip_id"], "0x00220ca1")

    def test_windows_paired_sensor(self):
        r = self.verdict(psk_hash=bytes(32), blob=b"\x01" * 202)
        self.assertEqual(r["windows_blob_len"], 202)
        self.assertLine(r, "NOTE", "recover_windows_psk.py")

    def test_unknown_psk_without_blob(self):
        self.assertLine(self.verdict(psk_hash=b"\x11" * 32),
                        "NOTE", "no Windows-sealed copy")

    def test_stored_psk_not_readable(self):
        r = self.verdict()
        self.assertEqual(r["psk_whitebox_len"], 0)
        self.assertLine(r, "OK", "does not return its stored PSK")

    def test_readable_psk_is_flagged_but_never_reported(self):
        # The container is as good as the key; reports get posted publicly.
        r = self.verdict(whitebox=ZERO_PSK_WB)
        self.assertLine(r, "NOTE", "returns its stored PSK")
        self.assertNotIn(ZERO_PSK_WB.hex()[32:64], json.dumps(r))

    def test_unknown_stored_psk_format_never_reported(self):
        r = self.verdict(whitebox=b"\xa5" * 96)
        self.assertLine(r, "NOTE", "96 bytes of unknown format")
        self.assertNotIn("a5a5", json.dumps(r))

    def test_other_bootloader_noted(self):
        self.assertLine(self.verdict(iap="MILAN_RTSEC_IAP_10031"),
                        "NOTE", "MILAN_RTSEC_IAP_10031")

    def test_odd_reset_number_noted(self):
        self.assertLine(self.verdict(reset_number=256), "NOTE", "reset number 256")

    def test_split_transfers_reassembled(self):
        for chunk in (1, 7, 64, 512):
            r = self.verdict(chunk=chunk)
            self.assertEqual(r["errors"], {}, "chunk %d" % chunk)
            self.assertEqual(r["chip_id"], "0x00220ca1")

    def test_corrupt_reply_is_reported_not_trusted(self):
        r = self.verdict(corrupt=P.CMD_READ_SENSOR_REGISTER)
        self.assertIn("chip_id", r["errors"])
        self.assertIsNone(r["chip_id"])
        self.assertLine(r, "FAIL", "chip ID: no answer")
        # Later steps still ran.
        self.assertIsNotNone(r["otp"])

    def test_silent_command_times_out_cleanly(self):
        r = self.verdict(silent={P.CMD_GET_IAP_VERSION})
        self.assertIn("iap", r["errors"])
        self.assertEqual(r["firmware"], "GF3268_RTSEC_APP_10041")

    def test_missing_nop_ack_tolerated(self):
        r = self.verdict(nop_ack=False)
        self.assertEqual(r["errors"], {})

    def test_wrong_reply_command_rejected(self):
        s = FakeSensor()
        probe = P.Probe(s)
        s._emit(ack(P.CMD_READ_OTP))
        s._emit(reply(P.CMD_FIRMWARE_VERSION, b"x\0"))
        s.silent.add(P.CMD_READ_OTP)
        with self.assertRaises(P.ProtocolError):
            probe.send(P.CMD_READ_OTP, b"\0\0")


if __name__ == "__main__":
    unittest.main(verbosity=2)
