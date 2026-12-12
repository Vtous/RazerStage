#!/usr/bin/env bash
set -euo pipefail

pkill -x RazerStage 2>/dev/null || true
rm -f "$HOME/Library/LaunchAgents/com.local.razerstage.plist"
rm -rf "/Applications/RazerStage.app"

osascript <<'EOF'
do shell script "rm -rf '/Library/Audio/Plug-Ins/HAL/RazerStage.driver' && killall -9 coreaudiod" with administrator privileges
EOF

echo "RazerStage 已完全卸载。"
