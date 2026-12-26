#!/bin/bash
# ネイティブライブラリ、管理アプリ、フラッシュ用モジュールを作成する。
set -euo pipefail
ROOT=$(cd "$(dirname "$0")" && pwd)
VER=$(grep '^version=' "$ROOT/module/module.prop" | cut -d= -f2)
OUT="$ROOT/dist"
STAGE="$ROOT/build/stage"

# 署名設定がない場合は、前回の APK を誤って配布しないようビルド前に止める。
export KAMIFG_SIGNING_PROPERTIES="${KAMIFG_SIGNING_PROPERTIES:-$ROOT/.signing/signing.properties}"
if [[ "$KAMIFG_SIGNING_PROPERTIES" != /* ]]; then
    KAMIFG_SIGNING_PROPERTIES="$ROOT/$KAMIFG_SIGNING_PROPERTIES"
fi
if [[ ! -f "$KAMIFG_SIGNING_PROPERTIES" || ! -r "$KAMIFG_SIGNING_PROPERTIES" ]]; then
    echo "リリース署名設定を読み込めません。KAMIFG_SIGNING_PROPERTIES または .signing/signing.properties を確認してください。" >&2
    exit 1
fi

if [ "$(uname -s)" = Darwin ]; then
    export ANDROID_HOME="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Library/Android/sdk}}"
    # Gradle が対応していない新しいシステム JDK の場合も、インストール済みの 21 を利用する。
    if [ -z "${JAVA_HOME:-}" ] || "$JAVA_HOME/bin/java" -version 2>&1 | grep -Eq 'version "(2[7-9]|[3-9][0-9])'; then
        if jdk=$(/usr/libexec/java_home -F -v 21 2>/dev/null); then export JAVA_HOME="$jdk"; fi
    fi
fi

Q="$ROOT/third_party/qairt"
# 中断したダウンロードをヘッダだけで完了と判定しない。
required=(include/QNN/QnnInterface.h LICENSE.pdf lib/aarch64-android/libQnn{Htp,HtpPrepare,System}.so)
for v in 73 75 79 81; do
    required+=("lib/aarch64-android/libQnnHtpV${v}Stub.so" "lib/hexagon-v$v/unsigned/libQnnHtpV${v}Skel.so")
done
for file in "${required[@]}"; do
    [ -s "$Q/$file" ] || { python3 -I "$ROOT/tools/fetch-qairt.py"; break; }
done
python3 -I "$ROOT/build-native.py"
(
    cd "$ROOT/app"
    args=(-q assembleRelease -Pkotlin.compiler.execution.strategy=in-process)
    ./gradlew --offline "${args[@]}" || ./gradlew "${args[@]}"
)

rm -rf "$STAGE" && mkdir -p "$STAGE/zygisk" "$STAGE/qnn" "$STAGE/models" "$OUT"
cp -r "$ROOT/module/." "$STAGE/"
cp "$ROOT/build/libkamifg.so" "$STAGE/zygisk/arm64-v8a.so"
cp "$ROOT/app/app/build/outputs/apk/release/app-release.apk" "$STAGE/KamiFG.apk"
Q="$ROOT/third_party/qairt/lib"
cp "$Q"/aarch64-android/libQnnHtp.so "$Q"/aarch64-android/libQnnHtpPrepare.so "$Q"/aarch64-android/libQnnSystem.so \
   "$Q"/aarch64-android/libQnnHtpV7[359]Stub.so "$Q"/aarch64-android/libQnnHtpV81Stub.so "$STAGE/qnn/"
for v in 73 75 79 81; do cp "$Q/hexagon-v$v/unsigned/libQnnHtpV${v}Skel.so" "$STAGE/qnn/"; done
cp "$ROOT"/models/*.kfm "$STAGE/models/"
mkdir -p "$STAGE/licenses" && cp "$ROOT/third_party/qairt/LICENSE.pdf" "$STAGE/licenses/QAIRT-LICENSE.pdf"
cp "$ROOT/THIRD_PARTY.md" "$STAGE/licenses/"

ZIP="$OUT/KamiFG-$VER.zip"
rm -f "$ZIP"
(cd "$STAGE" && zip -qr -9 "$ZIP" . -x '*.tmp' '*.DS_Store' '*/._*')
cp "$STAGE/KamiFG.apk" "$OUT/KamiFG-$VER.apk"
ls -la "$ZIP" "$OUT/KamiFG-$VER.apk"
