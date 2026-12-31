"""Goodix PSK "white-box" container (TLV 0xbb010003), as the sensor takes it.

A PSK is written to the sensor (command 0xe0) wrapped in this container. It
is obfuscation, not protection: every key comes from constants and the PSK's
length, so anyone who sees a container can open it.

  seed  = SHA256(LE32(len) || "123GOODIX")[:16], low nibble of the last
          byte replaced by that of len
  keys  = SHA256(seed || 48 zero bytes || CONSTANT)
  blob  = seed || AES-128-CBC(keys[:16], iv=seed, PKCS#7(psk))
               || HMAC-SHA256(keys, ciphertext)

Checked against the all-zero PSK's container that the sensor accepts
(tools/test_gx_whitebox.py) and those Windows wrote in USB captures.

Only wrap() and unwrap() need python-cryptography.
"""
import hashlib
import hmac
import struct

PSK_LEN = 32
WHITEBOX_LEN = 96  # seed 16 + ciphertext 48 + MAC 32

_SALT = b"123GOODIX"
_CONSTANT = bytes.fromhex("5cba6e25819518de2d53e96dc0347ab0")


def _seed_and_keys():
    seed = bytearray(hashlib.sha256(struct.pack("<I", PSK_LEN) + _SALT).digest()[:16])
    seed[15] = (seed[15] & 0xF0) | (PSK_LEN & 0x0F)
    seed = bytes(seed)
    return seed, hashlib.sha256(seed + bytes(48) + _CONSTANT).digest()


def _cipher(key, iv):
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
    return Cipher(algorithms.AES(key), modes.CBC(iv))


def is_whitebox(blob):
    """True if blob is an intact container of a 32-byte PSK."""
    if len(blob) != WHITEBOX_LEN:
        return False
    seed, keys = _seed_and_keys()
    mac = hmac.new(keys, blob[16:64], hashlib.sha256).digest()
    return blob[:16] == seed and hmac.compare_digest(blob[64:], mac)


def wrap(psk):
    """The container for a 32-byte PSK."""
    if len(psk) != PSK_LEN:
        raise ValueError("the PSK must be %d bytes, not %d" % (PSK_LEN, len(psk)))
    seed, keys = _seed_and_keys()
    enc = _cipher(keys[:16], seed).encryptor()
    ct = enc.update(psk + b"\x10" * 16) + enc.finalize()
    return seed + ct + hmac.new(keys, ct, hashlib.sha256).digest()


def unwrap(blob):
    """The PSK in a container; ValueError if it is damaged."""
    if not is_whitebox(blob):
        raise ValueError("not an intact PSK white-box container")
    seed, keys = _seed_and_keys()
    dec = _cipher(keys[:16], seed).decryptor()
    pt = dec.update(blob[16:64]) + dec.finalize()
    if pt[PSK_LEN:] != b"\x10" * 16:
        raise ValueError("bad padding in the PSK white-box container")
    return pt[:PSK_LEN]
