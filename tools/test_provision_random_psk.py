"""gx_whitebox and provision_random_psk against a simulated sensor that takes
the PSK out of the 0xe0 write and then runs a real TLS client with it (needs
pyusb and cryptography, as the tool does; no hardware)."""

import hashlib
import importlib.util
import io
import os
import stat
import struct
import sys
import tempfile
import unittest

for module in ("usb", "cryptography"):
    if importlib.util.find_spec(module) is None:
        raise unittest.SkipTest(module + " not installed")

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import capture_dataset_55b4 as cap
import gx_tls
import gx_whitebox as wb
import provision_random_psk as prov
import usb.core

APP_10041 = "GF3268_RTSEC_APP_10041"


class Whitebox(unittest.TestCase):
    def test_zero_psk_matches_the_container_the_sensor_accepts(self):
        self.assertEqual(wb.wrap(bytes(32)), cap.ZERO_PSK_WB)

    def test_round_trip(self):
        psk = bytes(range(32))
        self.assertNotEqual(wb.wrap(psk), cap.ZERO_PSK_WB)
        self.assertEqual(wb.unwrap(wb.wrap(psk)), psk)

    def test_damage_is_detected(self):
        good = wb.wrap(bytes(range(32)))
        for i in (0, 20, 95):
            bad = bytearray(good)
            bad[i] ^= 1
            with self.assertRaises(ValueError):
                wb.unwrap(bytes(bad))
        self.assertFalse(wb.is_whitebox(good[:-1]))

    def test_wrong_key_length_rejected(self):
        with self.assertRaises(ValueError):
            wb.wrap(bytes(16))


class TlsClient(gx_tls.PskServer):
    """The sensor's side of the handshake; gx_tls's key schedule and record
    protection, mirrored (it writes with the client keys)."""

    def hello(self):
        self.client_random = os.urandom(32)
        ch = gx_tls.handshake(1, gx_tls.VERSION + self.client_random +
                              b"\0\0\x04\x00\xae\x00\xff\x01\0")
        self.transcript = ch
        return gx_tls.record(gx_tls.CT_HANDSHAKE, ch)

    def flight(self, server_records):
        for _, body in gx_tls.split_records(server_records)[0]:
            self.transcript += body
            if body[0] == gx_tls.HS_SERVER_HELLO:
                self.server_random = body[6:38]
        cke = gx_tls.handshake(gx_tls.HS_CLIENT_KEY_EXCHANGE, b"\0\0")
        self.transcript += cke
        self._derive_keys()
        k = self.keys
        k["s_mac"], k["c_mac"] = k["c_mac"], k["s_mac"]
        k["s_key"], k["c_key"] = k["c_key"], k["s_key"]
        fin = gx_tls.handshake(gx_tls.HS_FINISHED, gx_tls.prf(
            self.master, b"client finished",
            hashlib.sha256(self.transcript).digest(), 12))
        return (gx_tls.record(gx_tls.CT_HANDSHAKE, cke) +
                gx_tls.record(gx_tls.CT_CCS, b"\x01") +
                gx_tls.record(gx_tls.CT_HANDSHAKE,
                              self.encrypt(gx_tls.CT_HANDSHAKE, fin)))


class Sensor:
    """What survives between USB sessions."""

    def __init__(self, psk=bytes(32), firmware=APP_10041):
        self.psk, self.firmware = psk, firmware
        self.writes = []          # TLVs written
        self.readable = False     # hands the white-box back out
        self.write_status = b"\0"
        self.hang_on = None       # ACKs the write of this TLV, never completes
        self.applies = True       # a successful write takes effect
        self.on_write = None
        self.sessions = 0

    def hash(self):
        # The real derivation is unknown; the tool must only read it back.
        if self.psk == bytes(32):
            return cap.ZERO_PSK_HASH
        return hashlib.sha256(b"sensor" + self.psk).digest()

    def open(self):
        self.sessions += 1
        return FakeDevice(self)


class FakeDevice(cap.Device):
    """The real Device over a simulated USB pipe."""

    def __init__(self, sensor):
        self.s, self.events, self.queue = sensor, io.StringIO(), []
        self.client, self.server_bytes = None, b""

    def close(self):
        pass

    def _read(self, timeout_ms):
        if not self.queue:
            raise usb.core.USBTimeoutError("timeout")
        return self.queue.pop(0)

    def _tls(self, data):
        hdr = b"\xb0" + struct.pack("<H", len(data))
        self.queue.append(hdr + bytes((sum(hdr) & 0xFF,)) + data)

    def _write(self, data):
        body = data[4:4 + struct.unpack_from("<H", data, 1)[0]]
        if data[0] == 0xB0:
            self.server_bytes += body
            records = gx_tls.split_records(self.server_bytes)[0]
            if len(records) == 2:  # ServerHello, ServerHelloDone
                self._tls(self.client.flight(self.server_bytes))
            return
        cmd, payload = body[0], body[3:-1]
        self.queue.append(self._cmd(0xB0, bytes((cmd, 1))))
        if cmd == 0xD0:
            self.client, self.server_bytes = TlsClient(self.s.psk), b""
            self._tls(self.client.hello())
        elif cmd != 0x00:
            reply = self._reply(cmd, payload)
            if reply is not None:
                self.queue.append(self._cmd(cmd, reply))

    def _reply(self, cmd, p):
        s = self.s
        if cmd == 0xA8:
            return s.firmware.encode() + b"\0"
        if cmd == 0xE4:
            tlv = struct.unpack_from("<I", p)[0]
            data = s.hash() if tlv == prov.TLV_PSK_HASH else (
                wb.wrap(s.psk) if s.readable else b"")
            return b"\0" + struct.pack("<II", tlv, len(data)) + data if data else b"\1"
        if cmd == 0xE0:
            tlv, n = struct.unpack_from("<II", p)
            assert len(p) == 8 + n
            if s.on_write:
                s.on_write()
            if s.hang_on == tlv:
                return None
            s.writes.append((tlv, p[8:]))
            if tlv == prov.TLV_PSK_WHITEBOX and s.write_status == b"\0" and s.applies:
                s.psk = wb.unwrap(p[8:])
            return s.write_status
        return bytes(4)


