"""端末を使わずに実際の監視ループを一周期ずつ進める。"""
import os
from pathlib import Path
import select
import signal
import subprocess
import tempfile
import time
import unittest

MODULE = Path(__file__).resolve().parents[1] / 'module'
PKG = 'com.example.game'

# 実機の dumpsys display から解像度とリフレッシュレートの照合に必要な項目を抜粋した。
S26_MODES = (
    'supportedModes=[{id=1, parentModeId=-1, sfModeId=0, width=1440, height=3120, fps=120.00001}, '
    '{id=2, sfModeId=1, width=1080, height=2340, fps=120.00001}, '
    '{id=4, sfModeId=-1, FLAG_ARR_RENDER_RATE, width=1440, height=3120, fps=60.0}]'
)
S26_DISPLAY = S26_MODES + (
    '\nmSfDisplayModes=[DisplayMode{id=0, width=1440, height=3120, peakRefreshRate=120.00001}, '
    'DisplayMode{id=1, width=1080, height=2340, peakRefreshRate=120.00001}]'
)
M08_MODES = (
    'supportedModes [{id=1, width=1200, height=2670, fps=120.00001}, '
    '{id=2, width=1200, height=2670, fps=144.00002}, '
    '{id=3, width=1200, height=2670, fps=90.0}, {id=4, width=1200, height=2670, fps=60.0}]'
)
M08_DISPLAY = M08_MODES + (
    '\nmSfDisplayModes=[DisplayMode{id=0, width=1200, height=2670, peakRefreshRate=120.00001}, '
    'DisplayMode{id=1, width=1200, height=2670, peakRefreshRate=144.00002}, '
    'DisplayMode{id=4, width=1200, height=2670, peakRefreshRate=90.0}, '
    'DisplayMode{id=5, width=1200, height=2670, peakRefreshRate=60.0}]'
)

# 外部コマンドの代わりに一時ディレクトリを読み書きする。待機時間は親側で検証する。
MOCK = r'''
record() { echo "$*" >> "$ROOT/events"; }
pidof() {
    echo "$*" >> "$ROOT/pidof_calls"
    for name in "$@"; do
        [ ! -f "$ROOT/running.$name" ] || cat "$ROOT/running.$name"
    done
}
dumpsys() {
    record dumpsys "$@"
    case "$1" in
        window) echo "mFocusedApp=ActivityRecord{b332 u0 $(cat "$ROOT/top")/.Game t33}" ;;
        SurfaceFlinger) cat "$ROOT/active" ;;
        display) cat "$ROOT/display" ;;
        power) cat "$ROOT/power" ;;
    esac
}
settings() {
    record settings "$@"
    case "$1" in
        get) cat "$ROOT/$3" 2>/dev/null || echo null ;;
        put) [ ! -e "$ROOT/fail" ] && echo "$4" > "$ROOT/$3" ;;
        delete) rm -f "$ROOT/$3" ;;
    esac
}
cmd() {
    record cmd "$@"
    case "$2" in
        list-modes) cat "$ROOT/modes" 2>/dev/null ;;
        list-configs) cat "$ROOT/configs" 2>/dev/null ;;
        set) [ ! -f "$ROOT/reject" ] ;;
    esac
}
service() { record service "$@"; }
am() { record am "$@"; }
appops() { record appops "$@"; }
# バックグラウンドで待機する場合も親からの合図を読めるようにする。
exec 3<&0
sleep() {
    echo "$1"
    read -r step <&3 || exit 0
}
mkdir -p "$ROOT/proc/$$"
printf '%s\000' sh "$0" > "$ROOT/proc/$$/cmdline"
'''

STAT = r'''#!/usr/bin/env python3
import os, pathlib, sys
with (pathlib.Path(os.environ['ROOT']) / 'stat_calls').open('a') as log:
    print(*sys.argv[1:], file=log)
for name in sys.argv[3:]:
    try:
        st = pathlib.Path(name).stat()
    except FileNotFoundError:
        continue
    fmt = sys.argv[2]
    print(fmt.replace('%n', name).replace('%i', str(st.st_ino)).replace('%s', str(st.st_size))
          .replace('%Y', str(int(st.st_mtime))).replace('%y', str(st.st_mtime_ns)))
'''

