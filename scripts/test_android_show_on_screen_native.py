"""Execute production SHOW_ON_SCREEN predicates/schema on the host JVM.

These checks do not run Android accessibility or qualify a native layout action.
The complete production policy file and exact Control field-count condition are
compiled, rather than maintaining a second admission implementation in tests.
"""
import base64
import json
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
NATIVE = ROOT / 'tools/android-observer/src/org/v1simple/observer'
CONTROL = NATIVE / 'Control.java'
BASE = {'selector','path','target_steps','clickable_ancestor','expected_checked','guard_steps',
    'guard','checkable_target','value','range','context','choice_parent'}
SHOW = BASE | {'show_scroll_selector','show_root'}


def tool(name):
    root = Path(os.environ.get('JAVA_HOME','/opt/homebrew/opt/openjdk/libexec/openjdk.jdk/Contents/Home'))
    selected = root/'bin'/name
    return str(selected) if selected.is_file() else shutil.which(name)


def count_condition():
    text=CONTROL.read_text();start=text.index('if (expected.length() !=')+3;depth=0
    for index in range(start,len(text)):
        if text[index]=='(':depth+=1
        elif text[index]==')':
            depth-=1
            if depth==0:return text[start+1:index]
    raise AssertionError('native schema expression is incomplete')


class NativeShowTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not tool('javac') or not tool('java'):
            raise AssertionError('host JVM is required for the selected native policy checks')
        cls.temp=tempfile.TemporaryDirectory();cls.directory=Path(cls.temp.name)
        harness='''package org.v1simple.observer;
import java.util.*;
public final class ShowPolicyHarness {
  static boolean b(String value) { return Boolean.parseBoolean(value); }
  static final class Expected {
    final Set<String> keys;
    Expected(String value) { keys=new HashSet<>(Arrays.asList(value.split(","))); }
    int length() { return keys.size(); }
    boolean has(String key) { return keys.contains(key); }
  }
  public static void main(String[] a) {
    boolean result=false;
    switch(a[0]) {
      case "schema": result=ShowOnScreenPolicy.schema(new Expected(a[1]).keys); break;
      case "target": result=ShowOnScreenPolicy.target(Integer.parseInt(a[1]),a[2],b(a[3]),b(a[4]),b(a[5]),b(a[6]),b(a[7]),b(a[8])); break;
      case "logical": result=ShowOnScreenPolicy.logical(b(a[1]),b(a[2]),b(a[3]),b(a[4]),b(a[5])); break;
      case "window": result=ShowOnScreenPolicy.window(Integer.parseInt(a[1]),b(a[2]),Integer.parseInt(a[3]),b(a[4]),b(a[5]),b(a[6]),b(a[7])); break;
      case "count":
        Expected expected=new Expected(a[1]);String action=a[2];boolean positiveContextClick=b(a[3]);boolean showOnScreen=b(a[4]);
        result=!(COUNT_CONDITION);break;
      default: throw new IllegalArgumentException();
    }
    System.out.print(result);
  }
}
'''.replace('COUNT_CONDITION',count_condition())
        path=cls.directory/'ShowPolicyHarness.java';path.write_text(harness)
        subprocess.run([tool('javac'),'-d',str(cls.directory),str(NATIVE/'ShowOnScreenPolicy.java'),str(path)],
            check=True,capture_output=True,timeout=30)

    @classmethod
    def tearDownClass(cls):cls.temp.cleanup()

    def admits(self,mode,*args):
        values=[str(x).lower() if type(x) is bool else str(x) for x in args]
        r=subprocess.run([tool('java'),'-cp',str(self.directory),'org.v1simple.observer.ShowPolicyHarness',mode,*values],
            check=True,capture_output=True,text=True,timeout=10)
        self.assertIn(r.stdout,('true','false'))
        return r.stdout=='true'

    def test_exact_fourteen_key_schema_and_control_count_reject_missing_foreign_or_value_routes(self):
        self.assertTrue(self.admits('schema',','.join(sorted(SHOW))))
        self.assertTrue(self.admits('count',','.join(sorted(SHOW)),'show_on_screen',False,True))
        for key in SHOW:
            with self.subTest(missing=key):
                self.assertFalse(self.admits('schema',','.join(sorted(SHOW-{key}))))
                self.assertFalse(self.admits('schema',','.join(sorted(SHOW-{key}|{'unknown'}))))
        for key in ('row_target_selector','context_mode','context_root','replacement_text','unknown'):
            with self.subTest(extra=key):self.assertFalse(self.admits('schema',','.join(sorted(SHOW|{key}))))

    def test_actual_adapter_payload_rejoins_production_native_schema_and_count(self):
        import test_android_show_on_screen as h
        dev,fake,target=h.device()
        result=dev.semantic_show_on_screen(target,scroll_ancestor=h.SCROLLER)
        payload=json.loads(base64.b64decode(result.control_receipt['request_target_base64']))
        self.assertEqual(set(payload),SHOW)
        self.assertIs(payload['expected_checked'],False)
        self.assertEqual(payload['guard_steps'],-1)
        self.assertEqual(payload['show_scroll_selector']['class_name'],'android.widget.ScrollView')
        self.assertIs(payload['show_scroll_selector']['scrollable'],True)
        keys=','.join(sorted(payload))
        self.assertTrue(self.admits('schema',keys))
        self.assertTrue(self.admits('count',keys,'show_on_screen',False,True))

    def test_existing_ordinary_context_row_checked_and_text_field_counts_are_preserved(self):
        cases=[(BASE,'click',False),(BASE,'long_click',False),(BASE,'scroll_forward',False),
            (BASE|{'context_root'},'click',True),
            (BASE|{'context_root','context_mode'},'click',True),
            (BASE|{'row_target_selector','row_checkables','row_root'},'click',False),
            (BASE|{'area_root'},'validated_area_double_tap',False),
            (BASE|{'context_root','replacement_text'},'set_text',True)]
        for keys,action,positive in cases:
            with self.subTest(action=action,keys=keys):
                self.assertTrue(self.admits('count',','.join(sorted(keys)),action,positive,False))
                self.assertFalse(self.admits('schema',','.join(sorted(keys))))

    def test_only_supported_enabled_checkable_same_state_checkbox_or_radio_can_receive_layout_action(self):
        for cls in ('android.widget.CheckBox','android.widget.RadioButton'):
            for checked in (False,True):
                self.assertTrue(self.admits('target',34,cls,True,True,checked,checked,False,True))
        good=[35,'android.widget.CheckBox',True,True,False,False,False,True]
        for index,value in ((0,31),(0,33),(1,'android.widget.Button'),(1,'android.widget.Switch'),
                (2,False),(3,False),(5,True),(6,True),(7,False)):
            altered=good.copy();altered[index]=value
            with self.subTest(index=index,value=value):self.assertFalse(self.admits('target',*altered))

    def test_logical_refresh_and_default_application_window_predicates_remain_mandatory(self):
        self.assertTrue(self.admits('logical',True,True,True,True,False))
        for index,value in ((0,False),(1,False),(2,False),(3,False),(4,True)):
            altered=[True,True,True,True,False];altered[index]=value
            self.assertFalse(self.admits('logical',*altered))
        good=[34,True,0,True,True,True,True]
        self.assertTrue(self.admits('window',*good))
        for index,value in ((0,31),(1,False),(2,1),(3,False),(4,False),(5,False),(6,False)):
            altered=good.copy();altered[index]=value
            with self.subTest(index=index):self.assertFalse(self.admits('window',*altered))

    def test_production_control_calls_policy_at_layout_only_boundaries_and_has_one_semantic_dispatch(self):
        source=CONTROL.read_text()
        self.assertIn('action.equals("show_on_screen") ? 16908342 : 0',source)
        self.assertIn('ShowOnScreenPolicy.schema(keys)',source)
        self.assertEqual(source.count('ShowOnScreenPolicy.target('),2)
        self.assertIn('ShowOnScreenPolicy.logical(node.refresh()',source)
        self.assertIn('ShowOnScreenPolicy.window(Build.VERSION.SDK_INT',source)
        self.assertIn('if (showOnScreen && i < path.length()-1) { validateShowLogicalNode(',source)
        self.assertEqual(source.count('if (showOnScreen) { showCacheClearCount++; }'),2)
        self.assertIn('showCacheClearCount != 2',source)
        self.assertIn('validateShowScope(automation, windowId, false)',source)
        self.assertIn('validateShowScope(automation, windowId, true)',source)
        self.assertEqual(source.count('target.performAction(actionId, arguments)'),1)
        # Ordinary input still validates visible, positive bounds. The explicit
        # show branch alone chooses logical validation for below-scroller nodes.
        begin=source.index('    private void validateNode(')
        end=source.index('    private void findAnchor(',begin)
        self.assertIn('!node.isVisibleToUser()',source[begin:end])
        self.assertIn('bounds.isEmpty()',source[begin:end])


if __name__=='__main__':unittest.main()
