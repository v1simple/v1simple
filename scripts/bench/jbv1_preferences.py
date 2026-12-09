"""Preserving app-preference cases inside the existing admitted bench runner."""
from __future__ import annotations

import json
from pathlib import Path
import time

from android import AndroidControlError, AndroidDevice, AndroidObservationDeadline, Selector
from behavior_state import Incomplete, atomic_json
from jbv1 import (Jbv1Driver, PACKAGE, RECOVERY_FILE as APP_RECOVERY_FILE, SELECTED_APP_BUILD, SUPPORTED_CORE_PACKAGES,
                  _disconnected_main, _identity, _prepare_awake, _selector)
from jbv1_settings import (FIELD_TITLES, RECOVERY_FILE, SettingsJournal,
                           read_mute_action_dialog, read_settings_page)


CHECKS = ("jbv1_preferences", "jbv1_settings_restoration", "jbv1_android_restoration")


def _title(text):
    return Selector(package=PACKAGE,resource_id="android:id/title",text=text,visible=True)


def _fields(ui):
    if _disconnected_main(ui):
        return {"screen":"main","connected":False}
    for screen,reader in (("v1_settings",read_settings_page),("mute_action_dialog",read_mute_action_dialog)):
        try:
            return {"screen":screen,**reader(ui)}
        except Incomplete:
            pass
    return {"screen":"navigation","foreground_activity":ui.foreground_activity}


def _binding(runner, device, ui):
    info,app = device.info(),device.package_info(PACKAGE)
    if (app.version_name, app.version_code) not in SUPPORTED_CORE_PACKAGES or info.boot_id != ui.boot_id:
        raise Incomplete("JBV1 preference adapter version or Android boot changed")
    return {"identity":_identity(runner.expected),"serial":info.serial,"boot_id":info.boot_id,
            "package":PACKAGE,"version_name":app.version_name,"version_code":app.version_code,
            "observation_backend":ui.observation_backend,"observer_apk_sha256":ui.observer_apk_sha256}


class _Navigation:
    def __init__(self, runner, device, driver, proof, path):
        self.runner,self.device,self.driver = runner,device,driver
        self.proof,self.path = proof,path

    def save(self):
        atomic_json(self.path,self.proof)

    def wait(self,label,predicate,*,timeout_s=30):
        deadline = time.monotonic_ns()+int(timeout_s*1e9)
        while time.monotonic_ns() < deadline:
            before = time.monotonic_ns()
            try:
                ui = self.device.snapshot(deadline_ns=deadline)
            except AndroidObservationDeadline:
                break
            self.driver._record(ui,label)
            self.runner.pump()
            if predicate(ui):
                return before,ui
        raise Incomplete("JBV1 preference navigation or value was not freshly observed within its deadline")

    def anchor(self,selector,label):
        return self.wait(label,lambda ui:sum(selector.matches(node) for node in ui.nodes) == 1)

    def click(self,label,selector,**parameters):
        self.anchor(selector,"before_"+label)
        return self.driver.semantic_click(label,selector,**parameters)

    def page(self):
        def complete(ui):
            try:
                read_settings_page(ui)
                return True
            except Incomplete:
                return False
        return self.wait("v1_settings",complete)

    def enter_from_main(self):
        self.wait("disconnected_main",_disconnected_main)
        self.click("open_menu",_selector("btOptions",text="Menu",clickable=True))
        self.click("open_settings",_selector("tvSettings",text="Settings",clickable=True))
        self.click("general",_title("General"),clickable_ancestor=True)
        self.click("v1_preferences",_title("V1"),clickable_ancestor=True)
        return self.page()

    def open_choices(self):
        self.click("open_mute_action",_title(FIELD_TITLES["v1_mute_button_action"]),clickable_ancestor=True)
        def complete(ui):
            try:
                read_mute_action_dialog(ui)
                return True
            except Incomplete:
                return False
        return self.wait("mute_action_choices",complete)

    def cold_main(self,label):
        before = self.device.process_state(PACKAGE)
        start = time.monotonic_ns()
        self.device.force_stop(PACKAGE)
        stopped = self.device.process_state(PACKAGE)
        event = {"label":label,"host_start_ns":start,"before":before,"stopped":stopped}
        self.proof["lifecycle"].append(event)
        self.save()
        if stopped["pid"] is not None or stopped["returncode"] != 1:
            raise Incomplete("JBV1 process did not stop before persistent preference verification")
        self.device.launch(PACKAGE)
        after = self.device.process_state(PACKAGE)
        event.update(after=after,host_end_ns=time.monotonic_ns())
        self.save()
        if (after["pid"] is None or after["returncode"] != 0
                or before["pid"] is not None and before["pid"] == after["pid"]):
            raise Incomplete("JBV1 cold launch did not establish a new actual process")
        return self.wait(label+"_main",_disconnected_main)

    def change(self,owner,binding,field,target,*,restoring=False):
        before,ui = self.page()
        intent = owner.intent(field,target,ui,binding=binding,after_ns=before,restoring=restoring)
        if field == "v1_priority_enabled":
            action = self.driver.semantic_click("priority_preference",_title(FIELD_TITLES[field]),value=target,
                expected_checked=intent["before"],checkable_target=True)
        else:
            before,ui = self.open_choices()
            authorization = owner.authorize_enum_dialog(intent["id"],ui,binding=binding,after_ns=before)
            selector = Selector(package=PACKAGE,resource_id=authorization["resource_id"],text=authorization["text"],
                class_name="android.widget.CheckedTextView",visible=True,checked=False)
            context = tuple(Selector(**item) for item in authorization["context"])
            try:
                action = self.driver.validated_touch("mute_action_preference", selector, value=target,
                                                     expected_checked=False, context=context)
            except AndroidControlError as exc:
                receipt = exc.control_receipt
                if not (exc.code == "controller_rejected_or_uncertain" and receipt.get("response_admitted") is True
                        and receipt.get("control_action") == "validated_touch"
                        and receipt.get("control_error") == "target_not_unique"
                        and receipt.get("action_attempted") == "false"
                        and receipt.get("down_attempts") == receipt.get("up_attempts") == "0"):
                    raise
                original = read_mute_action_dialog(ui)
                _, fresh = self.wait("mute_action_dialog_after_zero_input",
                                     lambda current: read_mute_action_dialog(current) == original)
                if _binding(self.runner, self.device, fresh) != binding:
                    raise Incomplete("JBV1 preference binding changed after the zero-input refusal")
                action = self.driver.validated_touch("mute_action_preference", selector, value=target,
                                                     expected_checked=False, context=context)
        def intended(ui):
            try:
                return read_settings_page(ui)["values"][field] == target
            except Incomplete:
                return False
        _,after = self.wait("preference_readback",intended)
        result = owner.readback(intent["id"],after,binding=binding,action=action,after_ns=action["host_bounds_ns"][1])
        self.proof["readbacks"].append(result)
        self.save()
        return result


