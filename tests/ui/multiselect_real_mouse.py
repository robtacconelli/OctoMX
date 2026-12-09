#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# [iss-3] issue #28 with a real mouse and keyboard (XTEST on an X display, also under wine): in the
# downloads list (rows collapsed, then expanded) and the uploads list, rows are selected with Ctrl+A,
# with a Shift click range and with Ctrl clicks; then a right click on one of the selected rows. The app
# logs (script verb "watch") which rows are selected when the menu opens: the selection must be the
# same as before the right click. A right click on a row outside the selection must select that row
# alone. Pictures of the selection with the menu open go to <work>/<list>-<case>.png.
#
#   python3 -I tests/ui/multiselect_real_mouse.py --exe <octomx or octomx.exe> [--wine] --display :N --work <dir>
# Prints one line per case and exits 1 when a right click changed the selection.
import argparse
import os
import shutil
import subprocess
import sys
import time

ap = argparse.ArgumentParser()
ap.add_argument('--exe', required=True)
ap.add_argument('--wine', action='store_true')
ap.add_argument('--display', required=True)
ap.add_argument('--work', required=True)
ap.add_argument('--shots', action='store_true', help='take a picture of every case (tools/x-screenshot.sh)')
args = ap.parse_args()

here = os.path.dirname(os.path.abspath(__file__))
xtest = os.path.join(here, 'xtest_input.py')
shot_tool = os.path.join(here, '..', '..', 'tools', 'x-screenshot.sh')
work = os.path.abspath(args.work)
shutil.rmtree(work, ignore_errors=True)
os.makedirs(os.path.join(work, 'prof'))
env = dict(os.environ)
env['DISPLAY'] = args.display
env['LC_ALL'] = 'C.UTF-8'
env.pop('QT_QPA_PLATFORM', None)


def winpath(p):
    if not args.wine:
        return p
    return subprocess.run(['winepath', '-w', p], capture_output=True, text=True, env=env).stdout.strip()


def x(*a):
    subprocess.run([sys.executable, '-I', xtest] + [str(v) for v in a], env=env, check=False, capture_output=True)


def lines(path):
    try:
        with open(path, encoding='utf-8', errors='replace') as f:
            return f.read().splitlines()
    except FileNotFoundError:
        return []


def rows_of(lst):
    out = []
    for ln in lines(rows_file[lst]):
        p = ln.split(' ', 6)
        if len(p) >= 6:
            out.append((int(p[2]), int(p[3]), int(p[4]), int(p[5]), p[6] if len(p) > 6 else ''))
    return out


def at(r):
    xx, yy, w, h, _ = r
    return xx + 40, yy + h // 2


def click(r, button=1, mods=()):
    px, py = at(r)
    x('mousemove', px, py)
    time.sleep(0.08)
    for m in mods:
        x('keydown', m)
    x('click', button)
    for m in mods:
        x('keyup', m)
    time.sleep(0.25)


def context_after(start):
    end = time.time() + 4
    while time.time() < end:
        for ln in lines(watch)[start:]:
            if ln.startswith('context '):
                return ln
        time.sleep(0.05)
    return None


failures = 0
report = []
ready = stop = watch = ''
rows_file = {}


def case(lst, name, rows, select, target, expect):
    """select(): makes the selection; target: row index right clicked; expect: set of row texts or None"""
    global failures
    select()
    time.sleep(0.3)
    start = len(lines(watch))
    click(rows[target], 3)
    ctx = context_after(start)
    time.sleep(0.6)
    if args.shots:
        subprocess.run(['bash', shot_tool, args.display, os.path.join(work, f'{lst}-{name}.png')], env=env, capture_output=True)
    x('key', 'Escape')
    time.sleep(0.3)
    if not ctx:
        failures += 1
        report.append(f'FAIL {lst} {name}: no menu')
        return
    # the texts of the first column, in any order (a source row may have an empty one: counted all the same)
    sel = sorted(ctx.split(' selected=', 1)[1].split('|')) if ' selected=' in ctx else []
    want = sorted(r[4] for r in expect)
    ok = sel == want
    failures += 0 if ok else 1
    report.append(f'{"ok  " if ok else "FAIL"} {lst} {name}: {len(sel)} rows selected when the menu opened, {len(want)} expected')




def run(tag, setup, lists):
    global ready, stop, watch, rows_file
    d = os.path.join(work, tag)
    os.makedirs(os.path.join(d, 'prof'), exist_ok=True)
    ready, stop, watch = (os.path.join(d, n) for n in ('READY', 'STOP', 'watch.log'))
    rows_file = {l: os.path.join(d, f'rows-{l}.txt') for l in lists}
    script = ['page transfers', 'wait 1500'] + setup + [f'report-rows {l} {winpath(rows_file[l])}' for l in lists] + \
        [f'echo-file {winpath(ready)}', f'watch 600 {winpath(watch)} {winpath(stop)}', 'wait 900000', 'quit']
    with open(os.path.join(d, 'a.script'), 'w') as f:
        f.write('\n'.join(script) + '\n')
    cmd = (['wine'] if args.wine else []) + [args.exe, '--profile', winpath(os.path.join(d, 'prof')), '--demo-frozen',
                                             '--size', '1000x700', '--script', winpath(os.path.join(d, 'a.script'))]
    proc = subprocess.Popen(cmd, env=env, stdout=open(os.path.join(d, 'app.log'), 'w'), stderr=subprocess.STDOUT)
    t0 = time.time()
    while not os.path.exists(ready) and time.time() - t0 < 120 and proc.poll() is None:
        time.sleep(0.2)
    if not os.path.exists(ready):
        report.append(f'FAIL {tag}: the app did not get ready, see {d}/app.log')
        proc.kill()
        return
    time.sleep(0.8)
    for lst in lists:
        rows = rows_of(lst)
        if len(rows) < 5:
            report.append(f'FAIL {tag} {lst}: only {len(rows)} rows')
            continue
        name = f'{tag}-{lst}'
        case(name, 'ctrl-a', rows, lambda: (click(rows[0]), x('key', 'ctrl+a')), 2, rows)
        case(name, 'shift-range', rows, lambda: (click(rows[0]), click(rows[3], 1, ['shift'])), 1, rows[0:4])
        case(name, 'ctrl-clicks', rows, lambda: (click(rows[0]), click(rows[2], 1, ['ctrl']), click(rows[4], 1, ['ctrl'])), 2,
             [rows[0], rows[2], rows[4]])
        case(name, 'outside', rows, lambda: (click(rows[0]), click(rows[2], 1, ['shift'])), 4, [rows[4]])
    open(stop, 'w').close()
    try:
        proc.wait(timeout=60)
    except subprocess.TimeoutExpired:
        proc.kill()


run('plain', [], ['downloadList', 'uploadList'])
# tree mode with expanded rows (source rows between the downloads) and a hidden column
run('expanded', ['expand-row downloadList 1', 'expand-row downloadList 0', 'column-visible downloadList 2 off', 'wait 300'],
    ['downloadList'])
print('\n'.join(report))
with open(os.path.join(work, 'report.txt'), 'w') as f:
    f.write('\n'.join(report) + '\n')
sys.exit(1 if failures else 0)
