"""Synthetic installed-APK transport and complete-shape controls, no app assets."""
from copy import deepcopy
from io import BytesIO
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from zipfile import ZipFile

import numpy as np
from PIL import Image,ImageDraw

sys.path.insert(0,str(Path(__file__).resolve().parent/'bench'))
import jbv1_dark_assets as subject  # noqa:E402
from android import AndroidDevice,AndroidError,PackageInfo  # noqa:E402
from behavior_state import Incomplete  # noqa:E402

REMOTE='/data/app/~~fixture/com.johnboysoftware.jbv1-fixture/base.apk'
APP=PackageInfo(subject.PACKAGE,*subject.VERSION)
BOOT='11111111-1111-1111-1111-111111111111'


def png(index,*,size=(240,240)):
    image=Image.new('RGBA',size,(0,0,0,0));draw=ImageDraw.Draw(image)
    draw.rectangle((50,65,190,180),outline=(136,136,136,255),width=10)
    draw.line((75,95,165,150),fill=(180,180,180,255),width=9)
    # Seven independent elementary stand-ins make every competing reference
    # observable. No installed JBV1 pixels or proprietary asset is included.
    draw.rectangle((22+index*28,22,38+index*28,40),fill=(136,136,136,255))
    data=BytesIO();image.save(data,format='PNG');return data.getvalue()


def apk(*,defect=None):
    data=BytesIO()
    with ZipFile(data,'w') as archive:
        for index,name in enumerate(subject.NAMES):
            if defect=='missing' and index==6:continue
            value=png(index,size=(239,240) if defect=='size' and index==0 else (240,240))
            if defect=='opposite-duplicate' and index==1:value=png(0)
            member='res/drawable-hdpi-v4/'+name+'.png';archive.writestr(member,value)
            if defect=='duplicate' and index==0:archive.writestr(member,value)
    return data.getvalue()


class Adb:
    def __init__(self,raw,defect=None):self.raw,self.defect,self.calls,self.pulled=raw,defect,[],False
    def __call__(self,argv,**kwargs):
        self.calls.append((list(argv),kwargs));args=argv[3:]
        if argv[:3]!=['fake-adb','-s','fixture']:raise AssertionError('unselected transport')
        code=0
        if args==['shell','cat','/proc/sys/kernel/random/boot_id']:
            value='22222222-2222-2222-2222-222222222222' if self.pulled and self.defect=='boot' else BOOT
            output=(value+'\n').encode()
        elif args==['shell','dumpsys','package',subject.PACKAGE]:
            version='other' if self.defect=='version' or self.pulled and self.defect=='post-version' else subject.VERSION[0]
            output=('versionCode='+subject.VERSION[1]+'\nversionName='+version+'\n').encode()
        elif args==['shell','pm','path',subject.PACKAGE]:
            remote=REMOTE
            if self.defect=='other-package':remote=remote.replace(subject.PACKAGE,'other.package')
            if self.defect=='traversal':remote=remote.replace('/base.apk','/../base.apk')
            if self.pulled and self.defect=='path-change':remote=remote.replace('-fixture','-updated')
            output=('package:'+remote+'\n').encode()
            if self.defect=='split':output+=b'package:/data/app/split.apk\n'
            if self.defect in ('valid-splits','split-set-change'):
                output+=('package:'+REMOTE.replace('base.apk','split_config.arm64_v8a.apk')+'\n'
                    +'package:'+REMOTE.replace('base.apk','split_config.en.apk')+'\n'
                    +'package:'+REMOTE.replace('base.apk','split_config.tvdpi.apk')+'\n').encode()
                if self.pulled and self.defect=='split-set-change':
                    output=output.replace(b'split_config.en.apk',b'split_config.fr.apk')
        elif args==['shell','sha256sum',REMOTE]:
            digest=hashlib.sha256(self.raw).hexdigest()
            if self.defect=='hash' or self.pulled and self.defect=='hash-change':digest='f'*64
            output=(digest+'  '+REMOTE+'\n').encode()
        elif args[:2]==['pull',REMOTE] and len(args)==3:
            target=Path(args[2])
            if not target.is_file() or target.stat().st_size!=0:raise AssertionError('pull did not reserve its exclusive local file')
            target.write_bytes(self.raw if self.defect!='pull-bytes' else b'wrong bytes')
            self.pulled=True;output=b'1 file pulled\n'
            if self.defect=='pull-failed':code=1
        else:raise AssertionError('unexpected command '+repr(args))
        return subprocess.CompletedProcess(argv,code,output,b'')
    def device(self):return AndroidDevice('fixture',adb='fake-adb',runner=self)


def collect(root,*,defect=None,raw=None):
    transport=Adb(apk() if raw is None else raw,defect)
    receipt=subject.collect_references(transport.device(),root/'assets',APP)
    return transport,receipt


