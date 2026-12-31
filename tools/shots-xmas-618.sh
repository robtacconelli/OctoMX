#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# [xmas-618] The festive program icon (a Santa hat from 8 December to 6 January), its pictures: the
# program's own export at every size (octomx --export-icons, and tst_logo with MX_LOGO_SHOTS for the
# sizes the export leaves out) on one contact sheet next to the plain logo (xmas-sheet.png: 1:1 on
# black, Windows grey, white and a dark task bar; 16 ... 32 px enlarged 8x with nearest neighbour; the
# icon as it sits in a title bar, a task bar and a tray, drawn by this script), and screenshots of the
# demo program (offscreen: main window, About box at 100 % and 200 %), with the main window once more
# inside a drawn title bar and task bar (xmas-window.png: the window system's parts, which an
# offscreen screenshot does not have).
#
#   tools/shots-xmas-618.sh [<out-dir> [<build-dir>]]     (default build/shots/xmas-618, build/linux)
#
# The day comes from MX_LOGO_DATE, which only a build with MX_TEST_HOOKS reads (never a release build).
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source "$ROOT/toolchain/env.sh"
OUT=$(realpath -m "${1:-$ROOT/build/shots/xmas-618}")
BUILD=$(realpath -m "${2:-$ROOT/build/linux}")
EXE=$BUILD/bin/octomx
WORK=${WORK:-$BUILD/shots-xmas-work}
DAY=2026-12-24
rm -rf "$WORK"
mkdir -p "$WORK" "$OUT"
export LC_ALL=C.UTF-8

# every size of the icon: the program's own export on a day of the season and on a day in July
QT_QPA_PLATFORM=offscreen MX_LOGO_DATE=$DAY "$EXE" --profile "$WORK/prof-export" \
    --export-icons "$WORK/export-festive" > "$WORK/export-festive.log" 2>&1
QT_QPA_PLATFORM=offscreen MX_LOGO_DATE=2026-07-01 "$EXE" --profile "$WORK/prof-export" \
    --export-icons "$WORK/export-plain" > "$WORK/export-plain.log" 2>&1
# without the hook the export is the plain logo on every day (the files in src/app/res and docs)
QT_QPA_PLATFORM=offscreen "$EXE" --profile "$WORK/prof-export" --export-icons "$WORK/export-today" > "$WORK/export-today.log" 2>&1
cmp -s "$WORK/export-today/octomx-256.png" "$WORK/export-plain/octomx-256.png" \
    || { echo "FAILED: --export-icons without the hook is not the plain logo"; exit 1; }
# the sizes the export leaves out (22, 28 ...): the same drawing through the test
QT_QPA_PLATFORM=offscreen MX_LOGO_SHOTS="$WORK/sizes" "$BUILD/bin/tst_logo" festiveEverySize -o "$WORK/tst_logo.txt,txt" > /dev/null 2>&1 \
    || { echo "tst_logo failed:"; tail -5 "$WORK/tst_logo.txt"; exit 1; }
for v in festive plain; do
    for s in 16 20 24 32 40 48 64 128 256 512; do   # the export and the test draw the same picture
        cmp -s "$WORK/export-$v/octomx-$s.png" "$WORK/sizes/logo-$v-$s.png" || { echo "FAILED: export and test differ, $v $s px"; exit 1; }
    done
done

