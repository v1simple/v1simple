"""Run-local installed JBV1 drawable references and independent pixel observation."""
from copy import deepcopy
from dataclasses import asdict,is_dataclass
from io import BytesIO
import hashlib
import json
import os
from pathlib import Path
import re
import time
from zipfile import BadZipFile,ZipFile

import numpy as np
from PIL import Image

from jbv1 import SELECTED_APP_BUILD
from behavior_state import Incomplete,atomic_json

PACKAGE='com.johnboysoftware.jbv1'
VERSION=('2026.11.04','2026110400')
NAMES=('display_on_185','display_off_185','display_on_auto_185','display_off_auto_185',
       'display_on_sensor_185','display_off_sensor_185','display_off_rear_185')
BACKGROUND=np.array((8,8,8),dtype=np.float64)
APK_NAME='installed-base.apk'
MANIFEST_NAME='references.json'


def _require(value,reason):
    if not value:raise Incomplete(reason)


def _sha(raw):return hashlib.sha256(raw).hexdigest()


def _app(value):
    row=asdict(value) if is_dataclass(value) else deepcopy(value)
    _require(isinstance(row,dict) and set(row)=={'package','version_name','version_code'}
        and row['package']==PACKAGE and (row['version_name'],row['version_code'])==SELECTED_APP_BUILD.get(),
        'Dark references are not qualified for this actual installed app tuple')
    return row


def _regular(path):
    path=Path(path)
    _require(path.is_file() and not path.is_symlink() and path.resolve()==path.absolute(),
        'Dark reference artifact is missing or linked')
    return path


def load_references(apk,*,expected_sha256):
    """Extract every competing reference from the admitted APK, without a default APK."""
    apk=_regular(apk)
    _require(isinstance(expected_sha256,str) and re.fullmatch(r'[a-f0-9]{64}',expected_sha256)
        and 0<apk.stat().st_size<=128_000_000,'Dark reference APK identity or size is invalid')
    raw=apk.read_bytes();_require(_sha(raw)==expected_sha256,'Dark reference APK hash changed')
    references={}
    try:
        with ZipFile(BytesIO(raw)) as archive:
            names=archive.namelist()
            for name in NAMES:
                member='res/drawable-hdpi-v4/'+name+'.png'
                _require(names.count(member)==1 and archive.getinfo(member).file_size<=2_000_000,
                    'Dark competing drawable is missing, duplicated or oversized')
                data=archive.read(member)
                with Image.open(BytesIO(data)) as image:
                    _require(image.format=='PNG' and image.size==(240,240),'Dark drawable intrinsic canvas changed')
                    rgba=np.array(image.convert('RGBA'))
                references[name]={'rgba':rgba,'asset_path':member,'sha256':_sha(data),
                    'mapped_display_on':name.startswith('display_on_'),'selected_pair':name in NAMES[:2],
                    'reference_apk_sha256':expected_sha256}
    except (BadZipFile,KeyError,OSError,ValueError) as error:
        raise Incomplete('Dark installed APK cannot supply complete drawable references') from error
    return references


def _reference_shape(references):
    _require(isinstance(references,dict) and set(references)==set(NAMES),'all seven competing Dark references are required')
    digests=set()
    for name,row in references.items():
        image=row.get('rgba');digest=row.get('reference_apk_sha256')
        _require(isinstance(digest,str) and re.fullmatch(r'[a-f0-9]{64}',digest)
            and isinstance(image,np.ndarray) and image.shape==(240,240,4) and image.dtype==np.uint8
            and row.get('asset_path')=='res/drawable-hdpi-v4/'+name+'.png'
            and row.get('mapped_display_on') is name.startswith('display_on_')
            and row.get('selected_pair') is (name in NAMES[:2]),'Dark reference provenance or role changed')
        digests.add(digest)
    _require(len(digests)==1,'Dark references mix different installed APKs')


def _assets(references):
    return {name:{key:value for key,value in row.items() if key!='rgba'} for name,row in references.items()}


def _paths(raw):
    rows=raw.splitlines()
    _require(1<=len(rows)<=128 and len(raw)<=16384,
        'installed JBV1 APK path listing is empty or unbounded')
    pattern=(r'package:(/data/app/(?:[A-Za-z0-9_~+=-]+/)?'+re.escape(PACKAGE)
        +r'-[A-Za-z0-9_~+=-]+/(?:base\.apk|split_[A-Za-z0-9_.-]+\.apk))')
    found=[re.fullmatch(pattern,row) for row in rows]
    _require(all(found),'installed JBV1 APK listing contains a foreign or malformed path')
    paths=tuple(sorted(match[1] for match in found))
    _require(len(set(paths))==len(paths) and sum(path.endswith('/base.apk') for path in paths)==1
        and len({path.rsplit('/',1)[0] for path in paths})==1,
        'installed JBV1 has no unique base APK and same-install split set')
    return paths


