"""Five finite Gen2 radio-choice byte mappings; no native input authority.

These descriptors are separate from the Boolean profile Owner/API. A visible
radio or an installed UI fallback does not make a reserved wire encoding valid.
"""
from dataclasses import dataclass
from types import MappingProxyType


@dataclass(frozen=True, slots=True)
class ChoiceState:
    key: str
    control: str
    caption: str
    encoding: int


@dataclass(frozen=True, slots=True)
class ProfileChoice:
    key: str
    radio_group: str
    byte_index: int
    shift: int
    width: int
    states: tuple[ChoiceState, ...]

    @property
    def mask(self):
        return ((1 << self.width) - 1) << self.shift

    def value(self, user_bytes):
        require_choice(self)
        values = _bytes(user_bytes)
        encoded = (values[self.byte_index] & self.mask) >> self.shift
        for state in self.states:
            if state.encoding == encoded:
                return state.key
        raise ValueError("reserved encoding for selected profile choice")

    def target(self, user_bytes, key):
        require_choice(self)
        values = _bytes(user_bytes)
        self.value(values)  # Never repair/normalize an unknown starting value.
        if type(key) is not str:
            raise ValueError("profile choice requires a canonical plain string key")
        state = next((state for state in self.states if state.key == key), None)
        if state is None:
            raise ValueError("choice key does not belong to this radio family")
        values[self.byte_index] = (values[self.byte_index] & ~self.mask) | (state.encoding << self.shift)
        return values

    def record(self):
        require_choice(self)
        return {"key": self.key, "radio_group": self.radio_group, "byte_index": self.byte_index,
            "shift": self.shift, "width": self.width, "mask": self.mask,
            "native_class": "android.widget.RadioButton",
            "states": [{"key": state.key, "control": state.control,
                "caption": state.caption, "encoding": state.encoding} for state in self.states]}


MUTED_VOLUME = ProfileChoice("muted-volume", "muted_volume", 0, 4, 1, (
    ChoiceState('lever', "rbMvLever", "Muted Volume", 1),
    ChoiceState('zero', "rbMvZero", "Zero Volume", 0)))
KA_SENSITIVITY = ProfileChoice("ka-sensitivity", "ka_sensitivity", 1, 6, 2, (
    ChoiceState('full', "rbKaSensFull", "Full", 3),
    ChoiceState('original', "rbKaSensOriginal", "Original", 2),
    ChoiceState('relaxed', "rbKaSensRelaxed", "Relaxed", 1)))
K_SENSITIVITY = ProfileChoice("k-sensitivity", "k_sensitivity", 2, 5, 2, (
    ChoiceState('full', "rbKSensFull", "Full", 2),
    ChoiceState('original', "rbKSensOriginal", "Original", 3),
    ChoiceState('relaxed', "rbKSensRelaxed", "Relaxed", 1)))
X_SENSITIVITY = ProfileChoice("x-sensitivity", "x_sensitivity", 3, 0, 2, (
    ChoiceState('full', "rbXSensFull", "Full", 2),
    ChoiceState('original', "rbXSensOriginal", "Original", 3),
    ChoiceState('relaxed', "rbXSensRelaxed", "Relaxed", 1)))
AUTO_MUTE = ProfileChoice("auto-mute", "auto_mute", 2, 3, 2, (
    ChoiceState('off', "rbAutoMuteOff", "Off", 3),
    ChoiceState('on', "rbAutoMuteOn", "On", 2),
    ChoiceState('advanced', "rbAutoMuteAdvanced", "Advanced", 1)))
CHOICES = MappingProxyType({choice.key: choice for choice in (
    MUTED_VOLUME, KA_SENSITIVITY, K_SENSITIVITY, X_SENSITIVITY, AUTO_MUTE)})


def _bytes(values):
    if type(values) is not list or len(values) != 6 or any(type(value) is not int or not 0 <= value <= 255 for value in values):
        raise ValueError("profile choice requires all six typed user bytes")
    return values.copy()


def require_choice(choice):
    if type(choice) is not ProfileChoice or type(choice.key) is not str or CHOICES.get(choice.key) is not choice:
        raise ValueError("profile choice is not a selected immutable mapping")
    return choice


def select_choice(key):
    if type(key) is not str or key not in CHOICES:
        raise ValueError("unknown profile radio family")
    return CHOICES[key]


def record_matches(value, choice):
    require_choice(choice)
    def same(left, right):
        if type(left) is not type(right):
            return False
        if type(right) is dict:
            return left.keys() == right.keys() and all(same(left[key], item) for key, item in right.items())
        if type(right) is list:
            return len(left) == len(right) and all(same(a, b) for a, b in zip(left, right))
        return left == right
    return same(value, choice.record())
