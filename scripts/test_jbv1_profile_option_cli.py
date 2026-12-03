"""The real ordinary parser/lease seam selects the matching option checks."""
from contextlib import redirect_stderr, redirect_stdout
import importlib.util
import io
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
import sys
from unittest.mock import patch

HERE=Path(__file__).resolve().parent
sys.path.insert(0,str(HERE/'bench'))

from jbv1_profile_options import KA_BAND, LASER
from jbv1_profiles import profile_checks
from test_jbv1_programming_contract import MODEL


SOURCE=HERE/'behavior_bench.py'
spec=importlib.util.spec_from_file_location('_profile_option_cli_subject',SOURCE)
bench=importlib.util.module_from_spec(spec);spec.loader.exec_module(bench)


class ProfileOptionCliTests(unittest.TestCase):
    def test_default_check_identity_is_preserved_and_ka_has_one_distinct_check(self):
        before=bench.required_checks('jbv1-profiles')
        after=bench.required_checks('jbv1-profiles',profile_option='ka-band')
        self.assertEqual(before,set(profile_checks(LASER)))
        self.assertEqual(after,set(profile_checks(KA_BAND)))
        self.assertEqual(before-after,{'jbv1_profile_laser_write'})
        self.assertEqual(after-before,{'jbv1_profile_ka_band_write'})
        with self.assertRaises(ValueError):bench.required_checks('jbv1-profiles',profile_option='unselected')

    def test_real_parser_passes_explicit_option_and_model_to_one_owned_runner(self):
        for selected in (None,'laser','ka-band','photo-verifier','mrct','redflex-halo','redflex-nk7','drivesafe-3d','drivesafe-3dhd','ekin','ka-priority','rear-laser','fast-laser-detection','startup-sequence','resting-display','bsm-plus','k-verifier','ka-sensitivity','k-sensitivity','x-sensitivity'):
            with self.subTest(selected=selected),TemporaryDirectory() as temporary:
                root=Path(temporary).resolve();model=root/'model.json';model.write_text(json.dumps(MODEL));events=[]
                tool_root=root/'tool-root';binary=tool_root/'tools/v1replay/.build/v1replay'
                binary.parent.mkdir(parents=True);binary.write_text('unused parser fixture')
                class Lease:
                    def __enter__(self):events.append('lease')
                    def __exit__(self,*args):events.append('release')
                class Runner:
                    def __init__(self,args,directory):
                        self.args=args
                        self.assert_owned=events[-1]=='lease'
                        events.append(('runner',args.jbv1_profile_option,args.detector_model_sha256))
                    def execute(self):
                        if not self.assert_owned:raise AssertionError('Runner outside lease')
                        expected=bench.required_checks(self.args.suite,profile_option=self.args.jbv1_profile_option)
                        return {'result':'PASS','restoration':'verified','checks':[{'check':name,'result':'PASS'} for name in expected]}
                argv=['run','--suite','jbv1-profiles','--out-dir',str(root/'run'),'--detector-model',str(model),
                    '--android-serial','synthetic','--android-observer-apk-sha256','b'*64,'--git','abcdef0','--image','abcdef012']
                if selected is not None:argv+=['--jbv1-profile-option',selected]
                with patch.object(bench,'DutLease',Lease),patch.object(bench,'Runner',Runner), \
                        patch.object(bench,'require_space'),patch.object(bench,'ROOT',tool_root),patch.object(bench.signal,'signal'),redirect_stdout(io.StringIO()):
                    self.assertEqual(bench.main(argv),0)
                self.assertEqual(events[0],'lease');self.assertEqual(events[-1],'release')
                self.assertEqual(events[1][0:2],('runner',selected or 'laser'))
                self.assertRegex(events[1][2],r'^[0-9a-f]{64}$')

    def test_real_campaign_keeps_legacy_one_argument_recipe_check_override(self):
        with TemporaryDirectory() as temporary:
            root=Path(temporary).resolve();events=[];calls=[]
            tool_root=root/'tools-root';binary=tool_root/'tools/v1replay/.build/v1replay'
            binary.parent.mkdir(parents=True);binary.write_text('unused parser fixture')
            def legacy_checks(suite):
                calls.append(suite)
                return {'selected_private_control'}
            class Lease:
                def __enter__(self):events.append('lease')
                def __exit__(self,*args):events.append('release')
            class Runner:
                def __init__(self,args,directory):
                    if events[0]!='lease':raise AssertionError('Runner outside lease')
                    self.args=args;events.append('runner')
                def execute(self):
                    return {'result':'PASS','scope':self.args.suite,'restoration':'verified',
                            'checks':[{'check':'selected_private_control','result':'PASS'}]}
            real_cycles=bench.run_cycles
            def cycles(args,directory):return real_cycles(args,directory,runner_factory=Runner)
            argv=['run','--suite','jbv1-programming','--cycles','2','--out-dir',str(root/'run'),
                  '--android-serial','synthetic','--android-observer-apk-sha256','b'*64,
                  '--git','abcdef0','--image','abcdef012']
            with patch.object(bench,'required_checks',legacy_checks),patch.object(bench,'DutLease',Lease), \
                    patch.object(bench,'run_cycles',cycles),patch.object(bench,'ROOT',tool_root), \
                    patch.object(bench,'require_space'),patch.object(bench.signal,'signal'),redirect_stdout(io.StringIO()):
                self.assertEqual(bench.main(argv),0)
            self.assertEqual(events,['lease','runner','runner','release'])
            self.assertEqual(calls,['jbv1-programming']*3)
            report=json.loads((root/'run/result.json').read_bytes())
            self.assertEqual(report['required_checks'],['selected_private_control'])
            self.assertEqual(report['result'],'PASS')

    def test_unknown_duplicate_foreign_suite_and_nonrun_selection_refuse_before_lease(self):
        for argv in (
            ['run','--suite','jbv1-profiles','--jbv1-profile-option','unselected'],
            ['run','--suite','jbv1-profiles','--jbv1-profile-option','ka-band','--jbv1-profile-option','laser'],
            ['run','--suite','jbv1-programming','--jbv1-profile-option','ka-band'],
            ['restore','--suite','jbv1-profiles','--jbv1-profile-option','laser'],
            ['analyze','--suite','jbv1-profiles','--jbv1-profile-option','ka-band']):
            with self.subTest(argv=argv),TemporaryDirectory() as temporary:
                with patch.object(bench,'DutLease') as lease,patch.object(bench,'Runner') as runner,redirect_stderr(io.StringIO()):
                    with self.assertRaises(SystemExit) as error:bench.main([*argv,'--out-dir',str(Path(temporary)/'run')])
                self.assertEqual(error.exception.code,2);lease.assert_not_called();runner.assert_not_called()


if __name__=='__main__':unittest.main()
