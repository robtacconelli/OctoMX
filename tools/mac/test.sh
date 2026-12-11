#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# tools/mac/test.sh: run the test suite of a Mac build tree (or one part of it) and summarise it.
#
#   tools/mac/test.sh <build-dir> <out-dir> [label] [extra ctest args...]
#
# QT_QPA_PLATFORM defaults to offscreen (set it to cocoa for the real platform). Writes
# <out-dir>/ctest-<label>.log (full), <out-dir>/ctest-<label>.xml (JUnit) and
# <out-dir>/summary-<label>.txt (one line per test, then the totals). The tests that do not
# run on macOS and why are in tools/mac/test-skips.txt (name<TAB>reason); exit 1 if any other fails.
#
# MX_TEST_PART=<part>: only the tests of that part of tools/mac/test-parts.txt (the macOS workflow runs
#   one part per job). First the check that every test of this build is in exactly one part (exit 1 if
#   not), then the part's tests, the longest first; then the check that ctest ran exactly those. Also
#   writes <out-dir>/planned-<label>.txt, summary-<label>.md (the job summary) and retried-<label>.txt.
# MX_TEST_JOBS: ctest -j (default: the part's jobs=, else 3).
# MX_TEST_RETRY=1 (default): a failed test runs once more at once (ctest --repeat until-pass:2); the run
#   passes only if that second try passes, and every such test is named as "passed on the second try" in
#   the log, the summaries and as a warning of the job. 0: no second try. Not added when the arguments
#   already have a --repeat.
set -uo pipefail
source "$(cd "$(dirname "$0")" && pwd)/env.sh"
[ $# -ge 2 ] || { echo "usage: $0 <build-dir> <out-dir> [label] [ctest args...]" >&2; exit 2; }
B=$(cd "$1" && pwd); OUT=$2; PART=${MX_TEST_PART:-}
LABEL=${3:-${PART:+part-$PART}}; LABEL=${LABEL:-offscreen}; shift 3 2>/dev/null || shift $#
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
export QT_QPA_PLATFORM=${QT_QPA_PLATFORM:-offscreen}
mkdir -p "$MX_OS_ROOT"
SKIPS=$OCTOMX_ROOT/tools/mac/test-skips.txt
PARTS_PY=(python3 -I "$OCTOMX_ROOT/tools/mac/test-parts.py")
EXCL=$(grep -v '^#' "$SKIPS" 2>/dev/null | cut -f1 | grep . | paste -sd'|' -)
JOBS=${MX_TEST_JOBS:-3}
SEL=()
if [ -n "$PART" ]; then
    INFO=$("${PARTS_PY[@]}" info "$PART") || exit 1
    eval "$INFO"   # JOBS= SETUP= RUN= of the part
    JOBS=${MX_TEST_JOBS:-$JOBS}
    ctest --test-dir "$B" -N > "$OUT/all-tests-$LABEL.txt" 2>&1 || { cat "$OUT/all-tests-$LABEL.txt"; exit 1; }
    "${PARTS_PY[@]}" check "$OUT/all-tests-$LABEL.txt" || { echo "the parts of tools/mac/test-parts.txt do not hold every test exactly once" >&2; exit 1; }
    "${PARTS_PY[@]}" select "$PART" "$OUT/all-tests-$LABEL.txt" > "$OUT/planned-$LABEL.txt" || exit 1
    if [ ! -s "$OUT/planned-$LABEL.txt" ]; then
        echo "part $PART has no offscreen tests"
        : > "$OUT/ctest-$LABEL.log"; : > "$OUT/retried-$LABEL.txt"
        exit 0
    fi
    # ctest starts the most expensive tests first when it knows their cost (from the parts file)
    "${PARTS_PY[@]}" costdata "$PART" "$B/Testing/Temporary/CTestCostData.txt"
    # test names are letters, digits and _ (escape the rest for ctest's regular expressions)
    SEL=(-R "^($(sed 's/[.+]/\\&/g' "$OUT/planned-$LABEL.txt" | paste -sd'|' -))\$")
    echo "part $PART: $(wc -l < "$OUT/planned-$LABEL.txt" | tr -d ' ') tests at -j$JOBS"
fi
ARGS=(--test-dir "$B" --timeout "${MX_TEST_TIMEOUT:-900}" -j "$JOBS" --output-junit "$OUT/ctest-$LABEL.xml" --output-on-failure
      --test-output-size-passed 4000000 --test-output-size-failed 4000000)
[ -n "$EXCL" ] && ARGS+=(-E "^($EXCL)\$")
RETRY=${MX_TEST_RETRY:-1}
for a in "$@"; do case "$a" in --repeat|--repeat=*|--repeat-until-fail) RETRY=0 ;; esac; done
[ "$RETRY" = 1 ] && ARGS+=(--repeat until-pass:2)
echo "tests ($LABEL, QT_QPA_PLATFORM=$QT_QPA_PLATFORM, $(uname -m)): ctest ${ARGS[*]} ${SEL[*]+${SEL[*]}} $*" | cut -c1-600
T0=$(date +%s)
ctest "${ARGS[@]}" ${SEL[@]+"${SEL[@]}"} "$@" > "$OUT/ctest-$LABEL.log" 2>&1
rc=$?
T1=$(date +%s)
{
    # one line per test with its last result (a test retried by --repeat until-pass has a line per try)
    grep -E '^ *([0-9]+/[0-9]+ )?Test +#[0-9]+: ' "$OUT/ctest-$LABEL.log" | sed -E 's/^ *([0-9]+\/[0-9]+ )?Test +#[0-9]+: //; s/ \.+/ /' |
        awk '{ if (!($1 in last)) order[++n] = $1; last[$1] = $0 } END { for (i = 1; i <= n; i++) print last[order[i]] }'
    # per suite: the QTest totals and the skipped functions with their reasons (from the JUnit file,
    # which keeps the whole output of every test)
    python3 -I - "$OUT/ctest-$LABEL.xml" <<'PY'
import re, sys, xml.etree.ElementTree as ET
tp = tf = ts = 0
for tc in ET.parse(sys.argv[1]).getroot().iter('testcase'):
    out = tc.findtext('system-out') or ''
    t = re.findall(r'Totals: (\d+) passed, (\d+) failed, (\d+) skipped', out)
    if t:
        p, f, s = map(int, t[-1]); tp += p; tf += f; ts += s
        print('suite %-32s %3d passed %2d failed %2d skipped' % (tc.get('name'), p, f, s))
    else:
        print('suite %-32s (not a QTest program: %s)' % (tc.get('name'), tc.get('status')))
    for m in re.finditer(r'^SKIP   : (\S+) (.*)$', out, re.M):
        print('    skipped %s: %s' % (m.group(1), m.group(2)[:160]))
print('QTest functions: %d passed, %d failed, %d skipped' % (tp, tf, ts))
PY
    grep -E 'tests passed|tests failed' "$OUT/ctest-$LABEL.log"
    [ -n "$EXCL" ] && echo "not run on macOS (tools/mac/test-skips.txt): $(echo "$EXCL" | tr '|' ' ')"
} > "$OUT/summary-$LABEL.txt"
# the job summary of the part, the retried tests, and the check that ctest ran exactly the part's tests
SUMARGS=(summary --part "${PART:-all}" --arch "$(uname -m)" --junit "$OUT/ctest-$LABEL.xml" --log "$OUT/ctest-$LABEL.log"
         --seconds $((T1 - T0)) --jobs "$JOBS" --retry "$RETRY" --rc "$rc" --retried-out "$OUT/retried-$LABEL.txt")
[ -n "$PART" ] && SUMARGS+=(--planned "$OUT/planned-$LABEL.txt")
"${PARTS_PY[@]}" "${SUMARGS[@]}" > "$OUT/summary-$LABEL.md" || rc=1
while IFS="$(printf '\t')" read -r t why; do
    [ -n "$t" ] || continue
    echo "PASSED ON THE SECOND TRY: $t (first try: $why)" >> "$OUT/summary-$LABEL.txt"
    [ -n "${GITHUB_ACTIONS:-}" ] && echo "::warning title=Flaky test ($(uname -m), ${PART:+part $PART})::$t passed on the second try (first try: $why)"
done < "$OUT/retried-$LABEL.txt"
grep -v -E ' Passed |^suite ' "$OUT/summary-$LABEL.txt" | head -n 80
grep -c ' Passed ' "$OUT/summary-$LABEL.txt" | sed 's/^/passed suites: /'
if [ $rc != 0 ]; then
    # the first failing lines of each failed test, to read in the CI log
    grep -E '^FAIL!|^QFATAL|Loc: \[|Totals:.*[1-9][0-9]* failed' "$OUT/ctest-$LABEL.log" | head -n 80 | cut -c1-300
fi
exit $rc
