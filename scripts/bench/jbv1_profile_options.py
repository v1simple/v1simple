"""Selected captioned Gen2 checkbox routes, with immutable byte mappings.

The registry is deliberately smaller than the complete editor reader. A logical
widget that can be read offscreen does not thereby authorize native input.
"""
from __future__ import annotations

from dataclasses import asdict, dataclass
from types import MappingProxyType


@dataclass(frozen=True, slots=True)
class ProfileOption:
    key: str
    control: str
    caption: str
    byte_index: int
    bit: int
    inverse: bool
    field: str
    label: str

    def value(self, user_bytes):
        require_option(self)
        values = _bytes(user_bytes)
        return bool(values[self.byte_index] & (1 << self.bit)) is not self.inverse

    def target(self, user_bytes, enabled):
        require_option(self)
        return _set_bit(user_bytes, self.byte_index, self.bit, enabled, inverse=self.inverse)

    def record(self):
        require_option(self)
        return asdict(self)


LASER = ProfileOption("laser", "cbLaser", "Laser", 0, 3, False, "laser_enabled", "front Laser")
KA_BAND = ProfileOption("ka-band", "cbKaBand", "Ka", 0, 2, False, "ka_enabled", "Ka Band")
PHOTO_VERIFIER = ProfileOption("photo-verifier", "cbPhotoVerifier", "Photo Verifier", 3, 7, True,
                               "photo_verifier_enabled", "Photo Verifier")
MRCT = ProfileOption("mrct", "cbMRCT", "MRCT", 2, 7, True, "mrct_enabled", "MRCT")
REDFLEX_HALO = ProfileOption("redflex-halo", "cbRedflexHalo", "Redflex Halo", 3, 4, True,
                            "redflex_halo_enabled", "Redflex Halo")
OPTIONS = MappingProxyType({option.key: option for option in (LASER, KA_BAND, PHOTO_VERIFIER, MRCT, REDFLEX_HALO)})


def _bytes(values):
    if type(values) is not list or len(values) != 6 or any(type(n) is not int or not 0 <= n <= 255 for n in values):
        raise ValueError("profile option requires all six typed user bytes")
    return values.copy()


def _set_bit(values, byte_index, bit, enabled, *, inverse):
    """Typed encoding shared by direct and inverse checkbox mappings."""
    result = _bytes(values)
    if (type(byte_index) is not int or not 0 <= byte_index < 6 or type(bit) is not int or not 0 <= bit < 8
            or type(enabled) is not bool or type(inverse) is not bool):
        raise ValueError("profile checkbox mapping and state must be typed")
    mask = 1 << bit
    result[byte_index] = result[byte_index] | mask if enabled is not inverse else result[byte_index] & ~mask
    return result


def require_option(option):
    # Identity prevents a copied/forged descriptor from admitting unselected UI.
    if type(option) is not ProfileOption or OPTIONS.get(option.key) is not option:
        raise ValueError("profile option is not a selected captioned native route")
    return option


def select_option(key):
    if type(key) is not str or key not in OPTIONS:
        raise ValueError("unknown profile option; only selected captioned native routes are admitted")
    return OPTIONS[key]


def record_matches(value, option):
    require_option(option)
    expected = option.record()
    return (type(value) is dict and value.keys() == expected.keys()
            and all(type(value[key]) is type(item) and value[key] == item for key, item in expected.items()))
