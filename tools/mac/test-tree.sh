#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# tools/mac/test-tree.sh: the test build tree as one file, so that the test jobs of the macOS workflow run
# the tests without compiling.
#
#   tools/mac/test-tree.sh pack <build-dir> <out-dir> [arch]     (on the build job's Mac)
#   tools/mac/test-tree.sh unpack <file-or-dir> <build-dir>      (on a test job's Mac, same kind)
#
# pack keeps what ctest and the test programs use: every CTestTestfile.cmake, the folders made at configure
# time (tmp, test-home, overlay-test-tmp ...), bin/ with the test programs, the helpers (crash_child,
# soulseek_server, mxcli, octomx.app with octomx-i2p ...) and every other small file of the tree. It leaves out
# what only the compiler and the linker need: CMakeFiles/ (the object files, which hold the debug
# information: a Mac program built with -g has none of its own, only a map to the object files), *_autogen/,
# static libraries, ninja's state. The programs are universal; a test job runs only its own kind of Mac,
# so each program keeps only the slice of [arch] (lipo -thin: the bytes of the slice are not changed, its
# signature stays valid). MX_TEST_TREE_THIN=0 keeps both slices. The symbol tables stay: a crash report of
# a test program shows the function names (macOS reads them from the program); file and line need the
# object files, so a crash that needs them is repeated with .github/workflows/macos-stress.yml, which keeps
# its build tree. Written for the bash 3.2 of macOS.
#
# Result: <out-dir>/tests-<arch>.tar.zst (zstd with a long window: the ~160 programs share most of their
# code) or tests-<arch>.tar.gz when there is no zstd. The tree must be unpacked at the same absolute path
# (CTestTestfile.cmake and the test environments hold it): unpack checks that. Sizes and times are printed
# and, in GitHub Actions, written to the job summary.
set -euo pipefail
usage() { echo "usage: $0 pack <build-dir> <out-dir> [arch] | unpack <file-or-dir> <build-dir>" >&2; exit 2; }
[ $# -ge 3 ] || usage
MODE=$1
now() { perl -MTime::HiRes=time -e 'printf "%.1f", time'; }
since() { perl -e 'printf "%.1f", $ARGV[1] - $ARGV[0]' "$1" "$(now)"; }
kb() { du -sk "$1" 2>/dev/null | awk '{print $1}'; }
mb() { awk -v k="$1" 'BEGIN {printf "%.0f MB", k / 1024}'; }
summary() { [ -n "${GITHUB_STEP_SUMMARY:-}" ] && echo "$*" >> "$GITHUB_STEP_SUMMARY"; echo "$*"; }

case "$MODE" in
pack)
    B=$(cd "$2" && pwd); mkdir -p "$3"; OUT=$(cd "$3" && pwd); ARCH=${4:-$(uname -m)}
    S=$B.pack
    rm -rf "$S"; mkdir -p "$S"
    T0=$(now)
    echo "disk before: $(df -h "$B" | tail -n 1)"
    # the folders (empty ones too) and the files, without the compiler's and linker's work files
    ( cd "$B" && find . \( -name CMakeFiles -o -name '*_autogen' -o -name Testing \) -prune -o -type d -print ) > "$S.dirs"
    ( cd "$B" && find . \( -name CMakeFiles -o -name '*_autogen' -o -name Testing \) -prune -o \( -type f -o -type l \) \
        ! -name '*.o' ! -name '*.a' ! -name '.ninja_deps' ! -name '.ninja_log' -print ) > "$S.files"
    while IFS= read -r d; do mkdir -p "$S/$d"; done < "$S.dirs"
    NMACHO=0; NTHIN=0; NRESIGN=0; FULLK=0
    while IFS= read -r f; do
        src=$B/${f#./}; dst=$S/${f#./}
        if [ ! -L "$src" ] && [ -x "$src" ] && archs=$(lipo -archs "$src" 2>/dev/null) && [ -n "$archs" ]; then
            NMACHO=$((NMACHO + 1))
            FULLK=$((FULLK + $(kb "$src")))
            case " $archs " in
            *" $ARCH "*)
                if [ "${MX_TEST_TREE_THIN:-1}" = 1 ] && [ "$archs" != "$ARCH" ]; then
                    lipo "$src" -thin "$ARCH" -output "$dst"
                    chmod "$(stat -f %Lp "$src")" "$dst"
                    NTHIN=$((NTHIN + 1))
                    # a program on Apple Silicon must carry a valid signature (the linker signs the arm64 slice and lipo
                    # keeps it; in run 48810514660 one program of 164 needed a new signature). On Intel the
                    # linker signs nothing and the programs run unsigned, as before the test parts
                    if [ "$ARCH" = arm64 ] && ! codesign -v "$dst" > /dev/null 2>&1; then
                        codesign -f -s - "$dst" > /dev/null 2>&1 && NRESIGN=$((NRESIGN + 1))
                    fi
                else
                    ln "$src" "$dst" 2>/dev/null || cp -p "$src" "$dst"
                fi ;;
            *) echo "test-tree: $f has no $ARCH slice ($archs)" >&2; exit 1 ;;
            esac
        else
            # hard links: no copy, the build tree is on the same disk
            if [ -L "$src" ]; then cp -P "$src" "$dst"; else ln "$src" "$dst" 2>/dev/null || cp -p "$src" "$dst"; fi
        fi
    done < "$S.files"
    T1=$(now)
    {
        echo "path $B"
        echo "arch $ARCH"
        echo "commit $(git -C "$(dirname "$0")/../.." rev-parse HEAD 2>/dev/null || echo unknown)"
        echo "files $(wc -l < "$S.files" | tr -d ' ')"
        echo "programs $NMACHO, $NTHIN thinned to $ARCH, $NRESIGN signed again"
    } > "$S/.test-tree-info"
    STAGEK=$(kb "$S")
    # what strip -S (the debug map: the names of the object files and their symbols) would save: measured on
    # the three largest programs, not applied (the map is useless without the object files, but it is small)
    for f in $(cd "$S" && find bin -type f -perm -u+x -size +1000k -exec ls -S {} + 2>/dev/null | head -n 3); do
        cp "$S/$f" "$S.strip" && strip -S "$S.strip" 2>/dev/null && \
            echo "strip -S would make $f $(kb "$S/$f") KB -> $(kb "$S.strip") KB" || true
        rm -f "$S.strip"
    done
    if command -v zstd > /dev/null; then
        FILE=$OUT/tests-$ARCH.tar.zst
        ( cd "$S" && tar -cf - . ) | zstd -q -T0 -6 --long=30 -o "$FILE" -f
    else
        echo "test-tree: no zstd on this Mac, gzip instead (larger)"
        FILE=$OUT/tests-$ARCH.tar.gz
        ( cd "$S" && tar -cf - . ) | gzip -6 > "$FILE"
    fi
    T2=$(now)
    OUTK=$(kb "$FILE")
    BINK=$(kb "$B/bin")
    NFILES=$(wc -l < "$S.files" | tr -d ' ')
    rm -rf "$S" "$S.dirs" "$S.files"
    summary "### The test programs for the test jobs ($ARCH)"
    summary ""
    summary "| | |"
    summary "|---|---|"
    summary "| build tree | $(mb "$(kb "$B")") (bin/ $(mb "$BINK")) |"
    summary "| programs | $NMACHO, universal $(mb "$FULLK"), $NTHIN thinned to $ARCH, $NRESIGN signed again |"
    summary "| packed tree | $NFILES files, $(mb "$STAGEK") unpacked |"
    summary "| file | $(basename "$FILE"): $(mb "$OUTK") |"
    summary "| time | copy and thin $(perl -e 'printf "%.0f", $ARGV[0] - $ARGV[1]' "$T1" "$T0") s, compress $(perl -e 'printf "%.0f", $ARGV[0] - $ARGV[1]' "$T2" "$T1") s |"
    summary ""
    echo "disk after: $(df -h "$B" | tail -n 1)"
    ;;
