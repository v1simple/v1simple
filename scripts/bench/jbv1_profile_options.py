"""Selected Gen2 checkbox and radio routes, with immutable byte mappings.

The registry is deliberately smaller than the complete editor reader. A logical
widget that can be read offscreen does not thereby authorize native input.
"""
from __future__ import annotations

from dataclasses import asdict, dataclass
from types import MappingProxyType
from jbv1_profile_choices import (ProfileChoice, KA_SENSITIVITY, K_SENSITIVITY, X_SENSITIVITY,
                                  require_choice, record_matches as choice_record_matches)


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
KA_PRIORITY = ProfileOption("ka-priority", "cbKaPriority", "", 1, 4, True,
                            "ka_priority_enabled", "Ka Priority")
REAR_LASER = ProfileOption("rear-laser", "cbRearLaser", "", 1, 2, False,
                           "rear_laser_enabled", "Rear Laser")
FAST_LASER_DETECTION = ProfileOption("fast-laser-detection", "cbFastLaserDetection", "", 1, 5, False,
                                     "fast_laser_detection_enabled", "Fast Laser Detection")
STARTUP_SEQUENCE = ProfileOption("startup-sequence", "cbStartupSequence", "", 2, 0, False,
                                 "startup_sequence_enabled", "Startup Sequence")
RESTING_DISPLAY = ProfileOption("resting-display", "cbRestingDisplay", "", 2, 1, False,
                                "resting_display_enabled", "Resting Display")
BSM_PLUS = ProfileOption("bsm-plus", "cbBsmPlus", "", 2, 2, True,
                         "bsm_plus_enabled", "BSM Plus")
K_VERIFIER = ProfileOption("k-verifier", "cbKVerifier", "", 1, 1, False,
                           "k_verifier_enabled", "K Verifier")
KA_BAND = ProfileOption("ka-band", "cbKaBand", "Ka", 0, 2, False, "ka_enabled", "Ka Band")
PHOTO_VERIFIER = ProfileOption("photo-verifier", "cbPhotoVerifier", "Photo Verifier", 3, 7, True,
                               "photo_verifier_enabled", "Photo Verifier")
MRCT = ProfileOption("mrct", "cbMRCT", "MRCT", 2, 7, True, "mrct_enabled", "MRCT")
REDFLEX_HALO = ProfileOption("redflex-halo", "cbRedflexHalo", "Redflex Halo", 3, 4, True,
                            "redflex_halo_enabled", "Redflex Halo")
REDFLEX_NK7 = ProfileOption("redflex-nk7", "cbRedflexNK7", "Redflex NK7", 3, 5, True,
                           "redflex_nk7_enabled", "Redflex NK7")
DRIVESAFE_3D = ProfileOption("drivesafe-3d", "cbDriveSafe3D", "DriveSafe 3D", 3, 2, True,
                            "drivesafe_3d_enabled", "DriveSafe 3D")
DRIVESAFE_3DHD = ProfileOption("drivesafe-3dhd", "cbDriveSafe3DHD", "DriveSafe 3DHD", 3, 3, True,
                              "drivesafe_3dhd_enabled", "DriveSafe 3DHD")
EKIN = ProfileOption("ekin", "cbEkin", "Ekin", 3, 6, True, "ekin_enabled", "Ekin")
# These selected blank native CheckBoxes use one checked and four positive Save anchors.
REVEAL_OPTIONS = (RESTING_DISPLAY, BSM_PLUS, K_VERIFIER)
CHECKED_CONTEXT_OPTIONS = (KA_PRIORITY, REAR_LASER, FAST_LASER_DETECTION, STARTUP_SEQUENCE, *REVEAL_OPTIONS)
# These three source-backed controls share the unchanged IMF-off availability.
IMF_OFF_OPTIONS = (DRIVESAFE_3D, DRIVESAFE_3DHD, EKIN)
OPTIONS = MappingProxyType({option.key: option for option in (
    LASER, KA_BAND, *CHECKED_CONTEXT_OPTIONS, PHOTO_VERIFIER, MRCT, REDFLEX_HALO, REDFLEX_NK7, *IMF_OFF_OPTIONS)})


@dataclass(frozen=True, slots=True)
class ProfileChoiceOption:
    choice: ProfileChoice
    label: str

    @property
    def key(self):
        return self.choice.key

    @property
    def field(self):
        return self.choice.radio_group

    def value(self, user_bytes):
        require_option(self)
        return self.choice.value(user_bytes)

    def target(self, user_bytes, value):
        require_option(self)
        return self.choice.target(user_bytes, value)

    def record(self):
        require_option(self)
        return {"kind": "radio_choice", "label": self.label, "mapping": self.choice.record()}


# Auto Mute and Muted Volume remain mapping-only until their deeper Save
# contexts have been observed. The Boolean registry/API stays unchanged.
SENSITIVITY_OPTIONS = tuple(ProfileChoiceOption(choice, label) for choice, label in (
    (KA_SENSITIVITY, "Ka Sensitivity"), (K_SENSITIVITY, "K Sensitivity"), (X_SENSITIVITY, "X Sensitivity")))
CHOICE_OPTIONS = MappingProxyType({option.key: option for option in SENSITIVITY_OPTIONS})
SELECTABLE_KEYS = (*OPTIONS, *CHOICE_OPTIONS)


def valid_value(option, value):
    require_option(option)
    return (type(value) is str and any(state.key == value for state in option.choice.states)
            if type(option) is ProfileChoiceOption else type(value) is bool)


def other_values(option, original):
    if not valid_value(option, original):
        raise ValueError("selected profile original value is not canonical")
    return (tuple(state.key for state in option.choice.states if state.key != original)
            if type(option) is ProfileChoiceOption else (not original,))


def native_target(option, value):
    if not valid_value(option, value):
        raise ValueError("selected profile native value is not canonical")
    if type(option) is ProfileChoiceOption:
        state = next(state for state in option.choice.states if state.key == value)
        return state.control, state.caption, "android.widget.RadioButton", True
    return option.control, option.caption, "android.widget.CheckBox", value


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
    if type(option) is ProfileChoiceOption and CHOICE_OPTIONS.get(option.key) is option:
        require_choice(option.choice)
        return option
    if type(option) is not ProfileOption or OPTIONS.get(option.key) is not option:
        raise ValueError("profile option is not a selected native route")
    return option


def select_option(key):
    if type(key) is not str or key not in SELECTABLE_KEYS:
        raise ValueError("unknown profile option; only selected native routes are admitted")
    return OPTIONS[key] if key in OPTIONS else CHOICE_OPTIONS[key]


def record_matches(value, option):
    require_option(option)
    expected = option.record()
    if type(option) is ProfileChoiceOption:
        return (type(value) is dict and value.keys() == expected.keys()
                and type(value.get("kind")) is str and value["kind"] == "radio_choice"
                and type(value.get("label")) is str and value["label"] == option.label
                and choice_record_matches(value.get("mapping"), option.choice))
    return (type(value) is dict and value.keys() == expected.keys()
            and all(type(value[key]) is type(item) and value[key] == item for key, item in expected.items()))
