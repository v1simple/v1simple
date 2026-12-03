"""Opt-in blank CheckBox context: real adapter and owning Java admission checks."""
import base64
from dataclasses import replace
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch
import xml.etree.ElementTree as ET

import android as a
import test_bench_android as fixtures
from test_android_row_schema import condition, jdk_tool, CONTROL


def editor(checked=False):
    def node(parent, name, text, cls, bounds, **extra):
        return ET.SubElement(parent, 'node', {'package': 'example.app', 'resource-id': 'example.app:id/'+name,
            'text': text, 'content-desc': '', 'class': cls, 'bounds': bounds, 'enabled': 'true',
            'visible-to-user': 'true', 'password': 'false', 'clickable': 'false', 'checkable': 'false',
            'checked': 'false', 'selected': 'false', **extra})
    hierarchy=ET.Element('hierarchy')
    root=node(hierarchy,'root','','android.widget.FrameLayout','[0,0][600,800]')
    node(root,'save','SAVE','android.widget.Button','[400,700][580,780]',clickable='true',actions='16')
    for index,(name,text) in enumerate((('name','Generated profile'),('generation','Gen2'),('region','USA'),('mode','Logic'))):
        node(root,name,text,'android.widget.TextView',f'[20,{100+index*80}][300,{140+index*80}]')
    node(root,'option','','android.widget.CheckBox','[320,200][400,260]',checkable='true',
         checked=str(checked).lower(),clickable='true',actions='16')
    target=a.Selector(package='example.app',resource_id='example.app:id/save',text='SAVE',visible=True)
    context=tuple(a.Selector(package='example.app',resource_id='example.app:id/'+name,text=text,visible=True)
        for name,text in (('name','Generated profile'),('generation','Gen2'),('region','USA'),('mode','Logic')))
    context+=(a.Selector(package='example.app',resource_id='example.app:id/option',text='',
        class_name='android.widget.CheckBox',checked=checked,visible=True,enabled=True),)
    return ET.tostring(hierarchy,encoding='unicode'),target,context


class Fake(fixtures.FakeAdb):
    def __call__(self,command,**kwargs):
        if command[-1:]==[a.CONTROL_COMPONENT]:
            payload=json.loads(base64.b64decode(command[command.index('target_base64')+1]))
            if payload.get('context_mode')=='checked_context':
                for key,value in {'context_mode':'checked_context','checked_context_blank_count':'1',
                                  'checked_context_cache_clear_count':'2'}.items():
                    self.control_overrides.setdefault(key,value)
        return super().__call__(command,**kwargs)


def device(checked=False):
    fake=Fake();fake.xml,target,context=editor(checked)
    fake.uptimes=['20.00 0','20.25 0','20.25 0','20.50 0']
    dev=a.AndroidDevice('test-device',runner=fake,observation_backend='observer',observer_apk_sha256='a'*64)
    return dev,fake,target,context


def controls(fake):
    return [r[0] for r in fake.calls if r[0][-1:]==[a.CONTROL_COMPONENT]]


def change_xml(fake,**attributes):
    root=ET.fromstring(fake.xml)
    node=next(n for n in root.iter('node') if n.get('resource-id')=='example.app:id/option')
    node.attrib.update(attributes)
    fake.xml=ET.tostring(root,encoding='unicode')


