"""Real adapter/receipt controls for two named rows with Auto+Manual switches."""
import base64
import json
from pathlib import Path
import sys
import unittest
import xml.etree.ElementTree as ET

sys.path.insert(0, str(Path(__file__).resolve().parent / 'bench'))

import android as a
import test_bench_android as fixtures


def xml(*,duplicate=False,missing=False,nested=False,other_checked=False):
    def node(cls,bounds,*,rid='',text='',checked=None,children=''):
        attrs={'package':'example.app','resource-id':rid,'text':text,'content-desc':'','class':cls,'bounds':bounds,
            'enabled':'true','visible-to-user':'true','password':'false','clickable':'true' if checked is not None else 'false',
            'checkable':'true' if checked is not None else 'false','checked':str(bool(checked)).lower(),
            'selected':'false','actions':'16' if checked is not None else ''}
        from xml.sax.saxutils import quoteattr
        return '<node '+' '.join(k+'='+quoteattr(v) for k,v in attrs.items())+'>'+children+'</node>'
    rows=[]
    for index,name in enumerate(('Original real','Original proxy')):
        top=100+index*200
        title=node('android.widget.TextView',f'[10,{top+10}][200,{top+50}]',rid='example.app:id/tvName',text=name)
        auto=node('android.widget.Switch',f'[220,{top+10}][300,{top+50}]',rid='example.app:id/swAutoStart',checked=False)
        manual=node('android.widget.Switch',f'[320,{top+10}][400,{top+50}]',rid='example.app:id/swManualStart',checked=other_checked)
        if index==1:
            if missing:auto=''
            if duplicate:auto+=auto
            if nested:auto=node('android.widget.TableRow',f'[210,{top}][310,{top+100}]',children=auto)
        rows.append(node('android.widget.TableRow',f'[0,{top}][500,{top+150}]',children=title+auto+manual))
    return '<hierarchy>'+node('android.widget.FrameLayout','[0,0][600,800]',children=''.join(rows))+'</hierarchy>'


def update_node(source, resource_id, bounds, **attributes):
    root=ET.fromstring(source)
    selected=[node for node in root.iter('node')
        if node.get('resource-id')==resource_id and node.get('bounds')==bounds]
    if len(selected)!=1:raise AssertionError('fixture target is missing or ambiguous')
    selected[0].attrib.update(attributes)
    return ET.tostring(root,encoding='unicode')


ANCHOR=a.Selector(package='example.app',resource_id='example.app:id/tvName',text='Original proxy',
    class_name='android.widget.TextView',enabled=True,visible=True)
TARGET=a.Selector(package='example.app',resource_id='example.app:id/swAutoStart',class_name='android.widget.Switch',
    checked=False,enabled=True,visible=True,clickable=True)


class Fake(fixtures.FakeAdb):
    def __call__(self,command,**kwargs):
        if command[-1:]==[a.CONTROL_COMPONENT]:
            payload=json.loads(base64.b64decode(command[command.index('target_base64')+1]))
            if 'row_target_selector' in payload:
                for key,value in {'row_scope_validated':'true','row_cache_clear_count':'2',
                        'row_checkable_count':str(len(payload['row_checkables'])),'display_id':'0'}.items():
                    self.control_overrides.setdefault(key,value)
        return super().__call__(command,**kwargs)


