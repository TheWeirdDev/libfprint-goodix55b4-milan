"""The key file of a sensor that does not use the all-zero PSK: two lines of
hex, the 32-byte PSK and the PSK hash the sensor reports for it. The driver
reads the same file (driver/goodix55b4/goodix55b4-secrets.h)."""

KEY_FILE = "/etc/goodix55b4/psk.hex"
_LEN = 32


def load_key_file(path):
    """(PSK, hash), or (None, None) if the file is missing or malformed.
    Other errors, such as a file only root can read, are raised."""
    try:
        with open(path) as f:
            psk, psk_hash = (bytes.fromhex(line) for line in f.read().split("\n")[:2])
    except (FileNotFoundError, ValueError):
        return None, None
    if len(psk) != _LEN or len(psk_hash) != _LEN:
        return None, None
    return psk, psk_hash
