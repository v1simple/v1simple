"""Typed finite radio mappings; native capability remains separately qualified."""
from copy import deepcopy
from dataclasses import FrozenInstanceError, replace
from enum import Enum
import json
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
import jbv1_profile_choices as c

BASE=list(bytes.fromhex('7FFFFFFFFFFF'))
LITERALS={
    'muted-volume':{'lever':'7FFFFFFFFFFF','zero':'6FFFFFFFFFFF'},
    'ka-sensitivity':{'full':'7FFFFFFFFFFF','original':'7FBFFFFFFFFF','relaxed':'7F7FFFFFFFFF'},
    'k-sensitivity':{'full':'7FFFDFFFFFFF','original':'7FFFFFFFFFFF','relaxed':'7FFFBFFFFFFF'},
    'x-sensitivity':{'full':'7FFFFFFEFFFF','original':'7FFFFFFFFFFF','relaxed':'7FFFFFFDFFFF'},
    'auto-mute':{'off':'7FFFFFFFFFFF','on':'7FFFF7FFFFFF','advanced':'7FFFEFFFFFFF'},
}


class ChoiceTests(unittest.TestCase):
    def test_independent_literal_sixbyte_targets_roundtrip_every_selected_choice(self):
        for choice in c.CHOICES.values():
            for state in choice.states:
                with self.subTest(family=choice.key,state=state.key):
                    expected=list(bytes.fromhex(LITERALS[choice.key][state.key]))
                    actual=choice.target(BASE,state.key)
                    self.assertEqual(actual,expected)
                    self.assertEqual(choice.value(actual),state.key)
                    self.assertIs(type(choice.value(actual)),str)
                    self.assertEqual(choice.target(BASE,json.loads(json.dumps(state.key))),expected)
                    self.assertEqual(choice.target(actual,choice.value(BASE)),BASE)
                    self.assertEqual(BASE,list(bytes.fromhex('7FFFFFFFFFFF')))

    def test_every_nonowned_bit_is_preserved_and_inputs_are_never_modified(self):
        for choice in c.CHOICES.values():
            for byte in range(6):
                for bit in range(8):
                    if byte==choice.byte_index and (1<<bit)&choice.mask:continue
                    original=BASE.copy();original[byte]^=1<<bit
                    for state in choice.states:
                        target=choice.target(original,state.key)
                        self.assertEqual(choice.value(target),state.key)
                        self.assertTrue(all((left^right)&(255^choice.mask if i==choice.byte_index else 255)==0
                            for i,(left,right)in enumerate(zip(original,target))))
                    self.assertEqual(original[byte],BASE[byte]^(1<<bit))

    def test_reserved_zero_is_refused_in_value_and_target_instead_of_installed_ui_defaulting(self):
        for choice in c.CHOICES.values():
            if choice.width==1:continue
            reserved=BASE.copy();reserved[choice.byte_index]&=~choice.mask
            with self.subTest(family=choice.key),self.assertRaisesRegex(ValueError,'reserved'):
                choice.value(reserved)
            for state in choice.states:
                with self.assertRaisesRegex(ValueError,'reserved'):choice.target(reserved,state.key)

    def test_six_bytes_and_plain_string_keys_require_exact_types_and_known_family_membership(self):
        invalid=[None,bytes(BASE),tuple(BASE),BASE[:-1],BASE+[0],['127',*BASE[1:]],
            [True,*BASE[1:]],[-1,*BASE[1:]],[256,*BASE[1:]],[127.0,*BASE[1:]]]
        class Foreign(Enum):FULL='full'
        class StringSubclass(str):pass
        for choice in c.CHOICES.values():
            for raw in invalid:
                with self.subTest(family=choice.key,raw=raw),self.assertRaises(ValueError):choice.value(raw)
                with self.assertRaises(ValueError):choice.target(raw,choice.states[0].key)
            for key in (True,0,None,'Full','',Foreign.FULL,StringSubclass(choice.states[0].key)):
                with self.assertRaises(ValueError):choice.target(BASE,key)
            foreign=next(key for key in ('lever','zero','full','original','relaxed','off','on','advanced') if key not in [state.key for state in choice.states])
            with self.assertRaises(ValueError):choice.target(BASE,foreign)

    def test_registry_identity_freezes_descriptors_and_nested_record_types(self):
        for choice in c.CHOICES.values():
            self.assertIs(c.select_choice(choice.key),choice)
            record=choice.record();self.assertTrue(c.record_matches(json.loads(json.dumps(record)),choice))
            for forged in (replace(choice),deepcopy(choice),replace(choice,byte_index=5)):
                for method in (lambda:forged.value(BASE),lambda:forged.target(BASE,choice.states[0].key),forged.record):
                    with self.assertRaises(ValueError):method()
            with self.assertRaises(FrozenInstanceError):choice.shift=0
            for altered in ({**record,'mask':True},{**record,'unknown':0},
                    {**record,'states':tuple(record['states'])}):
                self.assertFalse(c.record_matches(altered,choice))
            altered=deepcopy(record);altered['states'][0]['encoding']=True
            self.assertFalse(c.record_matches(altered,choice))
            altered=deepcopy(record);altered['states'][0]['control']='rbWrong'
            self.assertFalse(c.record_matches(altered,choice))
            record['states'][0]['caption']='Changed'
            self.assertNotEqual(record,choice.record())
        with self.assertRaises(TypeError):c.CHOICES['foreign']=c.MUTED_VOLUME
        for key in ('Full','ka_sensitivity','unknown',True,0,None):
            with self.assertRaises(ValueError):c.select_choice(key)


if __name__ == "__main__":
    unittest.main()