class CheckedContextTests(unittest.TestCase):
    def test_both_original_checked_states_have_one_raw_bound_click_and_four_positive_anchors(self):
        for checked in (False,True):
            with self.subTest(checked=checked):
                dev,fake,target,context=device(checked)
                result=dev.semantic_click(target,context=context,context_mode='checked_context')
                self.assertEqual(len(controls(fake)),1)
                receipt=result.control_receipt
                self.assertTrue(receipt['response_admitted']);self.assertTrue(receipt['action_attempted'])
                self.assertTrue(receipt['accepted']);self.assertIsNotNone(result.raw_control_response)
                self.assertEqual(receipt['context_mode'],'checked_context')
                self.assertEqual(receipt['checked_context_blank_count'],'1')
                self.assertEqual(receipt['checked_context_cache_clear_count'],'2')
                payload=json.loads(base64.b64decode(receipt['request_target_base64']))
                self.assertEqual(len(payload),14);self.assertEqual(payload['context_mode'],'checked_context')
                self.assertEqual(len(payload['context']),5)
                blank=payload['context'][-1]
                self.assertEqual(blank['description']['text'],'');self.assertIs(blank['checked'],checked)
                self.assertTrue(blank['checkable']);self.assertIs(blank['selector']['checked'],checked)
                self.assertIs(result.node,result.matched_node)

    def test_blank_never_enters_default_positive_context_or_other_action_routes(self):
        dev,fake,target,context=device()
        with self.assertRaises(ValueError):dev.semantic_click(target,context=context)
        for extra in ({'clickable_ancestor':True},{'expected_checked':False},{'checkable_target':True},
                      {'checkable_selector':context[-1]}):
            with self.subTest(extra=extra),self.assertRaises(ValueError):
                dev.semantic_click(target,context=context,context_mode='checked_context',**extra)
        with self.assertRaises(ValueError):dev._semantic_action(target,'set_text',context=context,
            replacement_text='New',context_mode='checked_context')
        self.assertEqual(controls(fake),[])

    def test_checked_context_parameter_shape_is_explicit_and_exact(self):
        dev,fake,target,context=device()
        invalid=[(),context[:-1],context+(context[0],),context[:-1]+(replace(context[-1],text=' '),),
            context[:-1]+(replace(context[-1],text=None),),context[:-1]+(replace(context[-1],class_name=None),),
            context[:-1]+(replace(context[-1],checked=None),),context[:-1]+(replace(context[-1],checked=0),),
            context[:-1]+(replace(context[-1],enabled=None),),context[:-1]+(replace(context[-1],visible=False),),
            context[:-1]+(replace(context[-1],resource_id=None),),context[:-1]+(replace(context[-1],package='foreign.app'),),
            (replace(context[0],text=''),*context[1:]),(*context[:-2],target,context[-1])]
        for selected in invalid:
            with self.subTest(selected=selected),self.assertRaises((ValueError,a.AndroidError)):
                dev.semantic_click(target,context=selected,context_mode='checked_context')
        for mode in ('',None,True,'positive','checked_context '):
            with self.subTest(mode=mode),self.assertRaises(ValueError):
                dev.semantic_click(target,context=context,context_mode=mode)
        self.assertEqual(controls(fake),[])

    def test_actual_checkbox_and_all_positive_nodes_must_remain_unique_visible_enabled_and_in_root(self):
        for attrs in ({'checked':'true'},{'checked':'0'},{'checkable':'false'}, {'class':'android.widget.Switch'},
                      {'text':'Changed'},{'visible-to-user':'false'},{'enabled':'false'},
                      {'bounds':'[580,200][620,260]'}):
            with self.subTest(attrs=attrs):
                dev,fake,target,context=device();change_xml(fake,**attrs)
                with self.assertRaises(a.AndroidError):dev.semantic_click(target,context=context,context_mode='checked_context')
                self.assertEqual(controls(fake),[])
        for kind in ('duplicate','missing','positive_hidden','root_foreign'):
            with self.subTest(kind=kind):
                dev,fake,target,context=device();tree=ET.fromstring(fake.xml);root=tree[0]
                if kind=='duplicate':root.append(ET.fromstring(ET.tostring(root[-1])))
                elif kind=='missing':root.remove(root[-1])
                elif kind=='positive_hidden':root[1].set('visible-to-user','false')
                else:root.set('package','foreign.app')
                fake.xml=ET.tostring(tree,encoding='unicode')
                with self.assertRaises(a.AndroidError):dev.semantic_click(target,context=context,context_mode='checked_context')
                self.assertEqual(controls(fake),[])

    def test_api34_cache_capability_is_required_before_snapshot(self):
        for sdk in ('31','33','unknown'):
            dev,fake,target,context=device()
            with self.subTest(sdk=sdk),patch.object(dev,'_text',return_value=sdk),patch.object(dev,'snapshot') as snap:
                with self.assertRaises(a.AndroidError):dev.semantic_click(target,context=context,context_mode='checked_context')
                snap.assert_not_called();self.assertEqual(controls(fake),[])

    def test_native_mode_cache_cardinality_root_and_raw_payload_echo_are_mandatory_without_retry(self):
        variants=[{'context_mode':'positive_context'},{'checked_context_blank_count':'0'},
            {'checked_context_blank_count':'2'},{'checked_context_cache_clear_count':'1'},
            {'checked_context_cache_clear_count':'true'},{'context_count':'4'},{'context_validated':'false'},
            {'context_root_bounds':'[0,0][1,1]'},{'display_id':'1'},{'target_base64':'e30='}]
        for override in variants:
            with self.subTest(override=override):
                dev,fake,target,context=device();fake.control_overrides.update(override)
                with self.assertRaises(a.AndroidError) as caught:
                    dev.semantic_click(target,context=context,context_mode='checked_context')
                self.assertEqual(len(controls(fake)),1)
                self.assertIsNotNone(caught.exception.raw_control_response)

    def test_controller_refusal_and_delivery_uncertainty_are_terminal_and_raw_retained(self):
        for override in ({'accepted':'false'}, {'control_error':'positive_context_changed',
                         'action_attempted':'false','accepted':'unknown'}, {'accepted':'unknown'}):
            with self.subTest(override=override):
                dev,fake,target,context=device();fake.control_overrides.update(override)
                try:
                    result=dev.semantic_click(target,context=context,context_mode='checked_context')
                    self.assertIs(result.control_receipt['accepted'],False)
                except a.AndroidError as exc:
                    self.assertIsNotNone(exc.raw_control_response)
                self.assertEqual(len(controls(fake)),1)

    def test_driver_forwards_only_explicit_opt_in(self):
        import jbv1
        driver=object.__new__(jbv1.Jbv1Driver)
        with patch.object(driver,'_semantic_control',return_value='actual-call') as call:
            _,_,target,context=device()
            self.assertEqual(driver.semantic_click('save',target,context=context,context_mode='checked_context'),'actual-call')
            self.assertEqual(call.call_args.kwargs['parameters'],{'context':context,'context_mode':'checked_context'})
            driver.semantic_click('default',target,context=context)
            self.assertEqual(call.call_args.kwargs['parameters'],{'context':context})


