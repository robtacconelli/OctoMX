# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/site/check.py: checks a built octomx.com site. Called by tools/site/check.sh (see there).
Exit 1 with one line per problem. Standard library only."""
import argparse
import hashlib
import html
import html.parser
import importlib.util
import json
import re
import struct
import sys
from pathlib import Path
from urllib.parse import parse_qs, unquote, urlsplit

ROOT = Path(__file__).resolve().parents[2]
OWN_HOST = "octomx.com"
REPO = "https://github.com/robtacconelli/OctoMX"
LIMIT = 5_000_000
VOID = {"area", "base", "br", "col", "embed", "hr", "img", "input", "link", "meta", "source", "track", "wbr"}
SVG_VOID_OK = {"path", "rect", "circle", "use"}  # may be written <path/> inside svg
TEXT_EXT = {".html", ".css", ".js", ".txt", ".xml", ".json", ".webmanifest", ".htaccess", ""}

problems = []


def bad(msg):
    problems.append(msg)


def load_ed2k():
    spec = importlib.util.spec_from_file_location("ed2k_link", Path(__file__).with_name("ed2k-link.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def load_make_torrent():
    spec = importlib.util.spec_from_file_location("make_torrent", Path(__file__).with_name("make-torrent.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class Page(html.parser.HTMLParser):
    def __init__(self, name):
        super().__init__(convert_charrefs=True)
        self.name = name
        self.stack = []
        self.ids = set()
        self.refs = []      # (kind, url, tag)
        self.in_script = False
        self.texts = []

    def handle_starttag(self, tag, attrs):
        self._start(tag, attrs, closed=False)

    def handle_startendtag(self, tag, attrs):
        self._start(tag, attrs, closed=True)

    def _start(self, tag, attrs, closed):
        a = {}
        for k, v in attrs:
            if k in a:
                bad(f"{self.name}: <{tag}> has the attribute {k} twice")
            a[k] = v if v is not None else ""
        if "id" in a:
            if a["id"] in self.ids:
                bad(f"{self.name}: id {a['id']!r} twice")
            self.ids.add(a["id"])
        if "style" in a:
            bad(f"{self.name}: <{tag} style=...>: the Content-Security-Policy forbids inline styles")
        for k in a:
            if k.startswith("on"):
                bad(f"{self.name}: <{tag} {k}=...>: the Content-Security-Policy forbids inline handlers")
        if tag == "style":
            bad(f"{self.name}: <style> element: the Content-Security-Policy forbids inline styles")
        if tag == "script":
            if "src" not in a:
                bad(f"{self.name}: inline <script>: the Content-Security-Policy forbids it")
            self.in_script = True
        if tag in ("iframe", "object", "embed", "frame", "form"):
            bad(f"{self.name}: <{tag}> is not expected on this site")
        for k in ("src", "poster", "data", "action", "formaction", "background"):
            if k in a:
                self.refs.append(("res", a[k], tag))
        if "srcset" in a:
            for part in a["srcset"].split(","):
                u = part.strip().split()[0] if part.strip() else ""
                if u:
                    self.refs.append(("res", u, tag))
        if "href" in a:
            if tag == "a":
                self.refs.append(("link", a["href"], tag))
            elif tag == "link":
                rel = a.get("rel", "")
                self.refs.append(("canon" if rel == "canonical" else "res", a["href"], tag))
            else:
                self.refs.append(("res", a["href"], tag))
        if tag == "meta" and a.get("property", a.get("name", "")) in ("og:image", "twitter:image", "og:url"):
            self.refs.append(("canon", a.get("content", ""), tag))
        if tag in VOID or closed:
            if closed and tag not in VOID and not (self.stack and "svg" in self.stack):
                bad(f"{self.name}: <{tag}/> outside svg")
            return
        self.stack.append(tag)

    def handle_endtag(self, tag):
        if tag in VOID:
            bad(f"{self.name}: </{tag}> for a void element")
            return
        if tag == "script":
            self.in_script = False
        if not self.stack or self.stack[-1] != tag:
            bad(f"{self.name}: </{tag}> does not close <{self.stack[-1] if self.stack else 'nothing'}> "
                f"(line {self.getpos()[0]})")
            if tag in self.stack:
                while self.stack and self.stack.pop() != tag:
                    pass
            return
        self.stack.pop()

    def handle_data(self, data):
        if self.in_script and data.strip():
            bad(f"{self.name}: script content in the page")
        self.texts.append(data)


def is_external(u):
    s = urlsplit(u)
    return bool(s.scheme or s.netloc)


def check_text_rules(site):
    """The rules of tools/check-no-dashes.sh, check-names.sh and check-content.sh, applied to the
    built files (the repository scripts only look at the sources)."""
    em, en, ell = chr(0x2014), chr(0x2013), chr(0x2026)
    old = "win" + "mx"   # the old name, written so that this file does not contain it
    allowed_mx = re.compile(r"original WinMX|classic WinMX-style|WinMX is named only")
    words = []
    for raw in (ROOT / "tools/content-denylist.txt").read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        p = re.escape(line)
        p = re.sub(r"(\\?[\s._-])+", "[\\\\s._-]*", p)
        words.append((line, p))
    deny = re.compile(r"(^|[^0-9A-Za-z])(" + "|".join(p for _, p in words) + r")([^0-9A-Za-z]|$)", re.I)
    for f in sorted(site.rglob("*")):
        if not f.is_file() or f.suffix not in TEXT_EXT or f.name.startswith("COPYING"):
            continue
        rel = f.relative_to(site).as_posix()
        if old in rel.lower():
            bad(f"{rel}: the old name in a file name")
        try:
            text = f.read_text(encoding="utf-8")
        except UnicodeDecodeError:
            continue
        for n, line in enumerate(text.splitlines(), 1):
            if em in line or en in line or ell in line:
                bad(f"{rel}:{n}: em dash, en dash or ellipsis character")
            if old in line.lower():
                rest = allowed_mx.sub("", line)
                if old in rest.lower():
                    bad(f"{rel}:{n}: the old name outside the allowed phrases: {line.strip()[:120]}")
            m = deny.search(line)
            if m:
                bad(f"{rel}:{n}: name of a real commercial work: {m.group(2)}")
            if f.suffix in (".html", ".css", ".js"):
                if re.search(r"[\w.+-]+@[\w-]+\.[\w.-]+", line) and "@media" not in line and "@font-face" not in line \
                        and "@keyframes" not in line:
                    bad(f"{rel}:{n}: looks like an e-mail address")
                for ip in re.findall(r"\b\d{1,3}(?:\.\d{1,3}){3}\b", line):
                    if ip != "127.0.0.1":
                        bad(f"{rel}:{n}: an IP address ({ip})")


def png_size(p):
    b = p.read_bytes()[:24]
    if b[:8] != b"\x89PNG\r\n\x1a\n":
        return None
    return struct.unpack(">II", b[16:24])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("site")
    ap.add_argument("--release")
    a = ap.parse_args()
    site = Path(a.site).resolve()
    if not (site / "index.html").is_file():
        print(f"check: {site} has no index.html", file=sys.stderr)
        return 1

    # ---- files that must be there
    for n in ("index.html", "404.html", ".htaccess", "robots.txt", "sitemap.xml", "favicon.ico",
              "apple-touch-icon.png", "og.png", "site.webmanifest", "release.json",
              "fonts/COPYING.LGPL-2.1.txt", "fonts/README.txt"):
        if not (site / n).is_file():
            bad(f"missing file: {n}")
    if (site / "og.png").is_file() and png_size(site / "og.png") != (1200, 630):
        bad("og.png is not a 1200 x 630 PNG")
    files = [f for f in site.rglob("*") if f.is_file()]
    total = sum(f.stat().st_size for f in files)
    if total > LIMIT:
        bad(f"the site is {total:,} bytes, more than {LIMIT:,}")
    for f in files:
        if f.suffix in (".zip", ".xz", ".gz", ".dmg", ".exe", ".7z") or f.stat().st_size > 1_000_000:
            bad(f"{f.relative_to(site)}: an archive or a large file in the site")

    # ---- pages: parse, references
    pages = {}
    for f in sorted(site.rglob("*.html")):
        rel = f.relative_to(site).as_posix()
        p = Page(rel)
        p.feed(f.read_text(encoding="utf-8"))
        p.close()
        if p.stack:
            bad(f"{rel}: elements left open at the end: {p.stack}")
        pages[rel] = p
    css_refs = []
    for f in site.rglob("*.css"):
        t = f.read_text(encoding="utf-8")
        for u in re.findall(r"url\(\s*['\"]?([^'\")]+)", t):
            css_refs.append((f, u))
        if "@import" in t:
            bad(f"{f.relative_to(site)}: @import")
    for f in site.rglob("*.js"):
        t = f.read_text(encoding="utf-8")
        for pat in ("://", "fetch(", "XMLHttpRequest", "WebSocket", "EventSource", "sendBeacon", "import(",
                    "localStorage", "sessionStorage", "document.cookie", "indexedDB"):
            if pat in t:
                bad(f"{f.relative_to(site)}: contains {pat!r}")
    manifest = site / "site.webmanifest"
    if manifest.is_file():
        try:
            for ic in json.loads(manifest.read_text(encoding="utf-8")).get("icons", []):
                css_refs.append((manifest, ic.get("src", "")))
        except ValueError:
            bad("site.webmanifest is not JSON")

    def local_target(base, u):
        path = unquote(urlsplit(u).path)
        if not path:
            return None
        t = (site / path.lstrip("/")) if path.startswith("/") else (base.parent / path)
        if t.is_dir() or path.endswith("/"):
            t = t / "index.html"
        return t

    for name, p in pages.items():
        base = site / name
        for kind, u, tag in p.refs:
            if not u:
                bad(f"{name}: empty address in <{tag}>")
                continue
            s = urlsplit(u)
            if kind == "link":
                if s.scheme in ("http", "https", "magnet", "mailto", "ed2k"):
                    if s.scheme == "mailto":
                        bad(f"{name}: an e-mail link")
                    if s.scheme == "http" and s.hostname not in ("127.0.0.1",):
                        bad(f"{name}: a link with http:// ({u})")
                    continue
                if s.scheme:
                    bad(f"{name}: a link with the scheme {s.scheme}: ({u})")
                    continue
                if not s.path and s.fragment:
                    if s.fragment not in p.ids:
                        bad(f"{name}: #{s.fragment} has no element with that id")
                    continue
                t = local_target(base, u)
                if t is not None and not t.is_file():
                    bad(f"{name}: link to a missing file {u}")
                if s.fragment and t is not None and t.suffix == ".html":
                    other = pages.get(t.relative_to(site).as_posix())
                    if other and s.fragment not in other.ids:
                        bad(f"{name}: {u}: no element with that id")
                continue
            if kind == "canon":
                if not u.startswith(f"https://{OWN_HOST}/"):
                    bad(f"{name}: {u} in <{tag}> is not an address of https://{OWN_HOST}/")
                continue
            if is_external(u):
                bad(f"{name}: <{tag}> loads from another host: {u}")
                continue
            t = local_target(base, u)
            if t is None or not t.is_file():
                bad(f"{name}: <{tag}> needs {u}, which is missing")
    for f, u in css_refs:
        if is_external(u) or u.startswith("//"):
            bad(f"{f.relative_to(site)}: loads from another host: {u}")
            continue
        if u.startswith("data:"):
            continue
        t = local_target(f, u)
        if t is None or not t.is_file():
            bad(f"{f.relative_to(site)}: needs {u}, which is missing")

    # ---- .htaccess
    ht = (site / ".htaccess").read_text(encoding="utf-8") if (site / ".htaccess").is_file() else ""
    for need in ("ErrorDocument 404 /404.html", "Content-Security-Policy \"default-src 'self'", "nosniff",
                 "Referrer-Policy", "frame-ancestors 'none'", "AddDefaultCharset utf-8", "mod_deflate",
                 "immutable", "application/x-bittorrent"):
        if need not in ht:
            bad(f".htaccess lacks {need!r}")
    redirect_on = bool(re.search(r"^\s*RewriteRule \^ https://", ht, re.M))

    # ---- the release: version, checksums, torrents
    info = {}
    try:
        info = json.loads((site / "release.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        bad("release.json is missing or not JSON")
    if info and redirect_on != bool(info.get("force_https")):
        bad(".htaccess: the https redirect does not match the --force-https of the build")
    index = (site / "index.html").read_text(encoding="utf-8") if (site / "index.html").is_file() else ""
    mt = load_make_torrent()
    ek = load_ed2k()
    rel_pkgs = {}
    if a.release:
        rd = Path(a.release)
        sums = {}
        for line in (rd / "SHA256SUMS").read_text(encoding="utf-8").splitlines():
            m = re.fullmatch(r"([0-9a-f]{64}) [ *]?(\S+)", line.strip())
            if m:
                sums[m.group(2)] = m.group(1)
        versions = {re.match(r"OctoMX-([^-]+)-", f).group(1) for f in sums if f.startswith("OctoMX-")}
        if len(versions) != 1:
            bad(f"release dir: versions {versions}")
        version = versions.pop() if versions else "?"
        if info.get("version") != version:
            bad(f"the site is for version {info.get('version')}, the release dir for {version}")
        for f, h in sums.items():
            rel_pkgs[f] = {"sha256": h, "size": (rd / f).stat().st_size, "path": rd / f}
        for f, d in rel_pkgs.items():
            if d["sha256"] not in index:
                bad(f"index.html lacks the SHA-256 of {f}")
            if f not in index:
                bad(f"index.html lacks the file name {f}")
        for h in set(re.findall(r"(?<![0-9a-f])[0-9a-f]{64}(?![0-9a-f])", index)):
            if h not in sums.values():
                bad(f"index.html has a SHA-256 that is not in SHA256SUMS: {h}")
        for v in set(re.findall(r"OctoMX (?:v)?(\d+\.\d+(?:\.\d+)?)", index)):
            if v != version:
                bad(f"index.html names OctoMX {v}, the release is {version}")
        if f"OctoMX {version}" not in index:
            bad(f"index.html does not name OctoMX {version}")
    else:
        print("check: no --release given: the comparison with the release dir and the piece hashes are skipped")

    tag = info.get("tag", "")
    magnets = {}
    for u in re.findall(r'href="(magnet:[^"]+)"', index):
        q = parse_qs(urlsplit(u.replace("&amp;", "&")).query)
        dn = (q.get("dn") or [""])[0]
        magnets[dn] = q
    torrents_dir = site / "torrents"
    own = set()
    for p in info.get("packages", []):
        f = p["file"]
        tp = torrents_dir / (f + ".torrent")
        own.add(tp.name)
        if not tp.is_file():
            bad(f"missing torrent {tp.relative_to(site)}")
            continue
        try:
            t, raw_info = mt.bdecode(tp.read_bytes())
        except (ValueError, IndexError) as e:
            bad(f"{tp.name}: does not parse ({e})")
            continue
        ti = t.get(b"info", {})
        ih = hashlib.sha1(raw_info).hexdigest()
        if set(ti) != {b"name", b"length", b"piece length", b"pieces"}:
            bad(f"{tp.name}: info has {sorted(k.decode() for k in ti)}, not exactly name, length, piece length, pieces")
        if ti.get(b"name") != f.encode():
            bad(f"{tp.name}: name {ti.get(b'name')!r} is not {f}")
        if p.get("infohash") != ih:
            bad(f"{tp.name}: infohash {ih} differs from release.json")
        if ti.get(b"piece length") != mt.PIECE:
            bad(f"{tp.name}: piece length is not {mt.PIECE}")
        gh = f"{REPO}/releases/download/{tag}/{f}"
        ul = t.get(b"url-list")
        ul = [ul] if isinstance(ul, bytes) else (ul or [])
        if not ul or ul[0] != gh.encode():
            bad(f"{tp.name}: the first url-list address is not {gh}")
        if a.release:
            d = rel_pkgs.get(f)
            if not d:
                bad(f"{tp.name}: {f} is not in the release dir")
            else:
                if ti.get(b"length") != d["size"]:
                    bad(f"{tp.name}: length {ti.get(b'length')} is not the size of {f} ({d['size']})")
                if ti.get(b"pieces") != mt.pieces_of(d["path"]):
                    bad(f"{tp.name}: the piece hashes do not match {f}")
        q = magnets.get(f)
        if not q:
            bad(f"index.html has no magnet link for {f}")
        else:
            if q.get("xt") != [f"urn:btih:{ih}"]:
                bad(f"magnet of {f}: xt {q.get('xt')} is not urn:btih:{ih}")
            if q.get("xl") != [str(ti.get(b"length"))]:
                bad(f"magnet of {f}: xl differs from the torrent's length")
            if gh not in q.get("ws", []):
                bad(f"magnet of {f}: no ws={gh}")
        # the eD2k link: name, size and hash (recomputed from the archive with --release)
        eds = [html.unescape(u) for u in re.findall(r'href="(ed2k://[^"]+)"', index)]
        mine = [u for u in eds if u.split("|")[2:3] == [f]]
        if len(mine) != 1:
            bad(f"index.html has {len(mine)} eD2k links for {f}, not one")
        else:
            parts = mine[0].split("|")
            if not re.fullmatch(r"ed2k://\|file\|[^|]+\|\d+\|[0-9A-F]{32}\|(s=https://[^|]+\|)*/", mine[0]):
                bad(f"eD2k link of {f} is not of the form ed2k://|file|name|size|HASH|/: {mine[0]}")
            if parts[3] != str(p.get("size")):
                bad(f"eD2k link of {f}: size {parts[3]} is not {p.get('size')}")
            if parts[4] != p.get("ed2k"):
                bad(f"eD2k link of {f}: hash differs from release.json")
            ws = [x[2:] for x in parts[5:] if x.startswith("s=")]
            if bool(ws) != bool(info.get("ed2k_web_source")):
                bad(f"eD2k link of {f}: web source present = {bool(ws)}, build option says {info.get('ed2k_web_source')}")
            if ws and ws != [gh]:
                bad(f"eD2k link of {f}: web source {ws} is not {gh}")
            if a.release and rel_pkgs.get(f):
                if parts[4] != ek.ed2k_hash(rel_pkgs[f]["path"]).hex().upper():
                    bad(f"eD2k link of {f}: the hash does not match the archive")
        if f'href="/torrents/{f}.torrent"' not in index:
            bad(f"index.html does not link /torrents/{f}.torrent")
    # torrents of older releases may stay in torrents/ (deploy.sh never deletes there): they only
    # have to parse
    if torrents_dir.is_dir():
        for tp in torrents_dir.iterdir():
            if tp.name in own:
                continue
            try:
                mt.bdecode(tp.read_bytes())
            except (ValueError, IndexError) as e:
                bad(f"torrents/{tp.name}: does not parse ({e})")

    check_text_rules(site)

    for m in problems:
        print("check: " + m)
    if problems:
        print(f"check: {len(problems)} problem(s) in {site}", file=sys.stderr)
        return 1
    print(f"check: {site} is fine: {len(files)} files, {total:,} bytes, {len(pages)} pages, "
          f"{len(info.get('packages', []))} torrents")
    return 0


if __name__ == "__main__":
    sys.exit(main())
