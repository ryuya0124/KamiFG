"""永続ランタイムの世代選択、ハードリンクの共有と復旧、削除を検証する。"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_watch import MODULE, STAT, prepare_runtime

MOCK = r'''
getprop() {
    case "$1" in
        ro.soc.manufacturer) echo "$MANUFACTURER" ;;
        ro.soc.model) echo "$MODEL" ;;
        ro.board.platform) echo "$BOARD" ;;
    esac
}
stat() {
    case "$2" in
        %u) if [ -f "$3/.nonroot" ]; then echo 2000; else echo 0; fi ;;
        %a) echo 666 ;;
        *) command stat "$@" ;;
    esac
}
sleep() { echo "sleep $*" >> "$ROOT/events"; }
mount() { echo "mount $*" >> "$ROOT/events"; return 1; }
umount() {
    echo "umount $*" >> "$ROOT/events"
    [ ! -f "$ROOT/busy" ] || return 1
    # 旧マウントの解除後は展開先と空の公開先を別のディレクトリに戻す。
    target="$ROOT/data/runtime/${1##*/}"
    [ -L "$target" ] && unlink "$target" && mv "$1" "$target" && mkdir "$1"
}
pm() { echo "pm $*" >> "$ROOT/events"; }
log() { echo "log $*" >> "$ROOT/events"; return 1; }
chcon() { echo "chcon $*" >> "$ROOT/events"; }
chown() { echo "chown $*" >> "$ROOT/events"; }
cp() { echo "copy $*" >> "$ROOT/events"; command cp "$@"; }
ln() {
    echo "link $*" >> "$ROOT/events"
    [ ! -e "$ROOT/fail-${2##*/}" ] && command ln "$@"
}
'''


class RuntimeTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.dst = self.root / 'data/runtime'
        self.legacy = self.root / 'legacy'
        self.node = self.root / 'dev/fastrpc-cdsp'
        self.node.parent.mkdir()
        self.node.touch()
        prepare_runtime(self.root, '$ROOT/data', '$ROOT/legacy')
        self.qnn = self.root / 'qnn'
        self.qnn.mkdir()
        (self.root / 'data').mkdir()
        (self.root / 'models').mkdir()
        (self.root / 'module.prop').write_text((MODULE / 'module.prop').read_text())
        (self.root / 'stat').write_text(STAT)
        (self.root / 'stat').chmod(0o755)
        libs = ['Htp', 'HtpPrepare', 'System']
        for v in (73, 75, 79, 81):
            libs += [f'HtpV{v}Stub', f'HtpV{v}Skel']
        for name in libs:
            (self.qnn / f'libQnn{name}.so').write_text(name)
        (self.root / 'models/kflow_v1.kfm').write_text('model')
        (self.root / 'models/kdepth_v1.kfm').write_text('depth')
        self.script = self.root / 'service.sh'
        source = (MODULE / 'service.sh').read_text()
        # 待機や掃除の分岐を含め、監視を起動する直前まで実際のスクリプトを通す。
        source = source[:source.index('chmod 0755 "$MODDIR/kamifg-watch.sh"')]
        for directory in ('vendor', 'odm', 'dev'):
            source = source.replace(f'/{directory}/', f'$ROOT/{directory}/')
        self.script.write_text(MOCK + source)
        (self.root / 'kamifg-watch.sh').touch()
        (self.root / 'uninstall.sh').write_text(MOCK + (MODULE / 'uninstall.sh').read_text())

    def install(self, model='', board='', manufacturer='', success=True):
        return self.run_script(self.script, success, MODEL=model, BOARD=board, MANUFACTURER=manufacturer)

    def uninstall(self, success=True):
        return self.run_script(self.root / 'uninstall.sh', success)

    def run_script(self, script, success, **props):
        env = dict(os.environ, ROOT=str(self.root), PATH=str(self.root) + os.pathsep + os.environ['PATH'],
                   **props)
        (self.root / 'events').write_text('')
        result = subprocess.run(['sh', script], env=env, capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode == 0, success, result.stderr)
        return (self.root / 'events').read_text()

    def assert_shared(self):
        self.assertTrue((self.dst / 'lib/libQnnHtp.so').is_file())
        self.assertTrue((self.dst / 'models/kflow_v1.kfm').is_file())
        for src in self.dst.glob('*/*'):
            dst = self.legacy / src.relative_to(self.dst)
            self.assertFalse(dst.is_symlink(), dst)
            self.assertTrue(src.samefile(dst), dst)
            self.assertEqual(src.stat().st_nlink, 2)
            self.assertEqual(dst.stat().st_mode & 0o777, 0o644)

    def test_shared_inodes_skip_and_restore(self):
        self.legacy.mkdir(mode=0o700)
        config = self.legacy / 'selftest_extra.conf'
        config.write_text('settings')
        first = self.install('SM8850')
        self.assertIn('chcon u:object_r:apk_data_file:s0 . lib models', first)
        for directory in (self.legacy, self.legacy / 'lib', self.legacy / 'models'):
            self.assertEqual(directory.stat().st_mode & 0o777, 0o755)
        self.assertEqual(first.count('link -f '), 7)
        self.assertNotIn('copy -p ', first)
        self.assert_shared()
        second = self.install('SM8850')
        self.assertNotIn('link ', second)
        self.assertNotIn('copy ', second)
        self.assertEqual(config.read_text(), 'settings')
        self.assert_shared()

        source = self.dst / 'lib/libQnnHtp.so'
        inode = source.stat().st_ino
        (self.legacy / 'lib/libQnnHtp.so').unlink()
        events = self.install('SM8850')
        self.assertEqual(events.count('link -f '), 1)
        self.assertNotIn('copy ', events)
        self.assert_shared()
        shutil.rmtree(self.legacy)
        self.assertEqual(source.read_text(), 'Htp')
        restored = self.install('SM8850')
        self.assertEqual(restored.count('link -f '), 7)
        self.assertNotIn('copy ', restored)
        self.assertEqual(source.stat().st_ino, inode)
        self.assert_shared()

    def test_copy_only_if_link_fails(self):
        failure = self.root / 'fail-kflow_v1.kfm'
        failure.touch()
        events = self.install('SM8850')
        model = self.legacy / 'models/kflow_v1.kfm'
        source = self.dst / 'models/kflow_v1.kfm'
        self.assertEqual(events.count('copy -p '), 1)
        self.assertIn(f'copy -p {source} models/kflow_v1.kfm', events)
        self.assertIn('chcon u:object_r:apk_data_file:s0 models/kflow_v1.kfm', events)
        self.assertFalse(source.samefile(model))
        self.assertEqual(model.read_bytes(), source.read_bytes())
        self.assertEqual(model.stat().st_mode & 0o777, 0o644)
        failure.unlink()
        self.assertEqual(self.install('SM8850').count('link -f '), 1)
        self.assert_shared()

    def test_m08_no_wait_no_copy_and_cleanup(self):
        self.node.unlink()
        self.assertEqual(self.install('MT6897', 'mt6897', 'Mediatek'), '')
        self.assertFalse(self.dst.exists())
        self.assertFalse(self.legacy.exists())
        self.node.touch()
        self.install('unknown', 'unknown')
        self.assert_shared()
        self.node.unlink()
        for stage in ('.runtime_old', '.runtime_new'):
            (self.dst.parent / stage).mkdir()
        old_files = ['lib/libQnnHtp.so', 'lib/libQnnHtpV81Stub.so', 'lib/libQnnSystem.so',
                     'lib/libQnnExtra.so', 'lib/libcdsprpc.so', 'models/kflow_v1.kfm', 'models/kdepth_v1.kfm']
        preserved = ['selftest.conf', 'selftest_extra.conf', 'lib/libOther.so', 'models/custom.kfm']
        for name in old_files + preserved:
            if not (self.legacy / name).exists():
                (self.legacy / name).write_text(name)
        for _ in range(2):
            events = self.install('MT6897', 'mt6897', 'Mediatek')
            self.assertEqual(events, '')
            self.assertFalse(self.dst.exists())
            self.assertFalse(list(self.dst.parent.glob('.runtime_*')))
            self.assertEqual(sorted(str(p.relative_to(self.legacy)) for p in self.legacy.rglob('*')
                                    if p.is_file()), sorted(preserved))
            for name in preserved:
                self.assertEqual((self.legacy / name).read_text(), name)
        self.assertTrue((self.qnn / 'libQnnHtp.so').is_file())

    def test_soc_detection_and_qcom_wait(self):
        self.node.unlink()
        for model, board, manufacturer in [('', '', 'mEdIaTeK'), ('MT6897', '', ''), ('', 'mt6897', ''),
                                           ('Exynos2600', '', ''), ('', 'GS101', ''), ('', '', 'MTK'),
                                           ('Tensor G5', '', ''), ('', 's5e9945', ''), ('KIRIN9000', '', '')]:
            with self.subTest(model=model, board=board, manufacturer=manufacturer):
                self.assertEqual(self.install(model, board, manufacturer), '')
                self.assertFalse(self.dst.exists())
        events = self.install('SM8850-AC', 'canoe', 'QTI')
        self.assertEqual(events.count('sleep 1\n'), 30)
        self.assertIn('copy ', events)

    def test_cleanup_unmount_and_busy(self):
        # 同一ディレクトリを指す状態でバインドマウントの同一性判定を再現する。
        self.dst.mkdir()
        for name in ('lib', 'models'):
            (self.legacy / name).mkdir(parents=True)
            (self.dst / name).symlink_to(self.legacy / name)
        library = self.legacy / 'lib/libQnnHtp.so'
        library.touch()
        (self.root / 'busy').touch()
        self.assertIn('umount ', self.install('MT6897', success=False))
        self.assertTrue(self.dst.is_dir())
        self.assertTrue(library.exists())
        (self.root / 'busy').unlink()
        self.assertEqual(self.install('MT6897').count('umount '), 2)
        self.assertFalse(self.dst.exists())
        self.assertFalse(library.exists())

    def test_cached_runtime_unmount_before_link(self):
        self.install('SM8850')
        for name in ('lib', 'models'):
            shutil.rmtree(self.legacy / name)
            (self.dst / name).rename(self.legacy / name)
            (self.dst / name).symlink_to(self.legacy / name)
        (self.root / 'busy').touch()
        failed = self.install('SM8850', success=False)
        self.assertIn('umount ', failed)
        self.assertNotIn('link ', failed)
        self.assertNotIn('chcon ', failed)
        (self.root / 'busy').unlink()
        events = self.install('SM8850')
        self.assertEqual(events.count('umount '), 2)
        self.assertLess(events.rindex('umount '), events.index('link -f '))
        self.assertNotIn('copy ', events)
        self.assert_shared()

    def test_cleanup_preserves_links_and_foreign_mounts(self):
        self.legacy.mkdir()
        (self.legacy / 'lib').symlink_to(self.qnn)
        self.install('MT6897')
        self.assertTrue((self.qnn / 'libQnnSystem.so').exists())
        self.dst.mkdir()
        (self.root / 'mounts').write_text(f'tmpfs {self.dst}/lib tmpfs rw 0 0\n')
        self.install('MT6897', success=False)
        self.assertTrue(self.dst.is_dir())

    def test_uninstall_preserves_user_files_and_removes_empty_directories(self):
        self.install('SM8850')
        config = self.legacy / 'selftest_extra.conf'
        config.write_text('settings')
        custom = self.legacy / 'models/custom.kfm'
        custom.write_text('user model')
        self.assertIn('pm uninstall io.kamifg.app', self.uninstall())
        self.assertFalse(self.dst.exists())
        self.assertFalse((self.legacy / 'lib').exists())
        self.assertEqual(list((self.legacy / 'models').iterdir()), [custom])
        self.assertEqual(custom.read_text(), 'user model')
        self.assertEqual(config.read_text(), 'settings')
        config.unlink()
        custom.unlink()
        self.install('SM8850')
        self.uninstall()
        self.assertFalse(self.legacy.exists())

    def test_uninstall_busy_mount(self):
        self.dst.mkdir()
        (self.legacy / 'lib').mkdir(parents=True)
        (self.dst / 'lib').symlink_to(self.legacy / 'lib')
        library = self.legacy / 'lib/libQnnHtp.so'
        library.touch()
        (self.root / 'busy').touch()
        failed = self.uninstall(success=False)
        self.assertIn('umount ', failed)
        self.assertNotIn('pm uninstall', failed)
        self.assertTrue(library.exists())
        (self.root / 'busy').unlink()
        self.assertIn('umount ', self.uninstall())
        self.assertFalse(self.legacy.exists())
        self.assertFalse(self.dst.exists())

    def test_expose_rejects_unsafe_directories(self):
        self.install('SM8850')
        for path in (self.legacy / 'lib', self.legacy / 'models', self.legacy):
            with self.subTest(path=path):
                marker = path / '.nonroot'
                marker.touch()
                self.assertNotIn('link ', self.install('SM8850', success=False))
                marker.unlink()
                backup = self.root / 'backup'
                path.rename(backup)
                path.symlink_to(backup)
                self.assertNotIn('link ', self.install('SM8850', success=False))
                path.unlink()
                backup.rename(path)
        (self.root / 'mounts').write_text(f'tmpfs {self.legacy}/lib tmpfs rw 0 0\n')
        self.install('SM8850', success=False)
        self.uninstall(success=False)
        self.assert_shared()

    def test_expose_replaces_file_symlinks(self):
        self.install('SM8850')
        file = self.legacy / 'lib/libQnnSystem.so'
        file.unlink()
        file.symlink_to(self.dst / 'lib/libQnnSystem.so')
        self.assertEqual(self.install('SM8850').count('link -f '), 1)
        self.assert_shared()

    def test_generation_selection(self):
        for v, model, board in [(81, 'SM8850-AC', 'canoe'), (79, 'SM8750', 'sun'),
                                (75, 'SM8650', 'pineapple'), (73, 'SM8550', 'kalama')]:
            for args in [(model, ''), ('', board)]:
                self.install(*args)
                expected = {f'libQnnHtpV{v}{kind}.so' for kind in ['Stub', 'Skel']}
                self.assertEqual({p.name for p in self.dst.glob('lib/*V*.so')}, expected)
                self.assertEqual({p.name for p in self.legacy.glob('lib/*V*.so')}, expected)
                self.assert_shared()
        self.install('unknown', 'unknown')
        self.assertEqual(len(list(self.dst.glob('lib/*V*.so'))), 8)

    def test_marker_and_repair(self):
        first = self.install('SM8850')
        self.assertIn('chcon -R u:object_r:apk_data_file:s0', first)
        self.assertEqual(self.dst.stat().st_mode & 0o777, 0o755)
        model = self.dst / 'models/kflow_v1.kfm'
        self.assertEqual(model.stat().st_mode & 0o777, 0o644)
        self.assertNotIn('copy ', self.install('SM8850'))
        model.write_text('truncated')
        self.assertIn('copy ', self.install('SM8850'))
        self.assertEqual(model.read_text(), 'model')
        self.assert_shared()
        (self.qnn / 'libQnnHtpV81Stub.so').unlink()
        self.install('SM8850', success=False)
        self.assertTrue((self.dst / 'lib/libQnnHtpV81Stub.so').is_file())
        self.assertTrue((self.dst / '.runtime_ver').is_file())


if __name__ == '__main__':
    unittest.main()
