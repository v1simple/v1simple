"""Observe and restore the three Silent Ride band switches used in the alert matrix."""
from dataclasses import replace
import json
from pathlib import Path
import time

from android import AndroidDevice
from behavior_state import Incomplete, atomic_json
from jbv1 import Jbv1Driver, PACKAGE, _disconnected_main, _identity, _selector
from jbv1_preferences import _Navigation, _title
from jbv1_settings import _descendants, _original_nodes

JOURNAL = "jbv1-silent-ride.json"
BANDS = ("X band", "K band", "Laser")
BUILD = ("2026.11.30", "2026113000")


def read_settings(ui):
    nodes = _original_nodes(ui)
    def children_of(resource):
        found = [i for i, n in enumerate(nodes) if _selector(resource).matches(n)]
        if len(found) != 1:
            raise Incomplete("Silent Ride settings container is missing or ambiguous")
        return found[0], _descendants(nodes, found[0])
    _, toolbar = children_of("toolbar")
    if [nodes[i].text for i in toolbar if nodes[i].visible and nodes[i].text] != ["Auto mute control"]:
        raise Incomplete("JBV1 is outside Auto mute control")
    recycler, _ = children_of("recycler_view")
    band_values = {}
    threshold = None
    inside = False
    for i, row in enumerate(nodes):
        if row.parent_index != recycler or not row.visible:
            continue
        members = [nodes[j] for j in _descendants(nodes, i) if nodes[j].visible and nodes[j].package == PACKAGE]
        titles = [node for node in members if node.resource_id == "android:id/title"]
        if len(titles) != 1:
            continue
        title = titles[0].text
        if title == "OTHER AUTO MUTE RULES":
            break
        if title == "SILENT RIDE":
            inside = True
        if not inside:
            continue
        if title == "Silent Ride speed threshold":
            summaries = [n.text for n in members if n.resource_id == "android:id/summary"]
            if len(summaries) == 1:
                threshold = summaries[0]
        switches = [n for n in members if n.checkable]
        if switches:
            if (title in band_values or len(switches) != 1 or not switches[0].enabled
                    or switches[0].attributes.get("checked") not in {"true", "false"}):
                raise Incomplete("Silent Ride switch is ambiguous or unavailable")
            band_values[title] = switches[0].checked
    if not threshold or not set(BANDS) <= band_values.keys():
        raise Incomplete("Tablet did not expose all selected Silent Ride settings")
    return {"threshold": threshold, "switches": band_values}


def _navigation(runner, device, label):
    directory = Path(runner.directory) / "jbv1" / f"silent-ride-{label}-{time.monotonic_ns()}"
    driver = Jbv1Driver(device, directory, session_id=directory.name, package=PACKAGE,
                        read_fields=lambda ui: {"disconnected_main": _disconnected_main(ui)})
    return _Navigation(runner, device, driver, {}, directory/"navigation.json")


def _open(nav):
    nav.wait("disconnected_main", _disconnected_main)
    nav.click("menu", _selector("btOptions", text="Menu", clickable=True))
    nav.click("settings", _selector("tvSettings", text="Settings", clickable=True))
    nav.click("auto_mute_control", _title("Auto mute control"), clickable_ancestor=True)
    _, ui = nav.anchor(_title("Silent Ride speed threshold"), "silent_ride_settings")
    return read_settings(ui)


def _witness(nav, runner):
    row = nav.driver.observations[-1]
    return {"xml": str((nav.driver.directory/row["ui_xml_path"]).relative_to(runner.directory)),
            "sha256": row["ui_xml_sha256"], "boot_id": row["boot_id"],
            "activity": row["foreground_activity"]}


def _cold_main(nav):
    nav.device.force_stop(PACKAGE)
    if nav.device.process_state(PACKAGE)["pid"] is not None:
        raise Incomplete("JBV1 remained running during Silent Ride readback")
    nav.device.launch(PACKAGE)
    return nav.wait("cold_disconnected_main", _disconnected_main)[1]


def _set_band(nav, current, band, target):
    before = current["switches"][band]
    expected = {**current, "switches": {**current["switches"], band: target}}
    nav.driver.semantic_click("set_silent_ride_"+band.split()[0], replace(_title(band), clickable=True),
                              expected_checked=before, checkable_target=True, value=target)
    def matches(ui):
        try:
            return read_settings(ui) == expected
        except Incomplete:
            return False
    nav.wait("readback_"+band.split()[0], matches)
    return expected


def _binding(runner, device):
    info, app = device.info(), device.package_info(PACKAGE)
    if (app.version_name, app.version_code) != BUILD:
        raise Incomplete("Silent Ride settings require the qualified app build")
    return {"serial": info.serial, "boot_id": info.boot_id, "version": list(BUILD),
            "identity": _identity(runner.expected)}


