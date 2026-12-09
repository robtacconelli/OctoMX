#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# tools/i2p-tracker-check.py: which trackers inside I2P answer, through the router OctoMX brings.
#
#   tools/i2p-tracker-check.py --router build/linux/bin/octomx-i2p --data build/i2p-check [--wait-names 900] URL...
#   tools/i2p-tracker-check.py --sam 127.0.0.1:<port> URL...          (a router that runs already)
#
# Starts octomx-i2p with --any-client and its data folder (routers.su3 must be there: copy one from a
# profile's i2p folder), waits for its tunnels, then for every http:// tracker URL: the name through SAM
# (NAMING LOOKUP: .b32.i2p names are looked up in the network, other names in the router's address book,
# which downloads its subscription a few minutes after the first start), a stream to it and one announce
# of the free film Big Buck Bunny (info-hash of its public torrent, left=0, numwant=5) from a transient
# destination, then "stopped". Prints per tracker: the destination's b32 address, the answer (interval,
# peers, or the failure reason) and the time. udp:// URLs are listed as not checked. Nothing else is sent.
import argparse, base64, hashlib, os, random, socket, subprocess, sys, time, urllib.parse

BBB = bytes.fromhex("dd8255ecdc7ca55fb0bbf81323d87062db1f6d1c")   # Big Buck Bunny (Blender Foundation, CC BY)


def b32_of(dest_b64):
    raw = base64.b64decode(dest_b64.replace("-", "+").replace("~", "/"))
    return base64.b32encode(hashlib.sha256(raw).digest()).decode().lower().rstrip("=") + ".b32.i2p"


class Sam:
    def __init__(self, addr, timeout=120):
        host, port = addr.rsplit(":", 1)
        self.s = socket.create_connection((host, int(port)), timeout=timeout)
        self.f = self.s.makefile("rb")
        self.cmd("HELLO VERSION MIN=3.1 MAX=3.1")

    def cmd(self, line):
        self.s.sendall(line.encode() + b"\n")
        return self.f.readline().decode(errors="replace").strip()

    def close(self):
        try:
            self.s.close()
        except OSError:
            pass


def field(reply, name):
    for part in reply.split():
        if part.startswith(name + "="):
            return part[len(name) + 1:]
    return ""


def bdecode(data, i=0):
    c = data[i:i + 1]
    if c == b"i":
        e = data.index(b"e", i)
        return int(data[i + 1:e]), e + 1
    if c == b"l":
        i += 1
        out = []
        while data[i:i + 1] != b"e":
            v, i = bdecode(data, i)
            out.append(v)
        return out, i + 1
    if c == b"d":
        i += 1
        out = {}
        while data[i:i + 1] != b"e":
            k, i = bdecode(data, i)
            v, i = bdecode(data, i)
            out[k] = v
        return out, i + 1
    colon = data.index(b":", i)
    n = int(data[i:colon])
    return data[colon + 1:colon + 1 + n], colon + 1 + n


