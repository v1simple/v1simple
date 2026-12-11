import hashlib
import time
import unittest
from copy import deepcopy
from types import SimpleNamespace
from unittest.mock import Mock

from android import AndroidControlError, AndroidDevice, AndroidObservationDeadline, parse_ui
from behavior_state import Incomplete
from jbv1 import PACKAGE, SELECTED_APP_BUILD, _selector
from jbv1_profiles import Navigation, _menu_layout


def exercise(action, source, raw, xml, *, alter=None, fail_renewal=False, different_context=False, frames=(), first_success=False):
    action, source = deepcopy(action), deepcopy(source)
    before = deepcopy(source)
    snap = SimpleNamespace(raw_xml=xml, nodes=parse_ui(xml), boot_id=source["boot_id"],
                           foreground_activity=source["foreground_activity"], observer_apk_sha256=source["observer_apk_sha256"], host_start_ns=action["host_bounds_ns"][1]+1)
    if alter:
        alter(action)
    error = AndroidControlError(action["error_code"], action["control_receipt"], snapshot=snap,
        host_start_ns=action["host_bounds_ns"][0], host_end_ns=action["host_bounds_ns"][1], raw_control_response=raw)
    driver = SimpleNamespace(actions=[], observations=[source], boot_id=source["boot_id"],session_id=source["session_id"],
        device=SimpleNamespace(observer_apk_sha256=source["observer_apk_sha256"],snapshot=Mock(return_value=snap)))
    driver.read_fields = Mock(side_effect=lambda current: {**source["fields"], **getattr(current, "fields", {})})
    driver._record = Mock()
    calls = []
    selected = iter(frames)
    def click(name, selector, *, snapshot_ready, deadline_ns):
        for _ in range(16):
            current = SimpleNamespace(**vars(driver.device.snapshot()))
            if frames:
                current.nodes, current.fields = next(selected)
            if different_context and calls:
                current.fields = {"programming_profile_label": "Changed"}
            if snapshot_ready(current):
                break
        else:
            raise AndroidObservationDeadline("target_did_not_settle_before_click")
        calls.append(name)
        if first_success:
            return {"bounds": list(_menu_layout(current.nodes, selector)[0])}
        if len(calls) == 1:
            driver.actions.append(action)
            raise error
        if fail_renewal:
            raise error
        return {"result":"admitted"}
    driver.semantic_click = click
    nav = SimpleNamespace(driver=driver,runner=SimpleNamespace(pump=lambda:None,replay=None),save=Mock())
    token = SELECTED_APP_BUILD.set(("2026.11.30","2026113000"))
    try:
        try:
            result = Navigation.open_connected_menu(nav,before,time.monotonic_ns()+1_000_000_000)
        except (AndroidControlError,AndroidObservationDeadline,Incomplete) as exc:
            result = type(exc).__name__
    finally:
        SELECTED_APP_BUILD.reset(token)
    return result, calls, driver.device.snapshot.call_count


def synthetic():
    from xml.etree.ElementTree import Element, SubElement, tostring
    tree=Element("hierarchy")
    SubElement(tree,"node", {"package":PACKAGE,"resource-id":PACKAGE+":id/ivSettings","bounds":"[12,20][50,64]",
        "class":"android.widget.ImageView","text":"","content-desc":"","visible-to-user":"true","enabled":"true","clickable":"true"})
    xml=tostring(tree,encoding="unicode")
    sha=hashlib.sha256(xml.encode()).hexdigest()
    receipt=dict(action_attempted="false",accepted="unknown",before_ns="0",action_start_ns="0",action_end_ns="0",
                 control_error="target_not_unique",request="a"*32)
    raw="\n".join(f"INSTRUMENTATION_RESULT: {k}={v}" for k,v in receipt.items())+"\nINSTRUMENTATION_CODE: 0"
    receipt.update(response_admitted=True,control_action="click",input_method="semantic_click",control_protocol="4",
                   control_version="1.15",action_id="16",target_role="anchor",observer_apk_sha256="f"*64)
    fields=dict(screen="v1", connected=True,has_alert=False, device_generation="GN2",profiles_menu_visible=False,
                programming_profile_label="Unknown",app_info="2026.11.30 v4.1038")
    source=dict(source_id="ui-001",boot_id="tablet",session_id="session",observer_apk_sha256="f"*64,fields=fields,
                foreground_activity=PACKAGE+"/.V1Screen",ui_xml_sha256=sha,host_bounds_ns=[1,3])
    action=dict(kind="open_profiles_menu",outcome="error",input_method="semantic_click",error_code="controller_rejected_or_uncertain",
                session_id="session",boot_id="tablet",host_bounds_ns=[4,8],source_id="ui-001",control_receipt=receipt,
                raw_source={"sha256":sha,"host_bounds_ns":[1,3]},raw_control_response={"sha256":hashlib.sha256(raw.encode()).hexdigest()},
                target={"resource_id":PACKAGE+":id/ivSettings","bounds":[12,20,50,64]})
    return action,source,raw,xml


