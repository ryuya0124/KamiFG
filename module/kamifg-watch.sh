#!/system/bin/sh
# 消灯中は復元が済んだら、通常はバックライトだけを確認する。
D=/data/adb/kamifg
SAVE=$D/.refresh_saved
GAME=$D/.game_saved
STAMP=$D/.conf.stamp
PIDF=$D/.watch.pid
LOGPID=$D/.logcat.pid
LOGFILE=$D/log/kamifg.log
HUD=io.kamifg.app/.OverlayService
umask 077

valid_pkg() {
    case "$1" in ''|*[!A-Za-z0-9._]*|.*) return 1 ;; esac
}

is_watcher() {
    case "$1" in ''|*[!0-9]*|0|1) return 1 ;; esac
    [ "$1" != "$$" ] && [ -r "/proc/$1/cmdline" ] &&
        tr '\000' '\n' < "/proc/$1/cmdline" | grep -qE '(^|/)kamifg-watch\.sh$'
}

# PID の再利用を考慮し、別のログ収集プロセスには触れない。
is_logger() {
    case "$1" in ''|*[!0-9]*|0|1) return 1 ;; esac
    [ -r "/proc/$1/cmdline" ] || return 1
    case " $(tr '\000' ' ' < "/proc/$1/cmdline") " in
        *"logcat -v threadtime -s kamifg:V -f $LOGFILE "*) return 0 ;;
    esac
    return 1
}

stop_logger() {
    if [ -s "$LOGPID" ]; then
        read -r logger < "$LOGPID"
        if is_logger "$logger"; then
            kill "$logger" 2>/dev/null
            wait "$logger" 2>/dev/null
        fi
        rm -f "$LOGPID"
    fi
    logger=
}

stop_old_loggers() {
    stop_logger
    # 旧版の service.sh が PID を保存せずに起動した分も回収する。
    for pid in $(pidof logcat 2>/dev/null); do
        is_logger "$pid" && kill "$pid" 2>/dev/null
    done
}

sync_logger() {
    if [ "$debug" = 1 ]; then
        [ -n "$logger" ] && kill -0 "$logger" 2>/dev/null && return
        mkdir -p "$D/log" || return
        logcat -v threadtime -s kamifg:V -f "$LOGFILE" -r 1024 -n 2 </dev/null >/dev/null 2>&1 &
        logger=$!
        echo "$logger" > "$LOGPID" || kill "$logger"
    elif [ -n "$logger" ]; then
        stop_logger
    fi
}

# 現在の解像度が確認できない場合は、別の解像度への切り替えを避ける。
mode_for() {
    size=$(dumpsys SurfaceFlinger 2>/dev/null | grep -m1 'activeMode=' |
        sed -nE 's/.*activeMode=[^}]*resolution=([0-9]+)[xX]([0-9]+).*/\1x\2/p')
    [ -n "$size" ] || return 0
    # 一度の取得で両方を照合する。supportedModes 内の候補は実モードが見つからない時だけ使う。
    dumpsys display 2>/dev/null |
        grep -oE '(DisplayMode)?\{id=[0-9]+,[^}]*\}|supportedModes[[:space:]:=]*\[|\]' | (
        set -f
        IFS=' ,'
        supported= selected=
        while IFS= read -r entry; do
            case "$supported:$entry" in
                *:supportedModes*) supported=1; continue ;;
                *:']') supported=; continue ;;
                *FLAG_ARR_RENDER_RATE*|*sfModeId=-1*) continue ;;
                1:*) key=sfModeId ;;
                :DisplayMode*) key=id ;;
                *) continue ;;
            esac
            fields=${entry#*\{}
            id= width= height= peak= fps=
            for field in ${fields%?}; do
                case "$field" in
                    "$key"=*) id=${field#*=} ;;
                    width=*) width=${field#*=} ;;
                    height=*) height=${field#*=} ;;
                    peakRefreshRate=*) peak=${field#*=} ;;
                    fps=*) fps=${field#*=} ;;
                esac
            done
            # ARR 仮想モードの -1 と、SF 側の対応が不明なモードを除外する。0 は有効。
            case "$id" in ''|*[!0-9]*) continue ;; esac
            [ "${width}x$height" = "$size" ] || continue
            rate=${peak:-$fps}
            case "$rate" in ''|.*|*.*.*|*[!0-9.]*) continue ;; esac
            # 120.00001 と 119.999 はどちらも 120 Hz として照合する。
            hz=${rate%%.*}
            case "$rate" in *.[5-9]*) hz=$((hz + 1)) ;; esac
            [ "$hz" = "$1" ] || continue
            if [ "$key" = id ]; then selected=$id; break; fi
            selected=${selected:-$id}
        done
        echo "$selected"
    )
}

