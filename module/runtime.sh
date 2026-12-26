#!/system/bin/sh
# サービスとアンインストールで同じ配置先と削除条件を使う。
D=/data/adb/kamifg
DST=$D/runtime
LEGACY=/data/local/tmp/kamifg

# マウント一覧が読めない場合も、他のマウントをたどって変更しない。
no_mounts_under() {
    grep -Fq -e " $1 " -e " $1/" /proc/self/mounts
    [ "$?" = 1 ]
}

enter_legacy() {
    [ ! -L "$LEGACY" ] && cd -P "$LEGACY" &&
        [ "$PWD" = "$LEGACY" ] && [ "$(stat -c %u .)" = 0 ]
}

# 旧版が展開先からバインドしたディレクトリだけを解除する。
unmount_runtime() (
    [ -d "$LEGACY" ] && [ ! -L "$LEGACY" ] || exit 0
    enter_legacy || exit 1
    for dir in lib models; do
        if [ ! -L "$dir" ] && [ "$dir" -ef "$DST/$dir" ]; then
            umount "$LEGACY/$dir" || exit 1
        fi
    done
    no_mounts_under "$LEGACY"
)

# 同梱ファイルのうち、現在の実体と共有していないものだけを消す。
clean_legacy_dir() (
    dir=$1
    [ ! -L "$dir" ] && cd -P "$dir" || exit 1
    [ "$PWD" = "$LEGACY/$dir" ] && [ "$(stat -c %u .)" = 0 ] || exit 1
    case "$dir" in
        lib) set -- libQnn*.so libcdsprpc.so ;;
        models) set -- kflow_v1.kfm kdepth_v1.kfm ;;
        *) exit 1 ;;
    esac
    for file in "$@"; do
        [ -L "$file" ] || [ -e "$file" ] || continue
        [ ! -L "$file" ] && [ "$file" -ef "$DST/$dir/$file" ] && continue
        rm -f "$file" || exit 1
    done
)

remove_runtime() (
    unmount_runtime || exit 1
    for path in "$DST" "$D/.runtime_old" "$D/.runtime_new"; do
        [ -e "$path" ] || continue
        no_mounts_under "$path" || exit 1
    done
    rm -rf "$DST" "$D/.runtime_old" "$D/.runtime_new" || exit 1
    [ -d "$LEGACY" ] && [ ! -L "$LEGACY" ] || exit 0
    enter_legacy || exit 1
    for dir in lib models; do
        [ -d "$dir" ] && [ ! -L "$dir" ] || continue
        clean_legacy_dir "$dir" || exit 1
        rmdir "$dir" 2>/dev/null || :
    done
    # セルフテスト設定などが残っている場合はディレクトリごと保持する。
    rmdir "$LEGACY" 2>/dev/null || :
)
