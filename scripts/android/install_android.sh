#!/bin/sh
# Installs the local APK and (for development) pushes game data via adb into
# the public Documents/NUN Recomp folder. Normal users can select the ISO in
# the app (ADICIONAR ISO) instead.
#
#   scripts/android/install_android.sh [serial]
#
# Put SLES_556.05 (patched ELF) and jogo.iso in the project root, or pass
# PS2_ELF / PS2_ISO. patches.txt and memcard.ps2 are optional.
set -e

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
ADB=${ADB:-adb}
PKG=com.nun5.recomp
REMOTE="/sdcard/Documents/NUN Recomp"
APK=${PS2_APK:-$ROOT/android/app/build/outputs/apk/release/app-release.apk}
ELF=${PS2_ELF:-$ROOT/games/naruto/patched/SLES_556.05}
ISO=${PS2_ISO:-$ROOT/jogo.iso}
PATCHES=${PS2_PATCHES:-$ROOT/games/naruto/patches.txt}
MEMCARD=${PS2_MEMCARD:-$ROOT/games/naruto/memcard.ps2}

if [ -n "${1:-}" ]; then
    export ANDROID_SERIAL=$1
fi
if [ ! -f "$APK" ]; then
    echo "missing APK: $APK (run scripts/android/build_android.sh)" >&2
    exit 1
fi

"$ADB" install -r "$APK"
"$ADB" shell svc power stayon usb
"$ADB" shell "mkdir -p '$REMOTE'"

for pair in "$ELF:SLES_556.05" "$ISO:jogo.iso" "$PATCHES:patches.txt" "$MEMCARD:memcard.ps2"; do
    src=${pair%%:*}
    dst=${pair#*:}
    if [ -f "$src" ]; then
        echo "push $(basename "$src") -> $REMOTE/$dst"
        "$ADB" push "$src" "$REMOTE/$dst"
    fi
done
"$ADB" shell "printf 'id=SLES-55605\ntitle=Naruto Shippuden: Ultimate Ninja 5\niso=jogo.iso\nelf=SLES_556.05\n' > '$REMOTE/recompiled.txt'"

"$ADB" shell am force-stop "$PKG"
"$ADB" shell am start -n "$PKG/com.nun5.recomp.LauncherActivity"
echo "started; select JOGAR in the launcher; logs: $ADB logcat -s SDL:V"
