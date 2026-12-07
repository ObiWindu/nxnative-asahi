"""Free space for existing paths and new paths on the same filesystem."""
from pathlib import Path
import shutil
import sys
import tempfile
import types
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import vol_space


class FreeBytes(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp()); self.addCleanup(shutil.rmtree, self.tmp)

    def test_existing_path(self):
        usage = types.SimpleNamespace(free=7 << 30)
        with mock.patch.object(vol_space.shutil, 'disk_usage', return_value=usage) as disk_usage:
            self.assertEqual(vol_space.free_bytes(self.tmp), usage.free)
        disk_usage.assert_called_once_with(self.tmp)

    def test_missing_path_asks_its_existing_parent(self):
        usage = types.SimpleNamespace(free=2)
        with mock.patch.object(vol_space.shutil, 'disk_usage', return_value=usage) as disk_usage:
            self.assertEqual(vol_space.free_bytes(self.tmp / 'a/b/c'), usage.free)
        disk_usage.assert_called_once_with(self.tmp)


if __name__ == '__main__':
    unittest.main()
