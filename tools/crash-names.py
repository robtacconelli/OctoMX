#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""[crash-1] Turns the stack of a problem report into function names.

    tools/crash-names.py <report.txt | -> [<folder with symbol files> ...]

The report (or crash.txt of a profile) says module + offset; the packages carry no names. The symbol
files of a release are in dist/OctoMX-<X.Y>-symbols/ (tools/release.sh, tools/release/fetch-mac.sh put
them there). Without a folder that one and build/release/symbols are searched. Only a symbol file whose
build id is the one of the report is used. Qt's functions come from the Qt the release was built with
(toolchain/qt). Needs llvm-symbolizer (toolchain/llvm-mingw or PATH).

[i77-618] A stall report in a log (lines "octomx: stall: ...", written when the window's thread stood still,
src/api/stall_watch.cpp) is read too: its "build:" line finds the symbol file, and each thread's frames
("module+0xoffset") are given one per line with their names. A log with several reports: the first build line counts.
"""
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
FRAME = re.compile(r"^([ \d]\d)([ ~]) (\S+) \+0x([0-9a-f]+)\s*$")
STALL = re.compile(r"octomx: stall: (.*)$")
STALL_FRAME = re.compile(r"(\S+)\+0x([0-9a-f]+)$")


def elf_id(path):
    out = subprocess.run(["readelf", "-n", str(path)], capture_output=True, text=True).stdout
    m = re.search(r"Build ID: ([0-9a-f]+)", out)
    return m.group(1) if m else ""


def pe_ids(path):
    """the build ids a Windows program can have: its link time and image size, as the crash file says them
    ("<TimeDateStamp>-<SizeOfImage>", src/api/crash_handler.cpp). [winquit-618] A symbol file of
    tools/release/pack-win.sh (llvm-objcopy --only-keep-debug) keeps the program's sections and its link time,
    but its image size counts the DWARF sections too: there the shipped program's size is the end of its
    own sections, plus the .gnu_debuglink section the shipped copy gets (it names the symbol file)."""
    with open(path, "rb") as f:
        head = f.read(4096)
        pe = struct.unpack_from("<I", head, 0x3C)[0]
        stamp = struct.unpack_from("<I", head, pe + 8)[0]
        symtab, nsyms = struct.unpack_from("<II", head, pe + 12)
        nsec, optsize = struct.unpack_from("<H", head, pe + 6)[0], struct.unpack_from("<H", head, pe + 20)[0]
        opt = pe + 24
        align, image = struct.unpack_from("<I", head, opt + 32)[0], struct.unpack_from("<I", head, opt + 56)[0]
        f.seek(opt + optsize)
        table = f.read(40 * nsec)
        strings = b""
        if symtab:
            f.seek(symtab + 18 * nsyms)
            strings = f.read(1 << 16)
    ids = {"%x-%x" % (stamp, image)}
    up = lambda n, a: (n + a - 1) // a * a
    end, debug = 0, False
    for i in range(nsec):
        raw = table[40 * i:40 * i + 8].rstrip(b"\0")
        name = strings[int(raw[1:]):].split(b"\0", 1)[0] if raw.startswith(b"/") and raw[1:].isdigit() else raw
        vsize, va = struct.unpack_from("<II", table, 40 * i + 8)
        if name.startswith(b".debug") or name.startswith(b".gnu_debug"):
            debug = True
            continue
        end = max(end, up(va + vsize, align))
    if debug and end:
        link = up(len(pathlib.Path(path).name.encode()) + 1, 4) + 4   # the debuglink: the file's name, padded, and its CRC
        ids |= {"%x-%x" % (stamp, end), "%x-%x" % (stamp, end + up(link, align))}
    return ids


def mac_ids(path):
    """the build ids of a Mach-O file (one per architecture)"""
    data = path.read_bytes()
    magic = struct.unpack_from(">I", data)[0]
    starts = [0]
    if magic == 0xCAFEBABE:
        n = struct.unpack_from(">I", data, 4)[0]
        starts = [struct.unpack_from(">I", data, 8 + 20 * i + 8)[0] for i in range(n)]
    ids = []
    for s in starts:
        if struct.unpack_from("<I", data, s)[0] != 0xFEEDFACF:
            continue
        pos = s + 32
        for _ in range(struct.unpack_from("<I", data, s + 16)[0]):
            cmd, size = struct.unpack_from("<II", data, pos)
            if cmd == 0x1B:
                ids.append(data[pos + 8:pos + 24].hex())
            pos += size
    return ids


def find_symbols(folders, system, want, unpacked):
    for folder in folders:
        if not folder.is_dir():
            continue
        for z in folder.glob("*.dSYM.zip") if system == "macos" else []:
            zipfile.ZipFile(z).extractall(unpacked)
        files = list(folder.rglob("*")) + list(pathlib.Path(unpacked).rglob("*"))
        for f in files:
            if not f.is_file():
                continue
            try:
                with open(f, "rb") as h:
                    start = h.read(4)
                if system == "linux" and start == b"\x7fELF" and elf_id(f) == want:
                    return f
                if system == "windows" and start[:2] == b"MZ" and want in pe_ids(f):
                    return f
                if system == "macos" and start in (b"\xca\xfe\xba\xbe", b"\xcf\xfa\xed\xfe") and want in mac_ids(f):
                    return f
            except (OSError, struct.error):
                continue
    return None


def main():
    if len(sys.argv) < 2 or sys.argv[1] in ("-h", "--help"):
        print(__doc__)
        return 2
    text = sys.stdin.read() if sys.argv[1] == "-" else pathlib.Path(sys.argv[1]).read_text(errors="replace")
    build = re.search(r"^build: ([a-z]+)-(\S+) ([0-9a-f-]+)\s*$", text, re.M) or \
        re.search(r"octomx: stall: build: ([a-z]+)-(\S+) ([0-9a-f-]+)\s*$", text, re.M)
    if not build:
        print("no crash and no stall report here (no line \"build: ...\")", file=sys.stderr)
        return 1
    system, arch, want = build.groups()
    version = re.search(r"^version: (\d+\.\d+)", text, re.M)
    folders = [pathlib.Path(a) for a in sys.argv[2:]] or [
        ROOT / "dist" / ("OctoMX-%s-symbols" % (version.group(1) if version else "")), ROOT / "build/release/symbols"]
    tool = shutil.which("llvm-symbolizer") or str(ROOT / "toolchain/llvm-mingw/bin/llvm-symbolizer")

    with tempfile.TemporaryDirectory() as unpacked:
        program = find_symbols(folders, system, want, unpacked)
        if program is None:
            print("no symbol file with the build id %s in %s" % (want, ", ".join(map(str, folders))), file=sys.stderr)
        else:
            print("symbols: %s" % program, file=sys.stderr)
        qt = {}
        for pattern in {"linux": ["toolchain/qt/*/gcc_64/lib/*.so.*", "toolchain/qt/*/gcc_64/plugins/*/*.so"],
                        "windows": ["toolchain/qt/*/llvm-mingw_64/bin/*.dll", "toolchain/qt/*/llvm-mingw_64/plugins/*/*.dll"]}.get(system, []):
            qt.update({p.name: p for p in ROOT.glob(pattern)})
        def module_of(name):
            if program is not None and name in ("octomx", "octomx.exe", program.name, program.stem):
                return program
            return qt.get(name)

        def names(module, address):
            args = [tool, "--obj=%s" % module, "--demangle", "--inlines", "--pretty-print", "--basenames"]
            if system == "windows":
                args.append("--relative-address")
            elif system == "macos":
                address += 0x100000000              # where a macOS program is linked to
                args.append("--default-arch=%s" % arch)
            return subprocess.run(args + [hex(address)], capture_output=True, text=True).stdout.strip()

        for line in text.splitlines():
            st = STALL.search(line)
            if st:                                  # [i77-618] a thread of a stall report: its frames, one per line
                words = st.group(1).split(" ")
                n = len(words)
                while n > 0 and (STALL_FRAME.match(words[n - 1]) or re.match(r"^0x[0-9a-f]+$", words[n - 1])):
                    n -= 1
                head, frames = " ".join(words[:n]), words[n:]
                print("stall: %s" % head)
                for i, f in enumerate(frames):
                    fm = STALL_FRAME.match(f)
                    module = fm and module_of(fm.group(1))
                    if not module:
                        print("  %2d %s" % (i, f))
                        continue
                    out = names(module, int(fm.group(2), 16) - (1 if i > 0 else 0))
                    print("  %2d %s  %s" % (i, f, out.replace("\n", "\n" + " " * 8) if out else "?"))
                continue
            m = FRAME.match(line)
            module = m and module_of(m.group(3))
            if not module:
                print(line)
                continue
            address = int(m.group(4), 16)
            if int(m.group(1)) > 0:
                address -= 1                        # the call, not the instruction after it
            out = names(module, address)
            print("%s%s %s +0x%s  %s" % (m.group(1), m.group(2), m.group(3), m.group(4),
                                         out.replace("\n", "\n" + " " * 30) if out else "?"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