def _path(raw):
    return next(path for path in _paths(raw) if path.endswith('/base.apk'))


def _digest(raw,path):
    found=re.fullmatch(r'([a-f0-9]{64})\s+'+re.escape(path),raw)
    _require(found is not None,'installed JBV1 APK hash output is malformed')
    return found[1]


def collect_references(device,directory,app_info):
    """Read the actual installed base APK into one exclusive run-local cache."""
    selected=_app(app_info);directory=Path(directory).absolute()
    _require(directory.resolve()==directory and directory.parent.is_dir() and not directory.exists(),
        'Dark reference cache must be a new unlinked run-local directory')
    directory.mkdir(mode=0o700)
    clock=getattr(device,'_clock_ns',time.monotonic_ns);start=clock()
    deadline=start+max(1,int(device.timeout_s*6*1e9))
    record={'schema':1,'result':'INCOMPLETE','package_info':selected,'serial':device.serial,'commands':[],
        'apk_path':APK_NAME,'scope':'actual installed drawable reference source only; no UI, wire or policy inference'}
    journal=directory/'collection.json';atomic_json(journal,record)
    def read(label,args):
        row={'label':label,'argv':list(args),'host_start_ns':clock(),'outcome':'uncertain'}
        record['commands'].append(row);atomic_json(journal,record)
        try:
            raw=device._run(args,deadline_ns=deadline)
            target=directory/(label+'.stdout')
            with target.open('xb') as stream:stream.write(raw)
            row.update(outcome='command_completed',raw_path=target.name,raw_sha256=_sha(raw))
            return raw.decode('utf-8',errors='strict').strip()
        finally:row['host_end_ns']=clock();atomic_json(journal,record)
    try:
        before_boot=device._boot_id(deadline);before_app=_app(device.package_info(PACKAGE,deadline_ns=deadline))
        _require(before_app==selected,'installed app changed before reference capture')
        remote_paths=_paths(read('before_path',['shell','pm','path',PACKAGE]))
        remote=next(path for path in remote_paths if path.endswith('/base.apk'))
        digest=_digest(read('before_sha256',['shell','sha256sum',remote]),remote)
        target=directory/APK_NAME
        with target.open('xb') as stream:stream.flush();os.fsync(stream.fileno())
        read('pull',['pull',remote,str(target)])
        references=load_references(target,expected_sha256=digest)
        _require(_paths(read('after_path',['shell','pm','path',PACKAGE]))==remote_paths
            and _digest(read('after_sha256',['shell','sha256sum',remote]),remote)==digest,
            'installed APK path or bytes changed during reference capture')
        after_app=_app(device.package_info(PACKAGE,deadline_ns=deadline));after_boot=device._boot_id(deadline)
        _require(before_boot==after_boot and before_app==after_app==selected,'Android boot/app changed during reference capture')
        record.update(result='PASS',boot_id=before_boot,package_info_after=after_app,remote_apk_path=remote,remote_apk_paths=list(remote_paths),
            apk_sha256=digest,apk_size_bytes=target.stat().st_size,assets=_assets(references),host_bounds_ns=[start,clock()])
        atomic_json(journal,record)
        path=directory/MANIFEST_NAME
        with path.open('x') as stream:json.dump(record,stream,indent=2,sort_keys=True);stream.write('\n')
        return {**record,'manifest_path':MANIFEST_NAME,'manifest_sha256':_sha(path.read_bytes())}
    except BaseException as error:
        record.update(error=type(error).__name__,result='INCOMPLETE',host_bounds_ns=[start,clock()]);atomic_json(journal,record)
        raise