# 適応モードで下限と上限が一致するのは、旧版の固定が残った可能性が高い。
normalize_min() {
    [ "$min" != null ] && [ "$peak" != null ] || return 0
    # 120 と 120.0 は同値だが、59.94 と 59.99 は別の値として扱う。
    if [ "$(printf '%.6f' "$min")" = "$(printf '%.6f' "$peak")" ] &&
       [ "$(settings get system refresh_rate_mode)" = 1 ]; then
        min=null
    fi
}

save_state() {
    [ ! -e "$SAVE" ] || return 1
    min=$(settings get system min_refresh_rate) || return 1
    peak=$(settings get system peak_refresh_rate) || return 1
    for rate in "$min" "$peak"; do
        case "$rate" in null) ;; ''|*[!0-9.]*|*.*.*) return 1 ;; esac
    done
    normalize_min
    # 端末設定を変更する前に必ず両方の値を確定させる。
    printf 'min=%s\npeak=%s\n' "$min" "$peak" > "$SAVE.tmp" && mv -f "$SAVE.tmp" "$SAVE"
}

set_setting() {
    if [ "$2" = null ]; then
        settings delete system "$1" >/dev/null
    else
        settings put system "$1" "$2"
    fi
}

restore_state() {
    [ -f "$SAVE" ] || return 0
    min=$(sed -n 's/^min=//p' "$SAVE")
    peak=$(sed -n 's/^peak=//p' "$SAVE")
    normalize_min
    failed=0
    service call SurfaceFlinger 1035 i32 -1 >/dev/null 2>&1 || failed=1
    set_setting min_refresh_rate "${min:-null}" || failed=1
    set_setting peak_refresh_rate "${peak:-null}" || failed=1
    # 起動途中などで失敗したら復元記録を残し、次の周期で再試行する。
    [ "$failed" = 0 ] && rm -f "$SAVE"
}

apply() {
    save_state || return 1
    settings put system peak_refresh_rate "$1.0" &&
        settings put system min_refresh_rate "$1.0" || return 1
    id=$(mode_for "$1")
    [ -z "$id" ] || service call SurfaceFlinger 1035 i32 "$id" >/dev/null 2>&1
}

apply_game() {
    # GameManager は set でカスタムモードへ移るため、変更前のモードも保存する。
    old_mode=$(cmd game list-modes "$1" 2>/dev/null | sed -nE 's/.*current mode: ([a-zA-Z]+),.*/\1/p' | tr A-Z a-z)
    old_fps=$(cmd game list-configs "$1" 2>/dev/null | sed -nE 's/.*Game Mode: *4,[^]]*Fps: *([0-9]+).*/\1/p')
    printf '%s %s %s\n' "$1" "${old_fps:-0}" "$old_mode" > "$GAME.tmp" && mv -f "$GAME.tmp" "$GAME" || return 1
    # ゲームに分類されていないアプリなどで拒否された場合はウィンドウ投票だけを使う。
    cmd game set --fps "$2" "$1" >/dev/null 2>&1 || rm -f "$GAME"
}

restore_game() {
    [ -f "$GAME" ] || return 0
    read -r game_pkg game_fps game_mode < "$GAME"
    valid_pkg "$game_pkg" || return 1
    case "$game_fps" in ''|*[!0-9]*) game_fps=0 ;; esac
    cmd game set --fps "$game_fps" "$game_pkg" >/dev/null 2>&1 || return 1
    case "$game_mode" in
        standard|battery|performance) cmd game mode "$game_mode" "$game_pkg" >/dev/null 2>&1 || return 1 ;;
    esac
    rm -f "$GAME"
}

release_all() {
    applied=
    restore_state
    restore_game
    [ ! -f "$SAVE" ] && [ ! -f "$GAME" ]
}