shot() {   # shot <name> <scale %> <script lines...>
    local name=$1 scale=$2; shift 2
    local prof=$WORK/prof-$name script=$WORK/$name.script
    mkdir -p "$prof"
    printf '%s\n' "$@" "shot $OUT/$name.png" "quit" > "$script"
    local dpi=$(( 96 * scale / 100 ))
    cat > "$WORK/screen-$name.json" <<JSON
{ "synchronousWindowSystemEvents": false, "windowFrameMargins": false,
  "screens": [ { "name": "shot", "x": 0, "y": 0, "width": 2560, "height": 1600,
                 "logicalDpi": $dpi, "logicalBaseDpi": 96, "dpr": 1 } ] }
JSON
    if QT_QPA_PLATFORM="offscreen:configfile=$WORK/screen-$name.json" MX_LOGO_DATE=$DAY timeout 90 "$EXE" \
            --profile "$prof" --demo-frozen --no-wizard --size "$(( 800 * scale / 100 ))x$(( 560 * scale / 100 ))" --script "$script" \
            > "$WORK/$name.log" 2>&1; then
        echo "ok: $name"
    else
        echo "FAILED: $name (see $WORK/$name.log)"
    fi
}
shot "xmas-main-100" 100 "page networks" "wait 300"
for scale in 100 200; do
    shot "xmas-about-$scale" $scale "page networks" "help-menu" "wait 100" "menu-pick About OctoMX..." "wait 400"
done

PY=$OCTOMX_VENV/bin/python3   # Pillow
[ -x "$PY" ] || PY=python3
"$PY" -I - "$OUT" "$WORK" <<'PY'
import os, sys
from PIL import Image, ImageDraw
out, work = sys.argv[1], sys.argv[2]
def logo(v, s):
    return Image.open(f'{work}/sizes/logo-{v}-{s}.png').convert('RGBA')
SIZES = [512, 256, 128, 64, 48, 40, 32, 28, 24, 22, 20, 16]
BGS = [('black', (0, 0, 0)), ('Windows grey #D4D0C8', (0xD4, 0xD0, 0xC8)), ('white', (255, 255, 255)),
       ('dark task bar #1F2430', (0x1F, 0x24, 0x30))]
pad, label = 12, 16
ink = lambda bg: (255, 255, 255) if sum(bg) < 400 else (0, 0, 0)

