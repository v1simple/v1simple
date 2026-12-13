#!/usr/bin/env python3
"""Android adapter regressions using a fake ADB boundary; no hardware access."""

from __future__ import annotations

import subprocess
import base64
import json
import hashlib
import io
import threading
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))

from android import (  # noqa: E402
    AndroidDevice, AndroidError, AndroidControlError, AndroidObservationError, AndroidObservationDeadline, AndroidObservationTransient,
    OBSERVER_PACKAGE, OBSERVER_VERSION, OBSERVER_VERSION_CODE, CONTROL_COMPONENT, STREAM_COMPONENT, POPUP_OBSERVER_COMPONENT, POPUP_CONTROL_COMPONENT,
    ClockProbe, ClockBridge, Selector, parse_ui,
)


BOOT = "12345678-1234-5678-1234-567812345678"
XML = ('<?xml version="1.0"?><hierarchy rotation="0">'
       '<node text="Mute" resource-id="example.app:id/mute" content-desc="Mute alert" '
       'package="example.app" class="android.widget.Button" enabled="true" '
       'clickable="true" checked="false" selected="false" bounds="[10,20][110,80]" />'
       '</hierarchy>')
FOREGROUND = "mResumedActivity: ActivityRecord{abc u0 example.app/.MainActivity t10}"
PNG = b"\x89PNG\r\n\x1a\nfixtureIEND\xaeB`\x82"


def popup_context():
    return tuple(Selector(package="example.app",resource_id="example.app:id/"+name,text=text,visible=True)
        for name,text in (("tvJBV1info","fixture 711"),("tvV1C","GN2"),
                          ("tvPriorityFrequency","34.700"),("tvPriorityBand","Ka band")))


def popup_fixture(selection):
    import xml.etree.ElementTree as ET
    def node(resource,cls,bounds,*,text="",window="80"):
        return {'package':'example.app','resource-id':resource,'class':cls,'text':text,'content-desc':'',
                'enabled':'true','visible-to-user':'true','password':'false','clickable':'false',
                'long-clickable':'false','checkable':'false','checked':'false','selected':'false',
                'bounds':bounds,'window-id':window,'actions':'4,8,64,16908342'}
    main=ET.Element('hierarchy',scope='focused_window')
    root=ET.SubElement(main,'node',node('','android.widget.FrameLayout','[0,0][400,600]'))
    for item in selection['context']:
        ET.SubElement(root,'node',node(item['resource_id'],'android.widget.TextView','[10,10][100,30]',text=item['text']))
    popup=ET.Element('hierarchy',scope='selected_popup_window')
    root=ET.SubElement(popup,'node',node('','android.widget.FrameLayout','[150,300][250,400]',window='81'))
    target=ET.SubElement(root,'node',node('example.app:id/rl','android.widget.RelativeLayout','[150,300][250,400]',window='81'))
    ET.SubElement(target,'node',node('','android.widget.ImageView','[150,300][250,400]',window='81'))
    a={'id':80,'type':1,'display_id':0,'layer':0,'active':True,'focused':True,'bounds':'[0,0][400,600]','root_package':'example.app'}
    p={'id':81,'type':1,'display_id':0,'layer':1,'active':False,'focused':False,'bounds':'[150,300][250,400]','root_package':'example.app'}
    binding={'anchor_window':a,'popup_window':p,'popup_nodes':[dict(n.attrib) for n in popup.iter('node')],
             'anchor_context':[{'selector':item,'attributes':dict(list(main.iter('node'))[index+1].attrib)}
                               for index,item in enumerate(selection['context'])]}
    enc=lambda value:base64.b64encode(value.encode()).decode()
    return {'anchor_xml_base64':enc(ET.tostring(main,encoding='unicode')),
            'popup_xml_base64':enc(ET.tostring(popup,encoding='unicode')),
            'popup_binding_base64':enc(json.dumps(binding)),'popup_inventory_base64':enc(json.dumps([p,a]))}


def renumber_popup(binding,offset):
    result=json.loads(json.dumps(binding))
    result['anchor_window']['id']+=offset
    result['popup_window']['id']+=offset
    for record in result['anchor_context']:
        record['attributes']['window-id']=str(result['anchor_window']['id'])
    for node in result['popup_nodes']:
        node['window-id']=str(result['popup_window']['id'])
    return result


