#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
APP_DEST="/Applications/RazerStage.app"
PLIST_DEST="$HOME/Library/LaunchAgents/com.local.razerstage.plist"

pkill -x RazerStage 2>/dev/null || true
sleep 0.5
rm -rf "$APP_DEST"
cp -R "$DIR/RazerStage.app" "$APP_DEST"

mkdir -p "$HOME/Library/LaunchAgents"
cp "$DIR/com.local.razerstage.plist" "$PLIST_DEST"

open "$APP_DEST"
sleep 1
pgrep -fl RazerStage