def load_collected_references(directory,receipt):
    """Rejoin the immutable installed source and re-extract all seven assets offline."""
    directory=Path(directory).absolute();_require(directory.resolve()==directory,'Dark reference cache is linked')
    _require(isinstance(receipt,dict) and receipt.get('manifest_path')==MANIFEST_NAME,'Dark reference receipt path changed')
    path=_regular(directory/MANIFEST_NAME);raw=path.read_bytes();manifest=json.loads(raw)
    _require(_sha(raw)==receipt.get('manifest_sha256') and receipt=={**manifest,'manifest_path':MANIFEST_NAME,'manifest_sha256':_sha(raw)}
        and manifest.get('schema')==1 and type(manifest.get('schema')) is int and manifest.get('result')=='PASS',
        'Dark reference receipt differs from its retained source manifest')
    _app(manifest['package_info']);_require(manifest['package_info']==manifest.get('package_info_after'),'Dark source app tuple changed')
    remote=manifest['remote_apk_path'];commands=manifest['commands']
    _require([row.get('label') for row in commands]==['before_path','before_sha256','pull','after_path','after_sha256'],
        'Dark source commands are missing, duplicated or reordered')
    expected=[['shell','pm','path',PACKAGE],['shell','sha256sum',remote],None,
        ['shell','pm','path',PACKAGE],['shell','sha256sum',remote]]
    for index,row in enumerate(commands):
        name=row.get('raw_path');_require(isinstance(name,str) and name==row['label']+'.stdout','Dark source raw path changed')
        artifact=_regular(directory/name);data=artifact.read_bytes()
        _require(row.get('outcome')=='command_completed' and _sha(data)==row.get('raw_sha256')
            and type(row.get('host_start_ns')) is int and type(row.get('host_end_ns')) is int
            and 0<row['host_start_ns']<=row['host_end_ns'],'Dark source command receipt is incomplete')
        if index==2:
            _require(len(row['argv'])==3 and row['argv'][:2]==['pull',remote]
                and Path(row['argv'][2]).name==APK_NAME,'Dark source pull target changed')
        else:_require(row['argv']==expected[index],'Dark source package/hash query changed')
        if index in (0,3):
            paths=_paths(data.decode().strip())
            _require(list(paths)==manifest.get('remote_apk_paths')
                and _path(data.decode().strip())==remote,'Dark installed source path set changed')
        if index in (1,4):_require(_digest(data.decode().strip(),remote)==manifest['apk_sha256'],'Dark installed source hash changed')
    _require(manifest.get('apk_path')==APK_NAME and _regular(directory/APK_NAME).stat().st_size==manifest.get('apk_size_bytes'),
        'Dark retained APK size/path changed')
    references=load_references(directory/APK_NAME,expected_sha256=manifest['apk_sha256'])
    _require(_assets(references)==manifest.get('assets'),'Dark retained drawable assets changed')
    return references


def _dilate(mask):
    padded=np.pad(mask,1,constant_values=False)
    return np.logical_or.reduce([padded[y:y+mask.shape[0],x:x+mask.shape[1]] for y in range(3) for x in range(3)])


def _erode(mask):
    padded=np.pad(mask,1,constant_values=False)
    return np.logical_and.reduce([padded[y:y+mask.shape[0],x:x+mask.shape[1]] for y in range(3) for x in range(3)])


def render_reference(reference,width,height,side,dx=0,dy=0,*,density_stage=True):
    """Known source canvas, allocated-view FIT_CENTER pose; no content fit."""
    image=Image.fromarray(reference['rgba'],'RGBA')
    if density_stage:
        # Portrait layout's ImageView is200dp tall; hdpi asset is240px at1.5x.
        # Resource density decoding can precede ImageView's FIT_CENTER scaling.
        decoded=max(1,round(height*.8))
        image=image.resize((decoded,decoded),Image.Resampling.BILINEAR)
    image=image.resize((side,side),Image.Resampling.BILINEAR)
    canvas=np.zeros((height,width,4),dtype=np.uint8)
    left=(width-side)//2+dx;top=(height-side)//2+dy
    x0,y0=max(0,left),max(0,top);x1,y1=min(width,left+side),min(height,top+side)
    if x1>x0 and y1>y0:canvas[y0:y1,x0:x1]=np.asarray(image)[y0-top:y1-top,x0-left:x1-left]
    alpha=canvas[:,:,3].astype(float)/255
    rgb=np.rint(canvas[:,:,:3].astype(float)*alpha[:,:,None]+BACKGROUND*(1-alpha[:,:,None])).astype(np.uint8)
    return rgb,canvas[:,:,3]


