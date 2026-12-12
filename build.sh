#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
export TMPDIR=/tmp
export CLANG_MODULE_CACHE_PATH=/tmp/viperbar-modcache
mkdir -p "$CLANG_MODULE_CACHE_PATH"

# 1. Build CoreAudio HAL Driver (RazerStage.driver)
DRV="$DIR/RazerStage.driver"
rm -rf "$DRV"
mkdir -p "$DRV/Contents/MacOS"
cp "$DIR/driver/Info.plist" "$DRV/Contents/Info.plist"
clang -Wall -Wextra -O2 -bundle \
    -framework CoreFoundation \
    -framework CoreAudio \
    "$DIR/driver/RazerStageDriver.c" \
    -o "$DRV/Contents/MacOS/RazerStage"
xattr -cr "$DRV"
codesign --force --sign - "$DRV"

# 2. Build Menu Bar App (RazerStage.app)
APP="$DIR/RazerStage.app"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
clang -Wall -Wextra -O2 -c "$DIR/app/audio_router.c" -o "$DIR/audio_router.o"
swiftc -O \
    -module-cache-path "$CLANG_MODULE_CACHE_PATH" \
    -import-objc-header "$DIR/app/audio_router.h" \
    "$DIR/app/main.swift" \
    "$DIR/audio_router.o" \
    -framework Cocoa \
    -framework CoreAudio \
    -framework AudioToolbox \
    -framework CoreFoundation \
    -o "$APP/Contents/MacOS/RazerStage"
rm -f "$DIR/audio_router.o"

cp "$DIR/app/Info.plist" "$APP/Contents/Info.plist"
swift -module-cache-path "$CLANG_MODULE_CACHE_PATH" "$DIR/app/make_icon.swift" "$APP/Contents/Resources/AppIcon.icns"
xattr -cr "$APP"
codesign --force --deep --sign - "$APP"

echo "Built driver: $DRV"
echo "Built app:    $APP"
