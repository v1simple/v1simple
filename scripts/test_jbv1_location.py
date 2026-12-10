"""Exercise the release tablet's GPS setup and restoration without a live device."""

from pathlib import Path
import sys
import unittest
from unittest.mock import Mock

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
from jbv1_location import FIXED_STATIONARY, Incomplete, jacksonville_location


class LocationFixtureTests(unittest.TestCase):
    def exercise(self, failure=None):
        names = ("gps", "network", "fused")
        mocked, fixes = set(), {}
        mode = "deny"
        device = Mock()

        def shell(args):
            nonlocal mode
            if args[1:3] == ["dumpsys", "location"]:
                return "".join(
                    f"    {name} provider{' [mock]' if name in mocked else ''}:\n"
                    f"      last location={fixes.get(name, 'null')}\n" for name in names)
            if args[2] == "appops":
                if args[3] == "get":
                    return "No operations.\nDefault mode: deny" if mode == "deny" else f"MOCK_LOCATION: {mode}"
                mode = args[-1]
                return ""
            operation, name = args[4:6]
            if operation == "add-test-provider":
                self.assertEqual(mode, "allow")
                mocked.add(name)
            elif operation == "remove-test-provider":
                mocked.remove(name)
                fixes.pop(name, None)
            elif operation == "set-test-provider-location":
                if failure == "inject" and name == "fused":
                    raise Incomplete("injected failure")
                fixes[name] = f"Location[{name} {args[7]} hAcc=3 mock]"
            else:
                self.assertEqual(operation, "set-test-provider-enabled")
            return ""

        device._text.side_effect = shell
        def run():
            with jacksonville_location(device) as check:
                check()
                self.assertTrue(FIXED_STATIONARY.get())
                self.assertEqual(mocked, set(names))
                self.assertEqual(set(fixes), set(names))
                if failure == "case":
                    raise Incomplete("injected failure")
        if failure:
            with self.assertRaisesRegex(Incomplete, "injected failure"):
                run()
        else:
            run()
        self.assertEqual((mocked, fixes, mode), (set(), {}, "deny"))
        self.assertFalse(FIXED_STATIONARY.get())

    def test_fix_and_return(self):
        for failure in (None, "inject", "case"):
            with self.subTest(failure=failure):
                self.exercise(failure)