def prepare(runner, device, mode):
    if mode not in {"installed", "unmuted"}:
        raise ValueError("Unknown Silent Ride test mode")
    nav = _navigation(runner, device, "setup")
    binding = _binding(runner, device)
    original = _open(nav)
    path = Path(runner.directory)/JOURNAL
    if path.exists():
        raise Incomplete("A prior Silent Ride change already owns this run directory")
    if not all(original["switches"][band] for band in BANDS):
        raise Incomplete("Installed profile must enable Silent Ride for X, K and Laser")
    saved = {"schema": 1, "mode": mode, "binding": binding, "original": original,
             "original_witness": _witness(nav, runner), "intents": [],
             "restoration": "required", "adb": device.adb,
             "observer_sha256": runner.args.android_observer_apk_sha256}
    atomic_json(path, saved)
    current = original
    if mode == "unmuted":
        for band in BANDS:
            saved["intents"].append(band)
            atomic_json(path, saved)
            current = _set_band(nav, current, band, False)
        _cold_main(nav)
        if _open(nav) != current:
            raise Incomplete("Cold Silent Ride fixture readback differs from the selected settings")
    saved["tested"] = current
    saved["tested_witness"] = _witness(nav, runner)
    atomic_json(path, saved)
    return _cold_main(nav)


def restore(runner):
    path = Path(runner.directory)/JOURNAL
    if not path.exists():
        return
    saved = json.loads(path.read_bytes())
    device = AndroidDevice.select(saved["binding"]["serial"], adb=saved["adb"],
                                  observation_backend="observer", observer_apk_sha256=saved["observer_sha256"])
    if (saved.get("schema") != 1 or _binding(runner, device) != saved["binding"]
            or saved["intents"] != list(BANDS[:len(saved["intents"])])):
        raise Incomplete("Silent Ride recovery no longer matches the original tablet or owned switches")
    nav = _navigation(runner, device, "return")
    _cold_main(nav)
    current = _open(nav)
    original = saved["original"]
    if (current["threshold"] != original["threshold"] or current["switches"].keys() != original["switches"].keys()
            or any(current["switches"][k] != v for k, v in original["switches"].items() if k not in saved["intents"])):
        raise Incomplete("An unowned Silent Ride setting changed")
    for band in reversed(saved["intents"]):
        if current["switches"][band] != original["switches"][band]:
            current = _set_band(nav, current, band, original["switches"][band])
    _cold_main(nav)
    restored = _open(nav)
    if restored != original:
        raise Incomplete("Cold Silent Ride readback differs from the original tablet settings")
    saved["restored_witness"] = _witness(nav, runner)
    _cold_main(nav)
    saved.update(restoration="verified", restored=restored)
    atomic_json(path, saved)


def muted_rows(ui, *, k_mhz=24199):
    """Read the alert identity and Silent Ride memo from the same native table row."""
    nodes = _original_nodes(ui)
    found = {"silent_ride_x": False, "silent_ride_k": False, "silent_ride_laser": False}
    labels = {"10.525": "x", f"{k_mhz / 1000:.3f}": "k", "laser": "laser"}
    for index, node in enumerate(nodes):
        if (node.class_name != "android.widget.TableRow" or node.parent_index is None or not node.visible
                or nodes[node.parent_index].resource_id != PACKAGE+":id/alertTable"):
            continue
        members = [nodes[i] for i in _descendants(nodes, index)]
        frequency = [n.text.casefold() for n in members if _selector("tvFreq").matches(n) and n.text]
        memo = [n.text for n in members if _selector("tvMuted").matches(n)]
        if len(frequency) == 1 and frequency[0] in labels and memo == ["Silent Ride"]:
            found["silent_ride_"+labels[frequency[0]]] = True
    return found


def verify_fixture(directory, mode):
    import hashlib
    from types import SimpleNamespace
    from android import parse_ui
    directory = Path(directory).resolve()
    saved = json.loads((Path(directory)/JOURNAL).read_bytes())
    original = saved["original"]
    if (mode not in {"installed", "unmuted"} or saved.get("mode") != mode
            or saved.get("binding", {}).get("version") != list(BUILD)
            or not all(original["switches"].get(k) is True for k in BANDS)):
        raise Incomplete("Alert receipt lacks its selected Silent Ride fixture")
    target = original if mode == "installed" else {
        **original, "switches": {**original["switches"], **dict.fromkeys(BANDS, False)}}
    if saved.get("tested") != target:
        raise Incomplete("Alert receipt lacks the selected native Silent Ride readback")
    for phase in ("original", "tested"):
        witness = saved[phase + "_witness"]
        source = (directory/witness["xml"]).resolve()
        if not source.is_relative_to(directory/"jbv1") or witness["boot_id"] != saved["binding"]["boot_id"]:
            raise Incomplete("Silent Ride readback belongs to a different run or boot")
        raw = source.read_bytes()
        if hashlib.sha256(raw).hexdigest() != witness["sha256"]:
            raise Incomplete("Recorded Silent Ride settings hierarchy changed")
        ui = SimpleNamespace(raw_xml=raw.decode(), nodes=parse_ui(raw.decode()), foreground_activity=witness["activity"])
        if read_settings(ui) != saved[phase]:
            raise Incomplete("Recorded Silent Ride switches differ from the raw settings hierarchy")
    return target