read_conf() {
    # 空白と行末コメントの扱いをネイティブ側に合わせる。
    while IFS='= 	' read -r key value rest || [ -n "$key" ]; do
        value=${value%%#*}
        case "$key" in
            enabled) enabled=$value ;;
            refresh_hz) hz=$value ;;
            target_fps) target=$value ;;
            debug_log) verbose=$value ;;
        esac
    done < "$1"
}

update_config() {
    # ファイルの追加・削除は一覧で、同名への差し替えは親ディレクトリの更新時刻でも検出する。
    # 秒単位で比較するシェルでも同じ秒の更新を拾うため、スタンプが厳密に新しい場合だけ省略する。
    config_files= changed=0
    for file in "$D" "$D/apps" "$D/global.conf" "$D"/apps/*.conf; do
        [ -e "$file" ] || continue
        config_files="$config_files $file"
        [ "$STAMP" -nt "$file" ] || changed=1
    done
    if [ "$changed" = 0 ] && [ "$config_files" = "$loaded_files" ]; then
        return 0
    fi

    # 読込中の変更を次の周期で拾えるよう先に記録する。書き込めなければ毎回読み直す。
    loaded_files=
    echo > "$STAMP" && loaded_files=$config_files
    enabled=1 verbose=0 hz=-1 target=120
    [ ! -f "$D/global.conf" ] || read_conf "$D/global.conf"
    master=$enabled debug=$verbose default_hz=$hz default_target=$target
    targets= packages=
    [ "$master" = 1 ] || return 0
    for file in "$D"/apps/*.conf; do
        [ -f "$file" ] || continue
        pkg=${file##*/}; pkg=${pkg%.conf}
        valid_pkg "$pkg" || continue
        enabled=0 verbose=0 hz=$default_hz target=$default_target
        read_conf "$file"
        [ "$enabled" = 1 ] || continue
        [ "$verbose" = 1 ] && debug=1
        case "$hz" in -1|0) ;; ''|*[!0-9]*|0*|????*) hz=0 ;; esac
        case "$target" in ''|*[!0-9]*|0*|????*) target=120 ;; esac
        [ "$hz" -le 240 ] || hz=0
        [ "$target" -ge 30 ] && [ "$target" -le 240 ] || target=120
        targets="$targets $pkg:$hz:$target"
        packages="$packages $pkg"
    done
}

screen_on() {
    if [ "$#" -eq 0 ]; then
        dumpsys power 2>/dev/null | grep -qE 'mWakefulness=Awake|Display Power: state=ON|mInteractive=true'
        return
    fi
    for light in "$@"; do
        read -r level 2>/dev/null < "$light" || continue
        case "$level" in ''|*[!0-9]*) continue ;; esac
        [ "$level" -gt 0 ] && return 0
    done
    return 1
}

sync_hud() {
    if [ -z "$1" ] || [ -f "$D/hud_off" ]; then
        if [ -n "$hud_pkg" ] || [ -f "$D/.hud_active" ]; then
            am stopservice -n "$HUD" >/dev/null 2>&1
            rm -f "$D/.hud_active"
        fi
        hud_pkg= hud_seen= hud_tick=0
        return
    fi
    # フォーカスが安定してからサービスを起動し、短い画面遷移での起動連打を避ける。
    if [ "$hud_seen" != "$1" ]; then hud_seen=$1; hud_tick=0; return; fi
    hud_tick=$((hud_tick + 1))
    if [ "$hud_pkg" != "$1" ] || [ "$hud_tick" -ge 30 ]; then
        if [ "$hud_pkg" != "$1" ]; then
            appops set io.kamifg.app SYSTEM_ALERT_WINDOW allow >/dev/null 2>&1
        fi
        : > "$D/.hud_active"
        am start-foreground-service -n "$HUD" >/dev/null 2>&1
        hud_pkg=$1 hud_tick=0
    fi
}