def run_preferences(runner):
    """Capture original app settings, then change the two selected fields once."""
    if runner.journal is None:
        raise Incomplete("JBV1 preferences require the existing admitted DUT recovery owner")
    backend = getattr(runner.args,"android_observation","observer")
    sha = getattr(runner.args,"android_observer_apk_sha256",None)
    device = AndroidDevice.select(runner.args.android_serial,adb=runner.args.adb or "adb",
                                  observation_backend=backend,observer_apk_sha256=sha)
    info,app = device.info(),device.package_info(PACKAGE)
    if (app.version_name, app.version_code) not in SUPPORTED_CORE_PACKAGES:
        raise Incomplete("JBV1 preferences adapter has not been verified for this app version")
    if (app.version_name, app.version_code) != SELECTED_APP_BUILD.get():
        raise Incomplete("installed JBV1 differs from the selected app build")
    _prepare_awake(runner,device,info,backend=backend,observer_sha256=sha)
    device.launch(PACKAGE)
    initial = device.snapshot()
    if not _disconnected_main(initial):
        raise Incomplete("JBV1 preferences require the original disconnected Main screen")
    directory = Path(runner.directory)/"jbv1"
    directory.mkdir(mode=0o700,exist_ok=False)
    atomic_json(Path(runner.directory)/APP_RECOVERY_FILE,{"schema":1,"identity":_identity(runner.expected),
        "package":PACKAGE,"serial":info.serial,"adb":device.adb,"version_name":app.version_name,
        "version_code":app.version_code,"boot_id":info.boot_id,"observation_backend":backend,
        "observer_apk_sha256":sha,"baseline":{"connected":False,"foreground_activity":initial.foreground_activity},
        "settings_intents":[],"app_mute_intents":[],"restoration":"required","stage":"backed_up"})
    proof = {"schema":1,"scope":"selected Boolean and enum app preferences; no database or full app-data backup",
             "collection_completed":False,"readbacks":[],"lifecycle":[]}
    path = directory/"preferences.json"
    driver = Jbv1Driver(device,directory/"preferences-android",session_id="preferences-"+str(time.monotonic_ns()),
                        package=PACKAGE,read_fields=_fields)
    driver._record(initial,"original_disconnected_main")
    navigation = _Navigation(runner,device,driver,proof,path)
    navigation.save()
    runner.plan["jbv1"] = {"proof_file":"jbv1/preferences.json","scope":proof["scope"]}
    atomic_json(Path(runner.directory)/"observations.json",runner.plan)
    try:
        navigation.enter_from_main()
        _,choices_ui = navigation.open_choices()
        choices = read_mute_action_dialog(choices_ui)
        navigation.click("cancel_mute_action",Selector(package=PACKAGE,resource_id="android:id/button2",text="CANCEL",visible=True))
        before,ui = navigation.page()
        binding = _binding(runner,device,ui)
        owner = SettingsJournal.create(runner.directory,binding=binding,baseline_snapshot=ui,after_ns=before,
            enum_choices={"v1_mute_button_action":choices["options"]})
        if choices["selected"] != owner.baseline["fields"]["values"]["v1_mute_button_action"]:
            raise Incomplete("JBV1 mute-action dialog and baseline page disagree")
        proof["baseline"] = owner.baseline
        navigation.save()
        original = owner.baseline["fields"]["values"]
        navigation.change(owner,binding,"v1_priority_enabled",not original["v1_priority_enabled"])
        targets = [option for option in choices["options"] if option != original["v1_mute_button_action"]]
        if len(targets) != 1:
            raise Incomplete("JBV1 selected mute-action scope requires exactly two observed choices")
        navigation.change(owner,binding,"v1_mute_button_action",targets[0])
        navigation.cold_main("changed_preferences_persistence")
        before,ui = navigation.enter_from_main()
        proof["intended_persistence"] = owner.verify_intended(ui,binding=binding,after_ns=before)
        proof["collection_completed"] = True
        navigation.save()
    except BaseException as exc:
        proof["error"] = type(exc).__name__
        navigation.save()
        raise
    return [{"check":"jbv1_preferences","result":"PASS","evidence":"jbv1/preferences.json",
             "scope":proof["scope"],"readbacks":proof["readbacks"]}]


