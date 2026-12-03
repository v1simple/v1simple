"""Execute the owning native field-count expression against real host payloads.

This is a JVM admission-expression check, not Android action qualification.
The expression is extracted verbatim from Control.onCreate; no second copy of
its field-count rule is used to produce the observed result.
"""
import base64
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_android_row_click import Fake,ANCHOR,TARGET,a

CONTROL=Path(__file__).resolve().parents[1]/'tools/android-observer/src/org/v1simple/observer/Control.java'


def jdk_tool(name):
    home=os.environ.get('JAVA_HOME')
    candidate=Path(home)/'bin'/name if home else None
    return str(candidate) if candidate is not None and candidate.is_file() else shutil.which(name)


def condition(source):
    text=Path(source).read_text();prefix='if (expected.length() !='
    if text.count(prefix)!=1:raise AssertionError('owning native count check is missing or ambiguous')
    begin=text.index(prefix)+3;depth=0
    for index in range(begin,len(text)):
        if text[index]=='(':depth+=1
        elif text[index]==')':
            depth-=1
            if depth==0:return text[begin+1:index]
    raise AssertionError('owning native count expression is incomplete')


def row_payload():
    fake=Fake()
    from test_android_row_click import xml
    fake.xml=xml();fake.uptimes=['20.00 0','20.25 0','20.25 0','20.50 0']
    device=a.AndroidDevice('test-device',runner=fake,observation_backend='observer',observer_apk_sha256='a'*64)
    result=device.semantic_click(ANCHOR,expected_checked=False,checkable_target=True,checkable_selector=TARGET)
    return json.loads(base64.b64decode(result.control_receipt['request_target_base64']))


@unittest.skipUnless(jdk_tool('javac') and jdk_tool('java'),'JDK is needed for native schema expression')
class NativeSchemaTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary=tempfile.TemporaryDirectory();cls.root=Path(cls.temporary.name)
        probe=subprocess.run([jdk_tool('javac'),'-version'],capture_output=True,timeout=10)
        if probe.returncode!=0:
            cls.temporary.cleanup()
            raise unittest.SkipTest('usable JDK compiler is unavailable; configure JAVA_HOME')
        cls.payload=row_payload();cls.new=condition(CONTROL)
        # Recreate the former count-only defect from the current production
        # expression. The actual 15-key host request must distinguish it.
        addition='+ (expected.has("row_target_selector") ? 3 : 0)'
        if cls.new.count(addition)!=1:raise AssertionError('owning row count rule changed')
        cls.old=cls.new.replace(addition,'')
        # The extracted production expressions are compiled as the actual
        # branch conditions, with only JSONObject.length/has represented by
        # their key-set operations. Android APIs are never invoked.
        source='''import java.util.*;
public final class RowSchemaHarness {
  static final class Expected {
    final Set<String> keys;
    Expected(String value) { keys=new HashSet<>(Arrays.asList(value.split(","))); }
    int length() { return keys.size(); }
    boolean has(String key) { return keys.contains(key); }
  }
  static boolean old(Expected expected,String action,boolean positiveContextClick) {
    if (OLD_EXPRESSION) { return false; } return true;
  }
  static boolean current(Expected expected,String action,boolean positiveContextClick) {
    if (NEW_EXPRESSION) { return false; } return true;
  }
  public static void main(String[] args) {
    Expected expected=new Expected(args[2]);
    System.out.print(args[0].equals("old") ? old(expected,args[1],Boolean.parseBoolean(args[3]))
        : current(expected,args[1],Boolean.parseBoolean(args[3])));
  }
}
'''.replace('OLD_EXPRESSION',cls.old).replace('NEW_EXPRESSION',cls.new)
        path=cls.root/'RowSchemaHarness.java';path.write_text(source)
        subprocess.run([jdk_tool('javac'),'-d',str(cls.root),str(path)],check=True,capture_output=True,timeout=30)
    @classmethod
    def tearDownClass(cls):cls.temporary.cleanup()
    def admits(self,payload,*,action='click',positive=False,old=False):
        result=subprocess.run([jdk_tool('java'),'-cp',str(self.root),'RowSchemaHarness',
            'old' if old else 'current',action,','.join(sorted(payload)),str(positive).lower()],
            check=True,capture_output=True,text=True,timeout=10)
        self.assertIn(result.stdout,('true','false'));return result.stdout=='true'
    def test_real_fifteen_key_host_row_payload_was_refused_and_is_now_admitted(self):
        self.assertEqual(len(self.payload),15)
        self.assertFalse(self.admits(self.payload,old=True));self.assertTrue(self.admits(self.payload))
    def test_existing_ordinary_context_area_and_set_text_shapes_keep_their_counts(self):
        ordinary={k:v for k,v in self.payload.items() if not k.startswith('row_')}
        self.assertEqual(len(ordinary),12)
        cases=[(ordinary,'click',False),(ordinary,'long_click',False),
            ({**ordinary,'context_root':{}},'click',True),
            ({**ordinary,'area_root':{}},'validated_area_double_tap',False),
            ({**ordinary,'context_root':{},'replacement_text':'34.300'},'set_text',True)]
        for payload,action,positive in cases:
            with self.subTest(action=action,keys=len(payload)):
                self.assertTrue(self.admits(payload,action=action,positive=positive,old=True))
                self.assertTrue(self.admits(payload,action=action,positive=positive))
    def test_missing_partial_or_extra_row_field_counts_do_not_get_admitted(self):
        for key in ('row_target_selector','row_checkables','row_root'):
            payload=dict(self.payload);payload.pop(key)
            with self.subTest(missing=key):self.assertFalse(self.admits(payload))
        self.assertFalse(self.admits({**self.payload,'unknown_row_extra':{}}))
    def test_ordinary_extra_or_missing_fields_remain_refused(self):
        ordinary={k:v for k,v in self.payload.items() if not k.startswith('row_')}
        self.assertFalse(self.admits({**ordinary,'unexpected':None}))
        ordinary.pop('path');self.assertFalse(self.admits(ordinary))


if __name__=='__main__':unittest.main()