def frame(reference):
    # Independent RGBA composition reproduces the known density/FIT_CENTER
    # pipeline; the observer receives neither a desired result nor source bit.
    image=Image.fromarray(reference['rgba'],'RGBA').resize((180,180),Image.Resampling.BILINEAR)
    image=image.resize((225,225),Image.Resampling.BILINEAR)
    view=Image.new('RGBA',(279,225),(8,8,8,255));view.alpha_composite(image,(27,0))
    rgb=np.full((300,350,3),8,dtype=np.uint8);rgb[30:255,20:299]=np.asarray(view.convert('RGB'))
    return rgb,[20,30,299,255]


class ReferenceTests(unittest.TestCase):
    def test_actual_android_api_transport_caches_all_seven_and_reextracts_without_device(self):
        with tempfile.TemporaryDirectory() as value:
            root=Path(value).resolve();transport,receipt=collect(root)
            self.assertEqual(receipt['result'],'PASS');self.assertEqual(receipt['boot_id'],BOOT)
            self.assertEqual(receipt['apk_sha256'],hashlib.sha256(transport.raw).hexdigest())
            self.assertEqual(receipt['package_info'],{'package':subject.PACKAGE,'version_name':subject.VERSION[0],'version_code':subject.VERSION[1]})
            count=len(transport.calls);references=subject.load_collected_references(root/'assets',receipt)
            self.assertEqual(len(transport.calls),count);self.assertEqual(set(references),set(subject.NAMES))
            self.assertEqual([row['label'] for row in receipt['commands']],['before_path','before_sha256','pull','after_path','after_sha256'])
            self.assertEqual(sum(args[3]=='pull' for args,_ in transport.calls),1)
            self.assertTrue(all(0<kwargs['timeout']<=90 for _,kwargs in transport.calls))

    def test_same_install_splits_admit_one_base_pull_and_offline_rejoin(self):
        with tempfile.TemporaryDirectory() as value:
            root=Path(value).resolve();transport,receipt=collect(root,defect='valid-splits')
            self.assertEqual(receipt['result'],'PASS')
            self.assertEqual(len(receipt['remote_apk_paths']),4)
            self.assertEqual(receipt['remote_apk_path'],REMOTE)
            count=len(transport.calls)
            self.assertEqual(len(subject.load_collected_references(root/'assets',receipt)),7)
            self.assertEqual(len(transport.calls),count)
            self.assertEqual(sum(args[3]=='pull' for args,_ in transport.calls),1)

    def test_split_listing_rejects_duplicates_other_installs_missing_base_and_extra_text(self):
        base='package:'+REMOTE
        split=base.replace('base.apk','split_config.en.apk')
        foreign=split.replace('-fixture/','-other/')
        for raw in (base+'\n'+base,split,base+'\n'+foreign,base+'\n'+split+'\n'+split,
                base+'\nwarning',base+'\n'+split.replace('.en.apk','/../en.apk')):
            with self.subTest(raw=raw),self.assertRaises(Incomplete):subject._paths(raw)

    def test_unsupported_supplied_or_fresh_version_has_no_qualified_cache(self):
        for supplied in (PackageInfo(subject.PACKAGE,'other',subject.VERSION[1]),PackageInfo('other.package',*subject.VERSION)):
            with self.subTest(supplied=supplied),tempfile.TemporaryDirectory() as value:
                root=Path(value).resolve();transport=Adb(apk())
                with self.assertRaises(Incomplete):subject.collect_references(transport.device(),root/'assets',supplied)
                self.assertEqual(transport.calls,[]);self.assertFalse((root/'assets').exists())
        with tempfile.TemporaryDirectory() as value:
            root=Path(value).resolve();transport=Adb(apk(),'version')
            with self.assertRaises(Incomplete):subject.collect_references(transport.device(),root/'assets',APP)
            self.assertFalse(transport.pulled);self.assertFalse((root/'assets/references.json').exists())

    def test_path_hash_pull_boot_or_updated_version_refuse_without_pull_retry(self):
        for defect in ('other-package','traversal','split','split-set-change','hash','path-change','hash-change','pull-bytes','pull-failed','boot','post-version'):
            with self.subTest(defect=defect),tempfile.TemporaryDirectory() as value:
                root=Path(value).resolve();transport=Adb(apk(),defect)
                with self.assertRaises((Incomplete,AndroidError)):subject.collect_references(transport.device(),root/'assets',APP)
                self.assertFalse((root/'assets/references.json').exists())
                journal=json.loads((root/'assets/collection.json').read_bytes());self.assertEqual(journal['result'],'INCOMPLETE')
                self.assertLessEqual(sum(args[3]=='pull' for args,_ in transport.calls),1)

    def test_missing_duplicate_wrong_canvas_or_changed_local_apk_refuses(self):
        for defect in ('missing','duplicate','size'):
            with self.subTest(defect=defect),tempfile.TemporaryDirectory() as value:
                root=Path(value).resolve();raw=apk(defect=defect);path=root/'fixture.apk';path.write_bytes(raw)
                with self.assertRaises(Incomplete):subject.load_references(path,expected_sha256=hashlib.sha256(raw).hexdigest())
        with tempfile.TemporaryDirectory() as value:
            path=Path(value).resolve()/'fixture.apk';path.write_bytes(apk())
            with self.assertRaises(Incomplete):subject.load_references(path,expected_sha256='f'*64)

    def test_existing_or_symlink_collection_and_retained_source_drift_refuse(self):
        for defect in ('existing','symlink'):
            with self.subTest(defect=defect),tempfile.TemporaryDirectory() as value:
                root=Path(value).resolve();transport=Adb(apk())
                if defect=='existing':(root/'assets').mkdir()
                else:(root/'assets').symlink_to(root/'not-created')
                with self.assertRaises(Incomplete):subject.collect_references(transport.device(),root/'assets',APP)
                self.assertEqual(transport.calls,[])
        for defect in ('apk','manifest','receipt','raw','symlink-apk','missing-competitor'):
            with self.subTest(defect=defect),tempfile.TemporaryDirectory() as value:
                root=Path(value).resolve();_,receipt=collect(root);folder=root/'assets'
                if defect=='apk':(folder/subject.APK_NAME).write_bytes(b'changed')
                elif defect=='manifest':(folder/subject.MANIFEST_NAME).write_text('{}')
                elif defect=='receipt':receipt['apk_sha256']='f'*64
                elif defect=='raw':(folder/'before_sha256.stdout').write_bytes(b'changed')
                elif defect=='symlink-apk':
                    original=folder/subject.APK_NAME;original.rename(folder/'original.apk');original.symlink_to(folder/'original.apk')
                else:receipt['assets'].pop(subject.NAMES[-1])
                with self.assertRaises(Incomplete):subject.load_collected_references(folder,receipt)


class PixelTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory=tempfile.TemporaryDirectory();cls.addClassCleanup(cls.directory.cleanup)
        path=Path(cls.directory.name).resolve()/'fixture.apk';raw=apk();path.write_bytes(raw)
        cls.references=subject.load_references(path,expected_sha256=hashlib.sha256(raw).hexdigest())
    def test_both_selected_and_all_five_competitors_use_their_own_complete_shape(self):
        for name in subject.NAMES:
            with self.subTest(name=name):
                rgb,box=frame(self.references[name]);observed=subject.observe_icon(rgb,box,self.references)
                self.assertEqual(observed['asset_identity'],name,observed)
                if name in subject.NAMES[:2]:
                    self.assertEqual(observed['result'],'OBSERVED');self.assertIs(observed['display_ui_on'],name==subject.NAMES[0])
                else:self.assertEqual(observed['result'],'UNKNOWN');self.assertIsNone(observed['display_ui_on'])
    def test_blank_solid_partial_core_extra_ink_shift_palette_or_clipped_view_stays_unknown(self):
        for defect in ('blank','solid','top','side','hole','extra','shift','palette','clipped'):
            with self.subTest(defect=defect):
                rgb,box=frame(self.references[subject.NAMES[1]]);crop=rgb[30:255,20:299]
                if defect=='blank':crop[:]=8
                elif defect=='solid':crop[:]=136
                elif defect=='top':crop[:100,27:252]=8
                elif defect=='side':crop[:,27:140]=8
                elif defect=='hole':crop[63:73,95:135]=8
                elif defect=='extra':crop[110:130,120:140]=(255,0,0)
                elif defect=='shift':old=crop.copy();crop[:]=8;crop[:,4:]=old[:,:-4]
                elif defect=='palette':crop[crop[:,:,0]>80]=220
                else:box[2]=900
                observed=subject.observe_icon(rgb,box,self.references)
                self.assertEqual(observed['result'],'UNKNOWN',observed);self.assertIsNone(observed['display_ui_on'])
    def test_missing_mixed_or_duplicate_competitor_cannot_manufacture_unique_selected_result(self):
        for defect in ('missing','mixed','duplicate'):
            with self.subTest(defect=defect):
                references=deepcopy(self.references)
                if defect=='missing':references.pop(subject.NAMES[-1])
                elif defect=='mixed':references[subject.NAMES[-1]]['reference_apk_sha256']='f'*64
                else:references[subject.NAMES[0]]['rgba']=references[subject.NAMES[1]]['rgba'].copy()
                rgb,box=frame(self.references[subject.NAMES[1]])
                self.assertEqual(subject.observe_icon(rgb,box,references)['result'],'UNKNOWN')


if __name__=='__main__':unittest.main()
