#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/lang/check_comments.py: [maps-618] every translator comment describes the text it sits on.
lupdate gives a `//:` comment to the NEXT tr() call in the source, so a comment written above a line with two calls
("Fails" : "Fails: %1") lands on the first, and the text it was meant for gets none. The translators then read an
example or a place that their text does not have. This check reads a catalog (translations/octomx_en.ts: every
message with its extracomment, as lupdate wrote it) and fails on a message whose comment
  1. names a place (%1 ... %9, %n) outside a quoted text that the source does not have ("Settings..." with
     "%1: "Kad"", a counted "%n files" with "%1: a number"),
  2. gives an example of the text itself in parentheses, ("Connection timed out, trying again"), that the text cannot
     make: the example shares a word with the source but does not hold every piece of the source between its places
     in order (an example of a place, "%1: why ("HTTP 403")", is a place's and is not read here),
  3. says it is "the tool tip of "<the source itself>"": a comment meant for the tool tip, given to the button.
One message used at several places has the comments of all of them, joined by a line of dashes: each is read alone.
What it cannot see: a comment that is wrong in words only (it describes another column), a comment that quotes
another text on purpose ("beside "Copy Magnet Link"", "as the Switch Off button") is left alone by design, and a
text without a comment. The catalog is what lupdate made: after a change of a comment, tools/lang-update.sh first
(or check_current.py --keep <dir> and --ts <dir>/octomx_en.ts to read the source as it is now).
    check_comments.py [--root <checkout>] [--ts <catalog>] [--self-test]
"""
import argparse
import os
import re
import sys
import xml.etree.ElementTree as ET

PLACE = re.compile(r'%(\d|n)(?![\w])')
QUOTED = re.compile(r'"[^"]*"|“[^”]*”|«[^»]*»')
# an example of the text itself: a quoted text right after "(" (also "(e.g. ", "(such as ")
EXAMPLE = re.compile(r'\(\s*(?:e\.g\.\s*|such as\s*|for example\s*)?(?:"([^"]+)"|“([^”]+)”)')
WORD = re.compile(r"[A-Za-z]{3,}")
TIP_OF = re.compile(r'tool tip of\s*(?:"([^"]+)"|“([^”]+)”)', re.I)
JOIN = "\n----------\n"


def shape(text):
    """the source as a pattern: its pieces in order, anything in the places, & (accelerators) left out"""
    parts = re.split(r'%(?:\d|n)', text)
    return re.compile(".*?".join(re.escape(p.replace("&", "")) for p in parts), re.I | re.S)


def problems_of(context, source, forms, comment):
    """the problems of one message: a list of texts"""
    out = []
    have = set(PLACE.findall(source))
    words = set(w.lower() for w in WORD.findall(PLACE.sub("", source)))
    plain = source.replace("&", "")
    for part in comment.split(JOIN):
        outside = QUOTED.sub("", part)
        missing = sorted(set(PLACE.findall(outside)) - have)
        if missing:
            out.append("names %s, which the text does not have" % ", ".join("%" + m for m in missing))
        for m in EXAMPLE.finditer(part):
            q = m.group(1) or m.group(2)
            before = part[:m.start()]
            last = max([p.end() for p in PLACE.finditer(before)], default=-1)
            if last >= 0 and not re.search(r'[.;]\s', before[last:]):
                continue   # an example of a place
            if not words & set(w.lower() for w in WORD.findall(q)):
                continue   # an example of something else (the values of a column)
            if not any(shape(f).search(q) for f in forms):
                out.append("its example \"%s\" is not this text" % q)
        for m in TIP_OF.finditer(part):
            if (m.group(1) or m.group(2)).replace("&", "") == plain:
                out.append("it is the comment of the tool tip of this text, not of the text")
    return out


def check(path):
    found = []
    root = ET.parse(path).getroot()
    count = 0
    for ctx in root.iter("context"):
        cname = ctx.findtext("name") or ""
        for msg in ctx.iter("message"):
            comment = msg.findtext("extracomment") or ""
            if not comment.strip():
                continue
            count += 1
            source = msg.findtext("source") or ""
            forms = [source] + [f.text for f in msg.findall("translation/numerusform") if f.text]
            for p in problems_of(cname, source, forms, comment):
                found.append("%s: %s: %s\n    comment: %s" % (cname, source[:90].replace("\n", " "), p, comment[:300].replace("\n", " / ")))
    return count, found


def self_test():
    cases = [
        ("Settings...", 'Networks page: the tool tip of "Settings...". %1: "Kad"', 2),
        ("Open the settings of %1", 'Networks page: the tool tip of "Settings...". %1: "Kad"', 0),
        ("Fails", 'a web index that does not work. %1: why ("HTTP 403")', 1),
        ("trying again", 'after the reason ("Connection timed out, trying again")', 0),
        ("trying again", 'after the reason ("Connection timed out, trying later")', 1),
        ("%n file(s)", 'a count. %1: a number', 1),
        ("Copy Torrent Magnet Link", 'beside "Copy Magnet Link"; "%1" in "%1 files" is a number', 0),
        ("Seen for", 'a column: for how long ("4 min 12 s")', 0),
        ("nothing new", 'a server.\n----------\nRats: torrents. %1: a number', 1),
    ]
    ok = True
    for source, comment, want in cases:
        got = len(problems_of("C", source, [source], comment))
        if got != want:
            print("check_comments.py self-test: %r with %r gave %d problem(s), not %d" % (source, comment, got, want))
            ok = False
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default=os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")))
    ap.add_argument("--ts", help="the catalog to read (default: translations/octomx_en.ts of the checkout)")
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test and not self_test():
        return 1
    path = a.ts or os.path.join(a.root, "translations", "octomx_en.ts")
    count, found = check(path)
    for f in found:
        print(f)
    print("check_comments.py: %d translator comments in %s, %d wrong" % (count, os.path.relpath(path, a.root) if not a.ts else a.ts, len(found)))
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
