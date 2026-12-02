"""Synthetic packet and app evidence for CF-stimulated sweep reads, no devices."""
from copy import deepcopy
import hashlib
import json
import base64
from pathlib import Path
import sys
import unittest

sys.path.insert(0,str(Path(__file__).resolve().parent))
sys.path.insert(0,str(Path(__file__).resolve().parent/"bench"))
import jbv1_sweep_contract as subject
from test_jbv1_controls import command, packet
from test_jbv1_programming_contract import MODEL, action, observation, accepted_reply

INPUT = {"package":subject.PACKAGE,"resource_id":subject.PACKAGE+":id/tvCF","visible":True}


def native(source,enabled,when):
    result=action(source,enabled)
    receipt=result["control_receipt"]
    payload=json.loads(base64.b64decode(receipt["request_target_base64"]))
    payload["selector"]=INPUT
    payload["path"][0].update({"resource-id":INPUT["resource_id"],"text":"CF"})
    receipt["request_target_base64"]=base64.b64encode(json.dumps(payload).encode()).decode()
    for prefix in ("target_","anchor_"):
        receipt[prefix+"resource_id"]=INPUT["resource_id"]
        receipt[prefix+"text"]="CF"
    result["target"].update(resource_id=INPUT["resource_id"],text="CF")
    result["host_bounds_ns"]=[when,when+10]
    return result


def response(packet_id,data,when,sequence):
    raw=bytes.fromhex(packet(packet_id,data))
    if packet_id==0x66:
        value=bytearray(raw);value[1]=0xD8;value[-2]=sum(value[:-2])%256;raw=bytes(value)
    value=2_166_136_261
    for byte in raw:
        value=((value^byte)*16_777_619)&0xFFFFFFFF
    return {"state":"notification_requested","characteristic":"B2CE","hostMonotonicNs":when,
            "globalTxSequence":sequence,"payloadHex":raw.hex().upper(),
            "payloadSha256":hashlib.sha256(raw).hexdigest(),"payloadFnv1a32":f"{value:08X}"}


def pair(packet_id,data,when,sequence):
    queued=response(packet_id,data,when,sequence)
    return [queued,accepted_reply(queued,when+5)]


def main(source,when):
    result=observation(source,when)
    result["fields"].update(programming_profile_label="Unknown")
    return result


def fixture(*,restore=False):
    enabled={**deepcopy(MODEL),"userBytes":subject.cf_user_bytes_target(MODEL,enabled=True)}
    before=main("original",160)
    source=observation("popup_on",180,screen="quick_change")
    on=native(source,True,200)
    events=[{"state":"session_transport","active":True},command(0x11,(),MODEL,100,1),
            *pair(0x12,MODEL["userBytes"],120,1),command(0x13,enabled["userBytes"],enabled,205,2),
            command(0x19,(),enabled,220,3),*pair(0x65,[0x19],225,2),
            command(0x19,(),enabled,240,4),*pair(0x20,[1],245,3),command(0x16,(),enabled,260,5),
            *pair(0x66,[0x16],265,4)]
    for index,row in enumerate(MODEL["sweepDefinitions"]):
        data=[0x80|index,row["upperMHz"]>>8,row["upperMHz"]&255,row["lowerMHz"]>>8,row["lowerMHz"]&255]
        events.extend(pair(0x17,data,275+index*10,5+index))
    table=observation("table",330,screen="current_sweeps")
    table["fields"]["current_sweeps"]=deepcopy(MODEL["sweepDefinitions"])
    after=[before,source,table]
    off=None
    if restore:
        off_source=observation("popup_off",480,screen="quick_change")
        off=native(off_source,False,500)
        after.extend([off_source,main("restored",560)])
        events.extend([command(0x13,MODEL["userBytes"],MODEL,505,6),command(0x11,(),MODEL,530,7),
                       *pair(0x12,MODEL["userBytes"],535,7)])
    return events,before,on,off,after