def observe_icon(rgb,node_bounds,references):
    report={'result':'UNKNOWN','asset_identity':None,'display_ui_on':None,'mapped_display_on':None,
        'reference_apk_sha256':None,'scope':'complete source-asset opaque core and bounded sampling fringe on the native FIT_CENTER square canvas; unused letterbox margins excluded; no wire or expected-state input',
        'native_qualification':False}
    try:
        _reference_shape(references)
        report['reference_apk_sha256']=references[NAMES[0]]['reference_apk_sha256']
        box=list(node_bounds)
        image=np.asarray(rgb)
        if (len(box)!=4 or any(type(v) is not int for v in box) or image.ndim!=3 or image.shape[2]!=3
            or image.dtype!=np.uint8 or not 0<=box[0]<box[2]<=image.shape[1] or not 0<=box[1]<box[3]<=image.shape[0]):
            raise ValueError('native RGB/bounds are invalid or clipped outside the screenshot')
        crop=image[box[1]:box[3],box[0]:box[2]].astype(np.int16);height,width=crop.shape[:2]
        if not 64<=min(width,height)<=512 or max(width,height)>800:raise ValueError('native view scale is outside this selected asset scope')
        report['bounds']=box
        # FIT_CENTER leaves unused horizontal/vertical letterbox margins. The
        # rounded popup can expose the dimmed parent through those margins;
        # neither margin is part of the source drawable's square canvas.
        side=min(width,height);left=(width-side)//2;top=(height-side)//2
        compare=np.zeros((height,width),dtype=bool);compare[top:top+side,left:left+side]=True
        report['source_canvas_bounds']=[box[0]+left,box[1]+top,box[0]+left+side,box[1]+top+side]
        foreground=(np.max(np.abs(crop-BACKGROUND.astype(np.int16)),axis=2)>20)&compare
        winners=[];best_failures=[]
        for name,reference in references.items():
            best=None;complete=[]
            for side_delta in (0,-1,1):
                side=min(width,height)+side_delta
                for density in (True,False):
                    for dy in (0,-1,1):
                        for dx in (0,-1,1):
                            wanted,alpha=render_reference(reference,width,height,side,dx,dy,density_stage=density)
                            # Two possible density/interpolation passes allow at
                            # most two native fringe pixels, never a content fit.
                            core=_erode(_erode(alpha>=250));allowed=_dilate(_dilate(alpha>4))
                            if int(core.sum())<128:continue
                            error=np.max(np.abs(crop-wanted.astype(np.int16)),axis=2)
                            missing=int(np.count_nonzero(core&(error>8)))
                            extra=int(np.count_nonzero(~allowed&foreground))
                            contrast=np.max(np.abs(wanted.astype(np.int16)-BACKGROUND.astype(np.int16)),axis=2)
                            if bool((core&(contrast<32)).any()):continue
                            observed_bbox=None;expected_bbox=None
                            for mask,key in ((foreground,'observed'),(alpha>=40,'expected')):
                                y,x=np.where(mask)
                                if len(x):
                                    value=[int(x.min()),int(y.min()),int(x.max()+1),int(y.max()+1)]
                                    if key=='observed':observed_bbox=value
                                    else:expected_bbox=value
                            extents=(observed_bbox is not None and expected_bbox is not None
                                and max(abs(a-b) for a,b in zip(observed_bbox,expected_bbox))<=1)
                            score=float(error.mean())
                            candidate={'side':side,'dx':dx,'dy':dy,'density_stage':density,'opaque_core_pixels':int(core.sum()),
                                'missing_core_pixels':missing,'extra_pixels':extra,'extent_match':extents,'mean_rgb_error':score}
                            if best is None or missing+extra<best['missing_core_pixels']+best['extra_pixels']:best=candidate
                            if missing==0 and extra==0 and extents:complete.append(candidate)
            if complete:winners.append({'asset':name,'pose':min(complete,key=lambda p:p['mean_rgb_error']),
                'asset_sha256':reference['sha256'],'mapped_display_on':reference['mapped_display_on'],'selected_pair':reference['selected_pair']})
            if best is not None:best_failures.append({'asset':name,**best})
        report.update(complete_candidates=deepcopy(winners),best_failed_shapes=best_failures)
        if len(winners)!=1:
            report['reason']='no unique complete source-asset shape/palette at the bounds-derived pose';return report
        winner=winners[0];report.update(asset_identity=winner['asset'],mapped_display_on=winner['mapped_display_on'],pose=winner['pose'])
        if not winner['selected_pair']:
            report['reason']='recognized automatic/sensor/rear decoration is outside the selected NoAction pair';return report
        report.update(result='OBSERVED',display_ui_on=winner['mapped_display_on'],reason='unique complete selected installed drawable')
        return report
    except (TypeError,ValueError,KeyError,Incomplete) as exc:
        report['reason']=str(exc);return report
