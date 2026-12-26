#!/system/bin/sh
MODDIR=${0%/*}
D=/data/adb/kamifg
DST=$D/runtime
LEGACY=/data/local/tmp/kamifg
mkdir -p "$D/apps" "$D/log"
chmod 0711 "$D"
chmod 0700 "$D/apps" "$D/log"

# 端末メーカーではなく SoC の情報を使う。不明な端末では従来の世代選択を維持する。
is_non_qcom_soc() {
    case "$(getprop ro.soc.manufacturer | tr A-Z a-z)" in
        mediatek*|mtk|samsung*|google*|hisilicon*|unisoc*|spreadtrum*|rockchip*|amlogic*) return 0 ;;
    esac
    for name in "$soc_model" "$board"; do
        case "$(printf '%s' "$name" | tr A-Z a-z)" in
            mt[0-9]*|exynos*|s5e*|gs[0-9]*|tensor*|kirin*) return 0 ;;
        esac
    done
    return 1
}

# HTP で使うノードの不足権限だけを追加する。
ensure_other() {  # 引数はノードと必要な権限
  [ -e "$1" ] || return
  m=$(stat -c %a "$1" 2>/dev/null) || return
  o=$(( ${m#${m%?}} ))
  case "$2" in
    rw) [ $((o & 6)) -eq 6 ] || chmod o+rw "$1" ;;
    r)  [ $((o & 4)) -eq 4 ] || chmod o+r "$1" ;;
  esac
}

# SoC 名を優先し、空欄や未知の表記の場合はボード名から判定する。
htp_generation() {
    case "$soc_model" in
        *SM8850*) echo 81 ;; *SM8750*) echo 79 ;; *SM8650*) echo 75 ;; *SM8550*) echo 73 ;;
        *) case "$board" in
            canoe) echo 81 ;; sun) echo 79 ;; pineapple) echo 75 ;; kalama) echo 73 ;;
            *) echo "73 75 79 81" ;;
        esac ;;
    esac
}

# 互換パスのうち、展開先と同じ実体を参照しているマウントだけを解除する。
unmount_runtime() {
    for dir in lib models; do
        if [ ! -L "$LEGACY" ] && [ ! -L "$LEGACY/$dir" ] && [ "$LEGACY/$dir" -ef "$DST/$dir" ]; then
            umount "$LEGACY/$dir" || return 1
        fi
    done
}

# 旧パスにはセルフテスト設定などもあるため、所有者と実体を確認して対象だけを消す。
clean_legacy_dir() (
    [ ! -L "$1" ] && cd -P "$1" || exit 1
    [ "$PWD" = "$LEGACY/$1" ] && [ "$(stat -c %u .)" = 0 ] || exit 1
    case "$1" in
        lib) rm -f libQnn*.so libcdsprpc.so ;;
        models) rm -f kflow_v1.kfm kdepth_v1.kfm ;;
    esac
)

remove_runtime() (
    unmount_runtime || exit 1
    # 他のマウントをたどって削除しない。読み取りエラー時も削除を見送る。
    for path in "$DST" "$D/.runtime_old" "$D/.runtime_new"; do
        [ -e "$path" ] || continue
        grep -Fq -e " $path " -e " $path/" /proc/self/mounts
        [ "$?" = 1 ] || exit 1
    done
    rm -rf "$DST" "$D/.runtime_old" "$D/.runtime_new" || exit 1
    [ -d "$LEGACY" ] && [ ! -L "$LEGACY" ] || exit 0
    cd -P "$LEGACY" || exit 1
    [ "$PWD" = "$LEGACY" ] && [ "$(stat -c %u .)" = 0 ] || exit 1
    for dir in lib models; do
        [ -d "$dir" ] && [ ! -L "$dir" ] || continue
        grep -Fq -e " $LEGACY " -e " $LEGACY/$dir " -e " $LEGACY/$dir/" /proc/self/mounts
        [ "$?" = 1 ] || exit 1
        clean_legacy_dir "$dir" || exit 1
    done
)

install_runtime() {
    generations=$(htp_generation)
    set -- "$MODDIR"/qnn/libQnnHtp.so "$MODDIR"/qnn/libQnnHtpPrepare.so "$MODDIR"/qnn/libQnnSystem.so
    for v in $generations; do
        set -- "$@" "$MODDIR/qnn/libQnnHtpV${v}Stub.so" "$MODDIR/qnn/libQnnHtpV${v}Skel.so"
    done
    for rpc in /vendor/lib64/libcdsprpc.so /odm/lib64/libcdsprpc.so; do
        [ ! -f "$rpc" ] || { set -- "$@" "$rpc"; break; }
    done
    set -- "$@" "$MODDIR"/models/*.kfm
    version="$(sed -n 's/^version=//p' "$MODDIR/module.prop"):$generations"
    # バージョンとコピー元の更新時刻、展開先のサイズを照合する。
    sources=$(stat -Lc '%n:%s:%Y' "$@") || return 1
    marker="$version
$sources"
    if [ -f "$DST/.runtime_ver" ] && [ "$(cat "$DST/.runtime_ver")" = "$marker" ]; then
        complete=1
        for file in "$@"; do
            case "$file" in *.so) dir=lib ;; *) dir=models ;; esac
            if [ ! -s "$DST/$dir/${file##*/}" ] ||
               [ "$(stat -Lc %s "$file")" != "$(stat -c %s "$DST/$dir/${file##*/}")" ]; then
                complete=0
                break
            fi
        done
        [ "$complete" = 1 ] && return 0
    fi

    # 途中失敗で稼働中のライブラリを破壊しないよう、全ファイルが揃ってから切り替える。
    stage=$D/.runtime_new
    rm -rf "$stage"
    mkdir -p "$stage/lib" "$stage/models" || return 1
    for file in "$@"; do
        case "$file" in *.so) dir=lib ;; *) dir=models ;; esac
        cp "$file" "$stage/$dir/" || return 1
    done
    printf '%s\n' "$marker" > "$stage/.runtime_ver" || return 1
    chown -R 0:0 "$stage" &&
        chmod 0755 "$stage" "$stage/lib" "$stage/models" &&
        chmod 0644 "$stage"/lib/* "$stage"/models/* "$stage/.runtime_ver" &&
        chcon -R u:object_r:apk_data_file:s0 "$stage" || return 1
    # 同じブート中に入れ替える場合、古い内容が互換パスに残らないよう先に解除する。
    unmount_runtime || return 1
    rm -rf "$D/.runtime_old"
    [ ! -e "$DST" ] || mv "$DST" "$D/.runtime_old" || return 1
    if ! mv "$stage" "$DST"; then
        mv "$D/.runtime_old" "$DST"
        return 1
    fi
    rm -rf "$D/.runtime_old"
}

# /data/adb 自体の権限は変更しない。親を通過できないアプリ用に旧パスへ読み取り専用で公開する。
expose_runtime() (
    [ ! -L "$LEGACY" ] && mkdir -p "$LEGACY" && cd -P "$LEGACY" || exit 1
    [ "$PWD" = "$LEGACY" ] && [ "$(stat -c %u .)" = 0 ] || exit 1
    chmod 0755 . || exit 1
    # 旧パス直下のセルフテスト設定は隠さず、ライブラリとモデルだけを共有する。
    for dir in lib models; do
        [ ! -L "$dir" ] && mkdir -p "$dir" && [ "$(stat -c %u "$dir")" = 0 ] || exit 1
        [ "$dir" -ef "$DST/$dir" ] && continue
        grep -q " $LEGACY/$dir " /proc/self/mounts && exit 1
        clean_legacy_dir "$dir" || exit 1
        mount -o bind "$DST/$dir" "$dir" || exit 1
        mount -o remount,bind,ro "$DST/$dir" "$dir" || { umount "$dir"; exit 1; }
    done
)

soc_model=$(getprop ro.soc.model)
board=$(getprop ro.board.platform)
if is_non_qcom_soc; then
    remove_runtime || log -t kamifg "Runtime cleanup failed"
else
    i=0
    while [ "$i" -lt 30 ] && [ ! -e /dev/fastrpc-cdsp ]; do i=$((i + 1)); sleep 1; done
    ensure_other /dev/fastrpc-cdsp rw
    ensure_other "/dev/dma_heap/qcom,system" r
    ensure_other /dev/dma_heap/system r
    if install_runtime; then
        expose_runtime || log -t kamifg "Failed to expose runtime at legacy path"
    else
        log -t kamifg "Runtime install failed"
    fi
fi

# 既存の監視を終了し、復元が終わった後に独立したセッションで起動する。
chmod 0755 "$MODDIR/kamifg-watch.sh"
sh "$MODDIR/kamifg-watch.sh" --stop
setsid sh "$MODDIR/kamifg-watch.sh" </dev/null >/dev/null 2>&1 &

# 管理アプリの更新
(
  while [ "$(getprop sys.boot_completed)" != "1" ]; do sleep 3; done
  APK="$MODDIR/KamiFG.apk"
  APK_VC=35
  if [ -f "$APK" ]; then
    VC=$(dumpsys package io.kamifg.app 2>/dev/null | grep -m1 'versionCode=' | sed 's/.*versionCode=\([0-9]*\).*/\1/')
    if [ -z "$VC" ] || [ "$VC" -lt "$APK_VC" ] 2>/dev/null; then
      # 上流版と署名が異なる場合も既存の管理アプリやデータを勝手に削除しない。
      pm install -r "$APK" >/dev/null 2>&1 || log -t kamifg "Manager update failed. Check APK signature."
    fi
  fi
  appops set io.kamifg.app SYSTEM_ALERT_WINDOW allow 2>/dev/null
) &