class ProfileMenuTest(unittest.TestCase):
    def test_authenticated_zero_input_requires_two_new_screen_observations(self):
        outcome,calls,reads=exercise(*synthetic())
        self.assertEqual(({"result":"admitted"},["open_profiles_menu","open_profiles_menu_after_zero_input"],4),(outcome,calls,reads))

    def test_changed_input_or_other_control_never_retries(self):
        for field,value in (("action_attempted","true"),("accepted","true"),("response_admitted",False),
                            ("action_start_ns","1"),("request","unexpected"),("control_error","target_changed")):
            with self.subTest(field=field):
                outcome,calls,reads=exercise(*synthetic(),alter=lambda a:a["control_receipt"].update({field:value}))
                self.assertEqual(("AndroidControlError",1,2),(outcome,len(calls),reads))
        for edit in (lambda a:a.update(kind="save_profile"),lambda a:a.update(boot_id="other"),
                     lambda a:a["target"].update(resource_id=PACKAGE+":id/btSave"),
                     lambda a:a["raw_control_response"].update(sha256="0"*64)):
            self.assertEqual(["open_profiles_menu"], exercise(*synthetic(),alter=edit)[1])

    def test_first_click_waits_for_menu_to_clear_visible_address_even_during_alert(self):
        action, source, raw, xml = synthetic()
        def frame(bounds, address="", banner="", **fields):
            layout = xml.replace("[12,20][50,64]",bounds)
            for item, text, rect in (("tvLocationAddress", address, "[100,90][180,100]"),
                                     ("tvStatus",banner,"[15,15][30,30]")):
                if text:
                    layout=layout.replace("</hierarchy>",f'<node package="{PACKAGE}" resource-id="{PACKAGE}:id/{item}"'
                        f' text="{text}" bounds="{rect}" visible-to-user="true" /></hierarchy>')
            return parse_ui(layout),fields
        rows = [frame("[12,72][50,96]", banner="V1 ONLINE"),
                frame("[12,72][50,96]", "example",has_alert=True),
                frame("[12,72][50,96]", "example",has_alert=True),
                frame("[12,45][50,82]", "example",has_alert=True),
                frame("[12,45][50,82]", "changed address",has_alert=True)]
        self.assertEqual(({"bounds":[12,45,50,82]},["open_profiles_menu"],5),
                         exercise(action,source,raw,xml,frames=rows,first_success=True))
        self.assertEqual(("AndroidObservationDeadline",[],16),
                         exercise(action,source,raw,xml,frames=[rows[1]]*16,first_success=True))

    def test_missing_location_does_not_block_a_stable_menu(self):
        self.assertEqual(({"bounds":[12,20,50,64]},["open_profiles_menu"],2),exercise(*synthetic(),first_success=True))

    def test_android_click_selects_only_the_approved_snapshot(self):
        dev = object.__new__(AndroidDevice)
        dev.observation_backend, dev.timeout_s, dev._clock_ns = "observer", 1, lambda: 100
        first, second = Mock(), Mock()
        dev.snapshot = Mock(side_effect=[first,second])
        class Selected(Exception):
            pass
        second.select_unique.side_effect=Selected()
        selector=_selector("ivSettings",clickable=True)
        with self.assertRaises(Selected):
            dev.semantic_click(selector,snapshot_ready=lambda snap:snap is second,deadline_ns=200)
        first.select_unique.assert_not_called()
        second.select_unique.assert_called_once_with(selector,before_control=True)

    def test_fresh_context_and_second_refusal(self):
        outcome,calls,reads=exercise(*synthetic(),different_context=True)
        self.assertEqual(("Incomplete",1,3),(outcome,len(calls),reads))
        outcome,calls,reads=exercise(*synthetic(),fail_renewal=True)
        self.assertEqual(("AndroidControlError",2,4),(outcome,len(calls),reads))


if __name__ == "__main__":
    unittest.main()