class FakeAdb:
    def __init__(self):
        self.calls = []
        self.remote_files = {}
        self.devices = "List of devices attached\ntest-device device product:fixture\n"
        self.xml = XML
        self.boots = [BOOT]
        self.foregrounds = [FOREGROUND]
        self.uptimes = ["20.00 10.00", "20.25 10.00"]
        self.dump_status = b"UI hierchary dumped to: "
        self.dump_writes = True
        self.fail_args = None
        self.timeout_args = None
        self.png = PNG
        self.observer_version = OBSERVER_VERSION
        self.observer_code = OBSERVER_VERSION_CODE
        self.observer_path = "/data/app/~~fixture/org.v1simple.observer-fixture/base.apk"
        self.observer_hash = "a" * 64
        self.observer_overrides = {}
        self.observer_timeout = False
        self.observer_sequence = []
        self.observer_hashes = []
        self.control_overrides = {}
        self.control_timeout = False
        self.screen_timeout = "2147483647"
        self.screen_timeout_noop = False
        self.pid_result = (0,b"1234\n",b"")
        self.popup_observer_overrides = {}
        self.popup_control_overrides = {}
        self.popup_control_timeout = False
        self.popup_control_renumber = False

    def __call__(self, command, **kwargs):
        self.calls.append((command, kwargs))
        if command[1:3] == ["-s", "test-device"]:
            args = command[3:]
        else:
            args = command[1:]
        if args == self.timeout_args:
            raise subprocess.TimeoutExpired(command, kwargs["timeout"])
        if args == self.fail_args:
            return SimpleNamespace(returncode=1, stdout=b"", stderr=b"private device output")
        output = b""
        if args == ["devices", "-l"]:
            output = self.devices.encode()
        elif args[:2] == ["shell", "pidof"]:
            code, stdout, stderr = self.pid_result
            return SimpleNamespace(returncode=code,stdout=stdout,stderr=stderr)
        elif args == ["shell", "cat", "/proc/sys/kernel/random/boot_id"]:
            output = self.boots[0].encode()
            if len(self.boots) > 1:
                self.boots.pop(0)
        elif args == ["shell", "cat", "/proc/uptime"]:
            output = self.uptimes[0].encode()
            if len(self.uptimes) > 1:
                self.uptimes.pop(0)
        elif args == ["shell", "dumpsys", "activity", "activities"]:
            output = self.foregrounds[0].encode()
            if len(self.foregrounds) > 1:
                self.foregrounds.pop(0)
        elif args[:3] == ["shell", "rm", "-f"]:
            self.remote_files.pop(args[3], None)
        elif args[:3] == ["shell", "uiautomator", "dump"]:
            if self.dump_writes:
                self.remote_files[args[3]] = self.xml.encode()
            output = self.dump_status + args[3].encode()
        elif args[:2] == ["shell", "cat"]:
            if args[2] not in self.remote_files:
                return SimpleNamespace(returncode=1, stdout=b"", stderr=b"missing")
            output = self.remote_files[args[2]]
        elif args[:3] == ["shell", "dumpsys", "package"]:
            if args[3] == OBSERVER_PACKAGE:
                output = f"versionCode={self.observer_code}\nversionName={self.observer_version}\n".encode()
            else:
                output = b"Package [example.app]:\n versionCode=42 minSdk=24\n versionName=1.2\n"
        elif args == ["shell", "pm", "path", OBSERVER_PACKAGE]:
            output = ("package:" + self.observer_path).encode()
        elif args[:2] == ["shell", "sha256sum"]:
            if self.observer_hashes:
                self.observer_hash = self.observer_hashes.pop(0)
            output = (self.observer_hash + "  " + self.observer_path).encode()
        elif args[:3] == ["shell", "am", "instrument"]:
            if args[-1] in (POPUP_OBSERVER_COMPONENT,POPUP_CONTROL_COMPONENT):
                if args[-1] == POPUP_CONTROL_COMPONENT and self.popup_control_timeout:
                    raise subprocess.TimeoutExpired(command,kwargs["timeout"])
                selection=json.loads(base64.b64decode(args[args.index("selection_base64")+1]))
                fixture=popup_fixture(selection)
                if args[-1] == POPUP_OBSERVER_COMPONENT:
                    fields={"request":args[args.index("request")+1],"popup_observer_protocol":"1",
                        "popup_version":OBSERVER_VERSION,"input_sent":"false","attempts":"1",
                        "device_start_ns":"20100000000","read_start_ns":"20110000000",
                        "read_end_ns":"20190000000","device_end_ns":"20200000000",**fixture}
                    fields.update(self.popup_observer_overrides)
                else:
                    original=json.loads(base64.b64decode(args[args.index("expected_popup_base64")+1]))
                    fresh=renumber_popup(original,100) if self.popup_control_renumber else original
                    fields={"request":args[args.index("request")+1],"popup_control_protocol":"1",
                        "window_identity_scope":"per_instrumentation_role_consistent",
                        "source_anchor_window_id":str(original["anchor_window"]["id"]),
                        "source_popup_window_id":str(original["popup_window"]["id"]),
                        "action_anchor_window_id":str(fresh["anchor_window"]["id"]),
                        "action_popup_window_id":str(fresh["popup_window"]["id"]),
                        "popup_version":OBSERVER_VERSION,"control_action":"validated_window_touch","target_role":"popup",
                        "action_attempted":"true","accepted":"true","device_start_ns":"20300000000",
                        "before_ns":"20320000000","action_start_ns":"20330000000","action_end_ns":"20340000000",
                        "device_end_ns":"20350000000","down_attempts":"1","up_attempts":"1",
                        "down_accepted":"true","up_accepted":"true","down_start_ns":"20331000000",
                        "down_end_ns":"20332000000","up_start_ns":"20333000000","up_end_ns":"20334000000",
                        "down_uptime_ms":"20331","up_uptime_ms":"20333","display_id":"0","touch_x":"200","touch_y":"350",
                        "popup_binding_base64":base64.b64encode(json.dumps(fresh).encode()).decode(),
                        "popup_inventory_base64":fixture["popup_inventory_base64"]}
                    fields.update(self.popup_control_overrides)
                finish_code=0 if fields.get("popup_error") or fields.get("control_error") else -1
                output=("\n".join("INSTRUMENTATION_RESULT: "+key+"="+value for key,value in fields.items())
                        +f"\nINSTRUMENTATION_CODE: {finish_code}\n").encode()
                return SimpleNamespace(returncode=0,stdout=output,stderr=b"")
            if args[-1] == CONTROL_COMPONENT:
                if self.control_timeout:
                    raise subprocess.TimeoutExpired(command, kwargs["timeout"])
                payload = json.loads(base64.b64decode(args[args.index("target_base64") + 1]))
                target = payload["guard"] if payload["checkable_target"] else payload["path"][payload["target_steps"]]
                nodes = parse_ui(self.xml)
                node = next(n for n in nodes if all(n.attributes.get(k, "") == v for k, v in target.items()))
                action = args[args.index("action") + 1]
                fields = {"request": args[args.index("request") + 1], "control_protocol": "4",
                          "action_id": str({"click":16,"long_click":32,"set_progress":16908349,"set_text":2097152,
                                            "scroll_forward":4096,"scroll_backward":8192,"validated_touch":0,
                                            "validated_area_double_tap":0}[action]),
                          "target_role": "noninteractive_area" if action == "validated_area_double_tap" else "choice" if action == "validated_touch" else "checkable" if payload["checkable_target"]
                          else "ancestor" if payload["target_steps"] else "anchor",
                          "target_checkable": str(node.checkable).lower(), "target_checked": str(node.checked).lower(),
                          "target_scrollable": str(node.scrollable).lower(),
                          "guard_checked": str(payload["expected_checked"]).lower(),
                          "control_version": OBSERVER_VERSION, "control_action": args[args.index("action") + 1],
                          "device_start_ns": "20300000000", "before_ns": "20320000000",
                          "action_start_ns": "20330000000", "action_end_ns": "20340000000",
                          "device_end_ns": "20350000000", "action_attempted": "true", "accepted": "true",
                          "target_base64": args[args.index("target_base64") + 1],
                          "target_enabled": "true", "target_visible": "true", "target_clickable": str(node.clickable).lower(),
                          "target_long_clickable": str(node.long_clickable).lower()}
                if action == "validated_touch":
                    fields.update(context_validated="true",context_count=str(len(payload["context"])),
                                  choice_count=str(sum(item["checkable"] for item in payload["context"])),
                                  down_attempts="1",up_attempts="1",down_accepted="true",up_accepted="true",
                                  down_start_ns="20331000000",down_end_ns="20332000000",up_start_ns="20333000000",
                                  up_end_ns="20334000000",display_id="0",touch_x=str(node.center[0]),
                                  touch_y=str(node.center[1]),down_uptime_ms="20331",up_uptime_ms="20333")
                if action == "validated_area_double_tap":
                    fields.update(context_validated="true",context_count=str(len(payload["context"])),
                                  tap_count_requested="2",inter_tap_gap_ms="80",double_tap_timeout_ms="300",
                                  display_id="0",touch_x=str(node.center[0]),touch_y=str(node.center[1]),
                                  area_root_bounds=payload["area_root"]["bounds"],
                                  action_end_ns="20420000000",device_end_ns="20430000000")
                    for name,stamp in zip(("tap1_down","tap1_up","tap2_down","tap2_up"),
                                          (20331000000,20333000000,20413000000,20415000000)):
                        fields.update({name+"_attempts":"1",name+"_accepted":"true",
                                       name+"_start_ns":str(stamp),name+"_end_ns":str(stamp+1000000),
                                       name+"_uptime_ms":str(stamp//1000000)})
                if action == "set_text":
                    fields.update(target_editable="true", target_password="false", set_text_cache_clear_count="2",
                                  requested_text_base64=base64.b64encode(payload["replacement_text"].encode("ascii")).decode(),
                                  target_actions=",".join(str(value) for value in node.action_ids))
                if action in {"click", "set_text"} and "context_root" in payload:
                    fields.update(context_validated="true",context_mode="positive_context",
                                  context_count=str(len(payload["context"])),display_id="0",
                                  context_root_bounds=payload["context_root"]["bounds"])
                fields.update(self.control_overrides)
                finish_code = 0 if fields.get("control_error") else -1
                output = ("\n".join("INSTRUMENTATION_RESULT: " + key + "=" + value for key, value in fields.items())
                          + f"\nINSTRUMENTATION_CODE: {finish_code}\n").encode()
                return SimpleNamespace(returncode=0, stdout=output, stderr=b"")
            if self.observer_timeout:
                raise subprocess.TimeoutExpired(command, kwargs["timeout"])
            fields = {"request": args[args.index("request") + 1], "observer_protocol": "1",
                      "observer_version": OBSERVER_VERSION, "device_start_ns": "20100000000",
                      "device_end_ns": "20200000000", "node_count": str(self.xml.count("<node")),
                      "xml_base64": base64.b64encode(self.xml.encode()).decode()}
            fields.update(self.observer_overrides)
            if self.observer_sequence:
                fields.update(self.observer_sequence.pop(0))
            finish_code = 0 if fields.get("observer_error") else -1
            output = ("\n".join("INSTRUMENTATION_RESULT: " + key + "=" + value for key, value in fields.items())
                      + f"\nINSTRUMENTATION_CODE: {finish_code}\n").encode()
        elif args == ["shell", "settings", "get", "system", "screen_off_timeout"]:
            output = self.screen_timeout.encode()
        elif args[:5] == ["shell", "settings", "put", "system", "screen_off_timeout"]:
            if not self.screen_timeout_noop:
                self.screen_timeout = args[5]
        elif args[:4] == ["shell", "cmd", "package", "resolve-activity"]:
            output = b"priority=0\nexample.app/.MainActivity\n"
        elif args[:3] == ["shell", "am", "start"]:
            output = b"Starting: Intent\nStatus: ok\n"
        elif args[:2] == ["shell", "getprop"]:
            output = {"ro.product.model": b"Test tablet", "ro.build.version.release": b"15",
                      "ro.build.version.sdk": b"35"}[args[2]]
        elif args == ["exec-out", "screencap", "-p"]:
            output = self.png
        elif args[:3] not in (["shell", "input", "tap"], ["shell", "input", "swipe"], ["shell", "input", "keyevent"],
                             ["shell", "am", "force-stop"]):
            raise AssertionError(f"unexpected fake ADB command: {command}")
        return SimpleNamespace(returncode=0, stdout=output, stderr=b"")


class FakeStreamProcess:
    def __init__(self, output=b"", *, hanging=False, ignore_terminate=False):
        self.terminated = self.killed = 0
        self.returncode = None if hanging else 0
        self.stopped = threading.Event()
        self.ignore_terminate = ignore_terminate
        if hanging:
            owner = self
            class Pipe:
                closed = False
                def readline(self, size):
                    owner.stopped.wait(3)
                    return b""
                def close(self):
                    self.closed = True
            self.stdout = Pipe()
        else:
            self.stdout = io.BytesIO(output)

    def poll(self):
        return self.returncode

    def terminate(self):
        self.terminated += 1
        if not self.ignore_terminate:
            self.returncode = -15
            self.stopped.set()

    def kill(self):
        self.killed += 1
        self.returncode = -9
        self.stopped.set()

    def wait(self, timeout):
        if self.returncode is None:
            raise subprocess.TimeoutExpired("owned fake process", timeout)
        return self.returncode


class FakeStreamFactory:
    def __init__(self, mutate=None, *, hanging=False, ignore_terminate=False):
        self.mutate, self.hanging, self.ignore_terminate = mutate, hanging, ignore_terminate
        self.calls = []
        self.process = None

    def __call__(self, command, **kwargs):
        self.calls.append((command, kwargs))
        request = command[command.index("request")+1]
        duration = int(command[command.index("duration_ms")+1])
        interval = int(command[command.index("interval_ms")+1])
        ids = (json.loads(base64.b64decode(command[command.index("resource_ids_base64")+1]))
               if "resource_ids_base64" in command else [])
        common = {"request": request, "stream_protocol": 1, "helper_version": OBSERVER_VERSION,
                  "helper_apk_sha256": "a"*64}
        header = dict(common, kind="header", duration_ms=duration, interval_ms=interval,
                      device_start_ns=20_050_000_000, max_nodes=5000, max_xml_bytes=196608,
                      max_samples=2000, max_total_xml_bytes=16777216, sample_timeout_ms=500,
                      clock="elapsedRealtimeNanos", cache_mode="clearCache_before_each_attempt",
                      child_prefetching_strategy="not_applicable" if ids else "hybrid", child_prefetching_flags=0 if ids else 4,
                      observation_scope="resource_ids" if ids else "full_hierarchy",resource_ids=ids,
                      query_completion_semantics="public_api_returned_list" if ids else "not_applicable",
                      window_identity_source="UiAutomation.active_window_root", helper_pid=123)
        xml = XML.replace('bounds="', 'window-id="7" bounds="')
        queries=[]
        if ids:
            matches=[]
            for resource_id in ids:
                count=int(resource_id=="example.app:id/mute")
                queries.append({"resource_id":resource_id,"match_count":count})
                if count:
                    node=xml[xml.index("<node"):xml.index("</hierarchy>")]
                    matches.append(node.replace("<node ",'<node observation-role="resource_match" query-resource-id="'+resource_id+'" ',1))
            xml=('<hierarchy scope="resource_ids"><node observation-role="active_root" package="example.app" '
                 'class="android.widget.FrameLayout" visible-to-user="true" window-id="7" bounds="[0,0][200,400]"/>'
                 +"".join(matches)+"</hierarchy>")
        else:
            xml=xml.replace('<hierarchy ','<hierarchy scope="full_hierarchy" ',1)
        encoded = base64.b64encode(xml.encode()).decode()
        first = dict(common, kind="sample", seq=1, state="complete", device_start_ns=20_100_000_000,
                     device_end_ns=20_130_000_000, root_observed_ns=20_110_000_000, root_package="example.app",
                     window_id=7, node_count=xml.count("<node"), nodes_visited=xml.count("<node"), xml_base64=encoded,
                     resource_queries=queries)
        missed = dict(common, kind="sample", seq=2, state="error", error="root_unavailable",
                      device_start_ns=20_150_000_000, device_end_ns=20_160_000_000, root_package="", window_id=-1,
                      nodes_visited=0)
        missed["resource_queries"]=[]
        last = dict(first, seq=3, device_start_ns=20_200_000_000, device_end_ns=20_230_000_000,
                    root_observed_ns=20_210_000_000)
        final = dict(common, kind="final", completed=True, reason="duration_elapsed",
                     device_start_ns=header["device_start_ns"], device_end_ns=header["device_start_ns"]+duration*1_000_000,
                     sample_count=3, complete_count=2, error_count=1, total_xml_bytes=2*len(xml.encode()),
                     max_device_gap_ns=40_000_000, cleanup="Instrumentation.finish")
        events = [header, first, missed, last, final]
        if self.mutate:
            self.mutate(events)
        lines = []
        for event in events:
            prefix = "INSTRUMENTATION_RESULT: " if event["kind"] == "final" else "INSTRUMENTATION_STATUS: "
            value = base64.b64encode(json.dumps(event).encode()).decode()
            lines.append(prefix+"stream_event="+value+"\n")
        lines.append("INSTRUMENTATION_CODE: -1\n")
        self.process = FakeStreamProcess("".join(lines).encode(), hanging=self.hanging,
                                         ignore_terminate=self.ignore_terminate)
        return self.process


class ClockBridgeTests(unittest.TestCase):
    def test_fast_probes_retain_full_host_brackets_and_proc_quantization_without_inputs(self):
        fake = FakeAdb()
        fake.uptimes = ["20.00 10.00", "20.01 10.00"]
        now = [1_000_000_000]
        def runner(command, **kwargs):
            result = fake(command, **kwargs)
            now[0] += 2_000_000
            return result
        device = AndroidDevice("test-device", runner=runner, clock_ns=lambda: now[0])
        probes = device.clock_probes(count=2)
        self.assertEqual([(p.device_lower_ns,p.device_upper_ns) for p in probes],
                         [(20_000_000_000,20_010_000_000),(20_010_000_000,20_020_000_000)])
        self.assertTrue(all(p.host_end_ns-p.host_start_ns == 2_000_000 for p in probes))
        self.assertEqual(ClockProbe.from_dict(probes[0].to_dict()), probes[0])
        self.assertFalse(any("input" in command or "put" in command for command, _ in fake.calls))

    def test_probe_rejects_unsupported_precision_and_boot_change(self):
        for uptime, boots in (("20.000 0.00", [BOOT]),
                              ("20.00 0.00", [BOOT,"87654321-1234-5678-1234-567812345678"])):
            fake = FakeAdb()
            fake.uptimes, fake.boots = [uptime], boots
            with self.assertRaises(AndroidError):
                AndroidDevice("test-device", runner=fake).clock_probes(count=1)

    def example(self):
        return ([ClockProbe(BOOT,15_000_000_000,15_003_000_000,10_000_000_000,10_010_000_000,"10.00 0.00"),
                 ClockProbe(BOOT,15_020_000_000,15_022_000_000,10_020_000_000,10_030_000_000,"10.02 0.00")],
                [ClockProbe(BOOT,17_001_000_000,17_003_000_000,12_000_000_000,12_010_000_000,"12.00 0.00")])

    def test_bridge_maps_conservatively_with_no_half_rtt_or_extrapolation(self):
        before, after = self.example()
        bridge = ClockBridge.from_probes(before, after)
        self.assertEqual((bridge.offset_lower_ns,bridge.offset_upper_ns),(4_991_000_000,5_002_000_000))
        self.assertEqual(bridge.map_interval(11_000_000_000,11_001_000_000),(15_991_000_000,16_003_000_000))
        saved = bridge.to_dict()
        rebuilt = ClockBridge.from_probes([ClockProbe.from_dict(x) for x in saved["before"]],
                                         [ClockProbe.from_dict(x) for x in saved["after"]])
        self.assertEqual(rebuilt.to_dict(), saved)
        for bounds in ((10_000_000_000,11_000_000_000),(11_000_000_000,12_020_000_000),
                       (11_001_000_000,11_000_000_000),(True,12_000_000_000)):
            with self.assertRaises(AndroidError):
                bridge.map_interval(*bounds)

    def test_bridge_rejects_clock_discontinuity_boot_change_and_malformed_evidence(self):
        before, after = self.example()
        for changed in (ClockProbe("other-boot",17_001_000_000,17_003_000_000,12_000_000_000,12_010_000_000,"12.00 0.00"),
                        ClockProbe(BOOT,18_001_000_000,18_003_000_000,12_000_000_000,12_010_000_000,"12.00 0.00")):
            with self.assertRaises(AndroidError):
                ClockBridge.from_probes(before,[changed])
        for row in ({}, [], dict(before[0].to_dict(),quantization_ns=1),dict(before[0].to_dict(),device_lower_ns=0)):
            with self.assertRaises(AndroidError):
                ClockProbe.from_dict(row)


class ObservationStreamTests(unittest.TestCase):
    def start(self, directory, factory=None, *, resource_ids=None, **kwargs):
        self.fake, self.factory = FakeAdb(), factory or FakeStreamFactory()
        self.device = AndroidDevice("test-device", runner=self.fake, observation_backend="observer",
                                    observer_apk_sha256="a"*64, popen_factory=self.factory, **kwargs)
        stream = self.device.start_observations(duration_ms=1000, interval_ms=50,
                                                output_directory=Path(directory)/"stream",resource_ids=resource_ids)
        return stream

    def test_complete_and_explicit_error_samples_are_fresh_native_sources_and_finish_is_idempotent(self):
        with tempfile.TemporaryDirectory() as directory:
            stream = self.start(directory)
            stream._reader.join(timeout=1)
            rows = stream.poll(timeout_s=0)
            self.assertEqual([row.seq for row in rows],[1,2,3])
            self.assertEqual([row.state for row in rows],["complete","error","complete"])
            self.assertEqual((rows[0].root_package,rows[0].window_id),("example.app",7))
            self.assertEqual(rows[0].root_observed_ns,20_110_000_000)
            self.assertEqual(rows[0].nodes_visited,1)
            self.assertFalse(hasattr(rows[0],"foreground_activity"))
            self.assertIsNone(rows[1].raw_xml)
            self.assertEqual(rows[1].nodes,())
            self.assertEqual(Path(rows[0].xml_path).read_text(),rows[0].raw_xml)
            receipt = stream.finish()
            self.assertTrue(receipt["collection_complete"])
            self.assertEqual(receipt["error_count"],1)
            self.assertEqual(receipt["max_device_gap_ns"],40_000_000)
            self.assertTrue(receipt["cleanup"]["normal_instrumentation_finish"])
            self.assertIs(stream.finish(),receipt)
            self.assertEqual(stream.poll(timeout_s=0),[])
            self.assertEqual(len(self.factory.calls),1)
            self.assertEqual(self.factory.calls[0][0][-1],STREAM_COMPONENT)
            self.assertNotIn("shell",self.factory.calls[0][1])
            events=[json.loads(line) for line in Path(receipt["events"]["path"]).read_text().splitlines()]
            self.assertEqual([x["event"]["kind"] for x in events],["header","sample","sample","sample","final"])

    def test_finish_drains_unpolled_samples_and_pins_post_boot_and_exact_helper(self):
        with tempfile.TemporaryDirectory() as directory:
            stream=self.start(directory)
            stream._reader.join(timeout=1)
            receipt=stream.finish()
            self.assertEqual(len(stream.samples),3)
            self.assertTrue(receipt["identity_verified"])
        for changed in ("boot","hash"):
            with self.subTest(changed=changed),tempfile.TemporaryDirectory() as directory:
                stream=self.start(directory)
                stream._reader.join(timeout=1)
                if changed=="boot":
                    self.fake.boots=["87654321-1234-5678-1234-567812345678"]
                else:
                    self.fake.observer_hash="b"*64
                self.assertFalse(stream.finish()["collection_complete"])

    def test_malformed_missing_reordered_partial_or_wrong_identity_events_never_complete(self):
        mutations=[lambda e:e[0].update(request="0"*32),lambda e:e[1].update(helper_apk_sha256="b"*64),
                   lambda e:e[0].update(max_nodes=5001),lambda e:e.pop(0),lambda e:e[1].update(seq=2),
                   lambda e:e[3].update(device_start_ns=20_000_000_000),lambda e:e[1].update(window_id=8),
                   lambda e:e[1].update(root_observed_ns=1),lambda e:e[2].update(xml_base64="partial"),
                   lambda e:e[-1].update(sample_count=4),lambda e:e[-1].update(total_xml_bytes=0),
                   lambda e:e[-1].update(device_end_ns=20_240_000_000),lambda e:e.pop(),
                   lambda e:e[0].update(stream_protocol=True),lambda e:e[1].update(node_count=True),
                   lambda e:e[-1].update(error_count=True),lambda e:e[1].update(xml_base64=123),
                   lambda e:e[1].update(device_start_ns=19_000_000_000),
                   lambda e:e[0].update(child_prefetching_flags=40),lambda e:e[0].update(child_prefetching_strategy="depth_first_uninterruptible"),
                   lambda e:e[1].update(nodes_visited=0),lambda e:e[2].update(nodes_visited=-1)]
        for mutate in mutations:
            with self.subTest(mutate=mutations.index(mutate)),tempfile.TemporaryDirectory() as directory:
                stream=self.start(directory,FakeStreamFactory(mutate))
                stream._reader.join(timeout=1)
                try:
                    stream.poll(timeout_s=0)
                except AndroidError:
                    pass
                self.assertFalse(stream.finish()["collection_complete"])

    def test_stream_blocks_all_input_and_one_shot_instrumentation_and_cleans_owned_process(self):
        with tempfile.TemporaryDirectory() as directory:
            stream=self.start(directory,FakeStreamFactory(hanging=True,ignore_terminate=True))
            count=len(self.fake.calls)
            for action in (lambda:self.device.tap(Selector(text="Mute")),
                           lambda:self.device.semantic_click(Selector(text="Mute")),self.device.wake,
                           lambda:self.device.launch("example.app"),lambda:self.device.force_stop("example.app"),
                           lambda:self.device.set_screen_timeout_ms(1000),self.device.snapshot):
                with self.assertRaises(AndroidError):
                    action()
            self.assertEqual(len(self.fake.calls),count)
            receipt=stream.finish()
            self.assertFalse(receipt["collection_complete"])
            self.assertTrue(receipt["cleanup"]["helper_force_stop"])
            self.assertEqual(self.factory.process.terminated,1)
            self.assertEqual(self.factory.process.killed,1)
            stops=[command for command,_ in self.fake.calls if "force-stop" in command]
            self.assertEqual(stops,[["adb","-s","test-device","shell","am","force-stop",OBSERVER_PACKAGE]])

    def test_host_deadline_and_output_limit_have_bounded_cleanup(self):
        now=[1_000_000_000]
        with tempfile.TemporaryDirectory() as directory:
            stream=self.start(directory,FakeStreamFactory(hanging=True),clock_ns=lambda:now[0])
            now[0]=20_000_000_000
            with self.assertRaisesRegex(AndroidError,"host deadline"):
                stream.poll(timeout_s=0)
            self.assertFalse(stream.finish()["collection_complete"])
        with tempfile.TemporaryDirectory() as directory,patch("android.AndroidObservationStream.MAX_OUTPUT_BYTES",20):
            stream=self.start(directory)
            stream._reader.join(timeout=1)
            receipt=stream.finish()
            self.assertIn("output_limit_exceeded",receipt["errors"])
            self.assertLessEqual(receipt["raw_output"]["size_bytes"],20)

    def test_old_helper_and_public_output_path_are_rejected_before_stream_process(self):
        fake,factory=FakeAdb(),FakeStreamFactory()
        fake.observer_version,fake.observer_code="1.1","2"
        device=AndroidDevice("test-device",runner=fake,observation_backend="observer",popen_factory=factory)
        with tempfile.TemporaryDirectory() as directory,self.assertRaises(AndroidError):
            device.start_observations(duration_ms=1000,output_directory=Path(directory)/"stream")
        self.assertEqual(factory.calls,[])
        fake.observer_version,fake.observer_code=OBSERVER_VERSION,OBSERVER_VERSION_CODE
        with tempfile.TemporaryDirectory() as root:
            (Path(root)/".git").mkdir()
            with self.assertRaisesRegex(AndroidError,"private destination"):
                device.start_observations(duration_ms=1000,output_directory=Path(root)/"forbidden-stream")
        self.assertEqual(factory.calls,[])

    def test_reader_thread_start_failure_cleans_owned_helper_and_process_before_returning_error(self):
        for ignore_terminate in (False,True):
            with self.subTest(ignore_terminate=ignore_terminate),tempfile.TemporaryDirectory() as directory:
                factory=FakeStreamFactory(hanging=True,ignore_terminate=ignore_terminate)
                with patch("android.threading.Thread.start",side_effect=RuntimeError("cannot start reader")):
                    with self.assertRaisesRegex(AndroidError,"reader could not start") as caught:
                        self.start(directory,factory)
                self.assertIsNone(self.device._active_stream)
                self.assertIsNotNone(factory.process.poll())
                self.assertEqual(factory.process.terminated,1)
                self.assertEqual(factory.process.killed,1 if ignore_terminate else 0)
                stops=[command for command,_ in self.fake.calls if "force-stop" in command]
                self.assertEqual(stops,[["adb","-s","test-device","shell","am","force-stop",OBSERVER_PACKAGE]])
                path=Path(directory)/"stream/stream-start-error.json"
                saved=json.loads(path.read_text())
                self.assertEqual(saved,caught.exception.stream_start_receipt)
                self.assertFalse(saved["collection_complete"])
                self.assertTrue(saved["cleanup"]["host_process_exited"])
                self.assertTrue(saved["cleanup"]["helper_force_stop"])
                self.assertTrue(saved["cleanup"]["pipes_closed"])
                self.assertFalse(saved["cleanup"]["reader_started"])
                self.assertTrue(factory.process.stdout.closed)

    def test_resource_scope_records_all_queries_matches_and_zero_returns_without_ancestry(self):
        ids=("example.app:id/mute","example.app:id/absent")
        with tempfile.TemporaryDirectory() as directory:
            stream=self.start(directory,resource_ids=ids)
            stream._reader.join(timeout=1)
            samples=stream.poll(timeout_s=0)
            self.assertEqual(stream.header["observation_scope"],"resource_ids")
            self.assertEqual(stream.header["resource_ids"],list(ids))
            self.assertEqual(stream.header["query_completion_semantics"],"public_api_returned_list")
            sample=samples[0]
            self.assertEqual(sample.observation_scope,"resource_ids")
            self.assertEqual(sample.resource_queries,({"resource_id":ids[0],"match_count":1},
                                                       {"resource_id":ids[1],"match_count":0}))
            self.assertEqual([n.attributes["observation-role"] for n in sample.nodes],["active_root","resource_match"])
            self.assertTrue(all(n.parent_index is None for n in sample.nodes))
            self.assertEqual(sample.nodes[1].text,"Mute")
            self.assertFalse(any(n.resource_id==ids[1] for n in sample.nodes))
            self.assertTrue(stream.finish()["collection_complete"])
            command=self.factory.calls[0][0]
            self.assertEqual(json.loads(base64.b64decode(command[command.index("resource_ids_base64")+1])),list(ids))

    def test_zero_resource_returns_retain_only_actual_root_and_do_not_create_widget_values(self):
        with tempfile.TemporaryDirectory() as directory:
            stream=self.start(directory,resource_ids=("example.app:id/absent",))
            stream._reader.join(timeout=1)
            sample=stream.poll(timeout_s=0)[0]
            self.assertEqual(len(sample.nodes),1)
            self.assertEqual(sample.nodes[0].attributes["observation-role"],"active_root")
            self.assertEqual(sample.resource_queries[0]["match_count"],0)
            self.assertTrue(stream.finish()["collection_complete"])

    def test_resource_id_validation_rejects_empty_duplicate_malformed_and_excessive_queries_before_adb(self):
        fake,factory=FakeAdb(),FakeStreamFactory()
        device=AndroidDevice("test-device",runner=fake,observation_backend="observer",popen_factory=factory)
        for values in ((),[],"example.app:id/mute",[None],["example.app:id/mute"]*2,
                       ["example.app:id/name;command"],["example.app/no_package"],
                       ["example.app:id/a"+str(i) for i in range(21)]):
            with self.subTest(values=values),tempfile.TemporaryDirectory() as directory:
                with self.assertRaises(ValueError):
                    device.start_observations(duration_ms=1000,output_directory=Path(directory)/"stream",resource_ids=values)
        self.assertEqual(fake.calls,[])
        self.assertEqual(factory.calls,[])

    def test_incomplete_duplicated_wrong_count_scope_or_foreign_resource_matches_never_complete(self):
        def xml_change(events,key,value):
            import xml.etree.ElementTree as ET
            event=events[1]
            tree=ET.fromstring(base64.b64decode(event["xml_base64"]))
            if key=="scope":
                tree.set(key,value)
            else:
                tree[1].set(key,value)
            event["xml_base64"]=base64.b64encode(ET.tostring(tree)).decode()
        mutations=[lambda e:e[1]["resource_queries"].pop(),
                   lambda e:e[1]["resource_queries"][1].update(resource_id="example.app:id/mute"),
                   lambda e:e[1]["resource_queries"][0].update(match_count=2),
                   lambda e:e[0].update(resource_ids=["example.app:id/absent","example.app:id/mute"]),
                   lambda e:e[0].update(query_completion_semantics="acknowledged_absence"),
                   lambda e:xml_change(e,"package","foreign.app"),lambda e:xml_change(e,"window-id","8"),
                   lambda e:xml_change(e,"query-resource-id","example.app:id/absent"),
                   lambda e:xml_change(e,"scope","full_hierarchy")]
        for index,mutate in enumerate(mutations):
            with self.subTest(index=index),tempfile.TemporaryDirectory() as directory:
                stream=self.start(directory,FakeStreamFactory(mutate),
                                  resource_ids=("example.app:id/mute","example.app:id/absent"))
                stream._reader.join(timeout=1)
                with self.assertRaises(AndroidError):
                    stream.poll(timeout_s=0)
                self.assertFalse(stream.finish()["collection_complete"])

    def test_resource_query_error_prefix_is_diagnostic_without_partial_xml_or_reused_values(self):
        def mutate(events):
            events[2].update(error="resource_query_failed",resource_queries=[{"resource_id":"example.app:id/mute","match_count":1}],
                             nodes_visited=2)
        with tempfile.TemporaryDirectory() as directory:
            stream=self.start(directory,FakeStreamFactory(mutate),
                              resource_ids=("example.app:id/mute","example.app:id/absent"))
            stream._reader.join(timeout=1)
            sample=stream.poll(timeout_s=0)[1]
            self.assertEqual(sample.state,"error")
            self.assertEqual(sample.resource_queries,({"resource_id":"example.app:id/mute","match_count":1},))
            self.assertIsNone(sample.raw_xml)
            self.assertEqual(sample.nodes,())
            self.assertIsNone(sample.xml_path)
            self.assertTrue(stream.finish()["collection_complete"])


class AndroidTests(unittest.TestCase):
    def setUp(self):
        self.fake = FakeAdb()
        self.device = AndroidDevice.select("test-device", runner=self.fake)

    def args(self):
        return [command[3:] for command, _kwargs in self.fake.calls if command[1:3] == ["-s", "test-device"]]

    def test_requires_explicit_serial_and_bounded_timeout(self):
        for serial in ("", "-device", "two devices"):
            with self.assertRaises(ValueError):
                AndroidDevice(serial, runner=self.fake)
        for timeout in (0, -1, float("inf"), float("nan")):
            with self.assertRaises(ValueError):
                AndroidDevice("test-device", runner=self.fake, timeout_s=timeout)
        for _command, kwargs in self.fake.calls:
            self.assertGreater(kwargs["timeout"], 0)
            self.assertLessEqual(kwargs["timeout"], 15)
            self.assertNotIn("shell", kwargs)

    def test_rejects_missing_unauthorized_offline_and_duplicate_selected_device(self):
        for listing in ("", "test-device unauthorized", "test-device offline",
                        "test-device device\ntest-device device"):
            self.fake.devices = "List of devices attached\n" + listing
            with self.assertRaises(AndroidError):
                AndroidDevice.select("test-device", runner=self.fake)

    def test_explicit_serial_disambiguates_other_devices(self):
        self.fake.devices += "another-device device\n"
        self.assertEqual(AndroidDevice.select("test-device", runner=self.fake).serial, "test-device")

    def test_info_package_and_app_lifecycle_are_pinned(self):
        info = self.device.info()
        self.assertEqual((info.sdk, info.model, info.boot_id), (35, "Test tablet", BOOT))
        package = self.device.package_info("example.app")
        self.assertEqual((package.version_name, package.version_code), ("1.2", "42"))
        self.device.launch("example.app")
        self.device.force_stop("example.app")
        self.assertIn(["shell", "am", "start", "-W", "-n", "example.app/.MainActivity"], self.args())
        for package in ("example.app;reboot", "example app", "-a", "example.app/Activity"):
            with self.assertRaises(ValueError):
                self.device.launch(package)

    def test_snapshot_is_fresh_bounded_and_cleans_remote_file(self):
        snapshot = self.device.snapshot()
        self.assertEqual(snapshot.boot_id, BOOT)
        self.assertEqual(snapshot.foreground_activity, "example.app/.MainActivity")
        self.assertLessEqual(snapshot.host_start_ns, snapshot.host_end_ns)
        self.assertEqual((snapshot.device_uptime_before_s, snapshot.device_uptime_after_s), (20, 20.25))
        self.assertEqual(snapshot.select_unique(Selector(resource_id="example.app:id/mute")).center, (60, 50))
        self.assertEqual(self.fake.remote_files, {})
        args = self.args()
        dump_index = next(index for index, value in enumerate(args) if value[:3] == ["shell", "uiautomator", "dump"])
        remote = args[dump_index][3]
        self.assertEqual(args[dump_index - 1], ["shell", "rm", "-f", remote])
        self.assertEqual(args[-1], ["shell", "rm", "-f", remote])
        self.device.snapshot()
        paths = [value[3] for value in self.args() if value[:3] == ["shell", "uiautomator", "dump"]]
        self.assertEqual(len(set(paths)), 2)

    def test_failed_dump_never_reuses_old_xml(self):
        self.fake.remote_files["/sdcard/window_dump.xml"] = XML.encode()
        self.fake.dump_writes = False
        with self.assertRaises(AndroidError):
            self.device.snapshot()
        self.assertEqual(set(self.fake.remote_files), {"/sdcard/window_dump.xml"})

    def test_dump_status_failure_does_not_read_xml_and_still_cleans(self):
        self.fake.dump_status = b"ERROR: null root node"
        with self.assertRaisesRegex(AndroidError, "fresh hierarchy"):
            self.device.snapshot()
        self.assertEqual(self.fake.remote_files, {})
        self.assertFalse(any(value[:2] == ["shell", "cat"] and value[2].endswith(".xml") for value in self.args()))

    def test_reboot_and_uptime_rollback_reject_observation(self):
        cases = (("boots", [BOOT, "87654321-1234-5678-1234-567812345678"]),
                 ("uptimes", ["20 0", "19 0"]))
        for attribute, values in cases:
            with self.subTest(attribute=attribute):
                fake = FakeAdb()
                setattr(fake, attribute, values)
                with self.assertRaises(AndroidError):
                    AndroidDevice("test-device", runner=fake).snapshot()
                self.assertEqual(fake.remote_files, {})

    def test_semantic_selection_rejects_empty_missing_and_ambiguous(self):
        snapshot = self.device.snapshot()
        for selector in (Selector(), Selector(text="Absent")):
            with self.assertRaises(AndroidError):
                snapshot.select_unique(selector)
        self.fake.xml = XML.replace("</hierarchy>", XML[XML.index("<node"):XML.index("</hierarchy>")] + "</hierarchy>")
        with self.assertRaisesRegex(AndroidError, "2 nodes"):
            self.device.tap(Selector(text="Mute"))
        self.assertFalse(any(value[:3] == ["shell", "input", "tap"] for value in self.args()))

    def test_tap_redumps_instead_of_using_previous_node_coordinates(self):
        self.device.snapshot()
        self.fake.xml = XML.replace("[10,20][110,80]", "[100,200][200,300]")
        action = self.device.tap(Selector(text="Mute", package="example.app"))
        self.assertEqual(action.node.center, (150, 250))
        self.assertEqual(self.args()[-1], ["shell", "input", "tap", "150", "250"])
        self.assertEqual(sum(value[:3] == ["shell", "uiautomator", "dump"] for value in self.args()), 2)

    def test_bounded_hold_uses_fresh_semantic_coordinates(self):
        self.device.long_press(Selector(text="Mute"), duration_ms=900)
        self.assertEqual(self.args()[-1], ["shell", "input", "swipe", "60", "50", "60", "50", "900"])
        count = len(self.fake.calls)
        for value in (-1, 0, 5001, True, 1.5):
            with self.assertRaises(ValueError):
                self.device.long_press(Selector(text="Mute"), duration_ms=value)
        self.assertEqual(count, len(self.fake.calls))

    def test_long_press_receipt_proves_command_completion_without_delivery_claim(self):
        action = self.semantic_device().long_press(Selector(text="Mute", package="example.app"))
        receipt = action.control_receipt
        self.assertEqual(action.input_method, "adb_long_press")
        self.assertEqual(receipt["receipt_kind"], "adb_command")
        self.assertEqual(receipt["control_action"], "adb_long_press")
        self.assertEqual(receipt["target_source"], "fresh_ui_snapshot")
        self.assertEqual(receipt["transport_outcome"], "command_completed")
        self.assertIs(receipt["command_completed"], True)
        self.assertIs(receipt["action_attempted"], True)
        self.assertNotIn("accepted", receipt)
        self.assertNotIn("response_admitted", receipt)
        self.assertEqual((receipt["hold_ms"], receipt["center_x"], receipt["center_y"]), (900, 60, 50))
        self.assertEqual(receipt["target_package"], "example.app")
        self.assertEqual(receipt["target_resource_id"], "example.app:id/mute")
        self.assertEqual(receipt["target_text"], "Mute")
        self.assertEqual(receipt["target_bounds"], "[10,20][110,80]")
        self.assertEqual(receipt["boot_id"], action.snapshot.boot_id)
        self.assertEqual(receipt["foreground_activity"], action.snapshot.foreground_activity)
        self.assertEqual(receipt["observer_apk_sha256"], "a" * 64)
        self.assertEqual((receipt["host_start_ns"], receipt["host_end_ns"]),
                         (action.host_start_ns, action.host_end_ns))
        self.assertLessEqual(action.snapshot.host_end_ns, action.host_start_ns)
        self.assertEqual([args for args in self.args() if args[:2] == ["shell", "input"]],
                         [["shell", "input", "swipe", "60", "50", "60", "50", "900"]])
        self.assertEqual(self.control_calls(), [])

    def test_long_press_uncertain_timeout_or_failed_command_retains_source_and_never_repeats(self):
        command = ["shell", "input", "swipe", "60", "50", "60", "50", "900"]
        for outcome in ("timeout_args", "fail_args"):
            with self.subTest(outcome=outcome):
                self.fake = FakeAdb()
                device = self.semantic_device()
                setattr(self.fake, outcome, command)
                with self.assertRaises(AndroidControlError) as caught:
                    device.long_press(Selector(text="Mute"))
                error = caught.exception
                self.assertEqual(error.code, "uncertain_adb_long_press")
                self.assertEqual(error.input_method, "adb_long_press")
                self.assertEqual(error.snapshot.raw_xml, self.fake.xml)
                self.assertEqual(error.node.text, "Mute")
                self.assertIs(error.control_receipt["action_attempted"], True)
                self.assertIs(error.control_receipt["command_completed"], False)
                self.assertEqual(error.control_receipt["transport_outcome"], "uncertain")
                self.assertEqual(error.control_receipt["observer_apk_sha256"], "a" * 64)
                self.assertNotIn("accepted", error.control_receipt)
                self.assertNotIn("response_admitted", error.control_receipt)
                self.assertEqual((error.host_start_ns, error.host_end_ns),
                                 (error.control_receipt["host_start_ns"], error.control_receipt["host_end_ns"]))
                self.assertEqual([args for args in self.args() if args[:2] == ["shell", "input"]], [command])
                self.assertEqual(self.args()[-1], command)
                self.assertEqual(self.control_calls(), [])
                self.assertNotIn("private device output", str(error))

    def test_long_press_rechecks_boot_foreground_and_helper_before_dispatch(self):
        for change in ("boot", "foreground", "helper"):
            with self.subTest(change=change):
                self.fake = FakeAdb()
                device = self.semantic_device()
                if change == "boot":
                    self.fake.boots = [BOOT, BOOT, "87654321-1234-5678-1234-567812345678"]
                elif change == "foreground":
                    self.fake.foregrounds = [FOREGROUND, FOREGROUND,
                        FOREGROUND.replace(".MainActivity", ".OtherActivity")]
                else:
                    self.fake.observer_hashes = ["a" * 64, "b" * 64]
                with self.assertRaises(AndroidError):
                    device.long_press(Selector(text="Mute"))
                self.assertFalse(any(args[:2] == ["shell", "input"] for args in self.args()))
                self.assertEqual(self.control_calls(), [])

    def area_fixture(self):
        self.fake = FakeAdb()
        self.fake.uptimes = ["20.00 0", "20.25 0", "20.25 0", "20.50 0"]
        self.fake.xml = ('<hierarchy><node package="example.app" class="android.widget.FrameLayout" '
            'enabled="true" visible-to-user="true" bounds="[0,0][400,600]">'
            '<node text="" package="example.app" resource-id="example.app:id/settings" '
            'class="android.widget.LinearLayout" enabled="true" visible-to-user="true" '
            'clickable="false" long-clickable="false" actions="4,8,64" bounds="[20,200][380,280]"/>'
            '<node text="Fixture 1.0" package="example.app" resource-id="example.app:id/version" '
            'class="android.widget.TextView" enabled="true" visible-to-user="true" bounds="[10,10][150,40]"/>'
            '<node text="GN2" package="example.app" resource-id="example.app:id/generation" '
            'class="android.widget.TextView" enabled="true" visible-to-user="true" bounds="[160,10][220,40]"/>'
            '</node></hierarchy>')
        target = Selector(package="example.app", resource_id="example.app:id/settings",
                          class_name="android.widget.LinearLayout", visible=True)
        context = tuple(Selector(package="example.app",resource_id="example.app:id/"+name,text=text,visible=True)
                        for name,text in (("version","Fixture 1.0"),("generation","GN2")))
        return self.observer(observer_apk_sha256="a"*64),target,context

    def test_explicit_area_hold_keeps_default_capability_guard_and_retains_positive_context(self):
        device,target,context = self.area_fixture()
        with self.assertRaises(AndroidError):
            device.long_press(target)
        self.assertFalse(any(args[:2]==["shell","input"] for args in self.args()))
        self.fake.uptimes=["20.00 0","20.25 0"]
        self.fake.xml=self.fake.xml.replace('[20,200][380,280]','[20,300][380,380]')
        result=device.area_long_press(target,context=context)
        receipt=result.control_receipt
        self.assertEqual(result.input_method,"adb_area_long_press")
        self.assertEqual(receipt["control_action"],"adb_area_long_press")
        self.assertEqual(receipt["receipt_kind"],"adb_command")
        self.assertEqual(receipt["target_role"],"noninteractive_area")
        self.assertEqual(receipt["target_bounds"],'[20,300][380,380]')
        self.assertEqual(receipt["area_root_bounds"],'[0,0][400,600]')
        self.assertEqual(receipt["context_count"],2)
        records=json.loads(base64.b64decode(receipt["context_base64"]))
        self.assertEqual([row["description"]["text"] for row in records],["Fixture 1.0","GN2"])
        self.assertEqual(receipt["transport_outcome"],"command_completed")
        self.assertNotIn("accepted",receipt)
        self.assertNotIn("response_admitted",receipt)
        self.assertEqual(self.args()[-1],["shell","input","swipe","200","340","200","340","900"])
        self.assertEqual(sum(args[:2]==["shell","input"] for args in self.args()),1)

    def test_area_hold_rejects_unsupported_or_missing_positive_context_before_observing(self):
        device,target,context=self.area_fixture()
        for invalid in ((),context[:1],list(context),context*5,
                        (Selector(package="example.app",resource_id="example.app:id/version",visible=True),context[1]),
                        (Selector(package="other.app",resource_id="example.app:id/version",text="Fixture 1.0",visible=True),context[1])):
            with self.subTest(context=invalid),self.assertRaises(ValueError):
                device.area_long_press(target,context=invalid)
        for duration in (0,899,901,True):
            with self.assertRaises(ValueError):
                device.area_long_press(target,context=context,duration_ms=duration)
        with self.assertRaises(ValueError):
            self.device.area_long_press(target,context=context)
        self.assertEqual(self.fake.calls,[])

    def test_area_hold_rejects_changed_hidden_foreign_duplicate_or_outside_context_and_interactive_target(self):
        mutations=(lambda xml:xml.replace('text="GN2"','text="GN1"'),
                   lambda xml:xml.replace('bounds="[160,10][220,40]"','bounds="[390,10][440,40]"'),
                   lambda xml:xml.replace('text="GN2" package="example.app"','text="GN2" package="other.app"'),
                   lambda xml:xml.replace('resource-id="example.app:id/generation"','resource-id="example.app:id/generation" visible-to-user="false"').replace('visible-to-user="false" class="android.widget.TextView" enabled="true" visible-to-user="true"','visible-to-user="false" class="android.widget.TextView" enabled="true"'),
                   lambda xml:xml.replace('clickable="false"','clickable="true"',1),
                   lambda xml:xml.replace('actions="4,8,64"','actions="4,8,64,32"'),
                   lambda xml:xml.replace('[20,200][380,280]','[20,200][480,280]'))
        for mutate in mutations:
            device,target,context=self.area_fixture()
            self.fake.xml=mutate(self.fake.xml)
            with self.assertRaises(AndroidError):
                device.area_long_press(target,context=context)
            self.assertFalse(any(args[:2]==["shell","input"] for args in self.args()))
        device,target,context=self.area_fixture()
        with self.assertRaises(AndroidError):
            device.area_long_press(target,context=(context[0],context[0]))
        self.assertFalse(any(args[:2]==["shell","input"] for args in self.args()))

    def test_area_hold_retains_uncertain_command_source_and_never_repeats(self):
        for failed in ("timeout_args","fail_args"):
            device,target,context=self.area_fixture()
            command=["shell","input","swipe","200","240","200","240","900"]
            setattr(self.fake,failed,command)
            with self.assertRaises(AndroidControlError) as caught:
                device.area_long_press(target,context=context)
            error=caught.exception
            self.assertEqual(error.code,"uncertain_adb_area_long_press")
            self.assertEqual(error.input_method,"adb_area_long_press")
            self.assertEqual(error.snapshot.raw_xml,self.fake.xml)
            self.assertEqual(error.node.resource_id,target.resource_id)
            self.assertEqual(error.control_receipt["transport_outcome"],"uncertain")
            self.assertFalse(error.control_receipt["command_completed"])
            self.assertTrue(error.control_receipt["action_attempted"])
            self.assertEqual(error.control_receipt["context_count"],2)
            self.assertEqual(sum(args==command for args in self.args()),1)
            self.assertEqual(self.args()[-1],command)

    def test_area_hold_rejects_boot_activity_and_helper_changes_before_input(self):
        for change in ("boot","foreground","helper"):
            device,target,context=self.area_fixture()
            if change=="boot":self.fake.boots=[BOOT,BOOT,"87654321-1234-5678-1234-567812345678"]
            elif change=="foreground":self.fake.foregrounds=[FOREGROUND,FOREGROUND,FOREGROUND.replace('.MainActivity','.OtherActivity')]
            else:self.fake.observer_hashes=["a"*64,"b"*64]
            with self.assertRaises(AndroidError):
                device.area_long_press(target,context=context)
            self.assertFalse(any(args[:2]==["shell","input"] for args in self.args()))

    def test_native_area_double_tap_retains_fresh_area_context_and_four_event_receipt(self):
        device,target,context=self.area_fixture()
        result=device.validated_area_double_tap(target,context=context)
        receipt=result.control_receipt
        self.assertEqual(result.input_method,"validated_area_double_tap")
        self.assertEqual(receipt["target_role"],"noninteractive_area")
        self.assertEqual(receipt["tap_count_requested"],"2")
        self.assertTrue(receipt["accepted"])
        self.assertTrue(receipt["response_admitted"])
        self.assertEqual(receipt["target_bounds"],"[20,200][380,280]")
        payload=json.loads(base64.b64decode(receipt["request_target_base64"]))
        self.assertEqual(payload["area_root"]["bounds"],"[0,0][400,600]")
        self.assertEqual([item["description"]["text"] for item in payload["context"]],["Fixture 1.0","GN2"])
        for name in ("tap1_down","tap1_up","tap2_down","tap2_up"):
            self.assertEqual(receipt[name+"_attempts"],"1")
            self.assertEqual(receipt[name+"_accepted"],"true")
        self.assertEqual(len(self.control_calls()),1)
        self.assertFalse(any(args[:2]==["shell","input"] for args in self.args()))
        with self.assertRaises(AndroidError):
            device.long_press(target)

    def test_long_second_tap_preserves_every_dispatch_receipt(self):
        device, target, context = self.area_fixture()
        self.fake.control_overrides = {"tap2_up_uptime_ms": "20917"}
        with self.assertRaises(AndroidControlError) as caught:
            device.validated_area_double_tap(target, context=context)
        self.assertEqual(caught.exception.code, "dispatched_double_tap_dwell_exceeded")
        receipt = caught.exception.control_receipt
        self.assertIs(receipt["action_attempted"], True)
        self.assertIs(receipt["accepted"], True)
        self.assertIs(receipt["response_admitted"], True)
        self.assertEqual([receipt[name + "_attempts"] for name in
                          ("tap1_down", "tap1_up", "tap2_down", "tap2_up")], ["1"] * 4)
        self.assertEqual(len(self.control_calls()), 1)

    def test_double_tap_uses_remaining_budget_for_native_control_or_stops_before_dispatch(self):
        device, target, context = self.area_fixture()
        deadline = device._clock_ns() + 2_500_000_000
        result = device.validated_area_double_tap(target, context=context, deadline_ns=deadline)
        self.assertTrue(result.control_receipt["accepted"])
        command, = self.control_calls()
        self.assertLessEqual(int(command[command.index("timeout_ms") + 1]), 1500)
        self.assertLessEqual(result.host_end_ns, deadline)

        device, target, context = self.area_fixture()
        with self.assertRaises(AndroidError):
            device.validated_area_double_tap(target, context=context, deadline_ns=device._clock_ns() + 500_000_000)
        self.assertEqual(self.control_calls(), [])

    def test_native_area_double_tap_refuses_missing_changed_and_interactive_context_before_dispatch(self):
        for mutation in (lambda x:x.replace('text="GN2"','text="GN1"'),
                         lambda x:x.replace('clickable="false"','clickable="true"',1),
                         lambda x:x.replace('[160,10][220,40]','[390,10][440,40]'),
                         lambda x:x.replace('actions="4,8,64"','actions="4,8,64,16"')):
            device,target,context=self.area_fixture()
            self.fake.xml=mutation(self.fake.xml)
            with self.assertRaises(AndroidError):
                device.validated_area_double_tap(target,context=context)
            self.assertEqual(self.control_calls(),[])
        device,target,context=self.area_fixture()
        for invalid in ((),context[:1],list(context),context*5):
            with self.assertRaises(ValueError):
                device.validated_area_double_tap(target,context=invalid)
        with self.assertRaises(AndroidError):
            device.validated_area_double_tap(target,context=(context[0],context[0]))
        self.assertEqual(self.control_calls(),[])

    def test_native_area_double_tap_rejects_malformed_late_or_partial_receipts_without_repeating_input(self):
        mutations=({"tap2_down_uptime_ms":"20700"},{"tap2_down_attempts":"2"},
                   {"tap1_up_attempts":"0"},{"tap2_up_accepted":"unknown"},
                   {"context_validated":"false"},{"context_count":"1"},
                   {"display_id":"1"},{"touch_x":"201"},{"area_root_bounds":"[0,0][400,601]"},
                   {"tap1_down_accepted":"false"},{"tap2_up_end_ns":"20440000000"})
        for changes in mutations:
            device,target,context=self.area_fixture()
            self.fake.control_overrides=changes
            with self.assertRaises(AndroidControlError) as caught:
                device.validated_area_double_tap(target,context=context)
            self.assertEqual(caught.exception.code,"invalid_action_receipt")
            self.assertEqual(caught.exception.input_method,"validated_area_double_tap")
            self.assertEqual(len(self.control_calls()),1)
            self.assertFalse(any(args[:2]==["shell","input"] for args in self.args()))

    def test_native_area_double_tap_preserves_partial_uncertain_and_rejected_attempts_no_retry(self):
        for failure in ("timeout","late_second","first_rejected","second_rejected"):
            device,target,context=self.area_fixture()
            if failure=="timeout": self.fake.control_timeout=True
            elif failure=="late_second":
                self.fake.control_overrides={"control_error":"double_tap_gap_exceeded", "accepted":"unknown",
                    "tap2_down_attempts":"0","tap2_up_attempts":"0"}
            elif failure=="first_rejected":
                self.fake.control_overrides={"control_error":"first_tap_not_accepted", "accepted":"false",
                    "tap1_down_accepted":"false","tap2_down_attempts":"0","tap2_up_attempts":"0"}
            else:
                self.fake.control_overrides={"tap2_down_accepted":"false","accepted":"false"}
                result=device.validated_area_double_tap(target,context=context)
                self.assertFalse(result.control_receipt["accepted"])
                self.assertEqual(len(self.control_calls()),1)
                continue
            with self.assertRaises(AndroidControlError) as caught:
                device.validated_area_double_tap(target,context=context)
            self.assertEqual(caught.exception.snapshot.raw_xml,self.fake.xml)
            if failure!="timeout":
                self.assertEqual(caught.exception.control_receipt["tap2_down_attempts"],"0")
                self.assertTrue(caught.exception.raw_control_response)
            self.assertEqual(len(self.control_calls()),1)
            self.assertFalse(any(args[:2]==["shell","input"] for args in self.args()))

    def test_native_area_double_tap_refuses_changed_session_before_input(self):
        for change in ("boot","foreground","helper"):
            device,target,context=self.area_fixture()
            if change=="boot":self.fake.boots=[BOOT,BOOT,"87654321-1234-5678-1234-567812345678"]
            elif change=="foreground":self.fake.foregrounds=[FOREGROUND,FOREGROUND,FOREGROUND.replace('.MainActivity','.OtherActivity')]
            else:self.fake.observer_hashes=["a"*64,"b"*64]
            with self.assertRaises(AndroidError):
                device.validated_area_double_tap(target,context=context)
            self.assertEqual(self.control_calls(),[])

    def test_long_press_rejects_stale_disabled_or_ambiguous_targets(self):
        self.device.snapshot()
        self.fake.xml = XML.replace("[10,20][110,80]", "[100,200][200,300]")
        self.device.long_press(Selector(text="Mute"))
        self.assertEqual(self.args()[-1], ["shell", "input", "swipe", "150", "250", "150", "250", "900"])
        delivered = sum(value[:3] == ["shell", "input", "swipe"] for value in self.args())
        for xml in (XML.replace('enabled="true"', 'enabled="false"'),
                    XML.replace('</hierarchy>', XML[XML.index('<node'):XML.index('</hierarchy>')] + '</hierarchy>')):
            self.fake.xml = xml
            with self.assertRaises(AndroidError):
                self.device.long_press(Selector(text="Mute"))
        self.assertEqual(sum(value[:3] == ["shell", "input", "swipe"] for value in self.args()), delivered)

    def test_tap_rejects_disabled_not_clickable_and_empty_bounds(self):
        for old, new in (("enabled=\"true\"", "enabled=\"false\""),
                         ("clickable=\"true\"", "clickable=\"false\""),
                         ("[10,20][110,80]", "[10,20][10,20]")):
            self.fake.xml = XML.replace(old, new)
            with self.assertRaises(AndroidError):
                self.device.tap(Selector(text="Mute"))
        self.assertFalse(any(value[:3] == ["shell", "input", "tap"] for value in self.args()))

    def test_preference_label_can_explicitly_target_nearest_clickable_ancestor(self):
        label = ('<node text="General" enabled="true" clickable="false" '
                 'bounds="[20,20][100,40]"/>')
        self.fake.xml = XML.replace('/></hierarchy>', '>' + label + '</node></hierarchy>')
        with self.assertRaises(AndroidError):
            self.device.tap(Selector(text="General"))
        action = self.device.tap(Selector(text="General"), clickable_ancestor=True)
        self.assertEqual(action.node.text, "Mute")
        self.assertEqual(action.matched_node.text, "General")
        self.assertEqual(action.matched_node.parent_index, 0)
        self.assertEqual(self.args()[-1], ["shell", "input", "tap", "60", "50"])
        self.fake.xml = self.fake.xml.replace('enabled="true"', 'enabled="false"', 1)
        with self.assertRaises(AndroidError):
            self.device.tap(Selector(text="General"), clickable_ancestor=True)

    def test_invalid_xml_and_bounds_fail_without_tapping(self):
        for xml in ("not XML", "<node/>", "<hierarchy/>", XML.replace("[10,20][110,80]", "bad"),
                    XML.replace("[10,20][110,80]", "[10,20][1,2]")):
            with self.assertRaises(AndroidError):
                parse_ui(xml)

    def test_subprocess_timeout_and_errors_do_not_echo_private_output(self):
        self.fake.timeout_args = ["shell", "am", "force-stop", "example.app"]
        with self.assertRaisesRegex(AndroidError, "deadline"):
            self.device.force_stop("example.app")
        self.fake.timeout_args = None
        self.fake.fail_args = ["shell", "am", "force-stop", "example.app"]
        with self.assertRaises(AndroidError) as caught:
            self.device.force_stop("example.app")
        self.assertNotIn("private device output", str(caught.exception))

    def test_single_snapshot_deadline_is_not_reset_for_each_command(self):
        now = [0]
        def advancing(command, **kwargs):
            result = self.fake(command, **kwargs)
            now[0] += 2_000_000_000
            return result
        device = AndroidDevice("test-device", runner=advancing, timeout_s=3,
                               clock_ns=lambda: now[0])
        with self.assertRaisesRegex(AndroidError, "deadline"):
            device.snapshot()
        timeouts = [kwargs["timeout"] for _command, kwargs in self.fake.calls][-2:]
        self.assertEqual(timeouts, [3, 1])

    def test_screenshot_is_atomic_and_failure_preserves_prior_file(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "screen.png"
            result = self.device.screenshot(path)
            self.assertEqual(path.read_bytes(), PNG)
            self.assertEqual(result["path"], str(path))
            self.fake.png = PNG[:-1]
            with self.assertRaises(AndroidError):
                self.device.screenshot(path)
            self.assertEqual(path.read_bytes(), PNG)
            self.assertEqual(list(Path(directory).iterdir()), [path])

    def test_screenshot_respects_original_deadline_and_does_not_replace_prior_capture(self):
        now=10_000_000_000
        device=AndroidDevice("test-device",runner=self.fake,clock_ns=lambda:now,timeout_s=15)
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory)/"screen.png"
            path.write_bytes(b"original")
            with self.assertRaises(AndroidError):
                device.screenshot(path,deadline_ns=now)
            self.assertEqual(path.read_bytes(),b"original")
            self.assertFalse(any(args==["exec-out","screencap","-p"] for args in self.args()))
            result=device.screenshot(path,deadline_ns=now+250_000_000)
            self.assertEqual(result["host_start_ns"],now)
            self.assertEqual(self.fake.calls[-1][1]["timeout"],.25)
            self.assertEqual(path.read_bytes(),PNG)

    def test_process_state_accepts_single_pid_or_exact_empty_exit_one_with_boot_bounds(self):
        for result,pid in (((0,b"1234\n",b""),1234),((1,b"",b""),None)):
            self.fake.pid_result=result
            state=self.device.process_state("example.app")
            self.assertEqual(state["pid"],pid)
            self.assertEqual(state["returncode"],result[0])
            self.assertEqual(state["boot_id"],BOOT)
            self.assertLessEqual(state["host_start_ns"],state["host_end_ns"])
            self.assertIn(["shell","pidof","example.app"],self.args())

    def test_process_state_does_not_hide_transport_multiple_pid_or_partial_results(self):
        for result in ((0,b"",b""),(0,b"0",b""),(0,b"123 456",b""),(1,b"\n",b""),
                       (1,b"",b"offline"),(2,b"",b""),(0,b"123",b"warning")):
            self.fake.pid_result=result
            with self.assertRaises(AndroidError):
                self.device.process_state("example.app")
        with self.assertRaises(ValueError):
            self.device.process_state("example.app;echo unsafe")
        self.fake.pid_result=(0,b"123",b"")
        self.fake.boots=[BOOT,"aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa"]
        with self.assertRaises(AndroidError):
            self.device.process_state("example.app")

    def observer(self, **kwargs):
        return AndroidDevice("test-device", runner=self.fake, observation_backend="observer", **kwargs)

    def semantic_device(self):
        self.fake.xml = XML.replace('clickable="true"', 'clickable="true" long-clickable="true"')
        self.fake.uptimes = ["20.00 0", "20.25 0", "20.25 0", "20.50 0"]
        return self.observer(observer_apk_sha256="a" * 64)

    def control_calls(self):
        return [value for value in self.args() if value[-1:] == [CONTROL_COMPONENT]]

    def test_missing_foreground_before_click_rechecks_once_and_never_repeats_input(self):
        absent = "ACTIVITY MANAGER ACTIVITIES (dumpsys activity activities)\n  topResumedActivity=null\n"
        for final in (FOREGROUND, absent, FOREGROUND.replace(".MainActivity", ".OtherActivity"), "reboot"):
            with self.subTest(final=final):
                self.fake = FakeAdb()
                device = self.semantic_device()
                self.fake.foregrounds = [FOREGROUND, FOREGROUND, absent, FOREGROUND if final=="reboot" else final]
                if final == "reboot":
                    self.fake.boots = [BOOT]*3 + ["87654321-1234-5678-1234-567812345678"]
                selector = Selector(resource_id="example.app:id/mute")
                if final != FOREGROUND:
                    with self.assertRaises(AndroidError):
                        device.semantic_click(selector)
                    self.assertEqual(self.control_calls(), [])
                else:
                    action = device.semantic_click(selector)
                    self.assertEqual(len(self.control_calls()), 1)
                    self.assertEqual(action.observation_retries[0]["raw_foreground_response"], absent)
                    self.assertEqual(action.observation_retries[0]["stage"], "before_dispatch")
                    self.assertEqual(action.snapshot.observation_retries, ())

    def test_semantic_long_click_is_explicit_single_dispatch_with_exact_target_and_receipt(self):
        device = self.semantic_device()
        result = device.semantic_long_click(Selector(resource_id="example.app:id/mute"))
        self.assertEqual(result.input_method, "semantic_long_click")
        self.assertEqual(len(self.control_calls()), 1)
        self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))
        receipt = result.control_receipt
        self.assertTrue(receipt["accepted"])
        self.assertTrue(receipt["action_attempted"])
        self.assertEqual(receipt["target_resource_id"], "example.app:id/mute")
        self.assertEqual(receipt["observer_apk_sha256"], "a" * 64)
        self.assertLessEqual(result.snapshot.host_end_ns, result.host_start_ns)
        self.assertLessEqual(result.host_start_ns, result.host_end_ns)
        self.assertEqual(receipt["action_start_ns"], 20330000000)
        self.assertTrue(all(isinstance(value, (str, int, float, bool)) for value in receipt.values()))

    def test_semantic_target_text_is_only_sent_as_bounded_base64_not_remote_shell_text(self):
        device = self.semantic_device()
        private_text = "Mute $(`a`) ' &quot; quote"
        self.fake.xml = self.fake.xml.replace('text="Mute"', 'text="' + private_text + '"')
        result = device.semantic_long_click(Selector(resource_id="example.app:id/mute"))
        command = self.control_calls()[0]
        encoded = command[command.index("target_base64") + 1]
        decoded = json.loads(base64.b64decode(encoded))
        self.assertEqual(decoded["path"][0]["text"], result.node.text)
        self.assertFalse(any("$(`a`)" in argument for argument in command))

    def long_click_row(self):
        self.fake=FakeAdb()
        device=self.semantic_device()
        self.fake.xml=('<hierarchy><node package="example.app" class="android.widget.FrameLayout" '
            'enabled="true" visible-to-user="true" bounds="[0,0][400,600]">'
            '<node package="example.app" class="android.widget.TableRow" clickable="true" long-clickable="true" '
            'enabled="true" visible-to-user="true" actions="16,32" bounds="[10,100][390,160]">'
            '<node package="example.app" resource-id="example.app:id/name" class="android.widget.TextView" '
            'text="Generated Set" clickable="true" long-clickable="false" enabled="true" '
            'visible-to-user="true" bounds="[20,110][200,150]"/></node></node></hierarchy>')
        return device,Selector(package="example.app",resource_id="example.app:id/name",text="Generated Set",visible=True)

    def contextual_dialog(self):
        self.fake=FakeAdb()
        device=self.semantic_device()
        self.fake.xml=('<hierarchy><node package="example.app" class="android.widget.FrameLayout" '
            'enabled="true" visible-to-user="true" bounds="[0,0][400,600]">'
            '<node package="example.app" resource-id="example.app:id/prompt" class="android.widget.TextView" '
            'text="Delete Generated Set?" enabled="true" visible-to-user="true" bounds="[20,100][380,180]"/>'
            '<node package="example.app" resource-id="example.app:id/ok" class="android.widget.Button" '
            'text="OK" clickable="true" actions="16" enabled="true" visible-to-user="true" bounds="[20,200][180,260]"/>'
            '<node package="example.app" resource-id="example.app:id/cancel" class="android.widget.Button" '
            'text="Cancel" clickable="true" actions="16" enabled="true" visible-to-user="true" bounds="[220,200][380,260]"/>'
            '</node></hierarchy>')
        context=tuple(Selector(package="example.app",resource_id="example.app:id/"+name,text=text,visible=True)
                      for name,text in (("prompt","Delete Generated Set?"),("ok","OK"),("cancel","Cancel")))
        return device,context[1],context

    def test_contextual_semantic_click_binds_exact_prompt_buttons_root_and_native_receipt(self):
        device,target,context=self.contextual_dialog()
        result=device.semantic_click(target,context=context)
        receipt=result.control_receipt
        self.assertEqual(result.input_method,"semantic_click")
        self.assertEqual(receipt["context_mode"],"positive_context")
        self.assertEqual(receipt["context_validated"],"true")
        self.assertEqual(receipt["context_count"],"3")
        self.assertTrue(receipt["accepted"])
        self.assertEqual(receipt["target_role"],"anchor")
        payload=json.loads(base64.b64decode(receipt["request_target_base64"]))
        self.assertEqual(payload["context_root"]["bounds"],"[0,0][400,600]")
        self.assertEqual([row["description"]["text"] for row in payload["context"]],
                         ["Delete Generated Set?","OK","Cancel"])
        self.assertEqual(len(self.control_calls()),1)
        self.assertFalse(any(args[:2]==["shell","input"] for args in self.args()))

    def test_contextual_click_needs_two_independent_positive_context_nodes_and_no_other_route_options(self):
        for invalid in (None,[],[Selector(text="x")]):
            device,target,_context=self.contextual_dialog()
            with self.assertRaises(ValueError):
                device.semantic_click(target,context=invalid)
            self.assertEqual(self.control_calls(),[])
        for changes in ({"clickable_ancestor":True},{"expected_checked":False},{"checkable_target":True}):
            device,target,context=self.contextual_dialog()
            with self.assertRaises(ValueError):
                device.semantic_click(target,context=context,**changes)
            self.assertEqual(self.control_calls(),[])
        for pick in ((0,),(0,1),(1,1,2)):
            device,target,context=self.contextual_dialog()
            with self.assertRaises((AndroidError,ValueError)):
                device.semantic_click(target,context=tuple(context[index] for index in pick))
            self.assertEqual(self.control_calls(),[])

    def test_contextual_click_rejects_changed_missing_hidden_foreign_and_outside_prompt_before_input(self):
        mutations=(lambda s:s.replace('Delete Generated Set?','Delete Other Set?'),
                   lambda s:s.replace('text="Cancel"','text="Close"'),
                   lambda s:s.replace('[20,100][380,180]','[20,100][480,180]'),
                   lambda s:s.replace('text="Delete Generated Set?" enabled="true" visible-to-user="true"',
                                       'text="Delete Generated Set?" enabled="true" visible-to-user="false"'),
                   lambda s:s.replace('package="example.app" resource-id="example.app:id/prompt"',
                                       'package="other.app" resource-id="example.app:id/prompt"'),
                   lambda s:s.replace('actions="16"','actions="4"',1))
        for mutate in mutations:
            device,target,context=self.contextual_dialog()
            self.fake.xml=mutate(self.fake.xml)
            with self.assertRaises(AndroidError):
                device.semantic_click(target,context=context)
            self.assertEqual(self.control_calls(),[])

    def test_contextual_click_rejects_changed_native_context_and_invalid_receipt_without_retry(self):
        for fields in ({"context_validated":"false"},{"context_count":"2"},
                       {"context_root_bounds":"[0,0][401,600]"},{"display_id":"1"},
                       {"context_mode":"ordinary"},
                       {"control_error":"positive_context_changed","action_attempted":"false","accepted":"unknown"}):
            device,target,context=self.contextual_dialog()
            self.fake.control_overrides=fields
            with self.assertRaises(AndroidControlError) as caught:
                device.semantic_click(target,context=context)
            self.assertTrue(caught.exception.raw_control_response)
            self.assertEqual(caught.exception.snapshot.raw_xml,self.fake.xml)
            self.assertEqual(len(self.control_calls()),1)
            self.assertFalse(any(args[:2]==["shell","input"] for args in self.args()))

    def test_contextual_click_preserves_false_or_uncertain_delivery_and_never_repeats_confirmation(self):
        device,target,context=self.contextual_dialog()
        self.fake.control_overrides={"accepted":"false"}
        result=device.semantic_click(target,context=context)
        self.assertFalse(result.control_receipt["accepted"])
        self.assertEqual(result.control_receipt["context_validated"],"true")
        self.assertEqual(len(self.control_calls()),1)
        device,target,context=self.contextual_dialog()
        self.fake.control_timeout=True
        with self.assertRaises(AndroidControlError) as caught:
            device.semantic_click(target,context=context)
        payload=json.loads(base64.b64decode(caught.exception.control_receipt["request_target_base64"]))
        self.assertEqual(payload["context"][0]["description"]["text"],"Delete Generated Set?")
        self.assertFalse(caught.exception.control_receipt["response_admitted"])
        self.assertEqual(len(self.control_calls()),1)

    def test_semantic_long_click_explicitly_resolves_nearest_long_capable_anonymous_ancestor(self):
        device,selector=self.long_click_row()
        with self.assertRaises(AndroidError):
            device.semantic_long_click(selector)
        device,selector=self.long_click_row()
        result=device.semantic_long_click(selector,clickable_ancestor=True)
        self.assertEqual(result.node.class_name,"android.widget.TableRow")
        self.assertEqual(result.node.resource_id,"")
        self.assertEqual(result.matched_node.text,"Generated Set")
        self.assertEqual(result.control_receipt["target_role"],"ancestor")
        self.assertEqual(result.control_receipt["target_steps"],1)
        self.assertEqual(result.control_receipt["anchor_resource_id"],"example.app:id/name")
        self.assertEqual(result.control_receipt["action_id"],"32")
        self.assertEqual(result.control_receipt["target_resource_id"],"")
        payload=json.loads(base64.b64decode(result.control_receipt["request_target_base64"]))
        self.assertEqual([row["class"] for row in payload["path"]],
                         ["android.widget.TextView","android.widget.TableRow"])
        self.assertIsNone(payload["expected_checked"])
        self.assertFalse(payload["checkable_target"])
        self.assertEqual(len(self.control_calls()),1)
        self.assertFalse(any(args[:2]==["shell","input"] for args in self.args()))

    def test_semantic_long_click_ancestor_requires_current_advertised_capability_and_bounded_visible_path(self):
        for mutation in (lambda s:s.replace('actions="16,32"','actions="16"'),
                         lambda s:s.replace('long-clickable="true"','long-clickable="false"'),
                         lambda s:s.replace('enabled="true" visible-to-user="true" actions=',
                                             'enabled="false" visible-to-user="true" actions='),
                         lambda s:s.replace('enabled="true" visible-to-user="true" actions=',
                                             'enabled="true" visible-to-user="false" actions='),
                         lambda s:s.replace('package="example.app" class="android.widget.TableRow"',
                                             'package="other.app" class="android.widget.TableRow"')):
            device,selector=self.long_click_row()
            self.fake.xml=mutation(self.fake.xml)
            with self.assertRaises(AndroidError):
                device.semantic_long_click(selector,clickable_ancestor=True)
            self.assertEqual(self.control_calls(),[])

    def test_semantic_long_click_ancestor_rejection_or_uncertainty_preserves_attempt_without_repeat(self):
        for uncertain in (False,True):
            device,selector=self.long_click_row()
            if uncertain:
                self.fake.control_timeout=True
                with self.assertRaises(AndroidControlError) as caught:
                    device.semantic_long_click(selector,clickable_ancestor=True)
                self.assertEqual(caught.exception.node.class_name,"android.widget.TableRow")
                self.assertEqual(caught.exception.control_receipt["target_steps"],1)
            else:
                self.fake.control_overrides={"accepted":"false"}
                result=device.semantic_long_click(selector,clickable_ancestor=True)
                self.assertIs(result.control_receipt["accepted"],False)
                self.assertTrue(result.control_receipt["action_attempted"])
                self.assertTrue(result.control_receipt["response_admitted"])
            self.assertEqual(len(self.control_calls()),1)
            self.assertFalse(any(args[:2]==["shell","input"] for args in self.args()))

    def test_semantic_long_click_ancestor_never_adds_checked_guard_or_uses_changed_native_path(self):
        device,selector=self.long_click_row()
        with self.assertRaises(ValueError):
            device._semantic_action(selector,"long_click",clickable_ancestor=True,expected_checked=False)
        self.assertEqual(self.control_calls(),[])
        self.fake.control_overrides={"control_error":"ancestor_relationship_changed","action_attempted":"false",
                                     "accepted":"unknown"}
        with self.assertRaises(AndroidControlError) as caught:
            device.semantic_long_click(selector,clickable_ancestor=True)
        self.assertEqual(caught.exception.control_receipt["control_error"],"ancestor_relationship_changed")
        self.assertEqual(len(self.control_calls()),1)

    def test_semantic_control_refuses_wrong_backend_or_nonactionable_ambiguous_foreign_node(self):
        with self.assertRaisesRegex(AndroidError, "explicit observer"):
            self.device.semantic_long_click(Selector(text="Mute"))
        self.assertEqual(self.control_calls(), [])
        for old, new in (('long-clickable="true"', 'long-clickable="false"'),
                         ('enabled="true"', 'enabled="false"'),
                         ('clickable="true"', 'clickable="true" visible-to-user="false"'),
                         ('package="example.app"', 'package="other.app"')):
            with self.subTest(new=new):
                device = self.semantic_device()
                self.fake.xml = self.fake.xml.replace(old, new)
                with self.assertRaises(AndroidError):
                    device.semantic_long_click(Selector(text="Mute"))
                self.assertEqual(self.control_calls(), [])
        device = self.semantic_device()
        second = self.fake.xml[self.fake.xml.index("<node"):self.fake.xml.index("</hierarchy>")]
        self.fake.xml = self.fake.xml.replace("</hierarchy>", second.replace('text="Mute"', 'text="Other"') + "</hierarchy>")
        device.semantic_long_click(Selector(text="Mute"))
        self.assertEqual(len(self.control_calls()), 1)
        self.fake.calls.clear()
        self.fake.uptimes = ["20.00 0", "20.25 0", "20.25 0", "20.50 0"]
        with self.assertRaisesRegex(AndroidError, "matched 2"):
            device.semantic_long_click(Selector(resource_id="example.app:id/mute"))
        self.assertEqual(self.control_calls(), [])

    def popup_device(self):
        device=self.semantic_device()
        self.fake.foregrounds=["mResumedActivity: ActivityRecord{abc u0 example.app/.V1Screen t10}"]
        return device

    @staticmethod
    def popup_selector():
        return Selector(package="example.app",resource_id="example.app:id/rl",class_name="android.widget.RelativeLayout",visible=True)

    def test_popup_snapshot_keeps_separate_nonfocused_tree_and_real_focused_context(self):
        result=self.popup_device().popup_snapshot(self.popup_selector(),context=popup_context())
        self.assertEqual(result.anchor.foreground_activity,'example.app/.V1Screen')
        self.assertEqual(len(result.popup_nodes),3)
        self.assertEqual(result.popup_nodes[1].resource_id,'example.app:id/rl')
        self.assertFalse(result.metadata['popup_window']['focused'])
        self.assertTrue(result.metadata['anchor_window']['focused'])
        self.assertNotIn('example.app:id/rl',result.anchor.raw_xml)
        self.assertEqual(result.popup_nodes[1].bounds,(150,300,250,400))
        self.assertFalse(any(x[-1:] == [POPUP_CONTROL_COMPONENT] for x in self.args()))

    def test_popup_control_one_pair_preserves_raw_popup_source_and_focused_anchor(self):
        result=self.popup_device().validated_window_touch(self.popup_selector(),context=popup_context())
        self.assertEqual(result.input_method,'validated_window_touch')
        self.assertTrue(result.control_receipt['accepted'])
        self.assertEqual(result.control_receipt['target_role'],'popup')
        self.assertEqual(result.control_receipt['target_resource_id'],'example.app:id/rl')
        self.assertIn('RelativeLayout',result.raw_popup_xml)
        self.assertIn('popup_observer_protocol',result.raw_popup_observer_response)
        self.assertIn('INSTRUMENTATION_CODE: -1',result.raw_control_response)
        self.assertIn('popup_control_protocol',result.raw_control_response)
        self.assertEqual(sum(x[-1:] == [POPUP_CONTROL_COMPONENT] for x in self.args()),1)
        self.assertFalse(any(x[:2] == ['shell','input'] for x in self.args()))

    def test_popup_observation_rejects_foreign_focus_changed_shape_context_and_display(self):
        selection=self.device._popup_selection(self.popup_selector(),popup_context())
        for kind in ('foreign','focused_popup','third_child','wrong_context','display','stale','missing'):
            device=self.popup_device();fixture=popup_fixture(selection)
            binding=json.loads(base64.b64decode(fixture['popup_binding_base64']))
            if kind=='foreign':binding['anchor_window']['root_package']='foreign.app'
            elif kind=='focused_popup':binding['popup_window']['focused']=True
            elif kind=='third_child':binding['popup_nodes'].append(binding['popup_nodes'][-1])
            elif kind=='wrong_context':binding['anchor_context'][0]['attributes']['text']='wrong'
            elif kind=='display':binding['popup_window']['display_id']=1
            elif kind=='stale':self.fake.popup_observer_overrides={'request':'0'*32}
            else:self.fake.popup_observer_overrides={'popup_error':'popup_unavailable_or_ambiguous'}
            if kind not in ('stale','missing'):
                self.fake.popup_observer_overrides={'popup_binding_base64':base64.b64encode(json.dumps(binding).encode()).decode()}
            with self.assertRaises(AndroidObservationError) as caught:
                device.validated_window_touch(self.popup_selector(),context=popup_context())
            self.assertIsNotNone(caught.exception.raw_popup_observer_response)
            self.assertFalse(any(x[-1:] == [POPUP_CONTROL_COMPONENT] for x in self.args()))
            self.fake.calls.clear();self.fake.popup_observer_overrides={}

    def test_popup_controller_changed_source_or_injection_receipt_never_retries_and_keeps_source(self):
        for overrides in ({'control_error':'popup_or_context_changed','action_attempted':'false','accepted':'unknown'},
                          {'down_attempts':'2'},{'up_attempts':'0'},{'touch_x':'999'},
                          {'request':'0'*32},{'display_id':'1'},{'up_accepted':'false'}):
            device=self.popup_device();self.fake.popup_control_overrides=overrides
            with self.assertRaises(AndroidControlError) as caught:
                device.validated_window_touch(self.popup_selector(),context=popup_context())
            self.assertIn('RelativeLayout',caught.exception.raw_popup_xml)
            self.assertIn('popup_observer_protocol',caught.exception.raw_popup_observer_response)
            self.assertIn('request_popup_base64',caught.exception.control_receipt)
            self.assertEqual(sum(x[-1:] == [POPUP_CONTROL_COMPONENT] for x in self.args()),1)
            self.fake.calls.clear()

    def test_popup_timeout_keeps_original_source_and_stops_only_helper(self):
        device=self.popup_device();self.fake.popup_control_timeout=True
        with self.assertRaises(AndroidControlError) as caught:
            device.validated_window_touch(self.popup_selector(),context=popup_context())
        self.assertIn('RelativeLayout',caught.exception.raw_popup_xml)
        self.assertEqual(self.args()[-1],['shell','am','force-stop',OBSERVER_PACKAGE])
        self.assertEqual(sum(x[-1:] == [POPUP_CONTROL_COMPONENT] for x in self.args()),1)

    def test_popup_helper_hash_changes_are_fatal_before_or_after_one_touch_dispatch(self):
        for hashes,kind,calls in ((["a"*64,"b"*64],AndroidObservationError,0),
                                   (["a"*64,"a"*64,"a"*64,"b"*64],AndroidControlError,1)):
            device=self.popup_device();self.fake.observer_hashes=hashes
            with self.assertRaises(kind) as caught:
                device.validated_window_touch(self.popup_selector(),context=popup_context())
            self.assertIsNotNone(caught.exception.raw_popup_xml)
            self.assertEqual(sum(x[-1:] == [POPUP_CONTROL_COMPONENT] for x in self.args()),calls)
            self.fake.calls.clear();self.fake.observer_hash="a"*64

    def test_popup_fresh_controller_binding_must_equal_independent_observer_source(self):
        device=self.popup_device()
        selection=self.device._popup_selection(self.popup_selector(),popup_context())
        binding=json.loads(base64.b64decode(popup_fixture(selection)['popup_binding_base64']))
        binding['popup_window']['id']=82
        self.fake.popup_control_overrides={'popup_binding_base64':base64.b64encode(json.dumps(binding).encode()).decode()}
        with self.assertRaises(AndroidControlError) as caught:
            device.validated_window_touch(self.popup_selector(),context=popup_context())
        self.assertEqual(caught.exception.code,'invalid_popup_control_receipt')
        self.assertFalse(caught.exception.control_receipt['response_admitted'])
        self.assertEqual(sum(x[-1:] == [POPUP_CONTROL_COMPONENT] for x in self.args()),1)
        self.assertIn('RelativeLayout',caught.exception.raw_popup_xml)

    def test_popup_all_window_ids_can_renumber_consistently_between_automation_sessions(self):
        device=self.popup_device();self.fake.popup_control_renumber=True
        action=device.validated_window_touch(self.popup_selector(),context=popup_context())
        receipt=action.control_receipt
        self.assertTrue(receipt['accepted'])
        self.assertEqual(receipt['source_anchor_window_id'],'80')
        self.assertEqual(receipt['action_anchor_window_id'],'180')
        self.assertEqual(receipt['source_popup_window_id'],'81')
        self.assertEqual(receipt['action_popup_window_id'],'181')
        self.assertEqual(receipt['window_identity_scope'],'per_instrumentation_role_consistent')
        self.assertIn('window-id="81"',action.raw_popup_xml)
        self.assertEqual(sum(x[-1:] == [POPUP_CONTROL_COMPONENT] for x in self.args()),1)

    def test_popup_role_binding_excludes_only_consistent_ids_and_retains_all_other_guards(self):
        selection=self.device._popup_selection(self.popup_selector(),popup_context())
        original=json.loads(base64.b64decode(popup_fixture(selection)['popup_binding_base64']))
        fresh=renumber_popup(original,100)
        self.assertTrue(AndroidDevice._popup_bindings_equal(original,fresh))
        independent=json.loads(json.dumps(fresh));independent['popup_window']['id']=221
        for node in independent['popup_nodes']:node['window-id']='221'
        self.assertTrue(AndroidDevice._popup_bindings_equal(original,independent))
        reordered={key:fresh[key] for key in reversed(list(fresh))}
        self.assertTrue(AndroidDevice._popup_bindings_equal(original,reordered))
        for mutate in (lambda b:b['popup_nodes'][2].update({'window-id':'999'}),
                       lambda b:b['anchor_context'][0]['attributes'].update({'window-id':'181'}),
                       lambda b:b['popup_window'].update(id=180),
                       lambda b:b['popup_window'].update(bounds='[151,300][251,400]'),
                       lambda b:b['popup_window'].update(layer=2),
                       lambda b:b['popup_window'].update(focused=True),
                       lambda b:b['anchor_window'].update(root_package='foreign.app'),
                       lambda b:b['anchor_context'][0]['attributes'].update(text='changed'),
                       lambda b:b['popup_nodes'][1].update(actions='16'),
                       lambda b:b['popup_nodes'].append(dict(b['popup_nodes'][-1]))):
            changed=json.loads(json.dumps(fresh));mutate(changed)
            self.assertFalse(AndroidDevice._popup_bindings_equal(original,changed))

    def test_popup_requires_full_positive_context_and_actual_foreground_before_read(self):
        for context in (popup_context()[:-1],popup_context()+popup_context()[:1]):
            with self.assertRaises(ValueError):
                self.device.popup_snapshot(self.popup_selector(),context=context)
        with self.assertRaises(AndroidError):
            self.observer().popup_snapshot(self.popup_selector(),context=popup_context())
        self.assertFalse(any(x[-1:] == [POPUP_CONTROL_COMPONENT] for x in self.args()))

    @staticmethod
    def preference_xml(*, checked="false", hidden="false", extra_switch=False):
        switch = ('<node package="example.app" class="android.widget.Switch" '
                  'resource-id="example.app:id/switchWidget" text="" enabled="true" '
                  'clickable="true" checkable="true" checked="' + checked + '" '
                  'visible-to-user="' + hidden.replace("false", "true") + '" bounds="[330,20][380,50]"/>')
        if hidden == "true":
            switch = switch.replace('visible-to-user="true"', 'visible-to-user="false"')
        if extra_switch:
            switch += switch.replace('[330,20][380,50]', '[280,20][320,50]')
        return ('<hierarchy><node package="example.app" class="android.widget.FrameLayout" '
                'resource-id="android:id/content" enabled="true" bounds="[0,0][400,600]">'
                '<node package="example.app" class="android.widget.LinearLayout" text="" '
                'enabled="true" clickable="true" bounds="[0,0][400,80]">'
                '<node package="example.app" class="android.widget.RelativeLayout" text="" '
                'enabled="true" bounds="[10,0][300,80]">'
                '<node package="example.app" class="android.widget.TextView" text="General" '
                'resource-id="android:id/title" enabled="true" clickable="false" bounds="[10,20][150,50]"/>'
                '</node>' + switch + '</node>'
                '<node package="example.app" class="android.widget.TextView" text="Other" '
                'resource-id="android:id/title" enabled="true" clickable="true" bounds="[10,100][150,130]"/>'
                '</node></hierarchy>')

    def test_semantic_preference_click_pins_unique_framework_title_actual_ancestor_and_guard(self):
        device = self.semantic_device()
        self.fake.xml = self.preference_xml()
        result = device.semantic_click(Selector(package="example.app", resource_id="android:id/title", text="General"),
                                       clickable_ancestor=True, expected_checked=False)
        self.assertEqual(result.matched_node.text, "General")
        self.assertEqual(result.node.resource_id, "")
        self.assertEqual(result.control_receipt["target_steps"], 2)
        self.assertEqual(result.control_receipt["guard_steps"], 2)
        self.assertIs(result.control_receipt["expected_checked"], False)
        self.assertEqual(result.control_receipt["guard_checked"], "false")
        payload = json.loads(base64.b64decode(result.control_receipt["target_base64"]))
        self.assertEqual(payload["path"][0]["resource-id"], "android:id/title")
        self.assertEqual(payload["guard"]["resource-id"], "example.app:id/switchWidget")
        self.assertEqual(len(self.control_calls()), 1)
        self.assertFalse(any(x[:2] == ["shell", "input"] for x in self.args()))

    def test_semantic_preference_guard_rejects_wrong_partial_hidden_or_multiple_state_before_input(self):
        for xml in (self.preference_xml(checked="true"), self.preference_xml(checked="unknown"),
                    self.preference_xml(hidden="true"), self.preference_xml(extra_switch=True),
                    self.preference_xml().replace('checkable="true"', 'checkable="false"')):
            with self.subTest(xml=xml):
                fake = FakeAdb(); fake.xml = xml
                fake.uptimes = ["20.00 0", "20.25 0", "20.25 0", "20.50 0"]
                with self.assertRaises(AndroidError):
                    AndroidDevice("test-device", runner=fake, observation_backend="observer").semantic_click(
                        Selector(text="General"), clickable_ancestor=True, expected_checked=False)
                self.assertFalse(any(command[-1] == CONTROL_COMPONENT for command, _ in fake.calls))

    def test_checked_guard_cannot_select_an_unrelated_switch_at_window_or_scroll_boundary(self):
        for scrollable in ("true","false"):
            device = self.semantic_device()
            xml = self.preference_xml().replace('checkable="true"', 'checkable="false"')
            xml = xml.replace('resource-id="android:id/content"',
                              'resource-id="android:id/content" scrollable="' + scrollable + '"')
            other = ('<node package="example.app" resource-id="example.app:id/unrelated" '
                     'class="android.widget.Switch" enabled="true" checkable="true" '
                     'checked="false" clickable="true" bounds="[300,300][380,350]"/>')
            xml = xml.replace('</node></hierarchy>',other+'</node></hierarchy>')
            self.fake.xml = xml
            with self.assertRaises(AndroidError):
                device.semantic_click(Selector(text="General"), clickable_ancestor=True, expected_checked=False)
            self.assertEqual(self.control_calls(),[])

    def test_rich_capabilities_preserve_actual_actions_and_range_without_widget_inference(self):
        self.progress_device()
        node = parse_ui(self.fake.xml)[0]
        self.assertEqual(node.action_ids,(16908349,))
        self.assertEqual(dict(node.range_info), {"type":0,"min":0.0,"max":9.0,"current":4.0})
        self.assertFalse(node.clickable)
        with self.assertRaises(AndroidError):
            parse_ui(self.fake.xml.replace('actions="16908349"','actions="16,16"'))[0].action_ids
        with self.assertRaises(AndroidError):
            parse_ui(self.fake.xml.replace('range-current="4.0"','range-current="nan"'))[0].range_info

    def test_semantic_preference_guard_stale_native_rejection_is_retained_and_never_retried(self):
        device = self.semantic_device(); self.fake.xml = self.preference_xml()
        self.fake.control_overrides = {"control_error":"checked_guard_changed", "action_attempted":"false",
                                       "accepted":"unknown"}
        with self.assertRaises(AndroidControlError) as caught:
            device.semantic_click(Selector(text="General"), clickable_ancestor=True, expected_checked=False)
        self.assertEqual(caught.exception.control_receipt["control_error"], "checked_guard_changed")
        self.assertIsNotNone(caught.exception.raw_control_response)
        self.assertIs(caught.exception.control_receipt["expected_checked"], False)
        self.assertEqual(json.loads(base64.b64decode(caught.exception.control_receipt["request_target_base64"]))[
            "selector"], {"text":"General"})
        self.assertEqual(len(self.control_calls()), 1)

    def test_explicit_checkable_target_clicks_guard_switch_not_clickable_title(self):
        device = self.semantic_device()
        self.fake.xml = self.preference_xml().replace('clickable="false" bounds="[10,20][150,50]"',
            'clickable="true" bounds="[10,20][150,50]"').replace(
            'checkable="true"', 'checkable="true" actions="16"')
        result = device.semantic_click(Selector(text="General"), expected_checked=False, checkable_target=True)
        self.assertEqual(result.matched_node.text,"General")
        self.assertEqual(result.node.class_name,"android.widget.Switch")
        self.assertEqual(result.control_receipt["target_role"],"checkable")
        self.assertEqual(result.control_receipt["target_resource_id"],"example.app:id/switchWidget")
        self.assertEqual(result.control_receipt["target_checkable"],"true")
        self.assertEqual(result.control_receipt["guard_checked"],"false")
        self.assertEqual(len(self.control_calls()),1)
        with self.assertRaises(ValueError):
            device.semantic_click(Selector(text="General"), checkable_target=True)

    @staticmethod
    def choice_xml():
        return ('<hierarchy><node package="example.app" class="android.widget.FrameLayout" '
                'resource-id="android:id/content" enabled="true" bounds="[0,0][400,600]">'
                '<node package="example.app" class="android.widget.TextView" resource-id="example.app:id/title" '
                'text="Policy" checkable="false" checked="false" enabled="true" bounds="[20,10][380,50]"/>'
                '<node package="example.app" class="android.widget.ListView" resource-id="example.app:id/list" '
                'text="" enabled="true" bounds="[20,60][380,180]">'
                '<node package="example.app" class="android.widget.CheckedTextView" resource-id="android:id/text1" '
                'text="New" checkable="true" checked="true" enabled="true" clickable="false" bounds="[20,60][380,120]"/>'
                '<node package="example.app" class="android.widget.CheckedTextView" resource-id="android:id/text1" '
                'text="Clear" checkable="true" checked="false" enabled="true" clickable="false" bounds="[20,120][380,180]"/>'
                '</node></node></hierarchy>')

    @staticmethod
    def choice_context():
        return (Selector(resource_id="example.app:id/title",text="Policy"),
                Selector(resource_id="android:id/text1",text="New",checked=True),
                Selector(resource_id="android:id/text1",text="Clear",checked=False))

    def test_validated_touch_is_explicit_checked_choice_with_complete_context_and_native_point_receipt(self):
        device = self.semantic_device(); self.fake.xml = self.choice_xml()
        result = device.validated_touch(Selector(text="Clear",checked=False),expected_checked=False,
                                        context=self.choice_context())
        self.assertEqual(result.input_method,"validated_touch")
        self.assertEqual(result.control_receipt["control_action"],"validated_touch")
        self.assertEqual(result.control_receipt["target_role"],"choice")
        self.assertEqual(result.control_receipt["down_attempts"],"1")
        self.assertEqual(result.control_receipt["up_attempts"],"1")
        self.assertEqual((result.control_receipt["touch_x"],result.control_receipt["touch_y"]),("200","150"))
        payload=json.loads(base64.b64decode(result.control_receipt["request_target_base64"]))
        self.assertEqual(len(payload["context"]),3)
        self.assertEqual(payload["choice_parent"]["class"],"android.widget.ListView")
        self.assertEqual(len(self.control_calls()),1)
        self.assertFalse(any(x[:2]==["shell","input"] for x in self.args()))

    def test_validated_touch_requires_complete_visible_parent_choice_set_title_and_checked_state(self):
        original=self.choice_xml()
        extra=('<node package="example.app" class="android.widget.CheckedTextView" resource-id="android:id/text1" '
               'text="Third" checkable="true" checked="false" enabled="true" bounds="[20,180][380,220]"/>')
        for xml, context in ((original,self.choice_context()[:-1]),
                             (original.replace('</node></node></hierarchy>',extra+'</node></node></hierarchy>'),self.choice_context()),
                             (original.replace('android.widget.ListView','android.widget.LinearLayout'),self.choice_context()),
                             (original.replace('checked="true"','checked="false"'),self.choice_context()),
                             (original.replace('text="Clear"','text="Clear" visible-to-user="false"'),self.choice_context()),
                             (original, (Selector(text="New"),Selector(text="Clear"),Selector(text="New")))):
            fake=FakeAdb();fake.xml=xml
            fake.uptimes=["20.00 0","20.25 0","20.25 0","20.50 0"]
            with self.assertRaises((AndroidError,ValueError)):
                AndroidDevice("test-device",runner=fake,observation_backend="observer").validated_touch(
                    Selector(text="Clear"),expected_checked=False,context=context)
            self.assertFalse(any(command[-1]==CONTROL_COMPONENT for command,_ in fake.calls))

    def test_validated_touch_rejects_bad_delivery_receipts_without_any_input_retry(self):
        for overrides in ({"down_attempts":"2"},{"up_attempts":"0"},{"display_id":"1"},
                          {"touch_x":"999"},{"target_role":"anchor"},{"down_accepted":"false"},
                          {"up_start_ns":"20300000000"},{"target_checked":"true"},{"context_validated":"false"},
                          {"choice_count":"1"},{"down_uptime_ms":"0"}):
            fake=FakeAdb();fake.xml=self.choice_xml();fake.control_overrides=overrides
            fake.uptimes=["20.00 0","20.25 0","20.25 0","20.50 0"]
            with self.assertRaises(AndroidControlError):
                AndroidDevice("test-device",runner=fake,observation_backend="observer").validated_touch(
                    Selector(text="Clear"),expected_checked=False,context=self.choice_context())
            self.assertEqual(len([x for x,_ in fake.calls if x[-1]==CONTROL_COMPONENT]),1)
            self.assertFalse(any(x[3:5]==["shell","input"] for x,_ in fake.calls))

    def test_validated_touch_false_acceptance_and_uncertain_dispatch_preserve_request_and_never_repeat(self):
        device=self.semantic_device();self.fake.xml=self.choice_xml()
        self.fake.control_overrides={"accepted":"false","down_accepted":"false","up_accepted":"true"}
        result=device.validated_touch(Selector(text="Clear"),expected_checked=False,context=self.choice_context())
        self.assertFalse(result.control_receipt["accepted"])
        self.assertEqual(len(self.control_calls()),1)
        self.fake.calls.clear();self.fake.control_timeout=True
        self.fake.uptimes=["20.00 0","20.25 0","20.25 0","20.50 0"]
        with self.assertRaises(AndroidControlError) as caught:
            device.validated_touch(Selector(text="Clear"),expected_checked=False,context=self.choice_context())
        self.assertEqual(caught.exception.control_receipt["input_method"],"validated_touch")
        self.assertIn("request_target_base64",caught.exception.control_receipt)
        self.assertEqual(len(self.control_calls()),1)

    def progress_device(self):
        device = self.semantic_device()
        self.fake.xml = XML.replace('android.widget.Button','android.widget.SeekBar').replace(
            'clickable="true"', 'clickable="false" actions="16908349" range-type="0" '
            'range-min="0.0" range-max="9.0" range-current="4.0"')
        return device

    def test_semantic_progress_uses_exact_range_action_and_value_without_clickable_assumption(self):
        device = self.progress_device()
        result = device.semantic_set_progress(Selector(resource_id="example.app:id/mute"), 6)
        self.assertEqual(result.input_method, "semantic_set_progress")
        self.assertEqual(result.control_receipt["action_id"], "16908349")
        self.assertEqual(result.control_receipt["requested_value"], 6.0)
        self.assertEqual(result.control_receipt["target_clickable"], "false")
        payload = json.loads(base64.b64decode(result.control_receipt["target_base64"]))
        self.assertEqual(payload["range"], {"type":0,"min":0.0,"max":9.0,"current":4.0})
        self.assertEqual(len(self.control_calls()), 1)

    def test_semantic_progress_rejects_missing_action_bad_range_fraction_and_nonfinite(self):
        for mutation in (lambda x:x.replace('actions="16908349"','actions="16"'),
                         lambda x:x.replace('range-current="4.0"','range-current="10"'),
                         lambda x:x.replace('range-min="0.0"',''),
                         lambda x:x.replace('range-max="9.0"','range-max="nan"')):
            device = self.progress_device(); self.fake.xml = mutation(self.fake.xml)
            with self.assertRaises(AndroidError):
                device.semantic_set_progress(Selector(text="Mute"), 6)
            self.assertEqual(self.control_calls(), [])
        for value in (-1,10,4.5,float("nan"),float("inf"),True):
            device = self.progress_device()
            with self.assertRaises((AndroidError,ValueError)):
                device.semantic_set_progress(Selector(text="Mute"), value)
            self.assertEqual(self.control_calls(), [])

    def test_semantic_scroll_is_one_advertised_action_and_no_gesture_fallback(self):
        for direction, action_id in (("forward",4096),("backward",8192)):
            device = self.semantic_device()
            self.fake.xml = self.fake.xml.replace('clickable="true"',
                'clickable="false" scrollable="true" actions="4096,8192"', 1)
            result = device.semantic_scroll(Selector(text="Mute"), direction=direction)
            self.assertEqual(result.control_receipt["action_id"], str(action_id))
            self.assertEqual(len(self.control_calls()),1)
            self.fake.calls.clear()
        device = self.semantic_device()
        with self.assertRaises(AndroidError):
            device.semantic_scroll(Selector(text="Mute"), direction="forward")
        with self.assertRaises(ValueError):
            device.semantic_scroll(Selector(text="Mute"), direction="left")
        self.assertEqual(self.control_calls(),[])

    def test_hidden_reversed_bounds_are_preserved_but_never_authorize_input(self):
        hidden = XML.replace('[10,20][110,80]', '[10,90][110,80]').replace(
            'enabled="true"', 'enabled="true" visible-to-user="false"')
        node = parse_ui(hidden)[0]
        self.assertEqual(node.bounds, (10,90,110,80))
        self.assertEqual(node.attributes["bounds"], '[10,90][110,80]')
        device = self.semantic_device(); self.fake.xml = hidden
        with self.assertRaises(AndroidError):
            device.semantic_click(Selector(text="Mute"))
        self.assertEqual(self.control_calls(),[])
        with self.assertRaises(AndroidError):
            parse_ui(hidden.replace('visible-to-user="false"','visible-to-user="true"'))

    def test_observer_parse_failure_retains_raw_xml_response_identity_and_bounds(self):
        self.fake.xml = XML.replace('[10,20][110,80]', '[10,90][110,80]')
        with self.assertRaises(AndroidObservationError) as caught:
            self.observer().snapshot()
        error = caught.exception
        self.assertEqual(error.raw_xml, self.fake.xml)
        self.assertIn("xml_base64", error.raw_observer_response)
        self.assertEqual(error.observation_receipt["observer_apk_sha256"], "a"*64)
        self.assertFalse(error.observation_receipt["ui_admitted"])
        self.assertLessEqual(error.observation_receipt["host_start_ns"],error.observation_receipt["host_end_ns"])
        self.assertEqual(len([x for x in self.args() if x[:3]==["shell","am","instrument"]]),1)

    def test_semantic_controller_rejection_and_false_acceptance_never_fall_back_or_retry(self):
        device = self.semantic_device()
        self.fake.control_overrides = {"control_error": "target_changed", "action_attempted": "false", "accepted": "unknown"}
        with self.assertRaises(AndroidControlError) as caught:
            device.semantic_long_click(Selector(text="Mute"))
        self.assertEqual(caught.exception.control_receipt["control_error"], "target_changed")
        self.assertEqual(len(self.control_calls()), 1)
        self.fake.calls.clear()
        device = self.semantic_device()
        self.fake.control_overrides = {"accepted": "false"}
        result = device.semantic_long_click(Selector(text="Mute"))
        self.assertFalse(result.control_receipt["accepted"])
        self.assertEqual(len(self.control_calls()), 1)
        self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))

    def test_semantic_uncertain_timeout_stops_only_helper_and_never_redispatches(self):
        device = self.semantic_device()
        self.fake.control_timeout = True
        with self.assertRaises(AndroidControlError) as caught:
            device.semantic_long_click(Selector(text="Mute"))
        self.assertEqual(caught.exception.control_receipt["input_method"], "semantic_long_click")
        self.assertEqual(len(self.control_calls()), 1)
        self.assertEqual(self.args()[-1], ["shell", "am", "force-stop", OBSERVER_PACKAGE])
        self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))

    def test_semantic_invalid_nonce_protocol_target_or_clock_is_not_retried(self):
        for overrides in ({"request": "0" * 32}, {"control_protocol": "1"}, {"control_action": "click"},
                          {"target_base64": base64.b64encode(b"{}").decode()},
                          {"target_long_clickable": "false"}, {"action_attempted": "false"},
                          {"action_start_ns": "20390000000"}, {"device_end_ns": "22000000000"}):
            with self.subTest(overrides=overrides):
                self.fake = FakeAdb()
                device = self.semantic_device()
                self.fake.control_overrides = overrides
                with self.assertRaises(AndroidControlError):
                    device.semantic_long_click(Selector(text="Mute"))
                self.assertEqual(len(self.control_calls()), 1)
                self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))

    def test_invalid_control_response_retains_private_raw_but_admits_only_host_identity(self):
        device = self.semantic_device()
        self.fake.control_overrides = {"request": "0" * 32, "accepted": "true"}
        with self.assertRaises(AndroidControlError) as caught:
            device.semantic_long_click(Selector(text="Mute"))
        error = caught.exception
        self.assertFalse(error.control_receipt["response_admitted"])
        self.assertNotIn("accepted", error.control_receipt)
        self.assertNotEqual(error.control_receipt["request"], "0" * 32)
        self.assertIn("INSTRUMENTATION_RESULT: accepted=true", error.raw_control_response)
        self.assertEqual(error.node.resource_id, "example.app:id/mute")
        self.assertLessEqual(error.snapshot.host_end_ns, error.host_start_ns)
        self.assertLessEqual(error.host_start_ns, error.host_end_ns)
        self.assertNotIn(error.raw_control_response, str(error))

    def test_semantic_only_pre_input_transient_read_can_retry_then_one_controller_dispatch(self):
        device = self.semantic_device()
        self.fake.observer_sequence = [{"observer_error": "root_unavailable"}, {}]
        self.fake.uptimes = ["20.00 0", "20.00 0", "20.25 0", "20.25 0", "20.50 0"]
        with patch("android.time.sleep"):
            result = device.semantic_long_click(Selector(text="Mute"))
        self.assertEqual(len(self.control_calls()), 1)
        self.assertEqual([row["code"] for row in result.observation_retries], ["root_unavailable"])
        self.assertTrue(all(row["host_end_ns"] <= result.host_start_ns for row in result.observation_retries))

    def test_semantic_changed_boot_before_dispatch_never_calls_controller(self):
        device = self.semantic_device()
        self.fake.boots = [BOOT, BOOT, "87654321-1234-5678-1234-567812345678"]
        with self.assertRaisesRegex(AndroidError, "session changed"):
            device.semantic_long_click(Selector(text="Mute"))
        self.assertEqual(self.control_calls(), [])

    def test_semantic_click_accepts_clickable_not_long_clickable_target_and_records_distinct_action(self):
        self.fake.uptimes = ["20.00 0", "20.25 0", "20.25 0", "20.50 0"]
        result = self.observer().semantic_click(Selector(resource_id="example.app:id/mute"))
        self.assertEqual(result.input_method, "semantic_click")
        self.assertEqual(result.control_receipt["control_action"], "click")
        self.assertEqual(result.control_receipt["target_clickable"], "true")
        self.assertEqual(result.control_receipt["target_long_clickable"], "false")
        self.assertEqual(len(self.control_calls()), 1)
        call = self.control_calls()[0]
        self.assertEqual(call[call.index("action") + 1], "click")
        self.assertEqual(call[call.index("control_protocol") + 1], "4")
        self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))

    def test_successful_control_retains_exact_native_response_in_shared_driver_artifacts(self):
        from jbv1 import Jbv1Driver
        self.fake.uptimes = ["20.00 0", "20.25 0", "20.25 0", "20.50 0"]
        device = self.observer()
        runner = device._runner
        responses = []
        def recorded(command, **kwargs):
            result = runner(command, **kwargs)
            if command[-1] == CONTROL_COMPONENT:
                responses.append(result.stdout)
            return result
        device._runner = recorded
        with tempfile.TemporaryDirectory() as directory:
            driver = Jbv1Driver(device, Path(directory)/"android", session_id="raw-success",
                package="example.app", read_fields=lambda snapshot: {"screen": "fixture"})
            driver.semantic_click("one_click", Selector(package="example.app", resource_id="example.app:id/mute"))
            self.assertEqual(len(responses), 1)
            action = driver.actions[0]
            raw = action["raw_control_response"]
            self.assertEqual((driver.directory/raw["path"]).read_bytes(), responses[0])
            self.assertEqual(raw["sha256"], hashlib.sha256(responses[0]).hexdigest())
            self.assertEqual(raw["size_bytes"], len(responses[0]))
            self.assertTrue(action["control_receipt"]["response_admitted"])
            self.assertEqual(len(self.control_calls()), 1)

    def test_semantic_click_rejects_nonclickable_long_clickable_node_without_dispatch(self):
        device = self.semantic_device()
        self.fake.xml = self.fake.xml.replace('clickable="true" long', 'clickable="false" long')
        with self.assertRaises(AndroidError):
            device.semantic_click(Selector(text="Mute"))
        self.assertEqual(self.control_calls(), [])

    def test_old_long_click_only_helper_is_rejected_before_any_click_dispatch(self):
        self.fake.observer_version, self.fake.observer_code = "1.0", "1"
        with self.assertRaisesRegex(AndroidError, "version"):
            self.observer().semantic_click(Selector(text="Mute"))
        self.assertFalse(any("instrument" in value or "input" in value for value in self.args()))

    def test_semantic_click_rejection_timeout_or_wrong_action_never_falls_back(self):
        for overrides, timeout in (({"accepted": "false"}, False),
                                   ({"control_error": "target_not_actionable", "action_attempted": "false"}, False),
                                   ({"control_action": "long_click"}, False), ({}, True)):
            with self.subTest(overrides=overrides, timeout=timeout):
                self.fake = FakeAdb()
                self.fake.uptimes = ["20.00 0", "20.25 0", "20.25 0", "20.50 0"]
                self.fake.control_overrides, self.fake.control_timeout = overrides, timeout
                if overrides == {"accepted": "false"}:
                    result = self.observer().semantic_click(Selector(text="Mute"))
                    self.assertFalse(result.control_receipt["accepted"])
                else:
                    with self.assertRaises(AndroidControlError) as caught:
                        self.observer().semantic_click(Selector(text="Mute"))
                    self.assertEqual(caught.exception.control_receipt["input_method"], "semantic_click")
                self.assertEqual(len(self.control_calls()), 1)
                self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))

    def test_semantic_helper_identity_changes_are_fatal_before_and_after_single_action(self):
        for hashes, dispatched in ((["a" * 64, "b" * 64], 0), (["a" * 64, "a" * 64, "b" * 64], 1)):
            with self.subTest(dispatched=dispatched):
                self.fake = FakeAdb()
                device = self.semantic_device()
                self.fake.observer_hashes = hashes
                with self.assertRaises(AndroidError) as caught:
                    device.semantic_long_click(Selector(text="Mute"))
                self.assertEqual(len(self.control_calls()), dispatched)
                if dispatched:
                    self.assertIsInstance(caught.exception, AndroidControlError)
                    self.assertEqual(caught.exception.control_receipt["action_attempted"], "true")

    def test_observer_backend_returns_full_request_matched_hierarchy_and_exact_apk_identity(self):
        snapshot = self.observer(observer_apk_sha256="a" * 64).snapshot()
        self.assertEqual(snapshot.raw_xml, XML)
        self.assertEqual(snapshot.observation_backend, "observer")
        self.assertEqual(snapshot.observer_apk_sha256, "a" * 64)
        self.assertEqual((snapshot.observer_protocol, snapshot.observer_version), ("1", OBSERVER_VERSION))
        self.assertEqual((snapshot.device_observation_start_ns, snapshot.device_observation_end_ns),
                         (20100000000, 20200000000))
        self.assertFalse(any(value[:2] == ["shell", "uiautomator"] for value in self.args()))
        self.assertFalse(any(value[:3] == ["shell", "rm", "-f"] for value in self.args()))

    def test_observer_rejects_stale_partial_protocol_error_and_out_of_bounds_results(self):
        cases = ({"request": "0" * 32}, {"observer_protocol": "2"},
                 {"observer_error": "observation_failed"}, {"xml_base64": "not base64"},
                 {"node_count": "2"}, {"device_start_ns": "21000000000", "device_end_ns": "22000000000"},
                 {"xml_base64": base64.b64encode(b"x" * 196609).decode()})
        for overrides in cases:
            with self.subTest(keys=tuple(overrides)):
                fake = FakeAdb()
                fake.observer_overrides = overrides
                with self.assertRaises(AndroidError):
                    AndroidDevice("test-device", runner=fake, observation_backend="observer").snapshot()
                self.assertFalse(any("uiautomator" in command for command, _kwargs in fake.calls))

    def test_observer_version_hash_and_owned_apk_path_are_fail_closed(self):
        for attribute, value in (("observer_version", "2.0"), ("observer_code", "999"),
                                 ("observer_path", "/data/app/example.app-fixture/base.apk"),
                                 ("observer_path", "/data/app/../org.v1simple.observer-fixture/base.apk")):
            with self.subTest(attribute=attribute, value=value):
                fake = FakeAdb()
                setattr(fake, attribute, value)
                with self.assertRaises(AndroidError):
                    AndroidDevice("test-device", runner=fake, observation_backend="observer").snapshot()
                self.assertFalse(any("instrument" in command for command, _kwargs in fake.calls))
        with self.assertRaisesRegex(AndroidError, "selected build"):
            self.observer(observer_apk_sha256="b" * 64).snapshot()

    def test_observer_timeout_stops_only_owned_helper_and_never_retries_action(self):
        self.fake.observer_timeout = True
        with self.assertRaises(AndroidError):
            self.observer().tap(Selector(text="Mute"))
        self.assertEqual(self.args()[-1], ["shell", "am", "force-stop", OBSERVER_PACKAGE])
        self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))

    def test_hidden_or_offscreen_observer_nodes_cannot_receive_input(self):
        for xml in (XML.replace('enabled="true"', 'enabled="true" visible-to-user="false"'),
                    XML.replace("[10,20][110,80]", "[-10,20][110,80]")):
            self.fake.xml = xml
            with self.assertRaises(AndroidError):
                self.device.tap(Selector(text="Mute"))
        self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))

    def test_snapshot_centrally_retries_transient_without_inventing_an_observation(self):
        self.fake.observer_sequence = [{"observer_error": "root_unavailable"}, {}]
        self.fake.uptimes = ["20.00 0", "20.00 0", "20.25 0"]
        device = self.observer(observer_apk_sha256="a" * 64)
        with patch("android.time.sleep"):
            snapshot = device.snapshot()
        self.assertEqual(snapshot.raw_xml, XML)
        self.assertEqual([row["code"] for row in snapshot.observation_retries], ["root_unavailable"])
        self.assertEqual(snapshot.boot_id, BOOT)
        self.assertEqual(snapshot.observer_apk_sha256, "a" * 64)
        self.assertEqual(sum("instrument" in value for value in self.args()), 2)
        self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))

    def test_foreground_transition_is_reread_as_one_fresh_complete_snapshot(self):
        other = FOREGROUND.replace(".MainActivity", ".OtherActivity")
        self.fake.foregrounds = [FOREGROUND, other, other, other]
        self.fake.uptimes = ["20.00 0", "20.05 0", "20.10 0", "20.25 0"]
        with patch("android.time.sleep"):
            snapshot = self.device.snapshot()
        self.assertEqual(snapshot.foreground_activity, "example.app/.OtherActivity")
        self.assertEqual([row["code"] for row in snapshot.observation_retries], ["foreground_changed"])
        self.assertEqual(snapshot.raw_xml, XML)

    def test_absent_or_ambiguous_foreground_retries_without_admitting_failed_ui(self):
        absent = "ACTIVITY MANAGER ACTIVITIES (dumpsys activity activities)\n  mFocusedApp=foreign.app/.Settings\n"
        ambiguous = "ACTIVITY MANAGER ACTIVITIES (dumpsys activity activities)\n" + FOREGROUND + "\n" + \
                    FOREGROUND.replace("example.app/.MainActivity", "foreign.app/.Settings") + "\n"
        for raw, code in ((absent,"foreground_unavailable"), (ambiguous,"foreground_ambiguous")):
            with self.subTest(code=code):
                self.fake = FakeAdb()
                self.fake.foregrounds = [raw,FOREGROUND,FOREGROUND]
                self.fake.uptimes = ["20.00 0","20.00 0","20.25 0"]
                device = self.observer(observer_apk_sha256="a"*64)
                with patch("android.time.sleep"):
                    ui = device.snapshot()
                self.assertEqual(ui.raw_xml,XML)
                self.assertEqual(ui.foreground_activity,"example.app/.MainActivity")
                self.assertEqual(ui.observer_apk_sha256,"a"*64)
                self.assertEqual([row["code"] for row in ui.observation_retries],[code])
                self.assertEqual(ui.observation_retries[0]["raw_foreground_response"],raw)
                self.assertLessEqual(ui.observation_retries[0]["host_end_ns"],ui.host_start_ns)
                self.assertEqual(sum("instrument" in command for command in self.args()),1)
                self.assertFalse(any(command[:2]==["shell","input"] for command in self.args()))

    def test_post_observation_foreground_gap_discards_tree_and_retains_known_helper_identity(self):
        absent = "ACTIVITY MANAGER ACTIVITIES (dumpsys activity activities)\n  topResumedActivity=null\n"
        ambiguous = "ACTIVITY MANAGER ACTIVITIES (dumpsys activity activities)\n" + FOREGROUND + "\n" + \
                    FOREGROUND.replace("example.app/.MainActivity", "foreign.app/.Settings") + "\n"
        for raw,code in ((absent,"foreground_unavailable"),(ambiguous,"foreground_ambiguous")):
            with self.subTest(code=code):
                self.fake = FakeAdb()
                self.fake.foregrounds = [FOREGROUND,raw,FOREGROUND,FOREGROUND]
                self.fake.uptimes = ["20.00 0","20.25 0","20.00 0","20.25 0"]
                with patch("android.time.sleep"):
                    ui = self.observer(observer_apk_sha256="a"*64).snapshot()
                self.assertEqual([row["code"] for row in ui.observation_retries],[code])
                self.assertEqual(sum("instrument" in command for command in self.args()),2)
                self.assertEqual(ui.observer_apk_sha256,"a"*64)

    def test_foreground_retry_unknown_helper_does_not_replace_known_identity(self):
        absent = "ACTIVITY MANAGER ACTIVITIES (dumpsys activity activities)\n"
        for drift in (False,True):
            with self.subTest(drift=drift):
                self.fake = FakeAdb()
                self.fake.foregrounds = [FOREGROUND,absent,FOREGROUND,FOREGROUND]
                self.fake.observer_sequence = [{"observer_error":"root_unavailable"},{}]
                self.fake.observer_hashes = ["a"*64, ("b" if drift else "a")*64]
                self.fake.uptimes = ["20.00 0"]*3+["20.25 0"]
                device = self.observer()
                with patch("android.time.sleep"):
                    if drift:
                        with self.assertRaisesRegex(AndroidError,"identity changed"):
                            device.snapshot()
                    else:
                        ui = device.snapshot()
                        self.assertEqual([row["code"] for row in ui.observation_retries],
                                         ["root_unavailable","foreground_unavailable"])
                self.assertFalse(any(command[:2]==["shell","input"] for command in self.args()))

    def test_foreground_transient_cannot_hide_reboot_or_selected_helper_mismatch(self):
        absent = "ACTIVITY MANAGER ACTIVITIES (dumpsys activity activities)\n"
        for drift in ("during_boot","between_boot","helper"):
            with self.subTest(drift=drift):
                self.fake = FakeAdb()
                self.fake.foregrounds = [absent,FOREGROUND,FOREGROUND]
                self.fake.uptimes = ["20.00 0","20.00 0","20.25 0"]
                other = "87654321-1234-5678-1234-567812345678"
                if drift=="during_boot": self.fake.boots=[BOOT,other]
                elif drift=="between_boot": self.fake.boots=[BOOT,BOOT,other]
                else: self.fake.observer_hash="b"*64
                with patch("android.time.sleep"),self.assertRaises(AndroidError):
                    self.observer(observer_apk_sha256="a"*64).snapshot()
                self.assertFalse(any(command[:2]==["shell","input"] for command in self.args()))

    def test_foreground_missing_unknown_or_malformed_output_and_transport_errors_remain_fatal(self):
        for raw in ("", "permission denied", "mFocusedApp=example.app/.MainActivity",
                    "ACTIVITY MANAGER ACTIVITIES\n  mResumedActivity: changed format\n",
                    "ACTIVITY MANAGER ACTIVITIES\n  mResumedActivity ???\n"):
            self.fake.foregrounds = [raw]
            with self.subTest(raw=raw),self.assertRaises(AndroidError) as caught:
                self.observer().snapshot()
            self.assertNotIsInstance(caught.exception,AndroidObservationTransient)
        self.fake = FakeAdb()
        self.fake.fail_args=["shell","dumpsys","activity","activities"]
        with self.assertRaises(AndroidError) as caught:
            self.observer().snapshot()
        self.assertNotIsInstance(caught.exception,AndroidObservationTransient)

    def test_foreground_retry_uses_original_deadline_and_never_retries_dispatched_input(self):
        absent = "ACTIVITY MANAGER ACTIVITIES (dumpsys activity activities)\n"
        self.fake=FakeAdb()
        self.fake.foregrounds=[absent]
        now=[1_000_000_000]
        def advancing(command,**kwargs):
            result=self.fake(command,**kwargs)
            now[0]+=10_000_000
            return result
        device=AndroidDevice("test-device",runner=advancing,clock_ns=lambda:now[0],timeout_s=.08)
        with patch("android.time.sleep",side_effect=lambda seconds:now.__setitem__(0,now[0]+round(seconds*1e9))):
            with self.assertRaises(AndroidObservationDeadline) as caught:
                device.snapshot()
        self.assertEqual(len(caught.exception.observation_retries),1)
        self.assertLessEqual(now[0],1_080_000_000)
        self.assertTrue(all(kwargs["timeout"]<=.08 for _command,kwargs in self.fake.calls))
        self.fake=FakeAdb()
        self.fake.foregrounds=[absent,FOREGROUND,FOREGROUND]
        self.fake.uptimes=["20.00 0","20.00 0","20.25 0"]
        self.fake.timeout_args=["shell","input","tap","60","50"]
        with patch("android.time.sleep"),self.assertRaises(AndroidError):
            self.observer().tap(Selector(text="Mute"))
        self.assertEqual(sum(command==self.fake.timeout_args for command in self.args()),1)

    def test_tap_and_hold_retry_only_pre_input_reads_and_dispatch_once(self):
        for hold in (False, True):
            with self.subTest(hold=hold):
                fake = FakeAdb()
                fake.observer_sequence = [{"observer_error": "root_unavailable"},
                                          {"observer_error": "hierarchy_changed"}, {}]
                fake.uptimes = ["20.00 0"] * 3 + ["20.25 0"]
                device = AndroidDevice("test-device", runner=fake, observation_backend="observer")
                with patch("android.time.sleep"):
                    result = (device.long_press(Selector(text="Mute")) if hold
                              else device.tap(Selector(text="Mute")))
                commands = [command[3:] for command, _kwargs in fake.calls]
                inputs = [value for value in commands if value[:2] == ["shell", "input"]]
                self.assertEqual(inputs, [["shell", "input", "swipe", "60", "50", "60", "50", "900"]]
                                 if hold else [["shell", "input", "tap", "60", "50"]])
                self.assertEqual([row["code"] for row in result.observation_retries],
                                 ["root_unavailable", "hierarchy_changed"])
                self.assertTrue(all(row["host_start_ns"] <= row["host_end_ns"] <= result.host_start_ns
                                    for row in result.observation_retries))
                self.assertEqual(sum("instrument" in value for value in commands), 3)
                self.assertEqual(commands[-1], inputs[0])

    def test_uncertain_input_failure_is_never_redispatched(self):
        self.fake.observer_sequence = [{"observer_error": "root_unavailable"}, {}]
        self.fake.uptimes = ["20.00 0", "20.00 0", "20.25 0"]
        self.fake.timeout_args = ["shell", "input", "tap", "60", "50"]
        with patch("android.time.sleep"), self.assertRaises(AndroidError):
            self.observer().tap(Selector(text="Mute"))
        self.assertEqual(sum(value == self.fake.timeout_args for value in self.args()), 1)
        self.assertEqual(self.args()[-1], self.fake.timeout_args)

    def test_permanent_protocol_failure_after_transient_never_dispatches_input(self):
        self.fake.observer_sequence = [{"observer_error": "root_unavailable"}, {"observer_protocol": "2"}]
        self.fake.uptimes = ["20.00 0"] * 2
        with patch("android.time.sleep"), self.assertRaises(AndroidError) as caught:
            self.observer().tap(Selector(text="Mute"))
        self.assertNotIsInstance(caught.exception, AndroidObservationTransient)
        self.assertFalse(any(value[:2] == ["shell", "input"] for value in self.args()))
        self.assertEqual(sum("instrument" in value for value in self.args()), 2)

    def test_boot_and_exact_helper_identity_cannot_change_between_pre_input_reads(self):
        for changed in ("boot", "hash"):
            with self.subTest(changed=changed):
                fake = FakeAdb()
                fake.observer_sequence = [{"observer_error": "root_unavailable"}, {}]
                fake.uptimes = ["20.00 0", "20.00 0", "20.25 0"]
                if changed == "boot":
                    fake.boots = [BOOT, BOOT, "87654321-1234-5678-1234-567812345678"]
                else:
                    fake.observer_hashes = ["a" * 64, "b" * 64]
                device = AndroidDevice("test-device", runner=fake, observation_backend="observer")
                with patch("android.time.sleep"), self.assertRaisesRegex(AndroidError, "identity changed"):
                    device.tap(Selector(text="Mute"))
                self.assertFalse(any("input" in command for command, _kwargs in fake.calls))

    def test_reboot_during_transient_read_is_permanent(self):
        self.fake.observer_overrides = {"observer_error": "root_unavailable"}
        self.fake.boots = [BOOT, "87654321-1234-5678-1234-567812345678"]
        with self.assertRaises(AndroidError) as caught:
            self.observer().snapshot()
        self.assertNotIsInstance(caught.exception, AndroidObservationTransient)

    def test_outer_snapshot_deadline_clips_every_read_and_expired_deadline_starts_none(self):
        fake = FakeAdb()
        device = AndroidDevice("test-device", runner=fake, clock_ns=lambda: 10_000_000_000)
        device.snapshot(deadline_ns=12_000_000_000)
        # The independent rm cleanup has its own allowance; all observation commands share the outer bound.
        for command, kwargs in fake.calls[:-1]:
            self.assertLessEqual(kwargs["timeout"], 2)
        count = len(fake.calls)
        with self.assertRaises(AndroidObservationDeadline) as caught:
            device.snapshot(deadline_ns=10_000_000_000)
        self.assertEqual(caught.exception.code, "expired_first_read")
        self.assertEqual(len(fake.calls), count)

    def test_insufficient_observer_budget_has_narrow_type_before_instrumentation_starts(self):
        fake = FakeAdb()
        device = AndroidDevice("test-device", runner=fake, observation_backend="observer",
                               clock_ns=lambda: 10_000_000_000)
        with self.assertRaises(AndroidObservationDeadline) as caught:
            device.snapshot(deadline_ns=11_000_000_000)
        self.assertEqual(caught.exception.code, "insufficient_observer_budget")
        self.assertFalse(any("instrument" in command or "input" in command for command, _kwargs in fake.calls))

    def test_startup_retries_only_one_read_on_the_admitted_boot(self):
        import jbv1
        from android import AndroidReadTimeout
        for mode, expected in (("recover", 2), ("persistent", 2), ("reboot", 1), ("spawn", 1)):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as root:
                fake = FakeAdb()
                fake.uptimes = ["20.00 0", "20.00 0", "20.25 0"]
                attempts = []

                def run(command, **kwargs):
                    if "instrument" in command:
                        attempts.append(1)
                        if mode == "spawn":
                            raise OSError("private-serial")
                        fake.observer_timeout = mode == "persistent" or len(attempts) == 1
                    if mode == "reboot" and attempts and command[-1].endswith("/boot_id"):
                        return subprocess.CompletedProcess(command, 0, b"00000000-0000-0000-0000-000000000001", b"")
                    return fake(command, **kwargs)

                device = AndroidDevice("test-device", runner=run, observation_backend="observer",
                                       clock_ns=lambda: 10_000_000_000)
                if mode == "recover":
                    self.assertEqual(jbv1.startup_snapshot(device, BOOT, root).boot_id, BOOT)
                else:
                    error = {"persistent": AndroidReadTimeout, "reboot": jbv1.Incomplete, "spawn": AndroidError}
                    with self.assertRaises(error[mode]) as caught:
                        jbv1.startup_snapshot(device, BOOT, root)
                    self.assertNotIn("private-serial", str(caught.exception))
                self.assertEqual(len(attempts), expected)
                receipt = Path(root) / "jbv1-startup-timeout.json"
                self.assertEqual(receipt.exists(), mode != "spawn")
                if receipt.exists():
                    self.assertIn("observer snapshot timed out", receipt.read_text())
                    self.assertNotIn("test-device", receipt.read_text())
                self.assertFalse(any("start" in cmd or "input" in cmd for cmd, _ in fake.calls))

    def test_identity_protocol_and_adb_failures_are_not_observation_budget_results(self):
        fake = FakeAdb()
        device = AndroidDevice("test-device", runner=fake, observation_backend="observer",
                               observer_apk_sha256="b" * 64, clock_ns=lambda: 10_000_000_000)
        with self.assertRaises(AndroidError) as caught:
            device.snapshot(deadline_ns=11_000_000_000)
        self.assertNotIsInstance(caught.exception, AndroidObservationDeadline)
        for overrides, timeout in (({"observer_protocol": "2"}, False), ({}, True)):
            fake = FakeAdb()
            fake.observer_overrides = overrides
            fake.observer_timeout = timeout
            device = AndroidDevice("test-device", runner=fake, observation_backend="observer",
                                   clock_ns=lambda: 10_000_000_000)
            with self.assertRaises(AndroidError) as caught:
                device.snapshot(deadline_ns=20_000_000_000)
            self.assertNotIsInstance(caught.exception, AndroidObservationDeadline)

    def test_transient_pre_input_reads_do_not_reset_operation_deadline(self):
        fake = FakeAdb()
        fake.observer_overrides = {"observer_error": "root_unavailable"}
        now = [10_000_000_000]

        def advancing_runner(command, **kwargs):
            result = fake(command, **kwargs)
            now[0] += 500_000_000
            return result

        device = AndroidDevice("test-device", runner=advancing_runner, timeout_s=5,
                               observation_backend="observer", clock_ns=lambda: now[0])
        with patch("android.time.sleep"), self.assertRaisesRegex(AndroidError, "deadline"):
            device.tap(Selector(text="Mute"))
        self.assertLessEqual(now[0], 15_000_000_000)
        self.assertFalse(any("input" in command for command, _kwargs in fake.calls))

    def test_screen_timeout_and_wake_are_narrow_and_restore_never_value(self):
        self.assertEqual(self.device.screen_timeout_ms(), 2147483647)
        self.assertEqual(self.device.set_screen_timeout_ms(1800000), 1800000)
        self.assertEqual(self.device.set_screen_timeout_ms(2147483647), 2147483647)
        self.assertEqual(self.device.set_screen_timeout_ms(0), 0)
        self.device.wake()
        self.assertEqual(self.args()[-1], ["shell", "input", "keyevent", "224"])
        writes = [value for value in self.args() if value[:3] == ["shell", "settings", "put"]]
        self.assertEqual(len(writes), 3)
        self.assertTrue(all(value[3:5] == ["system", "screen_off_timeout"] for value in writes))
        for value in (-1, 2147483648, True, 1.5, "1000"):
            with self.assertRaises(ValueError):
                self.device.set_screen_timeout_ms(value)
        for raw in ("null", "-1", "01", "2147483648", "1.5"):
            self.fake.screen_timeout = raw
            with self.assertRaises(AndroidError):
                self.device.screen_timeout_ms()

    def test_timeout_setting_uncertain_write_or_wrong_readback_is_never_retried(self):
        write = ["shell", "settings", "put", "system", "screen_off_timeout", "1800000"]
        self.fake.timeout_args = write
        with self.assertRaises(AndroidError):
            self.device.set_screen_timeout_ms(1800000)
        self.assertEqual(self.args(), [write])
        self.fake.calls.clear()
        self.fake.timeout_args = None
        self.fake.screen_timeout_noop = True
        with self.assertRaisesRegex(AndroidError, "independent readback"):
            self.device.set_screen_timeout_ms(1800000)
        self.assertEqual(self.args(), [write, ["shell", "settings", "get", "system", "screen_off_timeout"]])

    def text_editor(self):
        device,target,context=self.contextual_dialog()
        self.fake.xml=self.fake.xml.replace('text="Delete Generated Set?"','text="Sweep upper GHz"').replace(
            'resource-id="example.app:id/ok" class="android.widget.Button" text="OK" clickable="true" actions="16"',
            'resource-id="example.app:id/ok" class="android.widget.EditText" text="34.200" clickable="false" actions="2097152"')
        tree=ET.fromstring(self.fake.xml)
        field=next(node for node in tree.iter('node') if node.get('resource-id')=='example.app:id/ok')
        field.set('password',str(False).lower())
        self.fake.xml=ET.tostring(tree,encoding='unicode')
        target=Selector(package="example.app",resource_id="example.app:id/ok",class_name="android.widget.EditText",
                        text="34.200",visible=True)
        context=(Selector(package="example.app",resource_id="example.app:id/prompt",text="Sweep upper GHz",visible=True),
                 context[-1])
        return device,target,context

    def test_set_text_numeric_ghz_binds_original_native_editability_and_exact_replacement(self):
        device,target,context=self.text_editor()
        result=device.semantic_set_text(target,"34.300",context=context)
        receipt=result.control_receipt
        payload=json.loads(base64.b64decode(receipt["request_target_base64"]))
        self.assertEqual(result.input_method,"semantic_set_text")
        self.assertEqual(receipt["action_id"],"2097152")
        self.assertEqual(receipt["requested_text"],"34.300")
        self.assertEqual(payload["path"][0]["text"],"34.200")
        self.assertEqual(payload["selector"]["text"],"34.200")
        self.assertEqual(payload["replacement_text"],"34.300")
        self.assertEqual(receipt["target_editable"],"true")
        self.assertEqual(receipt["set_text_cache_clear_count"],"2")
        self.assertTrue(receipt["response_admitted"])
        self.assertTrue(receipt["action_attempted"])
        self.assertTrue(receipt["accepted"])
        self.assertEqual(len(self.control_calls()),1)
        # Input admission retains the actual original target. It never invents
        # a successful post-action field readback.
        self.assertEqual(result.node.text,"34.200")
        self.assertFalse(any(args[:3]==["shell","input","text"] for args in self.args()))

    def test_set_text_refuses_stale_original_unsupported_noneditable_or_password_field_before_input(self):
        for cause in ("stale_text","action","class","password","foreign","hidden","duplicate_context"):
            device,target,context=self.text_editor()
            if cause=="stale_text":self.fake.xml=self.fake.xml.replace('text="34.200"','text="34.250"')
            elif cause=="action":self.fake.xml=self.fake.xml.replace('actions="2097152"','actions="16"')
            elif cause=="class":self.fake.xml=self.fake.xml.replace('android.widget.EditText','android.widget.TextView')
            elif cause in {"password","hidden"}:
                tree=ET.fromstring(self.fake.xml)
                field=next(node for node in tree.iter('node') if node.get('resource-id')=='example.app:id/ok')
                field.set('password' if cause=='password' else 'visible-to-user',str(cause=='password').lower())
                self.fake.xml=ET.tostring(tree,encoding='unicode')
            elif cause=="foreign":self.fake.xml=self.fake.xml.replace('resource-id="example.app:id/ok"','resource-id="foreign.app:id/ok"')
            else:context=(context[0],context[0])
            with self.subTest(cause=cause),self.assertRaises(AndroidError):
                device.semantic_set_text(target,"34.300",context=context)
            self.assertEqual(self.control_calls(),[])

    def test_set_text_validates_replacement_and_explicit_target_context_before_dispatch(self):
        for value in (None,True,34.3,"", "34.200","x"*129,"34.300\n","é", "a\x00b"):
            device,target,context=self.text_editor()
            with self.subTest(value=value),self.assertRaises(ValueError):
                device.semantic_set_text(target,value,context=context)
            self.assertEqual(self.control_calls(),[])
        device,target,context=self.text_editor()
        with self.assertRaises(ValueError):device.semantic_set_text(target,"34.300",context=())
        self.assertEqual(self.control_calls(),[])

    def test_set_text_api31_or_unknown_sdk_refuses_before_observation_or_input(self):
        for sdk in ("31", "32", "33", "unknown"):
            device,target,context=self.text_editor()
            with self.subTest(sdk=sdk),patch.object(device,"_text",return_value=sdk),patch.object(device,"snapshot") as snapshot:
                with self.assertRaises(AndroidError):device.semantic_set_text(target,"34.300",context=context)
                snapshot.assert_not_called()
            self.assertEqual(self.control_calls(),[])

    def test_set_text_changed_helper_after_action_is_uncertain_and_keeps_original_source(self):
        device,target,context=self.text_editor()
        self.fake.observer_hashes=["a"*64,"a"*64,"c"*64]
        with self.assertRaises(AndroidControlError) as caught:
            device.semantic_set_text(target,"34.300",context=context)
        self.assertEqual(caught.exception.code,"post_action_identity_or_clock_check_failed")
        self.assertEqual(caught.exception.control_receipt["requested_text"],"34.300")
        self.assertEqual(caught.exception.node.text,"34.200")
        self.assertEqual(len(self.control_calls()),1)

    def test_set_text_native_false_accepted_is_terminal_and_not_a_field_readback(self):
        device,target,context=self.text_editor()
        self.fake.control_overrides={"accepted":"false"}
        result=device.semantic_set_text(target,"34.300",context=context)
        self.assertFalse(result.control_receipt["accepted"])
        self.assertTrue(result.control_receipt["response_admitted"])
        self.assertEqual(result.node.text,"34.200")
        self.assertEqual(len(self.control_calls()),1)

    def test_set_text_uncertain_reply_retains_once_request_and_has_no_typing_fallback(self):
        device,target,context=self.text_editor()
        self.fake.control_timeout=True
        with self.assertRaises(AndroidControlError) as caught:
            device.semantic_set_text(target,"34.300",context=context)
        error=caught.exception
        self.assertEqual(error.code,"uncertain_dispatch")
        self.assertEqual(error.control_receipt["requested_text"],"34.300")
        self.assertFalse(error.control_receipt["response_admitted"])
        self.assertNotIn("accepted",error.control_receipt)
        self.assertEqual(error.snapshot.select_unique(target).text,"34.200")
        self.assertEqual(len(self.control_calls()),1)
        self.assertFalse(any(args[:2]==["shell","input"] for args in self.args()))

    def test_set_text_wrong_argument_editability_cache_context_or_identity_receipt_is_terminal(self):
        for changes in ({"target_editable":"false"},{"target_password":"true"},{"set_text_cache_clear_count":"1"},
                        {"requested_text_base64":base64.b64encode(b"34.400").decode()},
                        {"context_validated":"false"},{"target_actions":"16"}, {"control_action":"click"}):
            device,target,context=self.text_editor()
            self.fake.control_overrides=changes
            with self.subTest(changes=changes),self.assertRaises(AndroidControlError):
                device.semantic_set_text(target,"34.300",context=context)
            self.assertEqual(len(self.control_calls()),1)



if __name__ == "__main__":
    unittest.main()
