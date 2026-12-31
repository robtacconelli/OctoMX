#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# tools/dev/run-update-path.sh <6.17 build dir> <6.18 build dir> [scenario numbers ...]
#
# [upd-618] The update path from 6.17 to 6.18 (tests/update/tst_update_path.cpp). Both build trees must have the target
# tst_update_path (the script builds it with ninja if it is missing or older than its source). For each scenario:
#   make     before each of the phases below, the 6.17 build runs makeNN at live/sNN below <6.18 build>/update-path:
#            the 6.17 engine to the scenario's point, a clean stop (phase make-<phase>). Each phase gets a profile made
#            for it where it is used, not a copy: a copy has other inodes, birth and change times, and the engine's
#            rules for files of an earlier session look at those (a delete of the last session takes only a file not
#            changed after it was asked for, 5 s allowed: a copy made later is "changed")
#   control  6.17 -> 6.17: the 6.17 build's checkNN
#   update   6.17 -> 6.18: the 6.18 build's checkNN
#   again    6.18 -> 6.18: the 6.18 build's checkNN that only checks what was restored and stops (phase "first618"),
#            then the 6.18 build's checkNN again on what that left
# and compares the warnings of each 6.18 run with those of the control (numbers, ids and paths left out). One line per
# scenario; the details are in update-path/results/<phase>/sNN.txt and update-path/logs/<phase>/sNN.log.
# Everything runs inside a network namespace of its own with only the loopback (nothing leaves the machine), with HOME
# and the XDG folders inside update-path/. Default scenarios: every one the 6.17 build knows.
set -u
if [ $# -lt 2 ]; then echo "usage: $0 <6.17 build dir> <6.18 build dir> [scenario numbers ...]" >&2; exit 2; fi
OLD=$(realpath "$1"); NEW=$(realpath "$2"); shift 2
if [ -z "${MX_UPD_NETNS:-}" ]; then
    export MX_UPD_NETNS=1
    exec unshare -rn sh -c 'ip link set lo up && ip link set lo multicast on && exec setpriv --bounding-set=-all --inh-caps=-all nice -n 10 "$0" "$@"' \
        "$(realpath "$0")" "$OLD" "$NEW" "$@"
fi
W=$NEW/update-path
mkdir -p "$W/made" "$W/live" "$W/home/Downloads" "$W/tmp" "$W/os-root"
for b in "$OLD" "$NEW"; do
    src=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$b/CMakeCache.txt")
    exe=$b/bin/tst_update_path
    if [ ! -x "$exe" ] || [ "$src/tests/update/tst_update_path.cpp" -nt "$exe" ]; then
        echo "building tst_update_path in $b" >&2
        blog=$W/build-$(basename "$src").log
        ( [ -f "$src/toolchain/env.sh" ] && . "$src/toolchain/env.sh"; ninja -C "$b" tst_update_path ) > "$blog" 2>&1 \
            || { echo "BUILD FAILED in $b: $blog" >&2; exit 3; }
    fi
done
OLDEXE=$OLD/bin/tst_update_path
NEWEXE=$NEW/bin/tst_update_path
if [ $# -eq 0 ]; then
    set -- $("$OLDEXE" -functions 2>/dev/null | sed -n 's/^make\([0-9][0-9]\)().*/\1/p')
fi

# [hashkeep-618] MX_TEST_NEW_FILE_MS=0 as every ctest has it (top CMakeLists.txt): a file the maker wrote a moment before
# is listed at once, not after 10 s of stillness (6.17 does not know the variable)
export QT_QPA_PLATFORM=offscreen MX_PORT_MAPPING=0 MX_LOOPBACK_ONLY=1 MX_GATE_PRESSURE=0 MX_TEST_NEW_FILE_MS=0 TMPDIR=$W/tmp HOME=$W/home \
    XDG_DOWNLOAD_DIR=$W/home/Downloads XDG_CONFIG_HOME=$W/home/.config XDG_DATA_HOME=$W/home/.local/share MX_OS_ROOT=$W/os-root \
    MX_UPD_DIR=$W QTEST_FUNCTION_TIMEOUT=900000

# run <exe> <phase> <progress 0|1> <function>
run() {
    mkdir -p "$W/qtest/$2"
    MX_UPD_PHASE=$2 MX_UPD_PROGRESS=$3 timeout 1200 "$1" "$4" -o "$W/qtest/$2/$4.txt,txt" > /dev/null 2>&1
    local rc=$?
    local n=${4: -2}
    if [ ! -s "$W/results/$2/s$n.txt" ]; then
        mkdir -p "$W/results/$2"
        echo "s$n $2 FAIL no result (exit $rc; $W/qtest/$2/$4.txt)" > "$W/results/$2/s$n.txt"
    fi
}
fresh() {   # fresh <NN> <phase>: a profile made by 6.17 for the phase, at live/sNN; the last one is kept as made/sNN
    rm -rf "$W/live/s$1"
    run "$OLDEXE" "make-$2" 1 "make$1"
    if [ "$(result "make-$2" "$1")" != "PASS" ] || [ ! -d "$W/live/s$1" ]; then
        cp "$W/results/make-$2/s$1.txt" "$W/results/$2/s$1.txt" 2>/dev/null || { mkdir -p "$W/results/$2"; echo "s$1 $2 FAIL make failed" > "$W/results/$2/s$1.txt"; }
        sed -i "s/^s$1 make-$2 [A-Z]* /s$1 $2 FAIL make failed: /" "$W/results/$2/s$1.txt"
        return 1
    fi
}
keep() { rm -rf "$W/made/s$1"; cp -a "$W/live/s$1" "$W/made/s$1"; }   # for a look afterwards only
warnings() {   # the warnings of a run, without numbers, ids, phases and the run's folders
    [ -f "$1" ] || return 0
    grep -E '^(warning|critical|fatal) ' "$1" | sed -E "s#$W##g; s/-(make-)?(make|control|update|first618|again)\b/-PHASE/g; s/[0-9a-f]{8,}/H/g; s/[0-9]+/N/g" | sort -u
}
result() { cut -d' ' -f3 "$W/results/$1/s$2.txt" 2>/dev/null || echo "none"; }

for n in "$@"; do
    n=$(printf '%02d' "$((10#$n))")
    rm -f "$W"/results/*/s$n.txt "$W"/results/*/s$n.newwarnings "$W"/logs/*/s$n.log
    rm -rf "$W/live/s$n"
    fresh "$n" control && run "$OLDEXE" control 1 "check$n"
    fresh "$n" update && run "$NEWEXE" update 1 "check$n"
    fresh "$n" first618 && { keep "$n"; run "$NEWEXE" first618 0 "check$n"; run "$NEWEXE" again 1 "check$n"; }
    rm -rf "$W/live/s$n"
    newwarn=""
    for p in update first618 again; do
        extra=$(comm -13 <(warnings "$W/logs/control/s$n.log") <(warnings "$W/logs/$p/s$n.log"))
        if [ -n "$extra" ]; then
            printf '%s\n' "$extra" > "$W/results/$p/s$n.newwarnings"
            newwarn="$newwarn $p:$(printf '%s\n' "$extra" | wc -l)"
        fi
    done
    what=$(cut -d' ' -f4- "$W/results/control/s$n.txt" 2>/dev/null | sed 's/ | .*//')
    line="s$n control=$(result control "$n") update=$(result update "$n") restart618=$(result first618 "$n")/$(result again "$n")"
    line="$line new-warnings=${newwarn:- none} | $what"
    for p in control update first618 again; do
        if [ "$(result "$p" "$n")" != "PASS" ]; then
            line="$line | $p: $(cut -d' ' -f4- "$W/results/$p/s$n.txt" 2>/dev/null | sed 's/^.*| FAILED: //; s/ | notes: .*//' | cut -c1-400)"
        fi
    done
    echo "$line"
done
