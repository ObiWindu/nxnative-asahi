"""NSP script --work-dir: the build folder is the folder given, as it is; without it the build folder is
<title ID>_build in the NSP folder. The provisional profile goes in <build folder>/profile (copied once from the
default place when --work-dir is new)."""
import importlib.util
import os
from pathlib import Path
import sys
import tempfile
import types
import unittest
from unittest import mock

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / 'dm/games'))
import game
spec = importlib.util.spec_from_file_location('nsp_build', REPO / 'scripts/nsp_build.py')
if spec is None or spec.loader is None: raise ImportError('scripts/nsp_build.py')
nsp = importlib.util.module_from_spec(spec); spec.loader.exec_module(nsp)
spec_b = importlib.util.spec_from_file_location('build_asahi_from_nsp', REPO / 'scripts/build_asahi_from_nsp.py')
assert spec_b is not None and spec_b.loader is not None
builder = importlib.util.module_from_spec(spec_b); spec_b.loader.exec_module(builder)

TID = 0x010015100B514000   # a game with a profile in dm/games


def args_ns(work_dir='', profile_out=''):
    return types.SimpleNamespace(work_dir=work_dir, profile_out=profile_out)


class Stop(Exception): pass


class WorkDir(unittest.TestCase):
    def setUp(self):
        td = tempfile.TemporaryDirectory(); self.addCleanup(td.cleanup)
        self.tmp = Path(td.name).resolve()
        self.nsps = self.tmp / 'nsps'; self.nsps.mkdir()
        (self.tmp / 'prod.keys').write_text('test')

    def plan(self, *opts):
        """What the Asahi script decides before it extracts anything: the build folder (created) and the
        folder the NSZ conversions were given (None: the default beside the NSPs)"""
        fam = {'base': self.nsps / 'base.nsp', 'updates': [], 'dlc': []}
        with mock.patch.object(builder.nsp, 'scan_nsps', return_value=(TID, fam)), \
             mock.patch.object(builder.nsp, 'decompress_nsz', return_value=fam) as nsz, \
             mock.patch.object(builder.nsp, 'extract', side_effect=Stop):
            with self.assertRaises(Stop):
                builder.main([str(self.nsps), '-k', str(self.tmp / 'prod.keys'), *opts])
        return nsz.call_args.args[5]

    def test_default(self):
        self.assertIsNone(self.plan())
        self.assertTrue((self.nsps / f'{TID:016X}_build').is_dir())

    def test_option_moves_the_build_folder(self):
        out = self.tmp / 'builds' / 'mine'
        self.assertEqual(self.plan('--work-dir', str(out)), str(out))   # the NSZ conversions are build files too
        self.assertTrue(out.is_dir())

    def test_profile_folder(self):
        default = self.nsps / f'{TID:016X}_build' / 'profile'
        with mock.patch.object(nsp, 'WORK_DIR', ''), mock.patch.object(nsp, 'PROFILE_OUT', ''), mock.patch.object(nsp, 'say'):
            self.assertEqual(nsp.profile_folder(args_ns(), self.nsps, TID), default)
            work = self.tmp / 'w'
            self.assertEqual(nsp.profile_folder(args_ns(work_dir=str(work)), self.nsps, TID), work / 'profile')
            self.assertFalse(work.exists())   # no profile to migrate: nothing is made
            elsewhere = self.tmp / 'p'
            self.assertEqual(nsp.profile_folder(args_ns(work_dir=str(work), profile_out=str(elsewhere)), self.nsps, TID), elsewhere)
            # the setting does the same as the option
            with mock.patch.object(nsp, 'WORK_DIR', str(work)):
                self.assertEqual(nsp.profile_folder(args_ns(), self.nsps, TID), work / 'profile')

    def test_the_builds_own_profile_is_not_taken_as_registered(self):
        # a provisional or derived profile in the folder this script writes them to, reached through DM_GAMES_DIR
        own = self.nsps / f'{TID:016X}_build' / 'profile'; (own / f'{TID:016X}').mkdir(parents=True)
        mine = game.by_title(TID); assert mine, 'no profile for the test game'
        with mock.patch.dict(os.environ, {'DM_GAMES_DIR': str(own), 'DM_GAMES_FIRST': '1'}), mock.patch.object(nsp, 'PROFILE_OUT', ''):
            self.assertIn(own, nsp.own_profile_folders(args_ns(), self.nsps, TID))
            self.assertIn(own, nsp.own_profile_folders(args_ns(work_dir=str(self.tmp / 'w')), self.nsps, TID))   # a profile from before --work-dir too

    def test_profile_migrates_once_and_keeps_the_original(self):
        old = self.nsps / f'{TID:016X}_build' / 'profile' / f'{TID:016X}'; old.mkdir(parents=True)
        (old / 'game.tsv').write_text('old')
        work = self.tmp / 'w'
        with mock.patch.object(nsp, 'WORK_DIR', ''), mock.patch.object(nsp, 'PROFILE_OUT', ''), mock.patch.object(nsp, 'say'):
            got = nsp.profile_folder(args_ns(work_dir=str(work)), self.nsps, TID)
            self.assertEqual(got, work / 'profile')
            self.assertEqual((got / f'{TID:016X}' / 'game.tsv').read_text(), 'old')
            self.assertEqual((old / 'game.tsv').read_text(), 'old')   # the original stays
            (got / f'{TID:016X}' / 'game.tsv').write_text('edited'); (old / 'game.tsv').write_text('newer old')
            nsp.profile_folder(args_ns(work_dir=str(work)), self.nsps, TID)
            self.assertEqual((got / f'{TID:016X}' / 'game.tsv').read_text(), 'edited')   # a profile there is not overwritten
            other = self.tmp / 'x'; (other / 'profile').mkdir(parents=True)
            nsp.profile_folder(args_ns(work_dir=str(other)), self.nsps, TID)
            self.assertEqual(list((other / 'profile').iterdir()), [])   # a folder that already has a profile is left alone


if __name__ == '__main__':
    unittest.main()