def bars(W):
    # the icon where a system shows it, drawn by this script (not a screenshot): title bars, a task bar, a tray
    h = 2 * pad + label + 40
    im = Image.new('RGB', (W, h), (0x80, 0x80, 0x80))
    d = ImageDraw.Draw(im)
    d.text((pad, 4), 'as a system shows it (drawn by the script, not a screenshot): light and dark title bar 16 px, '
                     'classic title bar, task bar 24 px and 32 px, tray 16 px and 24 px; festive, then plain', fill=(255, 255, 255))
    x, y = pad, label + pad
    for bg, fg, s, text in (((255, 255, 255), (0, 0, 0), 16, 'OctoMX'), ((0x20, 0x20, 0x20), (255, 255, 255), 16, 'OctoMX'),
                            ((0x0A, 0x24, 0x6A), (255, 255, 255), 16, 'OctoMX'), ((0x1F, 0x24, 0x30), None, 24, ''),
                            ((0x1F, 0x24, 0x30), None, 32, ''), ((0xEC, 0xE9, 0xD8), None, 32, ''),
                            ((0x1F, 0x24, 0x30), None, 16, ''), ((0xF3, 0xF3, 0xF3), None, 16, ''), ((0x1F, 0x24, 0x30), None, 24, '')):
        for which in ('festive', 'plain'):
            w = 150 if text else s + 24
            d.rectangle([x, y, x + w - 1, y + 39], fill=bg)
            a = logo(which, s)
            im.paste(a, (x + (8 if text else 12), y + (40 - s) // 2), a)
            if text:
                d.text((x + 8 + s + 6, y + 14), text, fill=fg)
            x += w + 4
        x += pad
    return im

v = 'festive'
W = pad + 512 + pad + 512 + pad + sum(s + pad for s in SIZES[1:]) + pad
blocks = []
head = Image.new('RGB', (W, 30), (0x40, 0x40, 0x40))
ImageDraw.Draw(head).text((pad, 9), 'OctoMX festive icon (8 December to 6 January). Each block: the festive icon, the plain logo of today next to it or under it.', fill=(255, 255, 255))
blocks.append(head)
for name, bg in BGS:   # 1:1
    h = 512 + 2 * pad + label
    im = Image.new('RGB', (W, h), bg)
    d = ImageDraw.Draw(im)
    d.text((pad, 4), f'1:1 on {name}: 512 px festive and plain; then ' + ', '.join(map(str, SIZES[1:])) + ' px, festive (upper row) and plain (lower row)', fill=ink(bg))
    y0 = label + pad
    im.paste(logo(v, 512), (pad, y0), logo(v, 512))
    im.paste(logo('plain', 512), (pad + 512 + pad, y0), logo('plain', 512))
    x = pad + 512 + pad + 512 + pad
    for s in SIZES[1:]:
        a, b = logo(v, s), logo('plain', s)
        im.paste(a, (x, y0 + 256 - s), a)
        im.paste(b, (x, y0 + 512 - s), b)
        x += s + pad
    blocks.append(im)
z = 8
for name, bg, which in (('Windows grey', (0xD4, 0xD0, 0xC8), v), ('white', (255, 255, 255), v), ('dark task bar', (0x1F, 0x24, 0x30), v),
                        ('Windows grey, the plain logo', (0xD4, 0xD0, 0xC8), 'plain')):
    small = [16, 20, 22, 24, 28, 32]
    h = 32 * z + 2 * pad + label
    im = Image.new('RGB', (W, h), bg)
    d = ImageDraw.Draw(im)
    d.text((pad, 4), f'8x, nearest neighbour, on {name}: ' + ', '.join(map(str, small)) + ' px', fill=ink(bg))
    x = pad
    for s in small:
        a = logo(which, s).resize((s * z, s * z), Image.NEAREST)
        im.paste(a, (x, label + pad), a)
        x += s * z + pad
    blocks.append(im)
blocks.append(bars(W))
sheet = Image.new('RGB', (W, sum(b.height for b in blocks)), (0x80, 0x80, 0x80))
y = 0
for b in blocks:
    sheet.paste(b, (0, y))
    y += b.height
sheet.save(f'{out}/xmas-sheet.png')
print(f'{out}/xmas-sheet.png: {sheet.width}x{sheet.height}')

# the main window as a desktop shows it: the offscreen screenshot has no title bar (that is the window
# system's), so a light title bar, a dark task bar with the window's button and a tray are drawn round it
main = Image.open(f'{out}/xmas-main-100.png').convert('RGB')
W, bar, task = main.width + 2, 31, 40
im = Image.new('RGB', (W, bar + main.height + 1 + task + label + 6), (0x60, 0x60, 0x60))
d = ImageDraw.Draw(im)
d.rectangle([0, 0, W - 1, bar - 1], fill=(255, 255, 255))
a = logo(v, 16)
im.paste(a, (9, 8), a)
d.text((32, 10), 'OctoMX', fill=(0, 0, 0))
for i, sign in enumerate(('x', 'o', '_')):
    d.text((W - 24 - 46 * i, 10), sign, fill=(0, 0, 0))
im.paste(main, (1, bar))
y = bar + main.height + 1
d.rectangle([0, y, W - 1, y + task - 1], fill=(0x1F, 0x24, 0x30))
d.rectangle([8, y + 2, 8 + 44, y + task - 3], fill=(0x3A, 0x41, 0x52))
d.rectangle([8 + 12, y + task - 4, 8 + 32, y + task - 3], fill=(0x76, 0xB9, 0xED))
a = logo(v, 24)
im.paste(a, (8 + 10, y + 8), a)
a = logo(v, 16)
im.paste(a, (W - 120, y + 12), a)
d.text((W - 90, y + 14), '21:07  24.12.', fill=(255, 255, 255))
d.text((6, y + task + 4), 'the title bar (16 px), the task bar button (24 px) and the tray (16 px) are drawn by the script', fill=(255, 255, 255))
im.save(f'{out}/xmas-window.png')
print(f'{out}/xmas-window.png: {im.width}x{im.height}')
PY
[ -n "${KEEP_WORK:-}" ] || rm -rf "$WORK"
