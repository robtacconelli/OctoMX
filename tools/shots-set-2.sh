#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# tools/shots-set-2.sh: screenshots of the search field of the Settings window [set-2] (demo core).
#
#   tools/shots-set-2.sh <out-dir> [build-dir]      (build-dir default: build/linux)
#
# Linux offscreen, 100 to 200 %, dark and light. Nothing outside <out-dir> is written.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
OUT=$(realpath -m "${1:?usage: tools/shots-set-2.sh <out-dir> [build-dir]}")
BUILD=${2:-$ROOT/build/linux}
EXE="$BUILD/bin/octomx"
mkdir -p "$OUT"
WORK=$OUT/.work
rm -rf "$WORK"; mkdir -p "$WORK"
export LC_ALL=C.UTF-8
export MX_DIGIT_GROUPING=space
export MX_SOUND_OFF=1
export MX_OS_ROOT=$WORK/os-root
unset MX_TRASH

# shot <name> <scale%> <theme dark|light> <script lines...>
shot() {
    local name=$1 scale=$2 theme=$3; shift 3
    local prof=$WORK/prof-$name
    mkdir -p "$prof"
    echo "{\"ui/settingsMigrated\":1,\"ui/chatWarningDisabled\":true,\"ui/colorTheme\":\"$theme\"}" > "$prof/settings.json"
    local dpi=$(( 96 * scale / 100 ))
    local size=1024x689
    [ "$scale" = 200 ] && size=2048x1378
    cat > "$WORK/screen-$name.json" <<EOF
{ "synchronousWindowSystemEvents": false, "windowFrameMargins": false,
  "screens": [ { "name": "shot", "x": 0, "y": 0, "width": 3840, "height": 2400,
                 "logicalDpi": $dpi, "logicalBaseDpi": 96, "dpr": 1 } ] }
EOF
    local script=$WORK/$name.script
    : > "$script"
    for l in "$@"; do echo "$l" >> "$script"; done
    { echo "shot $OUT/$name.png"; echo "close-menus"; echo "close-dialogs"; echo "wait 100"; echo "quit"; } >> "$script"
    if ! QT_QPA_PLATFORM="offscreen:configfile=$WORK/screen-$name.json" MX_UI_SCALE=$scale \
            timeout 120 "$EXE" --profile "$prof" --demo-frozen --size "$size" --script "$script" > "$WORK/$name.log" 2>&1; then
        echo "FAILED: $name (see $WORK/$name.log)"; tail -3 "$WORK/$name.log"
    else
        echo "ok: $name.png"
    fi
}

for scale in 100 125 150 200; do
    shot "empty-$scale" $scale dark "settings misc"
    shot "outgoing-$scale" $scale dark "settings connection/outgoing" "settext settingsFind proxy" "key settingsFind Return"
done
shot speed-limit 100 light "settings throttle" "settext settingsFind speed limit" "key settingsFind Return" "key settingsFind Return"
shot dark 100 dark "settings appearance" "settext settingsFind dark"
shot port 100 dark "settings connection/incoming" "settext settingsFind port"
shot advanced 100 dark "settings advanced" "settext settingsFind splitters" "key settingsFind Return"
shot not-on-page 100 dark "settings misc" "settext settingsFind seed"
shot nothing 100 dark "settings misc" "settext settingsFind zebra"
# the windows alone are the pictures, not the main window behind them
find "$OUT" -maxdepth 1 -name '*.png' ! -name '*.settingsDialog.png' -delete