watch_once() {
    if ! screen_on "$@"; then
        interval=30
        if [ -n "$applied" ] || [ -f "$SAVE" ] || [ -f "$GAME" ] ||
           [ -n "$hud_pkg" ] || [ -f "$D/.hud_active" ]; then
            release_all
            sync_hud ""
        fi
        # 消灯直前にフォーカスを得ただけの場合も、再点灯後に改めて安定を確認する。
        hud_seen= hud_tick=0
        [ "$debug" = 1 ] || return 0
        update_config
        sync_logger
        return 0
    fi
    update_config
    sync_logger
    interval=6 fg= want=
    # 検証済みの名前をまとめて渡し、対象が多くても待機中の /proc 走査は一度だけにする。
    if [ -n "$packages" ] && [ -n "$(pidof $packages 2>/dev/null)" ]; then
        interval=1
        top=$(dumpsys window displays 2>/dev/null | grep -m1 'mFocusedApp=' |
            sed -n 's/.* u[0-9]* \([^/ ]*\)\/.*/\1/p')
        for item in $targets; do
            [ "$top" = "${item%%:*}" ] || continue
            pidof "$top" >/dev/null 2>&1 || break
            fg=$top
            case "${item#*:}" in
                0:*) ;;
                -1:*) want="$fg:game:${item##*:}" ;;
                *) pair=${item#*:}; want="$fg:panel:${pair%%:*}" ;;
            esac
            break
        done
    fi
    if [ "$want" != "$applied" ]; then
        if release_all; then
            case "$want" in
                *:game:*) apply_game "$fg" "${want##*:}" && applied=$want ;;
                *:panel:*) apply "${want##*:}" && applied=$want || restore_state ;;
            esac
        fi
    elif [ -z "$applied" ] && { [ -f "$SAVE" ] || [ -f "$GAME" ]; }; then
        release_all
    fi
    sync_hud "$fg"
}

stop_watcher() {
    if [ -s "$PIDF" ] && read -r previous < "$PIDF" && is_watcher "$previous"; then
        kill -TERM "$previous" 2>/dev/null
        count=0
        while is_watcher "$previous"; do
            [ "$count" -lt 70 ] || return 1
            sleep 0.1
            count=$((count + 1))
        done
    fi
    rm -f "$PIDF"
    stop_old_loggers
    sync_hud ""
    release_all
}

cleanup() {
    trap '' TERM INT
    if [ -n "$sleep_pid" ]; then
        kill "$sleep_pid" 2>/dev/null
        wait "$sleep_pid" 2>/dev/null
    fi
    release_all
    sync_hud ""
    stop_logger
    rm -f "$PIDF"
}

case "$1" in
    --stop) stop_watcher; exit $? ;;
    --recover)
        stop_watcher
        result=$?
        [ ! -s "$PIDF" ] || exit 1
        service call SurfaceFlinger 1035 i32 -1 >/dev/null 2>&1 || result=1
        settings delete system min_refresh_rate >/dev/null || result=1
        [ "$(settings get system min_refresh_rate)" = null ] || result=1
        if [ ! -f "${0%/*}/disable" ]; then
            setsid sh "$0" </dev/null >/dev/null 2>&1 &
        fi
        exit "$result" ;;
esac

# ハードリンクで PID の取得を排他にし、起動競合による二重復元を防ぐ。
if [ -e "$PIDF" ]; then
    if read -r previous < "$PIDF" && is_watcher "$previous"; then exit 0; fi
    rm -f "$PIDF"
fi
echo $$ > "$PIDF.$$" || exit 1
ln "$PIDF.$$" "$PIDF" 2>/dev/null || { rm -f "$PIDF.$$"; exit 0; }
rm -f "$PIDF.$$"
sleep_pid=
trap cleanup EXIT
trap 'exit 0' TERM INT
# 旧版のログ収集プロセスの探索は service.sh からの --stop で済ませる。
stop_logger
release_all
sync_hud ""
# 読み取れるパスを起動時に一度だけ位置パラメータへ保存し、空白を含む名前もそのまま渡す。
set --
for light in /sys/class/backlight/*/brightness /sys/devices/platform/*/backlight/*/brightness \
             /sys/class/leds/*backlight*/brightness; do
    [ -r "$light" ] && set -- "$@" "$light"
done
while true; do
    watch_once "$@"
    # 消灯中の待機は --stop の猶予より長い。待機中も TERM を受け取れるようにする。
    sleep "$interval" &
    sleep_pid=$!
    wait "$sleep_pid"
    sleep_pid=
done