class Provision(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.out = os.path.join(tmp.name, "goodix55b4", "psk.hex")
        self.pending = self.out + ".pending"
        self.said = []

    def run_tool(self, sensor, **kw):
        kw.setdefault("write", True)
        return prov.provision(sensor.open, self.out, say=self.said.append, **kw)

    def refused(self, sensor, text, **kw):
        with self.assertRaisesRegex(prov.ProvisionError, text):
            self.run_tool(sensor, **kw)

    def assertInstalled(self, sensor):
        with open(self.out) as f:
            self.assertEqual(f.read(), "%s\n%s\n" % (sensor.psk.hex(), sensor.hash().hex()))
        self.assertEqual(stat.S_IMODE(os.stat(self.out).st_mode), 0o600)
        self.assertEqual(os.listdir(os.path.dirname(self.out)), ["psk.hex"])

    def test_zero_psk_sensor_gets_a_random_key(self):
        s = Sensor()
        self.assertTrue(self.run_tool(s))
        self.assertNotEqual(s.psk, bytes(32))
        self.assertInstalled(s)
        self.assertEqual([t for t, _ in s.writes],
                         [prov.TLV_PSK_BLOB, prov.TLV_PSK_WHITEBOX])
        # The slot anyone can read holds nothing derived from the key, and
        # the key is not printed.
        self.assertEqual(s.writes[0][1], prov.BLOB_MARKER)
        self.assertNotIn(s.psk.hex(), "\n".join(self.said))

    def test_keys_differ_between_sensors(self):
        a, b = Sensor(), Sensor()
        self.run_tool(a)
        self.run_tool(b, force=True)
        self.assertNotEqual(a.psk, b.psk)

    def test_check_only_changes_nothing(self):
        s = Sensor()
        self.assertFalse(self.run_tool(s, write=False))
        self.assertEqual(s.writes, [])
        self.assertFalse(os.path.exists(os.path.dirname(self.out)))

    def test_key_is_on_disk_before_the_sensor_is_written(self):
        s = Sensor()
        s.on_write = lambda: self.assertTrue(os.path.getsize(self.pending))
        self.run_tool(s)

    def test_unknown_pairing_needs_consent(self):
        s = Sensor(psk=b"W" * 32)
        self.refused(s, "--replace-pairing")
        self.assertEqual((s.psk, s.writes), (b"W" * 32, []))
        self.assertFalse(os.path.exists(self.pending))
        self.assertTrue(self.run_tool(s, replace_pairing=True))
        self.assertInstalled(s)

    def test_firmware_gate(self):
        s = Sensor(firmware="GF3208_RTSEC_APP_10042")
        self.refused(s, "--any-firmware")
        self.assertTrue(self.run_tool(s, any_firmware=True))
        for fw in ("MILAN_RTSEC_IAP_10027", "GF5288_HTSEC_APP_10020"):
            s = Sensor(firmware=fw)
            self.refused(s, "not one the driver supports", any_firmware=True, force=True)
            self.assertEqual(s.writes, [])

    def test_existing_key_file_needs_force(self):
        s = Sensor()
        self.run_tool(s)
        first = s.psk
        self.refused(s, "--force")
        self.assertEqual(s.psk, first)
        self.assertTrue(self.run_tool(s, force=True))  # known key: no other flag
        self.assertNotEqual(s.psk, first)
        self.assertInstalled(s)

    def test_firmware_that_never_completes_the_write(self):
        # 10037 ACKs 0xe0 and then stays silent, keeping its key.
        s = Sensor(firmware="GF3268_RTSEC_APP_10037")
        s.hang_on = prov.TLV_PSK_BLOB
        self.refused(s, "did not complete command 0xe0", any_firmware=True)
        self.assertEqual(s.psk, bytes(32))
        self.assertFalse(os.path.exists(self.out))

    def test_rejected_or_ineffective_write_installs_nothing(self):
        s = Sensor()
        s.write_status = b"\1"
        self.refused(s, "rejected the write")
        s.write_status, s.applies = b"\0", False
        self.refused(s, "did not change")
        self.assertFalse(os.path.exists(self.out))

    def test_failed_handshake_installs_nothing(self):
        s = Sensor()
        real = s.open

        def open_other_key():
            dev = real()
            dev.bring_up = lambda psk: cap.Device.bring_up(dev, b"X" * 32)
            return dev
        s.open = open_other_key
        self.refused(s, "handshake with the new key failed")
        self.assertFalse(os.path.exists(self.out))
        self.assertTrue(os.path.exists(self.pending))

    def test_resume_after_the_key_was_written(self):
        s = Sensor()
        os.makedirs(os.path.dirname(self.out))
        s.psk = prov.create_pending(self.pending)
        self.assertFalse(self.run_tool(s, write=False))
        self.assertIn("may already use the pending key", self.said[-1])
        self.assertTrue(self.run_tool(s))
        self.assertEqual(s.writes, [])
        self.assertInstalled(s)

    def test_resume_before_the_key_was_written(self):
        s = Sensor()
        s.hang_on = prov.TLV_PSK_WHITEBOX
        self.refused(s, "did not complete")
        saved = prov.load_pending(self.pending)
        s.hang_on = None
        self.assertTrue(self.run_tool(s))
        self.assertEqual(s.psk, saved)
        self.assertInstalled(s)

    def test_pending_key_does_not_bypass_consent(self):
        # Interrupted before writing to a Windows-paired sensor.
        s = Sensor(psk=b"W" * 32)
        prov.create_pending(self.pending)
        self.refused(s, "--replace-pairing")
        self.assertEqual(s.sessions, 2)  # reopened after the failed handshake
        self.assertTrue(self.run_tool(s, replace_pairing=True))
        self.assertInstalled(s)

    def test_interrupted_between_install_and_cleanup(self):
        s = Sensor()
        self.run_tool(s)
        first = s.psk
        with open(self.pending, "w") as f:
            f.write(first.hex() + "\n")
        self.assertTrue(self.run_tool(s, force=True))
        self.assertNotEqual(s.psk, first)
        self.assertInstalled(s)

    def test_damaged_pending_key_is_not_used(self):
        s = Sensor()
        prov.create_pending(self.pending)
        with open(self.pending, "w") as f:
            f.write("12ab")
        self.refused(s, "damaged")
        self.assertEqual(s.sessions, 0)

    def test_warns_when_the_sensor_returns_the_key(self):
        s = Sensor()
        s.readable = True
        self.run_tool(s)
        self.assertIn("WARNING", self.said[-1])
        self.assertNotIn(s.psk.hex(), self.said[-1])


class CapturePsk(unittest.TestCase):
    """Which key the capture tool opens the sensor with."""

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.key_file = os.path.join(tmp.name, "psk.hex")

    def capture_init(self, sensor, **kw):
        dev = sensor.open()
        info = dev.init(kw.pop("write_zero_psk", False), self.key_file)
        self.assertNotIn(sensor.psk.hex(), dev.events.getvalue() + repr(info))
        return info

    def write_key(self, psk, psk_hash):
        with open(self.key_file, "w") as f:
            f.write("%s\n%s\n" % (psk.hex(), psk_hash.hex()))

    def test_key_file_opens_a_provisioned_sensor(self):
        s = Sensor()
        prov.provision(s.open, self.key_file, write=True, say=lambda _: None)
        psk, writes = s.psk, list(s.writes)
        self.capture_init(s)  # completes a TLS handshake
        self.assertEqual((s.psk, s.writes), (psk, writes))

    def test_zero_psk_sensor_ignores_the_key_file(self):
        self.write_key(b"K" * 32, b"H" * 32)
        s = Sensor()
        self.assertIn("mcu_state_after_tls", self.capture_init(s))
        self.assertEqual(s.writes, [])

    def test_refuses_without_the_right_key(self):
        s = Sensor(psk=b"W" * 32)
        with self.assertRaisesRegex(SystemExit, "no valid key file"):
            self.capture_init(s)
        self.write_key(b"K" * 32, b"H" * 32)
        with self.assertRaisesRegex(SystemExit, "not the one it holds"):
            self.capture_init(s)
        self.write_key(b"W" * 31, s.hash())
        with self.assertRaisesRegex(SystemExit, "no valid key file"):
            self.capture_init(s)
        self.assertEqual((s.psk, s.writes), (b"W" * 32, []))

    def test_wrong_psk_with_the_right_hash_fails_the_handshake(self):
        s = Sensor(psk=b"W" * 32)
        self.write_key(b"K" * 32, s.hash())
        with self.assertRaises(gx_tls.TlsError):
            self.capture_init(s)

    def test_capture_tool_still_provisions_the_zero_psk(self):
        s = Sensor(psk=b"W" * 32)
        self.write_key(s.psk, s.hash())  # the flag wins over the key file
        info = self.capture_init(s, write_zero_psk=True)
        self.assertEqual(s.psk, bytes(32))
        self.assertTrue(info["psk_written"])
        self.assertIn("mcu_state_after_tls", info)


if __name__ == "__main__":
    unittest.main()
