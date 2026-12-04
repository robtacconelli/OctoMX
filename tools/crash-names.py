#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""[crash-1] Turns the stack of a problem report into function names.

    tools/crash-names.py <report.txt | -> [<folder with symbol files> ...]

The report (or crash.txt of a profile) says module + offset; the packages carry no names. The symbol
files of a release are in dist/OctoMX-<X.Y>-symbols/ (tools/release.sh, tools/release/fetch-mac.sh put
them there). Without a folder that one and build/release/symbols are searched. Only a symbol file whose
build id is the one of the report is used. Qt's functions come from the Qt the release was built with
(toolchain/qt). Needs llvm-symbolizer (toolchain/llvm-mingw or PATH).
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


def elf_id(path):
    out = subprocess.run(["readelf", "-n", str(path)], capture_output=True, text=True).stdout
    m = re.search(r"Build ID: ([0-9a-f]+)", out)
    return m.group(1) if m else ""


def pe_id(path):
    with open(path, "rb") as f:
        head = f.read(4096)
    pe = struct.unpack_from("<I", head, 0x3C)[0]
    return "%x-%x" % (struct.unpack_from("<I", head, pe + 8)[0], struct.unpack_from("<I", head, pe + 24 + 56)[0])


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
                if system == "windows" and start[:2] == b"MZ" and pe_id(f) == want:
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
    build = re.search(r"^build: ([a-z]+)-(\S+) ([0-9a-f-]+)\s*$", text, re.M)
    if not build:
        print("no crash in this report (no line \"build: ...\")", file=sys.stderr)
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
        for line in text.splitlines():
            m = FRAME.match(line)
            module = m and (program if m.group(3) == "octomx" else qt.get(m.group(3)))
            if not module:
                print(line)
                continue
            address = int(m.group(4), 16)
            if int(m.group(1)) > 0:
                address -= 1                        # the call, not the instruction after it
            args = [tool, "--obj=%s" % module, "--demangle", "--inlines", "--pretty-print", "--basenames"]
            if system == "windows":
                args.append("--relative-address")
            elif system == "macos":
                address += 0x100000000              # where a macOS program is linked to
                args.append("--default-arch=%s" % arch)
            out = subprocess.run(args + [hex(address)], capture_output=True, text=True).stdout.strip()
            print("%s%s %s +0x%s  %s" % (m.group(1), m.group(2), m.group(3), m.group(4),
                                         out.replace("\n", "\n" + " " * 30) if out else "?"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