unpack)
    SRC=$2; mkdir -p "$3"; B=$(cd "$3" && pwd)
    if [ -d "$SRC" ]; then
        FILE=$(ls "$SRC"/tests-*.tar.zst "$SRC"/tests-*.tar.gz 2>/dev/null | head -n 1 || true)
    else
        FILE=$SRC
    fi
    [ -n "$FILE" ] && [ -f "$FILE" ] || { echo "test-tree: no tests-*.tar.zst or .tar.gz in $SRC" >&2; exit 1; }
    T0=$(now)
    case "$FILE" in
        *.zst) zstd -q -d --long=30 -c "$FILE" | tar -xf - -C "$B" ;;
        *.gz)  gzip -dc "$FILE" | tar -xf - -C "$B" ;;
    esac
    [ -f "$B/.test-tree-info" ] || { echo "test-tree: $FILE has no .test-tree-info" >&2; exit 1; }
    WANT=$(sed -n 's/^path //p' "$B/.test-tree-info")
    [ "$WANT" = "$B" ] || { echo "test-tree: the tree was built at $WANT and is unpacked at $B: CTestTestfile.cmake holds the build path" >&2; exit 1; }
    A=$(sed -n 's/^arch //p' "$B/.test-tree-info")
    [ "${MX_TEST_TREE_THIN:-1}" = 0 ] || [ "$A" = "$(uname -m)" ] || { echo "test-tree: the programs are for $A, this Mac is $(uname -m)" >&2; exit 1; }
    sed 's/^/test-tree: /' "$B/.test-tree-info"
    echo "test-tree: $(basename "$FILE") $(mb "$(kb "$FILE")") unpacked to $(mb "$(kb "$B")") in $(since "$T0") s"
    ;;
*) usage ;;
esac