@unittest.skipUnless(jdk_tool('javac') and jdk_tool('java'),'JDK required for owning Java policy/schema')
class CheckedJavaTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp=tempfile.TemporaryDirectory();cls.root=Path(cls.temp.name)
        cls.policy=CONTROL.with_name('CheckedContextPolicy.java')
        cls.current=condition(CONTROL)
        addition='+ (expected.has("context_mode") ? 1 : 0)'
        if cls.current.count(addition)!=1:raise AssertionError('owning opt-in count rule missing')
        old=cls.current.replace(addition,'')
        source='''package org.v1simple.observer;
import java.util.*;
public final class CheckedHarness {
  static final class Expected {
    Set<String> keys; Expected(String value) {keys=new HashSet<>(Arrays.asList(value.split(",")));}
    int length(){return keys.size();} boolean has(String key){return keys.contains(key);}
  }
  public static void main(String[] args) {
    if (args[0].equals("blank")) {
      System.out.print(CheckedContextPolicy.blank(args[1],args[2],Boolean.parseBoolean(args[3]),
        Boolean.parseBoolean(args[4]),Boolean.parseBoolean(args[5]),Boolean.parseBoolean(args[6])));return;
    }
    if (args[0].equals("complete")) {
      System.out.print(CheckedContextPolicy.complete(Integer.parseInt(args[1]),Integer.parseInt(args[2]),
        Integer.parseInt(args[3]),Integer.parseInt(args[4])));return;
    }
    Expected expected=new Expected(args[2]); String action=args[3]; boolean positiveContextClick=Boolean.parseBoolean(args[4]);
    if (args[1].equals("old")) {System.out.print(!(OLD));} else {System.out.print(!(CURRENT));}
  }
}
'''.replace('OLD',old).replace('CURRENT',cls.current)
        file=cls.root/'CheckedHarness.java';file.write_text(source)
        subprocess.run([jdk_tool('javac'),'-d',str(cls.root),str(cls.policy),str(file)],check=True,capture_output=True,timeout=30)
    @classmethod
    def tearDownClass(cls):cls.temp.cleanup()
    def java(self,*args):
        r=subprocess.run([jdk_tool('java'),'-cp',str(self.root),'org.v1simple.observer.CheckedHarness',*args],
            check=True,capture_output=True,text=True,timeout=10)
        self.assertIn(r.stdout,('true','false'));return r.stdout=='true'
    def test_actual_fourteen_key_checked_host_payload_discriminates_previous_native_count(self):
        dev,_,target,context=device();result=dev.semantic_click(target,context=context,context_mode='checked_context')
        p=json.loads(base64.b64decode(result.control_receipt['request_target_base64']))
        self.assertEqual(len(p),14);keys=','.join(p)
        self.assertFalse(self.java('count','old',keys,'click','true'))
        self.assertTrue(self.java('count','new',keys,'click','true'))
        for key in p:
            with self.subTest(missing=key):
                # Removing the opt-in key yields the unchanged 13-key positive shape;
                # its blank node is refused by the independent native context rule.
                if key=='context_mode':continue
                self.assertFalse(self.java('count','new',','.join(k for k in p if k!=key),'click','true'))
        self.assertFalse(self.java('count','new',keys+',extra','click','true'))
    def test_actual_production_blank_policy_refuses_wrong_class_missing_state_or_visibility(self):
        args=['','android.widget.CheckBox','true','true','true','true']
        self.assertTrue(self.java('blank',*args))
        for index,value in ((0,' '),(0,'caption'),(1,'android.widget.Switch'),(1,''),(2,'false'),
                            (3,'false'),(4,'false'),(5,'false')):
            changed=list(args);changed[index]=value
            with self.subTest(index=index,value=value):self.assertFalse(self.java('blank',*changed))
    def test_actual_production_complete_policy_requires_one_blank_four_positive_non_target_nodes(self):
        self.assertTrue(self.java('complete','5','1','4','5'))
        for values in ((4,1,3,4),(6,1,5,6),(5,0,5,5),(5,2,3,5),(5,1,4,4),(5,1,3,5)):
            with self.subTest(values=values):self.assertFalse(self.java('complete',*map(str,values)))


if __name__=='__main__':unittest.main()
