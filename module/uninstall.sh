#!/system/bin/sh
D=/data/adb/kamifg
# 監視が落ちていても、同じ復元手順で固定とゲーム別指定を解除する。
sh "${0%/*}/kamifg-watch.sh" --stop
legacy=/data/local/tmp/kamifg
if [ ! -L "$legacy" ] && [ -d "$legacy" ] && [ "$(stat -c %u "$legacy")" = 0 ]; then
    for dir in lib models; do
        [ ! -L "$legacy/$dir" ] || continue
        if [ "$legacy/$dir" -ef "$D/runtime/$dir" ]; then
            umount "$legacy/$dir" || exit 1
        fi
        case "$dir" in
            lib) rm -f "$legacy"/lib/libQnnHtp*.so "$legacy"/lib/libQnnSystem.so "$legacy"/lib/libcdsprpc.so ;;
            models) rm -f "$legacy"/models/kflow_v1.kfm "$legacy"/models/kdepth_v1.kfm ;;
        esac
        rmdir "$legacy/$dir" 2>/dev/null
    done
    rmdir "$legacy" 2>/dev/null
fi
# グローバル設定とゲーム別設定は再インストール用に残す。
rm -rf "$D/runtime" "$D/.runtime_old" "$D/.runtime_new"
pm uninstall io.kamifg.app >/dev/null 2>&1
