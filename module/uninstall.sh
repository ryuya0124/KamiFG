#!/system/bin/sh
MODDIR=${0%/*}
. "$MODDIR/runtime.sh" || exit 1
# 監視が落ちていても、同じ復元手順で固定とゲーム別指定を解除する。
sh "$MODDIR/kamifg-watch.sh" --stop
# グローバル設定とゲーム別設定は再インストール用に残す。
remove_runtime || exit 1
pm uninstall io.kamifg.app >/dev/null 2>&1