LOGGER = r'''#!/bin/sh
mkdir -p "$ROOT/proc/$$"
printf '%s\000' logcat "$@" > "$ROOT/proc/$$/cmdline"
echo "logcat $*" >> "$ROOT/events"
exec /bin/sleep 30
'''


def prepare_runtime(root, data, legacy):
    source = (MODULE / 'runtime.sh').read_text()
    source = source.replace('/data/adb/kamifg', data).replace('/data/local/tmp/kamifg', legacy)
    (root / 'mounts').touch()
    (root / 'runtime.sh').write_text(source.replace('/proc/self/mounts', '"$ROOT/mounts"'))


class WatchTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.env = dict(os.environ, ROOT=temp.name, PATH=temp.name + os.pathsep + os.environ['PATH'])
        for name, content in [('stat', STAT), ('logcat', LOGGER)]:
            path = self.root / name
            path.write_text(content)
            path.chmod(0o755)
        self.app = self.root / 'apps' / (PKG + '.conf')
        self.app.parent.mkdir()
        self.screen = self.root / 'sys/class/backlight/panel/brightness'
        self.screen.parent.mkdir(parents=True)
        self.screen.write_text('20\n')
        self.put('global.conf', 'enabled=1\ndebug_log=0')
        self.put('top', PKG)
        self.put('active', 'activeMode={id=4, hwcId=1, resolution=1440x3120, refreshRate=60}')
        self.put('display', 'mSfDisplayModes=[DisplayMode{id=7, width=1080, height=2340, fps=120.0}, '
                 'DisplayMode{id=1, vsync=1, width=1440, height=3120, fps=120.00001, group=1}, '
                 'DisplayMode{id=3, width=1440, height=3120, peakRefreshRate=89.9999}]')
        self.put('events', '')
        (self.root / 'stat_calls').touch()
        (self.root / 'pidof_calls').touch()
        self.watcher = self.root / 'kamifg-watch.sh'
        script = (MODULE / self.watcher.name).read_text().replace('/data/adb/kamifg', '"$ROOT"')
        self.watcher.write_text(MOCK + script.replace('/sys/', '$ROOT/sys/').replace('/proc/', '$ROOT/proc/'))
        self.proc = None
        self.addCleanup(self.stop)

    def put(self, name, value):
        (self.root / name).write_text(value + '\n')

    def configure(self, hz=-1, debug=0, enabled=1, target=120):
        self.app.write_text(f'enabled={enabled}\nrefresh_hz={hz}\ntarget_fps={target}\ndebug_log={debug}\n')

    def running(self):
        self.put('running.' + PKG, '431')

    @property
    def events(self):
        return (self.root / 'events').read_text()

    @property
    def poll_calls(self):
        return tuple((self.root / name).read_text() for name in ('stat_calls', 'pidof_calls'))

    def cycle(self, interval=1):
        if not self.proc:
            self.proc = subprocess.Popen(['sh', self.watcher], env=self.env, stdin=subprocess.PIPE,
                                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                                         start_new_session=True)
        else:
            self.proc.stdin.write('continue\n')
            self.proc.stdin.flush()
        self.assertTrue(select.select([self.proc.stdout], [], [], 8)[0], self.events)
        reported = self.proc.stdout.readline().strip()
        if not reported:
            self.fail(self.proc.stderr.read())
        self.assertEqual(str(interval), reported, self.events)

    def stop(self, sig=signal.SIGTERM):
        if self.proc:
            p, self.proc = self.proc, None
            p.send_signal(sig)
            try:
                _, err = p.communicate(timeout=4)
            finally:
                try:
                    os.killpg(p.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            if sig != signal.SIGKILL:
                self.assertEqual(p.returncode, 0, err)
                self.assertFalse((self.root / '.watch.pid').exists())

    def test_idle_no_binder_calls(self):
        self.cycle(6)
        self.configure(enabled=0, hz=120, debug=1)
        self.running()
        self.cycle(6)
        self.configure()
        self.put('global.conf', 'enabled=0')
        self.cycle(6)
        (self.root / ('running.' + PKG)).unlink()
        self.put('global.conf', 'enabled=1')
        self.cycle(6)
        self.cycle(6)
        self.assertFalse(self.events.strip())

    def test_screen_off_skips_config_and_processes(self):
        self.configure()
        self.running()
        self.screen.write_text('0\n')
        self.cycle(30)
        self.configure(target=90)
        self.cycle(30)
        self.assertEqual(self.poll_calls, ('', ''))
        self.assertFalse((self.root / '.conf.stamp').exists())
        self.assertFalse(self.events.strip())
        self.screen.write_text('20\n')
        self.cycle()
        self.assertIn('cmd game set --fps 90 ' + PKG, self.events)

    def test_screen_off_term_interrupts_sleep(self):
        self.screen.write_text('0\n')
        self.cycle(30)
        # 次の周期の合図を送らず、入力も閉じないまま終了できることを確認する。
        self.proc.terminate()
        self.assertEqual(self.proc.wait(timeout=4), 0)
        self.assertFalse((self.root / '.watch.pid').exists())

    def test_cached_backlights(self):
        self.screen.write_text('0\n')
        second = self.root / 'sys/devices/platform/display/backlight/second/brightness'
        second.parent.mkdir(parents=True)
        second.write_text('10\n')
        self.cycle(6)
        second.write_text('0\n')
        # 起動後に増えたパスは再探索しない。
        extra = self.screen.parent.parent / 'extra/brightness'
        extra.parent.mkdir()
        extra.write_text('10\n')
        self.cycle(30)
        self.assertNotIn('dumpsys power', self.events)

    def test_arrows_m08_led_backlight(self):
        # M08 では backlight クラスが空で、輝度は LED クラスからのみ読み取れる。
        panel = self.root / 'sys/class/leds/lcd-backlight'
        panel.parent.mkdir(parents=True)
        self.screen.parent.rename(panel)
        self.cycle(6)
        (panel / 'brightness').write_text('0\n')
        self.cycle(30)
        (panel / 'brightness').write_text('20\n')
        self.cycle(6)
        self.assertNotIn('dumpsys power', self.events)
        self.assertEqual(self.poll_calls, ('', ''))

    def test_idle_config_cache_and_atomic_replace(self):
        self.configure()
        self.cycle(6)
        stamp = self.root / '.conf.stamp'
        # 実時間を待たず、全ファイルと両ディレクトリがスタンプより古い状態を作る。
        for path in (self.root, self.app.parent, self.root / 'global.conf', self.app):
            os.utime(path, (1, 1))
        os.utime(stamp, (2, 2))
        self.cycle(6)
        self.assertEqual(stamp.stat().st_mtime, 2)
        self.assertEqual(self.poll_calls, ('', (PKG + '\n') * 2))

        # ファイルの更新時刻は元のまま、親ディレクトリの更新時刻だけがスタンプと同じ秒になる。
        replacement = self.app.with_suffix('.conf.tmp')
        replacement.write_text(self.app.read_text().replace('enabled=1', 'enabled=0'))
        os.utime(replacement, (1, 1))
        replacement.replace(self.app)
        os.utime(self.app.parent, (2, 2))
        self.cycle(6)
        self.assertEqual((self.root / 'pidof_calls').read_text(), (PKG + '\n') * 2)

    def test_multiple_targets_and_live_disable(self):
        self.configure()
        self.put('apps/a.other.conf', 'enabled=1')
        self.cycle(6)
        self.assertIn('a.other ' + PKG, (self.root / 'pidof_calls').read_text())
        self.running()
        self.cycle()
        self.assertIn('cmd game set --fps 120 ' + PKG, self.events)
        self.put('global.conf', 'enabled=0')
        self.cycle(6)
        self.cycle(6)
        self.assertEqual(self.events.count('cmd game set --fps 0 ' + PKG), 1)
        self.assertEqual(self.events.count('dumpsys window displays'), 1)

    def test_auto_switch_and_screen_off(self):
        self.configure()
        self.running()
        self.cycle()
        self.cycle()
        self.assertEqual(self.events.count('cmd game set --fps 120 ' + PKG), 1)
        self.assertIn('am start-foreground-service', self.events)
        before_off = self.poll_calls
        self.screen.write_text('0\n')
        self.cycle(30)
        self.assertIn('cmd game set --fps 0 ' + PKG, self.events)
        self.assertIn('am stopservice', self.events)
        self.assertFalse((self.root / '.game_saved').exists())
        self.assertFalse((self.root / '.hud_active').exists())
        self.assertEqual(self.events.count('dumpsys window displays'), 2)
        self.assertNotIn('settings ', self.events)
        self.assertNotIn('SurfaceFlinger', self.events)
        self.assertNotIn('dumpsys power', self.events)
        after_restore = self.events
        self.configure(target=90)
        self.cycle(30)
        self.assertEqual(self.events, after_restore)
        self.assertEqual(self.poll_calls, before_off)
        self.screen.write_text('20\n')
        self.cycle()
        self.assertIn('cmd game set --fps 90 ' + PKG, self.events)

    def test_game_mode_snapshot_and_background(self):
        self.running()
        self.configure(target=90)
        self.put('modes', PKG + ' current mode: performance, available game modes: [1,2,3,4]')
        self.put('configs', '[Game Mode:4,Scaling:1.0,Use Angle:false,Fps:45,Loading Boost Duration:0]')
        self.cycle()
        self.assertIn('cmd game set --fps 90 ' + PKG, self.events)
        self.put('top', 'com.example.home')
        self.cycle()
        self.assertIn('cmd game set --fps 45 ' + PKG, self.events)
        self.assertIn('cmd game mode performance ' + PKG, self.events)
        self.assertFalse((self.root / '.game_saved').exists())

    def test_fixed_modes_and_restore(self):
        self.running()
        self.configure(120)
        self.put('min_refresh_rate', '1.0')
        self.put('peak_refresh_rate', '120.0')
        self.cycle()
        self.assertIn('service call SurfaceFlinger 1035 i32 1\n', self.events)
        self.configure(90)
        self.cycle()
        self.assertIn('service call SurfaceFlinger 1035 i32 3\n', self.events)
        self.assertIn('settings put system min_refresh_rate 90.0', self.events)
        self.configure(0)
        self.cycle()
        self.assertIn('service call SurfaceFlinger 1035 i32 -1', self.events)
        self.assertEqual((self.root / 'min_refresh_rate').read_text().strip(), '1.0')
        self.assertEqual((self.root / 'peak_refresh_rate').read_text().strip(), '120.0')
        self.assertNotIn('cmd game', self.events)
        self.assertFalse((self.root / '.refresh_saved').exists())

    def check_mode(self, display, resolution, hz, expected):
        self.put('display', display)
        self.put('active', f'activeMode={{id=0, resolution={resolution}, refreshRate=120}}')
        self.running()
        self.configure(hz)
        self.put('events', '')
        self.cycle()
        calls = [line for line in self.events.splitlines() if line.startswith('service call ')]
        self.stop()
        self.assertEqual(calls, [] if expected is None else [f'service call SurfaceFlinger 1035 i32 {expected}'])
        self.assertLessEqual(self.events.count('dumpsys display'), 1)

    def test_s26_ultra_sf_modes_and_arr(self):
        self.check_mode(S26_DISPLAY, '1440x3120', 120, 0)
        self.check_mode(S26_DISPLAY, '1080x2340', 120, 1)
        self.check_mode(S26_DISPLAY, '1440x3120', 60, None)
        self.check_mode(S26_MODES, '1440x3120', 120, 0)
        self.check_mode(S26_MODES, '1440x3120', 60, None)

    def test_arrows_m08_non_contiguous_ids(self):
        for hz, mode_id in [(120, 0), (144, 1), (90, 4), (60, 5)]:
            with self.subTest(hz=hz):
                self.check_mode(M08_DISPLAY, '1200x2670', hz, mode_id)
        self.check_mode(M08_MODES, '1200x2670', 120, None)

    def test_sf_priority_and_safe_fallback(self):
        self.check_mode(S26_DISPLAY.replace('sfModeId=0', 'sfModeId=9'), '1440x3120', 120, 0)
        self.check_mode(S26_MODES.replace('supportedModes', 'otherModes'), '1440x3120', 120, None)
        self.check_mode(S26_MODES.replace('{id=', 'DisplayMode{id='), '1440x3120', 120, 0)
        self.check_mode(S26_MODES.replace('FLAG_ARR_RENDER_RATE, ', ''), '1440x3120', 60, None)
        self.check_mode(S26_DISPLAY, '1080x3120', 120, None)
        self.check_mode(S26_DISPLAY, 'unknown', 120, None)

    def test_sf_rate_priority_and_nested_lists(self):
        display = ('supportedModes: [{id=7, sfModeId=8, width=1440, height=3120, fps=60, alternativeRefreshRates=[90]}, '
                   '{id=8, width=1440, height=3120, fps=119.999, sfModeId=6}]\n'
                   'mSfDisplayModes=[DisplayMode{id=0, height=3120, width=1440, peakRefreshRate=60.0, fps=120.0}]')
        self.check_mode(display, '1440x3120', 120, 6)
        self.check_mode(display, '1440x3120', 60, 0)

    def test_adaptive_broken_baseline_and_term(self):
        self.put('min_refresh_rate', '120')
        self.put('peak_refresh_rate', '120.0')
        self.put('refresh_rate_mode', '1')
        self.running()
        self.configure(90)
        self.cycle()
        self.assertIn('min=null\n', (self.root / '.refresh_saved').read_text())
        self.stop()
        self.assertFalse((self.root / 'min_refresh_rate').exists())
        self.assertIn('settings delete system min_refresh_rate', self.events)

    def test_restart_after_crash(self):
        self.running()
        self.configure()
        self.cycle()
        previous = self.proc.pid
        self.stop(signal.SIGKILL)
        self.assertTrue((self.root / '.game_saved').exists())
        (self.root / f'proc/{previous}/cmdline').unlink()
        self.put('.refresh_saved', 'min=120.0\npeak=120.0')
        self.put('refresh_rate_mode', '1')
        self.app.unlink()
        self.cycle(6)
        self.assertIn('settings delete system min_refresh_rate', self.events)
        self.assertIn('cmd game set --fps 0 ' + PKG, self.events)
        self.assertFalse((self.root / '.game_saved').exists())
        self.assertFalse((self.root / '.refresh_saved').exists())

    def test_transient_restore_failure(self):
        self.put('.refresh_saved', 'min=60.0\npeak=60.0')
        self.put('refresh_rate_mode', '0')
        self.put('fail', '1')
        self.cycle(6)
        self.assertTrue((self.root / '.refresh_saved').exists())
        (self.root / 'fail').unlink()
        self.cycle(6)
        self.assertEqual((self.root / 'min_refresh_rate').read_text().strip(), '60.0')
        self.assertFalse((self.root / '.refresh_saved').exists())

    def test_screen_off_retries_panel_restore(self):
        self.running()
        self.configure(90)
        self.put('min_refresh_rate', '60.0')
        self.cycle()
        self.assertEqual((self.root / 'min_refresh_rate').read_text().strip(), '90.0')
        before_off = self.poll_calls
        self.screen.write_text('0\n')
        self.put('fail', '1')
        self.cycle(30)
        self.assertTrue((self.root / '.refresh_saved').exists())
        (self.root / 'fail').unlink()
        self.cycle(30)
        self.assertEqual((self.root / 'min_refresh_rate').read_text().strip(), '60.0')
        self.assertFalse((self.root / '.refresh_saved').exists())
        self.assertEqual(self.poll_calls, before_off)

    def test_no_backlight_and_rejected_game(self):
        self.screen.unlink()
        self.configure()
        self.running()
        self.put('power', 'mWakefulness=Asleep')
        self.cycle(30)
        self.assertIn('dumpsys power', self.events)
        self.assertEqual(self.poll_calls, ('', ''))
        self.assertNotIn('dumpsys window', self.events)
        self.put('power', 'mWakefulness=Awake')
        self.put('reject', '1')
        self.cycle()
        self.cycle()
        self.assertEqual(self.events.count('cmd game set'), 1)
        self.assertNotIn('settings ', self.events)
        self.assertFalse((self.root / '.game_saved').exists())

    def test_single_logger_and_watcher(self):
        self.configure(debug=1)
        self.cycle(6)
        pidfile = self.root / '.logcat.pid'
        pid = int(pidfile.read_text())
        for _ in range(100):
            if 'logcat ' in self.events:
                break
            time.sleep(.01)
        subprocess.run(['sh', self.watcher], stdin=subprocess.DEVNULL, env=self.env, check=True, timeout=3)
        self.cycle(6)
        self.put('global.conf', 'enabled=1\ndebug_log=1')
        self.app.unlink()
        self.cycle(6)
        self.assertEqual(pid, int(pidfile.read_text()))
        self.assertEqual(self.events.count('logcat -v threadtime -s kamifg:V'), 1)
        self.screen.write_text('0\n')
        self.put('global.conf', 'enabled=1\ndebug_log=0')
        self.cycle(30)
        self.assertFalse(pidfile.exists())
        with self.assertRaises(ProcessLookupError):
            os.kill(pid, 0)

    def test_uninstall_with_orphan_logger(self):
        log = self.root / 'log/kamifg.log'
        logger = subprocess.Popen([self.root / 'logcat', '-v', 'threadtime', '-s', 'kamifg:V',
                                   '-f', log, '-r', '1024', '-n', '2'], env=self.env)
        try:
            for _ in range(100):
                if 'logcat ' in self.events:
                    break
                time.sleep(.01)
            self.put('.logcat.pid', str(logger.pid))
            self.put('.game_saved', PKG + ' 0 standard')
            self.put('.refresh_saved', 'min=null\npeak=120.0')
            self.put('min_refresh_rate', '120.0')
            self.configure()
            (self.root / 'runtime').mkdir()
            uninstall = self.root / 'uninstall.sh'
            source = (MODULE / 'uninstall.sh').read_text()
            prepare_runtime(self.root, '"$ROOT"', '"$ROOT/old"')
            uninstall.write_text('pm() { echo "$*" >> "$ROOT/events"; }\n' + source)
            subprocess.run(['sh', uninstall], env=self.env, check=True, timeout=5)
            logger.wait(timeout=2)
            self.assertFalse((self.root / '.logcat.pid').exists())
            self.assertFalse((self.root / 'runtime').exists())
            self.assertFalse((self.root / 'min_refresh_rate').exists())
            self.assertIn('cmd game set --fps 0 ' + PKG, self.events)
            self.assertTrue(self.app.exists())
        finally:
            if logger.poll() is None:
                logger.kill()
                logger.wait()

    def test_emergency_recovery(self):
        self.put('disable', '')
        self.put('min_refresh_rate', '120.0')
        self.put('peak_refresh_rate', '120.0')
        subprocess.run(['sh', self.watcher, '--recover'], env=self.env, check=True, timeout=3)
        self.assertFalse((self.root / 'min_refresh_rate').exists())
        self.assertEqual((self.root / 'peak_refresh_rate').read_text().strip(), '120.0')


if __name__ == '__main__':
    unittest.main()