def announce(sam_addr, session, own_b64, dest, url, event):
    u = urllib.parse.urlsplit(url)
    peer_id = b"-OX0000-" + bytes(random.getrandbits(8) for _ in range(12))
    q = "info_hash=%s&peer_id=%s&port=6881&uploaded=0&downloaded=0&left=0&compact=1&numwant=5&ip=%s.i2p" % (
        urllib.parse.quote_from_bytes(BBB), urllib.parse.quote_from_bytes(peer_id), own_b64)
    if event:
        q += "&event=" + event
    path = (u.path or "/") + ("&" if "?" in (u.path or "") else "?") + q
    s = Sam(sam_addr)
    try:
        r = s.cmd("STREAM CONNECT ID=%s DESTINATION=%s SILENT=false" % (session, dest))
        if field(r, "RESULT") != "OK":
            return "no stream: " + r
        s.s.sendall(("GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: OctoMX\r\nConnection: close\r\n\r\n" % (path, u.hostname)).encode())
        body = b""
        while True:
            try:
                chunk = s.s.recv(65536)
            except socket.timeout:
                break
            if not chunk:
                break
            body += chunk
    finally:
        s.close()
    head, _, payload = body.partition(b"\r\n\r\n")
    status = head.split(b"\r\n", 1)[0].decode(errors="replace")
    if not payload:
        return "no answer (%s)" % (status or "nothing")
    try:
        d, _ = bdecode(payload)
    except Exception:
        return "%s, not bencoded: %r" % (status, payload[:60])
    if b"failure reason" in d:
        return "%s, failure: %s" % (status, d[b"failure reason"].decode(errors="replace"))
    peers = d.get(b"peers", b"")
    n = len(peers) // 32 if isinstance(peers, bytes) else len(peers)
    return "%s, interval %s, %d peers, complete %s, incomplete %s" % (status, d.get(b"interval"), n, d.get(b"complete"), d.get(b"incomplete"))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--router")
    ap.add_argument("--data")
    ap.add_argument("--sam")
    ap.add_argument("--wait-names", type=int, default=900, help="seconds to wait for the address book")
    ap.add_argument("urls", nargs="+")
    a = ap.parse_args()
    t0 = time.time()
    log = lambda m: print("[%5.0fs] %s" % (time.time() - t0, m), flush=True)
    proc = None
    sam = a.sam
    if not sam:
        os.makedirs(a.data, exist_ok=True)
        proc = subprocess.Popen([os.path.abspath(a.router), "--any-client"], cwd=a.data, stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        proc.stdin.write("datadir=.\nreseed.file=routers.su3\nnotransit\nbandwidth=256\n\n")
        proc.stdin.flush()
        tunnels = False
        while not tunnels:
            line = proc.stdout.readline()
            if not line:
                log("router ended")
                return 2
            if line.startswith("sam "):
                sam = "127.0.0.1:" + line.split()[1]
                log("SAM bridge on " + sam)
            if line.startswith("error"):
                log(line.strip())
            if line.startswith("state") and sam:
                st = dict(p.split("=", 1) for p in line.split()[1:])
                tunnels = int(st.get("in", 0)) >= 2 and int(st.get("out", 0)) >= 2
        log("tunnels up")
        # keep reading the router's lines, or it blocks on a full pipe
        import threading
        threading.Thread(target=lambda: [None for _ in proc.stdout], daemon=True).start()
    try:
        ctl = Sam(sam, timeout=600)
        session = "chk%d" % random.randrange(100000)
        r = ctl.cmd("SESSION CREATE STYLE=STREAM ID=%s DESTINATION=TRANSIENT SIGNATURE_TYPE=7" % session)
        if field(r, "RESULT") != "OK":
            log("no session: " + r)
            return 2
        own_b64 = field(ctl.cmd("NAMING LOOKUP NAME=ME"), "VALUE")
        log("session up, own destination %s" % b32_of(own_b64))
        results = []
        resolved = {}
        pending = []
        failed = {}
        for url in a.urls:
            u = urllib.parse.urlsplit(url)
            if u.scheme != "http":
                results.append((url, "-", "not checked: %s trackers over I2P are not supported by libtorrent" % u.scheme))
            else:
                pending.append(url)
        deadline = time.time() + a.wait_names
        while pending:
            for url in list(pending):
                host = urllib.parse.urlsplit(url).hostname
                look = Sam(sam)
                rr = look.cmd("NAMING LOOKUP NAME=%s" % host)
                look.close()
                if field(rr, "RESULT") == "OK":
                    resolved[url] = field(rr, "VALUE")
                    log("%s: found (%s)" % (host, b32_of(resolved[url])))
                    pending.remove(url)
                else:
                    failed[url] = field(rr, "RESULT")
            if not pending or time.time() >= deadline:
                break
            # a fresh router finds few lease sets and has an empty address book: both are asked again
            log("waiting for lease sets and the address book: %s" % ", ".join(urllib.parse.urlsplit(p).hostname for p in pending))
            time.sleep(60)
        for url in pending:
            host = urllib.parse.urlsplit(url).hostname
            if host.endswith(".b32.i2p"):
                results.append((url, host, "no lease set found (%s)" % failed.get(url, "?")))
            else:
                results.append((url, "-", "name not found in the address book"))
        for url, dest in resolved.items():
            t = time.time()
            res = announce(sam, session, own_b64, dest, url, "started")
            took = time.time() - t
            if not res.startswith("no "):
                announce(sam, session, own_b64, dest, url, "stopped")
            results.append((url, b32_of(dest), "%s (%.0f s)" % (res, took)))
            log("%s: %s" % (url, results[-1][2]))
        print("\nRESULTS")
        for url, b32, res in results:
            print("%s\n    %s\n    %s" % (url, b32, res))
        ctl.close()
    finally:
        if proc:
            proc.stdin.close()
            proc.wait(timeout=30)
    return 0


if __name__ == "__main__":
    sys.exit(main())
