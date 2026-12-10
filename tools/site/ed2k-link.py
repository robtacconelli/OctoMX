#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/site/ed2k-link.py: the eD2k hash and link of a file, standard library only.

  tools/site/ed2k-link.py <file> [--web-source <url>]

MD4 is written out here (RFC 1320) because hashlib has no MD4 with OpenSSL 3. The eD2k hash: the
file in parts of 9,728,000 bytes; a file smaller than one part has the MD4 of its bytes, otherwise
the hash is the MD4 of the concatenated MD4s of the parts. When the size is an exact multiple of
the part size (and not 0), an empty last part is counted too: its MD4 is appended (as eMule does).
Used by tools/site/build.py and tools/site/check.py.
"""
import os
import struct
import sys
from urllib.parse import quote

PART = 9728000
_MASK = 0xFFFFFFFF


def _rol(x, n):
    return ((x << n) | (x >> (32 - n))) & _MASK


class MD4:
    def __init__(self):
        self.h = [0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476]
        self.buf = b""
        self.n = 0

    def update(self, data):
        self.n += len(data)
        data = self.buf + data
        full = len(data) - len(data) % 64
        for i in range(0, full, 64):
            self._block(data[i:i + 64])
        self.buf = data[full:]
        return self

    def _block(self, blk):
        x = struct.unpack("<16I", blk)
        a, b, c, d = self.h
        f = lambda x_, y, z: (x_ & y) | (~x_ & z)
        g = lambda x_, y, z: (x_ & y) | (x_ & z) | (y & z)
        h = lambda x_, y, z: x_ ^ y ^ z
        for k in (0, 4, 8, 12):
            a = _rol((a + f(b, c, d) + x[k]) & _MASK, 3)
            d = _rol((d + f(a, b, c) + x[k + 1]) & _MASK, 7)
            c = _rol((c + f(d, a, b) + x[k + 2]) & _MASK, 11)
            b = _rol((b + f(c, d, a) + x[k + 3]) & _MASK, 19)
        for k in (0, 1, 2, 3):
            a = _rol((a + g(b, c, d) + x[k] + 0x5A827999) & _MASK, 3)
            d = _rol((d + g(a, b, c) + x[k + 4] + 0x5A827999) & _MASK, 5)
            c = _rol((c + g(d, a, b) + x[k + 8] + 0x5A827999) & _MASK, 9)
            b = _rol((b + g(c, d, a) + x[k + 12] + 0x5A827999) & _MASK, 13)
        for k in (0, 2, 1, 3):
            a = _rol((a + h(b, c, d) + x[k] + 0x6ED9EBA1) & _MASK, 3)
            d = _rol((d + h(a, b, c) + x[k + 8] + 0x6ED9EBA1) & _MASK, 9)
            c = _rol((c + h(d, a, b) + x[k + 4] + 0x6ED9EBA1) & _MASK, 11)
            b = _rol((b + h(c, d, a) + x[k + 12] + 0x6ED9EBA1) & _MASK, 15)
        self.h = [(v + w) & _MASK for v, w in zip(self.h, (a, b, c, d))]

    def digest(self):
        saved = (list(self.h), self.buf, self.n)
        bits = (self.n * 8) & 0xFFFFFFFFFFFFFFFF
        pad = b"\x80" + b"\x00" * ((55 - self.n) % 64) + struct.pack("<Q", bits)
        self.update(pad)
        out = struct.pack("<4I", *self.h)
        self.h, self.buf, self.n = saved
        return out


def md4(data):
    return MD4().update(data).digest()


def ed2k_hash(path):
    size = os.path.getsize(path)
    parts = []
    with open(path, "rb") as f:
        while True:
            b = f.read(PART)
            if not b:
                break
            parts.append(md4(b))
    if size < PART:
        return parts[0] if parts else md4(b"")
    if size % PART == 0:
        parts.append(md4(b""))
    return md4(b"".join(parts))


def ed2k_link(name, size, digest, web_sources=()):
    """ed2k://|file|<name>|<size>|<HASH>|[s=<url>|]/ ; the name with | and blanks encoded."""
    link = f"ed2k://|file|{quote(name, safe='')}|{size}|{digest.hex().upper()}|"
    for u in web_sources:
        link += f"s={u}|"
    return link + "/"


def main():
    import argparse
    ap = argparse.ArgumentParser(description="eD2k hash and link of a file")
    ap.add_argument("file")
    ap.add_argument("--web-source", action="append", default=[])
    a = ap.parse_args()
    d = ed2k_hash(a.file)
    print(d.hex().upper())
    print(ed2k_link(os.path.basename(a.file), os.path.getsize(a.file), d, a.web_source))


if __name__ == "__main__":
    # self-test with the RFC 1320 vectors
    assert md4(b"").hex() == "31d6cfe0d16ae931b73c59d7e0c089c0"
    assert md4(b"abc").hex() == "a448017aaf21d8525fc10ae87aa6729d"
    assert md4(b"12345678901234567890123456789012345678901234567890123456789012345678901234567890").hex() \
        == "e33b4ddc9c38f2199c3e7b164fcc0536"
    sys.exit(main())
