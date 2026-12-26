"""永続ランタイムの世代選択、更新、再起動時の書き込みを検証する。"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_watch import MODULE, STAT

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
        %u) echo 0 ;;
        %a) echo 666 ;;
        *) command stat "$@" ;;
    esac
}
sleep() { echo "sleep $*" >> "$ROOT/events"; }
mount() { :; }
umount() { echo "umount $*" >> "$ROOT/events"; [ ! -f "$ROOT/busy" ]; }
log() { echo "log $*" >> "$ROOT/events"; return 1; }
chcon() { echo "chcon $*" >> "$ROOT/events"; }
chown() { echo "chown $*" >> "$ROOT/events"; }
cp() { echo "copy $*" >> "$ROOT/events"; command cp "$@"; }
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
        (self.root / 'mounts').touch()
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
        self.script = self.root / 'service.sh'
        source = (MODULE / 'service.sh').read_text()
        # 待機や掃除の分岐を含め、監視を起動する直前まで実際のスクリプトを通す。
        source = source[:source.index('chmod 0755 "$MODDIR/kamifg-watch.sh"')]
        source = source.replace('/data/adb/kamifg', '$ROOT/data').replace('/data/local/tmp/kamifg', '$ROOT/legacy')
        source = source.replace('/proc/self/mounts', '"$ROOT/mounts"')
        for directory in ('vendor', 'odm', 'dev'):
            source = source.replace(f'/{directory}/', f'$ROOT/{directory}/')
        self.script.write_text(MOCK + source)

    def install(self, model='', board='', manufacturer='', success=True):
        env = dict(os.environ, ROOT=str(self.root), PATH=str(self.root) + os.pathsep + os.environ['PATH'],
                   MODEL=model, BOARD=board, MANUFACTURER=manufacturer)
        (self.root / 'events').write_text('')
        result = subprocess.run(['sh', self.script], env=env, capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode == 0, success, result.stderr)
        return (self.root / 'events').read_text()

    def test_m08_no_wait_no_copy_and_cleanup(self):
        self.install('unknown', 'unknown')
        self.node.unlink()
        for stage in ('.runtime_old', '.runtime_new'):
            (self.dst.parent / stage).mkdir()
        old_files = ['lib/libQnnHtp.so', 'lib/libQnnHtpV81Stub.so', 'lib/libQnnSystem.so',
                     'lib/libQnnExtra.so', 'lib/libcdsprpc.so', 'models/kflow_v1.kfm', 'models/kdepth_v1.kfm']
        preserved = ['selftest.conf', 'lib/libOther.so', 'models/custom.kfm']
        for name in old_files + preserved:
            (self.legacy / name).write_text(name)
        for _ in range(2):
            events = self.install('MT6897', 'mt6897', 'Mediatek')
            self.assertEqual(events, '')
            self.assertFalse(self.dst.exists())
            self.assertFalse(list(self.dst.parent.glob('.runtime_*')))
            for name in old_files:
                self.assertFalse((self.legacy / name).exists(), name)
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

    def test_cleanup_preserves_links_and_foreign_mounts(self):
        self.legacy.mkdir()
        (self.legacy / 'lib').symlink_to(self.qnn)
        self.install('MT6897')
        self.assertTrue((self.qnn / 'libQnnSystem.so').exists())
        self.dst.mkdir()
        (self.root / 'mounts').write_text(f'tmpfs {self.dst}/lib tmpfs rw 0 0\n')
        self.install('MT6897', success=False)
        self.assertTrue(self.dst.is_dir())

    def test_generation_selection(self):
        for v, model, board in [(81, 'SM8850-AC', 'canoe'), (79, 'SM8750', 'sun'),
                                (75, 'SM8650', 'pineapple'), (73, 'SM8550', 'kalama')]:
            for args in [(model, ''), ('', board)]:
                self.install(*args)
                expected = {f'libQnnHtpV{v}{kind}.so' for kind in ['Stub', 'Skel']}
                self.assertEqual({p.name for p in self.dst.glob('lib/*V*.so')}, expected)
        self.install('unknown', 'unknown')
        self.assertEqual(len(list(self.dst.glob('lib/*V*.so'))), 8)

    def test_marker_and_repair(self):
        first = self.install('SM8850')
        self.assertIn('chcon -R u:object_r:apk_data_file:s0', first)
        self.assertEqual(self.dst.stat().st_mode & 0o777, 0o755)
        model = self.dst / 'models/kflow_v1.kfm'
        self.assertEqual(model.stat().st_mode & 0o777, 0o644)
        self.assertEqual(self.install('SM8850'), '')
        model.write_text('truncated')
        self.assertIn('copy ', self.install('SM8850'))
        self.assertEqual(model.read_text(), 'model')
        (self.qnn / 'libQnnHtpV81Stub.so').unlink()
        self.install('SM8850', success=False)
        self.assertTrue((self.dst / 'lib/libQnnHtpV81Stub.so').is_file())
        self.assertTrue((self.dst / '.runtime_ver').is_file())


if __name__ == '__main__':
    unittest.main()
