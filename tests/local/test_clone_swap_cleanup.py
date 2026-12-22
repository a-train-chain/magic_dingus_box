"""Real temporary files exercise the clone swap guard without touching host swap."""
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch

HELPER = Path(__file__).resolve().parents[2] / 'scripts/golden_image/clone_swap_cleanup.py'


class SwapCleanupTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        assert HELPER.is_file(), 'clone preparation needs an allocated-swap scrubber'
        spec = importlib.util.spec_from_file_location('clone_swap_cleanup', HELPER)
        cls.mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.mod)

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        (self.root / 'etc').mkdir()
        (self.root / 'etc/fstab').write_text('')
        self.swaps = self.root / 'swaps'
        self.swaps.write_text('Filename\tType\tSize\tUsed\tPriority\n')
        self.formats = []
        self.stopped = []
        self.masked = []
        self.release_works = True
        self.sys_block = self.root / 'sys-block'
        self.sys_block.mkdir()

    def attach_as_zram_backing(self, path='/var/swap', zram='zram0', loop='loop0', backs='/dev/loop0'):
        """What Trixie's rpi-swap sets up: file -> loop device -> zram writeback."""
        (self.sys_block / loop / 'loop').mkdir(parents=True)
        (self.sys_block / loop / 'loop/backing_file').write_text(path + '\n')
        (self.sys_block / zram).mkdir()
        (self.sys_block / zram / 'backing_dev').write_text(backs + '\n')
        self.swaps.write_text('Filename Type Size Used Priority\n/dev/' + zram + ' partition 2048 10 100\n')

    def stop_units(self, args):
        self.stopped.extend(args[2:])
        if self.release_works and 'dev-zram0.swap' in args:
            self.swaps.write_text('Filename Type Size Used Priority\n')
        if self.release_works and 'rpi-setup-loop@var-swap.service' in args:
            shutil.rmtree(self.sys_block / 'loop0/loop')
        return subprocess.CompletedProcess(args, 0)

    def swapfile(self, path='/var/swap'):
        target = self.root / path.lstrip('/')
        target.parent.mkdir(parents=True, exist_ok=True)
        content = bytearray(b'synthetic-stale-memory-' * 1000)
        content[1036:1052] = bytes(range(16))
        content[4086:4096] = b'SWAPSPACE2'
        target.write_bytes(content)
        return target

    def format_swap(self, args, **kwargs):
        if args[:2] == ['systemctl', 'stop']:
            return self.stop_units(args)
        if args[0] == 'systemctl':
            self.masked.append((args[1:], bool(self.stopped)))
            return subprocess.CompletedProcess(args, 0)
        target = Path(args[-1])
        self.assertEqual(set(target.read_bytes()), {0})
        self.formats.append(args)
        return subprocess.CompletedProcess(args, 0)

    def run_cleanup(self, check_only=False):
        with patch.object(self.mod.subprocess, 'run', side_effect=self.format_swap), \
             patch.object(self.mod.shutil, 'which', return_value='/usr/sbin/mkswap'):
            self.mod.clean_swap(self.root, self.swaps, self.sys_block, check_only=check_only)

    def test_inactive_legacy_swap_is_zeroed_and_reformatted_with_same_uuid(self):
        target = self.swapfile()
        size = target.stat().st_size
        self.run_cleanup()
        self.assertEqual(target.stat().st_size, size)
        self.assertEqual(set(target.read_bytes()), {0})
        self.assertEqual(self.formats[0][1:-1], ['--uuid', '00010203-0405-0607-0809-0a0b0c0d0e0f'])

    def test_check_is_read_only(self):
        target = self.swapfile()
        before = target.read_bytes()
        self.run_cleanup(check_only=True)
        self.assertEqual(target.read_bytes(), before)
        self.assertEqual(self.formats, [])

    def test_active_disk_file_or_partition_rejected_before_writing(self):
        target = self.swapfile()
        before = target.read_bytes()
        for source, kind in [('/var/swap', 'file'), ('/dev/mmcblk0p3', 'partition')]:
            with self.subTest(source=source):
                self.swaps.write_text('Filename Type Size Used Priority\n' + source + ' ' + kind + ' 2048 0 -2\n')
                with self.assertRaisesRegex(RuntimeError, 'active disk'):
                    self.run_cleanup()
                self.assertEqual(target.read_bytes(), before)

    def test_zram_allowed(self):
        self.swaps.write_text('Filename Type Size Used Priority\n/dev/zram0 partition 2048 10 100\n')
        self.swapfile()
        self.run_cleanup()
        self.assertEqual(len(self.formats), 1)

    def test_fstab_swap_file_with_escaped_space_is_scrubbed(self):
        target = self.swapfile('/swap area/pagefile')
        (self.root / 'etc/fstab').write_text('/swap\\040area/pagefile none swap sw 0 0\n')
        self.run_cleanup()
        self.assertEqual(set(target.read_bytes()), {0})

    def test_standard_swapfile_is_scrubbed(self):
        target = self.swapfile('/swapfile')
        self.run_cleanup()
        self.assertEqual(set(target.read_bytes()), {0})

    def test_symlink_file_and_parent_refused_without_touching_target(self):
        target = self.swapfile('/elsewhere/pagefile')
        before = target.read_bytes()
        (self.root / 'var').mkdir()
        alias = self.root / 'var/swap'
        alias.symlink_to(target)
        with self.assertRaisesRegex(RuntimeError, 'symlink'):
            self.run_cleanup()
        alias.unlink()
        (self.root / 'var').rmdir()
        (self.root / 'var').symlink_to(target.parent)
        (self.root / 'etc/fstab').write_text('/var/pagefile none swap sw 0 0\n')
        with self.assertRaisesRegex(RuntimeError, 'symlink'):
            self.run_cleanup()
        self.assertEqual(target.read_bytes(), before)

    def test_off_root_filesystem_refused_before_writing_any_candidate(self):
        target = self.swapfile()
        before = target.read_bytes()
        real_stat = self.mod.os.lstat
        def other_device(path):
            result = real_stat(path)
            if Path(path) == target:
                fields = list(result)
                fields[2] = result.st_dev + 1
                return os.stat_result(fields)
            return result
        with patch.object(self.mod.os, 'lstat', side_effect=other_device):
            with self.assertRaisesRegex(RuntimeError, 'root filesystem'):
                self.run_cleanup()
        self.assertEqual(target.read_bytes(), before)

    def test_unrecognized_file_and_hardlink_refused(self):
        target = self.swapfile()
        os.link(target, self.root / 'alias')
        with self.assertRaisesRegex(RuntimeError, 'hardlink'):
            self.run_cleanup()
        (self.root / 'alias').unlink()
        target.write_bytes(b'ordinary data, not swap')
        with self.assertRaisesRegex(RuntimeError, 'swap signature'):
            self.run_cleanup()
        self.assertEqual(target.read_bytes(), b'ordinary data, not swap')

    def test_fstab_partition_or_uuid_refused_even_if_inactive(self):
        for source in ['/dev/mmcblk0p3', 'UUID=fixture', '../../outside']:
            with self.subTest(source=source):
                (self.root / 'etc/fstab').write_text(source + ' none swap sw 0 0\n')
                with self.assertRaises(RuntimeError):
                    self.run_cleanup()

    def test_unreadable_or_malformed_swap_inventory_fails_closed(self):
        for content in ['', 'not a swaps table\n', 'Filename Type Size Used Priority\ncorrupt\n']:
            self.swaps.write_text(content)
            with self.assertRaises(RuntimeError):
                self.run_cleanup()

    # The owner's Pi 5, 2026-12-22: /proc/swaps showed only /dev/zram0, while
    # 12737 pages of live memory sat in /var/swap, zram's writeback file.
    # Zeroing it under the kernel corrupts whatever those pages belong to.
    def test_live_zram_backing_file_is_released_before_it_is_zeroed(self):
        target = self.swapfile()
        self.attach_as_zram_backing()
        before = target.read_bytes()
        real_stop = self.stop_units
        def stop(args):
            self.assertEqual(target.read_bytes(), before, 'written while still in use')
            return real_stop(args)
        self.stop_units = stop
        self.run_cleanup()
        self.assertEqual(self.stopped, ['rpi-zram-writeback.timer', 'rpi-zram-writeback.service',
                                        'dev-zram0.swap', 'rpi-setup-loop@var-swap.service'])
        # Any login or service start pulls swap.target, which turned it back on
        # 18 minutes into the first rehearsal. Runtime: a reboot forgets it.
        self.assertEqual(self.masked, [(['mask', '--runtime', 'dev-zram0.swap', 'rpi-zram-writeback.timer'], True)])
        self.assertEqual(set(target.read_bytes()), {0})
        self.assertEqual(len(self.formats), 1)

    def test_check_accepts_the_live_backing_file_and_releases_nothing(self):
        target = self.swapfile()
        self.attach_as_zram_backing()
        before = target.read_bytes()
        self.run_cleanup(check_only=True)
        self.assertEqual((self.stopped, self.masked), ([], []))
        self.assertEqual(target.read_bytes(), before)

    def test_backing_file_that_will_not_let_go_is_never_written(self):
        target = self.swapfile()
        self.attach_as_zram_backing()
        self.release_works = False
        before = target.read_bytes()
        with self.assertRaisesRegex(RuntimeError, 'still in use'):
            self.run_cleanup()
        self.assertEqual(target.read_bytes(), before)

    def test_unknown_loop_user_refused_at_the_preflight(self):
        cases = [dict(path='/swapfile'), dict(backs='none'), dict(zram='zram1')]
        for case in cases:
            with self.subTest(case=case):
                target = self.swapfile(case.get('path', '/var/swap'))
                self.attach_as_zram_backing(**case)
                before = target.read_bytes()
                with self.assertRaisesRegex(RuntimeError, 'loop device'):
                    self.run_cleanup(check_only=True)
                self.assertEqual((self.stopped, target.read_bytes()), ([], before))
                shutil.rmtree(self.sys_block)
                self.sys_block.mkdir()
                target.unlink()

    def test_loop_device_on_another_file_is_ignored(self):
        target = self.swapfile()
        self.attach_as_zram_backing(path='/srv/other.img', backs='none')
        self.run_cleanup()
        self.assertEqual(self.stopped, [])
        self.assertEqual(set(target.read_bytes()), {0})

    def test_no_swap_is_noop(self):
        self.run_cleanup()
        self.assertEqual(self.formats, [])


if __name__ == '__main__':
    unittest.main()