class RowClickTests(unittest.TestCase):
    def device(self,**shape):
        fake=Fake();fake.xml=xml(**shape);fake.uptimes=['20.00 0','20.25 0','20.25 0','20.50 0']
        return a.AndroidDevice('test-device',runner=fake,observation_backend='observer',observer_apk_sha256='a'*64),fake
    def calls(self,fake):return [r[0] for r in fake.calls if r[0][-1:]==[a.CONTROL_COMPONENT]]
    def click(self,device):return device.semantic_click(ANCHOR,expected_checked=False,checkable_target=True,checkable_selector=TARGET)

    def test_same_row_target_uses_exact_title_and_preserves_both_checkable_states(self):
        device,fake=self.device();result=self.click(device)
        self.assertEqual(result.input_method,'semantic_click');self.assertEqual(result.matched_node.text,'Original proxy')
        self.assertEqual(result.node.resource_id,'example.app:id/swAutoStart');self.assertEqual(result.node.bounds,(220,310,300,350))
        receipt=result.control_receipt
        self.assertIs(receipt['row_scope_validated'],True);self.assertEqual(receipt['row_checkable_count'],2)
        self.assertEqual(receipt['row_cache_clear_count'],2)
        for key in ('accepted','action_attempted','response_admitted'):self.assertIs(receipt[key],True)
        self.assertIsNotNone(result.raw_control_response);self.assertEqual(len(self.calls(fake)),1)
        payload=json.loads(base64.b64decode(receipt['request_target_base64']))
        self.assertEqual(payload['selector']['text'],'Original proxy');self.assertEqual(payload['row_target_selector']['resource_id'],'example.app:id/swAutoStart')
        self.assertEqual(payload['path'][payload['guard_steps']]['class'],'android.widget.TableRow')
        self.assertEqual([r['description']['resource-id'] for r in payload['row_checkables']],
            ['example.app:id/swAutoStart','example.app:id/swManualStart'])
        self.assertEqual([r['checked'] for r in payload['row_checkables']],[False,False])

    def test_current_original_checked_true_is_explicit_not_a_requested_post_state(self):
        device,fake=self.device()
        fake.xml=update_node(fake.xml,'example.app:id/swAutoStart','[220,310][300,350]',checked='true')
        target=a.Selector(**{**vars(TARGET),'checked':True})
        result=device.semantic_click(ANCHOR,expected_checked=True,checkable_target=True,checkable_selector=target)
        self.assertEqual(result.control_receipt['guard_checked'],'true');self.assertIs(result.node.checked,True)

    def test_missing_duplicate_or_nested_target_never_climbs_into_other_row(self):
        for options in ({'missing':True},{'duplicate':True},{'nested':True}):
            with self.subTest(options=options):
                device,fake=self.device(**options)
                with self.assertRaises(a.AndroidError):self.click(device)
                self.assertEqual(self.calls(fake),[])

    def test_hidden_disabled_ambiguous_anchor_or_changed_target_refuse_before_dispatch(self):
        for defect in ('hidden','disabled','checked','anchor_duplicate','class','rowless'):
            device,fake=self.device()
            if defect=='hidden':fake.xml=fake.xml.replace('text="Original proxy" content-desc="" class="android.widget.TextView" bounds="[10,310][200,350]" enabled="true" visible-to-user="true"',
                'text="Original proxy" content-desc="" class="android.widget.TextView" bounds="[10,310][200,350]" enabled="true" visible-to-user="false"')
            elif defect=='disabled':fake.xml=fake.xml.replace('class="android.widget.Switch" bounds="[220,310][300,350]" enabled="true"','class="android.widget.Switch" bounds="[220,310][300,350]" enabled="false"')
            elif defect=='checked':fake.xml=update_node(fake.xml,'example.app:id/swAutoStart','[220,310][300,350]',checked='true')
            elif defect=='anchor_duplicate':fake.xml=fake.xml.replace('Original real','Original proxy')
            elif defect=='class':fake.xml=fake.xml.replace('android.widget.TableRow','android.widget.LinearLayout')
            else:fake.xml=fake.xml.replace('android.widget.TableRow','android.widget.FrameLayout')
            with self.subTest(defect=defect),self.assertRaises(a.AndroidError):self.click(device)
            self.assertEqual(self.calls(fake),[])

    def test_owned_non_target_checked_state_is_bound_without_policy_override(self):
        device,fake=self.device(other_checked=True)
        result=self.click(device)
        payload=json.loads(base64.b64decode(result.control_receipt['request_target_base64']))
        self.assertEqual([r['checked'] for r in payload['row_checkables']],[False,True])
        self.assertEqual(len(self.calls(fake)),1)

    def test_no_row_selector_keeps_original_ambiguous_guard_refusal(self):
        device,fake=self.device()
        with self.assertRaises(a.AndroidError):device.semantic_click(ANCHOR,expected_checked=False,checkable_target=True)
        self.assertEqual(self.calls(fake),[])

    def test_wrong_native_scope_count_cache_window_or_accepted_false_is_terminal_once(self):
        for key,value in (('row_scope_validated','false'),('row_checkable_count','1'),('row_cache_clear_count','1'),('display_id','1')):
            device,fake=self.device();fake.control_overrides[key]=value
            with self.subTest(key=key),self.assertRaises(a.AndroidControlError) as caught:self.click(device)
            self.assertEqual(caught.exception.code,'invalid_action_receipt');self.assertEqual(len(self.calls(fake)),1)
            self.assertIsNotNone(caught.exception.raw_control_response)
        device,fake=self.device();fake.control_overrides['accepted']='false';result=self.click(device)
        self.assertIs(result.control_receipt['accepted'],False);self.assertEqual(len(self.calls(fake)),1)

    def test_unknown_or_attempted_native_error_is_retained_without_retry(self):
        for attempted in ('false','true'):
            device,fake=self.device();fake.control_overrides.update(control_error='row_target_changed',action_attempted=attempted,accepted='unknown')
            with self.assertRaises(a.AndroidControlError) as caught:self.click(device)
            self.assertEqual(len(self.calls(fake)),1);self.assertIsNotNone(caught.exception.raw_control_response)
            self.assertEqual(caught.exception.control_receipt['action_attempted'],attempted)

    def test_invalid_api_combinations_and_old_helper_version_refuse_before_controller(self):
        device,fake=self.device()
        for changes in ({'checkable_target':False},{'expected_checked':None},{'clickable_ancestor':True},
                {'checkable_selector':a.Selector(**{**vars(TARGET),'package':'other.app'})}):
            kwargs={'expected_checked':False,'checkable_target':True,'checkable_selector':TARGET};kwargs.update(changes)
            with self.subTest(changes=changes),self.assertRaises(ValueError):device.semantic_click(ANCHOR,**kwargs)
        self.assertEqual(self.calls(fake),[])
        device,fake=self.device();fake.observer_version='1.12';fake.observer_code='13'
        with self.assertRaises(a.AndroidError):self.click(device)
        self.assertEqual(self.calls(fake),[])


if __name__=='__main__':unittest.main()
