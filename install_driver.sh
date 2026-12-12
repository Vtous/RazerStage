#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
SRC="$DIR/RazerStage.driver"
STAGE="/tmp/RazerStage.driver"
DEST="/Library/Audio/Plug-Ins/HAL/RazerStage.driver"

# Stage in /tmp so the elevated installer doesn't hit macOS ~/Documents TCC restrictions
rm -rf "$STAGE"
cp -R "$SRC" "$STAGE"
xattr -cr "$STAGE"

osascript - "$STAGE" "$DEST" <<'EOF'
on run argv
    set srcPath to item 1 of argv
    set dstPath to item 2 of argv
    set cmd to "rm -rf " & quoted form of dstPath & " && cp -R " & quoted form of srcPath & " " & quoted form of dstPath & " && chown -R root:wheel " & quoted form of dstPath & " && chmod -R 755 " & quoted form of dstPath & " && killall -9 coreaudiod"
    do shell script cmd with administrator privileges
end run
EOF

rm -rf "$STAGE"
sleep 2
ls -ld "$DEST"
