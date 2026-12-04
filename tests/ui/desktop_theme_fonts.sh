#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# [ui-k] Does the desktop (GNOME theme, its font, live theme changes) reach the fonts of the window? (issue 8)
#
#   tests/ui/desktop_theme_fonts.sh [octomx binary] [work-dir]
#
# Two demo runs on a private Xvnc display: one without any desktop and session bus, one as on a GNOME
# desktop with a private session bus (dbus-run-session, never the real session's) and a mock settings
# portal: interface font "Inter 10", text scaling 1.25, and font, colour scheme and theme changing every
# 0.7 s. The two pictures must be the same, pixel by pixel.
# Needs Xvnc, dbus-run-session, python3 with dbus and gi. By hand, not in ctest.
set -uo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
source "$ROOT/toolchain/env.sh"
EXE=$(realpath "${1:-$ROOT/build/linux/bin/octomx}")
W=$(realpath -m "${2:-$ROOT/build/desktop-theme-fonts}")
N=${DISPLAY_NUMBER:-79}
rm -rf "$W"; mkdir -p "$W"
export MX_PORT_MAPPING=0 MX_OVERLAY_DISCOVERY=0 LC_ALL=C.UTF-8
unset QT_QPA_PLATFORM
cat > "$W/portal.py" <<'PY'
import dbus, dbus.service, dbus.mainloop.glib
from gi.repository import GLib
dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
IF = 'org.freedesktop.portal.Settings'
def settings():
    return {'org.gnome.desktop.interface': dbus.Dictionary({'font-name': 'Inter 10', 'text-scaling-factor': 1.25,
                                                            'gtk-theme': 'Blue-Light'}, signature='sv'),
            'org.freedesktop.appearance': dbus.Dictionary({'color-scheme': dbus.UInt32(2)}, signature='sv')}
class Portal(dbus.service.Object):
    @dbus.service.method(IF, in_signature='as', out_signature='a{sa{sv}}')
    def ReadAll(self, namespaces):
        print('ReadAll', flush=True)
        return dbus.Dictionary(settings(), signature='sa{sv}')
    @dbus.service.method(IF, in_signature='ss', out_signature='v')
    def Read(self, namespace, key):
        return settings()[namespace][key]
    @dbus.service.signal(IF, signature='ssv')
    def SettingChanged(self, namespace, key, value):
        print('changed', key, value, flush=True)
name = dbus.service.BusName('org.freedesktop.portal.Desktop', dbus.SessionBus())
portal = Portal(dbus.SessionBus(), '/org/freedesktop/portal/desktop')
count = 0
def tick():
    global count
    count += 1
    portal.SettingChanged('org.gnome.desktop.interface', 'font-name', dbus.String('Inter %d' % (10 + count % 3), variant_level=1))
    portal.SettingChanged('org.freedesktop.appearance', 'color-scheme', dbus.UInt32(1 + count % 2, variant_level=1))
    portal.SettingChanged('org.gnome.desktop.interface', 'gtk-theme', dbus.String('Theme%d' % count, variant_level=1))
    return True
GLib.timeout_add(700, tick)
GLib.MainLoop().run()
PY
run() {   # <name> <wait ms>
    printf 'wait %s\nshot %s\n' "$2" "$W/$1.png" > "$W/$1.script"
    timeout 60 "$EXE" --profile "$W/$1" --demo-frozen --size 1148x660 --page networks --script "$W/$1.script" > "$W/$1.log" 2>&1
}
export -f run; export EXE W
"$ROOT/tools/xvnc-start.sh" "$N" > /dev/null || exit 2
export DISPLAY=:$N
DBUS_SESSION_BUS_ADDRESS=disabled: XDG_CURRENT_DESKTOP= run plain 400
XDG_CURRENT_DESKTOP=zorin:GNOME timeout 90 dbus-run-session -- bash -c '
    python3 "$W/portal.py" > "$W/portal.log" 2>&1 & P=$!
    sleep 1
    run gnome 5000
    kill $P'
"$ROOT/tools/xvnc-stop.sh" "$N" > /dev/null
grep -q ReadAll "$W/portal.log" || { echo "FAIL: the program did not ask the mock portal ($W/portal.log)"; exit 1; }
cmp "$W/plain.png" "$W/gnome.png" || { echo "FAIL: the desktop changed the window"; exit 1; }
echo "OK: the window is the same with $(grep -c changed "$W/portal.log") changes of the desktop's font and theme"