def restore_preferences(runner):
    """Recover owned values, reread after actual reopening and a cold restart."""
    path = Path(runner.directory)/RECOVERY_FILE
    if not path.exists():
        return "not_needed"
    saved = json.loads(path.read_text())
    original = saved["binding"]
    app_recovery = json.loads((Path(runner.directory)/APP_RECOVERY_FILE).read_text())
    device = AndroidDevice.select(original["serial"],adb=app_recovery["adb"],
        observation_backend=original["observation_backend"],observer_apk_sha256=original["observer_apk_sha256"])
    # Verify immutable identity before any cleanup input, including force-stop.
    info,app = device.info(),device.package_info(PACKAGE)
    current = {**original,"identity":_identity(runner.expected),"serial":info.serial,"boot_id":info.boot_id,
               "version_name":app.version_name,"version_code":app.version_code}
    owner = SettingsJournal.load(runner.directory,binding=current)
    directory = Path(runner.directory)/"jbv1"
    proof_path = directory/("preferences-restoration-"+str(time.monotonic_ns())+".json")
    proof = {"schema":1,"scope":"original selected and unrelated observed app preferences",
             "readbacks":[],"lifecycle":[],"restoration":"required"}
    driver = Jbv1Driver(device,directory/("preferences-recovery-"+str(time.monotonic_ns())),
        session_id="preferences-recovery-"+str(time.monotonic_ns()),package=PACKAGE,read_fields=_fields)
    navigation = _Navigation(runner,device,driver,proof,proof_path)
    navigation.save()
    try:
        navigation.cold_main("recovery_entry")
        before,ui = navigation.enter_from_main()
        plan = owner.recovery_plan(ui,binding=current,after_ns=before)
        for change in plan:
            navigation.change(owner,current,change["field"],change["target"],restoring=True)
        navigation.click("settings_home",_selector("miHome",content_desc="Home",clickable=True))
        navigation.wait("settings_root_or_main",lambda ui:_disconnected_main(ui) or any(
            _title("General").matches(node) for node in ui.nodes))
        # Settings-home behavior is itself an unrelated user preference. Read
        # its actual destination and navigate accordingly, without changing it.
        _,ui = navigation.wait("after_settings_home",lambda ui:True)
        if _disconnected_main(ui):
            before,ui = navigation.enter_from_main()
        else:
            navigation.click("reopen_general",_title("General"),clickable_ancestor=True)
            navigation.click("reopen_v1",_title("V1"),clickable_ancestor=True)
            before,ui = navigation.page()
        owner.verify_restored(ui,binding=current,after_ns=before,phase="reopened")
        navigation.cold_main("persistent_verification")
        before,ui = navigation.enter_from_main()
        proof["restoration"] = owner.verify_restored(ui,binding=current,after_ns=before,phase="restarted")
        if proof["restoration"] != "verified":
            raise Incomplete("JBV1 owned preference restoration remains unverified")
        navigation.cold_main("leave_original_main")
        navigation.save()
    except BaseException as exc:
        proof.update(error=type(exc).__name__,restoration="unverified")
        navigation.save()
        raise
    if not any(check.get("check") == "jbv1_settings_restoration" for check in runner.checks):
        runner.checks.append({"check":"jbv1_settings_restoration","result":"PASS", "scope":proof["scope"],
                              "evidence":str(proof_path.relative_to(runner.directory))})
    return "verified"