class SweepReadContractTests(unittest.TestCase):
    def grade(self,data=None,*,restore=False,**kwargs):
        events,before,on,off,after=fixture(restore=restore) if data is None else data
        args={"original_model":MODEL,"baseline_event_index":1,"deadline_ns":700 if restore else 400,
              "input_target":INPUT}
        args.update(kwargs)
        if restore:
            return subject.grade_cf_restore(events,before,on,off,after,**args)
        return subject.grade_cf_sweep_read(events,before,on,after,**args)

    def test_literal_enabled_write_maximum_and_unchanged_sweeps_without_cf_ui_claim(self):
        data=fixture()
        self.assertEqual(data[0][4]["commandHex"],"AADAE613077FF7FFFFFFFFF6AB")
        self.assertEqual(data[0][5]["commandHex"],"AADAE6190184AB")
        self.assertEqual(data[0][10]["payloadHex"],"AAD6EA2002018DAB")
        result=self.grade(data)
        self.assertEqual(result["result"],"PASS")
        self.assertFalse(result["cf_ui_indicator_qualified"])
        self.assertFalse(result["sweep_writes_qualified"])
        self.assertFalse(result["notification_acceptance_is_app_ack"])
        self.assertEqual(len([row for row in result["sweep_readbacks"] if row["packet_id"]==0x17]),2)

    def test_restore_uses_independent_original_six_bytes_and_fresh_main_context(self):
        data=fixture(restore=True)
        result=self.grade(data,restore=True)
        self.assertEqual(result["result"],"PASS")
        self.assertEqual(result["restored_user_byte_readbacks"][0]["user_bytes"],MODEL["userBytes"])
        self.assertEqual(result["upstream_writes"][-1]["modelState"],MODEL)
        self.assertNotIn("cf_enabled",data[-1][-1]["fields"])

    def test_optional_preconsumed_fault_needs_no_invented_rejection_or_fresh_sections_query(self):
        data=fixture(); del data[0][5:8]
        data[0][5]["commandSequence"]=3;data[0][8]["commandSequence"]=4
        del data[0][9:11]  # No Busy is required after its one-time fixture exercise.
        self.assertEqual(self.grade(data)["result"],"PASS")

    def test_missing_max_query_retry_reply_definitions_or_last_slot_never_passes(self):
        for index in (5,6,7,8,9,10,11,14,15,16,17):
            with self.subTest(index=index):
                data=fixture();data[0].pop(index)
                self.assertNotEqual(self.grade(data)["result"],"PASS")
        data=fixture()
        data[0][-2:]=pair(0x17,[0x80,0x5E,0x56,0x5D,0xF2],285,6)
        self.assertEqual(self.grade(data)["result"],"INCOMPLETE")

    def test_bad_maximum_wrong_edges_index_checksum_header_and_later_bad_reply_fail(self):
        for packet_id,body in ((0x20,[2]),(0x17,[0x81,0x85,0x99,0x85,0x34]),
                               (0x17,[0x82,0x85,0x98,0x85,0x34]),(0x65,[0x16]),(0x66,[0x19])):
            data=fixture();data[0].extend(pair(packet_id,body,310,9))
            self.assertEqual(self.grade(data)["result"],"FAIL")
        for patch in ({"payloadHex":"AAD6EA17ZZ"},{"payloadHex":"AAD6EA1706818598853400AB"},
                      {"characteristic":"B4E0"}):
            data=fixture();bad=deepcopy(data[0][-1]);bad.update(hostMonotonicNs=310,globalTxSequence=9,**patch);data[0].append(bad)
            self.assertEqual(self.grade(data)["result"],"FAIL")

    def test_queue_acceptance_and_query_order_cannot_be_faked_or_reused(self):
        for patch in ({"payloadSha256":"c"*64},{"globalTxSequence":True},{"stimulusSequence":3},
                      {"attemptedHostMonotonicNs":100},{"hostMonotonicNs":None}):
            data=fixture();data[0][-1].update(patch)
            self.assertEqual(self.grade(data)["result"],"INCOMPLETE")
        data=fixture();data[0][-1]["state"]="notification_dropped"
        self.assertEqual(self.grade(data)["result"],"INCOMPLETE")
        data=fixture();data[0][-2]["globalTxSequence"]=1;data[0][-1]["globalTxSequence"]=1
        self.assertEqual(self.grade(data)["result"],"INCOMPLETE")
        data=fixture();data[0][11]["hostMonotonicNs"]=244
        self.assertNotEqual(self.grade(data)["result"],"PASS")

    def test_no_sweep_write_or_nonowned_change_can_hide_behind_restored_state(self):
        for key,value in (("mode",119),("savedMainVolume",4),("userBytes",[126,247,255,255,255,255]),
                          ("sweepDefinitions",[]),("schemaVersion",True)):
            data=fixture();data[0][8]["modelState"][key]=value
            self.assertEqual(self.grade(data)["result"],"FAIL")
        for command_id in (0x14,0x15,0x18,0x34,0x36,0x39):
            data=fixture();data[0][8]["commandID"]=command_id
            self.assertEqual(self.grade(data)["result"],"FAIL")
        data=fixture();data[0][4]["accepted"]=False
        self.assertEqual(self.grade(data)["result"],"FAIL")

    def test_fresh_table_requires_all_actual_typed_rows_not_cached_or_wrong_values(self):
        for mutation in (lambda row:row.update(host_bounds_ns=[270,280]),
                         lambda row:row["fields"]["current_sweeps"].pop(),
                         lambda row:row["fields"]["current_sweeps"][0].update(index=False),
                         lambda row:row["fields"]["current_sweeps"][1].update(lowerMHz=34101),
                         lambda row:row.update(field_errors={"current_sweeps":"unknown"}),
                         lambda row:row.update(boot_id="other")):
            data=fixture();mutation(data[-1][-1])
            self.assertEqual(self.grade(data)["result"],"INCOMPLETE")
        data=fixture();later=deepcopy(data[-1][-1]);later.update(source_id="later",host_bounds_ns=[350,360])
        later["fields"]["current_sweeps"][1]["upperMHz"]=34201;data[-1].append(later)
        self.assertEqual(self.grade(data)["result"],"FAIL")

    def test_restore_missing_query_wrong_bytes_missing_ui_or_competing_write_never_passes(self):
        for removed in (-1,-2,-3,-4):
            data=fixture(restore=True);data[0].pop(removed)
            self.assertNotEqual(self.grade(data,restore=True)["result"],"PASS")
        data=fixture(restore=True);data[-1][-1]["fields"]["programming_profile_label"]="Other"
        self.assertEqual(self.grade(data,restore=True)["result"],"INCOMPLETE")
        data=fixture(restore=True);data[0][-4]["payloadHex"]="7FF7FFFFFFFF"
        self.assertEqual(self.grade(data,restore=True)["result"],"FAIL")

    def test_user_byte_reply_identity_cannot_be_reused_across_baseline_sweeps_and_restore(self):
        for sequence in (1,5,6):
            data=fixture(restore=True)
            for row in data[0][-2:]:
                row["globalTxSequence"]=sequence
            self.assertEqual(self.grade(data,restore=True)["result"],"INCOMPLETE")
        data=fixture()
        enabled=data[0][4]["modelState"]
        data[0].extend([command(0x11,(),enabled,305,6),*pair(0x12,enabled["userBytes"],310,7)])
        self.assertEqual(self.grade(data)["result"],"PASS")
        for row in data[0][-2:]:
            row["globalTxSequence"]=1
        self.assertEqual(self.grade(data)["result"],"INCOMPLETE")

    def test_later_identical_user_byte_polls_cannot_reverse_actual_acceptance_order(self):
        data=fixture(restore=True)
        data[0].extend([command(0x11,(),MODEL,545,8),*pair(0x12,MODEL["userBytes"],550,8)])
        self.assertEqual(self.grade(data,restore=True)["result"],"PASS")
        accepted=data[0].pop(-4)
        accepted.update(hostMonotonicNs=559,attemptedHostMonotonicNs=558)
        data[0].append(accepted)
        self.assertEqual(self.grade(data,restore=True)["result"],"INCOMPLETE")

    def test_source_epoch_closed_prefix_identity_and_original_deadline(self):
        for patch in ({"transportGeneration":2},{"commandSequence":7},{"hostMonotonicNs":None}):
            data=fixture();data[0][11].update(patch)
            self.assertEqual(self.grade(data)["result"],"INCOMPLETE")
        for patch in ({},{"hostMonotonicNs":350},{"observerHostMonotonicNs":9000}):
            data=fixture();data[0].append({"state":"session_transport","active":False,**patch})
            self.assertEqual(self.grade(data)["result"],"INCOMPLETE")
        data=fixture();data[2]["control_receipt"]["accepted"]=False
        self.assertEqual(self.grade(data)["result"],"INCOMPLETE")
        data=fixture();data[0][-1]["hostMonotonicNs"]=401
        self.assertEqual(self.grade(data)["result"],"INCOMPLETE")
        data=fixture();self.assertEqual(self.grade(data,event_end_index=len(data[0])-1)["result"],"INCOMPLETE")
        data=fixture();end=len(data[0]);data[0].append(command(1,(),data[0][4]["modelState"],500,6))
        self.assertEqual(self.grade(data,event_end_index=end,observed_until_ns=350)["result"],"PASS")


if __name__=="__main__":
    unittest.main()
