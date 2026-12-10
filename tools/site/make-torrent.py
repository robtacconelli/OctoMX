#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/site/make-torrent.py: a single-file BitTorrent v1 torrent with web seeds, standard library only.

  tools/site/make-torrent.py <file> --webseed <url> [--webseed <url> ...] --out <file.torrent>
                             [--date YYYY-MM-DD] [--comment <text>] [--tracker <url> ...] [--show <file.torrent>]

The info dictionary holds exactly name, length, piece length (262144) and pieces, so the infohash
depends only on the file: every rebuild gives the same infohash, and with the same options the same
bytes (the creation date is the given date at 00:00 UTC, never the clock). The web seeds go into
url-list (BEP 19), trackers (optional) into announce / announce-list. Prints the infohash and the
magnet link. Used by tools/site/build.py and tools/site/check.py.
"""
import argparse
import datetime as dt
import hashlib
import os
import sys
from urllib.parse import quote

PIECE = 262144


def bencode(x):
    if isinstance(x, bool):
        raise TypeError("no booleans in bencode")
    if isinstance(x, int):
        return b"i%de" % x
    if isinstance(x, str):
        x = x.encode("utf-8")
    if isinstance(x, (bytes, bytearray)):
        return b"%d:%s" % (len(x), bytes(x))
    if isinstance(x, list):
        return b"l" + b"".join(bencode(v) for v in x) + b"e"
    if isinstance(x, dict):
        items = sorted(((k.encode("utf-8") if isinstance(k, str) else k), v) for k, v in x.items())
        return b"d" + b"".join(bencode(k) + bencode(v) for k, v in items) + b"e"
    raise TypeError(f"cannot bencode {type(x).__name__}")


def bdecode(data):
    """Strict decoder: returns (value, info_slice) where info_slice is the raw bytes of the top-level
    "info" value (the infohash is computed over exactly those bytes)."""
    pos = 0
    info_span = [None]

    def parse(depth):
        nonlocal pos
        c = data[pos:pos + 1]
        if c == b"i":
            end = data.index(b"e", pos)
            s = data[pos + 1:end]
            if not s or (s != b"0" and (s.startswith(b"0") or s.startswith(b"-0"))):
                raise ValueError("bad integer")
            pos = end + 1
            return int(s)
        if c == b"l":
            pos += 1
            out = []
            while data[pos:pos + 1] != b"e":
                out.append(parse(depth + 1))
            pos += 1
            return out
        if c == b"d":
            pos += 1
            out = {}
            last = None
            while data[pos:pos + 1] != b"e":
                k = parse(depth + 1)
                if not isinstance(k, bytes):
                    raise ValueError("dictionary key is not a string")
                if last is not None and k <= last:
                    raise ValueError("dictionary keys not sorted")
                last = k
                start = pos
                out[k] = parse(depth + 1)
                if depth == 0 and k == b"info":
                    info_span[0] = (start, pos)
            pos += 1
            return out
        if c.isdigit():
            colon = data.index(b":", pos)
            n = int(data[pos:colon])
            pos = colon + 1 + n
            if pos > len(data):
                raise ValueError("string runs past the end")
            return data[colon + 1:pos]
        raise ValueError(f"unexpected byte at {pos}")

    v = parse(0)
    if pos != len(data):
        raise ValueError("bytes after the end")
    s = info_span[0]
    return v, (data[s[0]:s[1]] if s else None)


def pieces_of(path):
    h = []
    with open(path, "rb") as f:
        while True:
            b = f.read(PIECE)
            if not b:
                break
            h.append(hashlib.sha1(b).digest())
    return b"".join(h)


def make(path, webseeds, date=None, comment=None, trackers=(), created_by="OctoMX website"):
    info = {"name": os.path.basename(path), "length": os.path.getsize(path),
            "piece length": PIECE, "pieces": pieces_of(path)}
    t = {"info": info, "url-list": list(webseeds), "created by": created_by}
    if comment:
        t["comment"] = comment
    if date:
        d = dt.date.fromisoformat(date) if isinstance(date, str) else date
        t["creation date"] = int(dt.datetime(d.year, d.month, d.day, tzinfo=dt.timezone.utc).timestamp())
    if trackers:
        t["announce"] = trackers[0]
        t["announce-list"] = [[u] for u in trackers]
    data = bencode(t)
    infohash = hashlib.sha1(bencode(info)).hexdigest()
    return data, infohash, info


def magnet(infohash, name, length, webseeds):
    m = f"magnet:?xt=urn:btih:{infohash}&dn={quote(name, safe='')}&xl={length}"
    for w in webseeds:
        m += "&ws=" + quote(w, safe="")
    return m


def main():
    ap = argparse.ArgumentParser(description="make a single-file torrent with web seeds")
    ap.add_argument("file", nargs="?")
    ap.add_argument("--webseed", action="append", default=[])
    ap.add_argument("--tracker", action="append", default=[])
    ap.add_argument("--out")
    ap.add_argument("--date")
    ap.add_argument("--comment")
    ap.add_argument("--show", help="print the infohash, name and length of a .torrent")
    a = ap.parse_args()
    if a.show:
        v, raw = bdecode(open(a.show, "rb").read())
        i = v[b"info"]
        print(hashlib.sha1(raw).hexdigest(), i[b"name"].decode(), i[b"length"])
        return
    if not a.file or not a.out or not a.webseed:
        ap.error("<file>, --out and at least one --webseed are needed")
    data, ih, info = make(a.file, a.webseed, a.date, a.comment, a.tracker)
    with open(a.out, "wb") as f:
        f.write(data)
    print(ih)
    print(magnet(ih, info["name"], info["length"], a.webseed))


if __name__ == "__main__":
    sys.exit(main())
