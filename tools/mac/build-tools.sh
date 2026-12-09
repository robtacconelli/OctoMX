#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# tools/mac/build-tools.sh: the two build tools of the macOS workflow, without Homebrew.
#
# Homebrew stopped building bottles for macOS on Intel in September 2026: "brew install ccache bash"
# then compiles cmake, openssl and more from source and took over three hours on the Intel test
# machine. So both kinds of Mac get the tools the same way:
#   ccache  the universal program of the ccache release, checked against its SHA-256
#   bash 5  built from the GNU source (checked against its SHA-256); the scripts in tools/ need
#           bash 4 or newer and macOS has 3.2
# into toolchain/mac-tools (the workflow keeps that folder in a cache), and adds its bin folder to
# the PATH of the following steps. Runs with the bash 3.2 of macOS.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
DEST=$ROOT/toolchain/mac-tools
CCACHE_VERSION=4.14.4
CCACHE_SHA256=de1429cbcd37d761c5b01153aa99f6f7df7b9a6796d0bd6661bea72782954c72
BASH_VERSION_WANTED=5.3
BASH_SHA256=0d5cd86965f869a26cf64f4b71be7b96f90a3ba8b3d74e27e8e9d9d5550f31ba

mkdir -p "$DEST/bin" "$DEST/work"

# fetch <file> <sha256> <url>...: the first address that gives the right file
fetch() {
    file=$1; want=$2; shift 2
    for url in "$@"; do
        if curl -fsSL --retry 3 --connect-timeout 20 -o "$file" "$url"; then
            got=$(shasum -a 256 "$file" | awk '{print $1}')
            [ "$got" = "$want" ] && return 0
            echo "build-tools: wrong checksum from $url ($got)" >&2
        else
            echo "build-tools: could not download $url" >&2
        fi
    done
    return 1
}

if [ ! -x "$DEST/bin/ccache" ]; then
    fetch "$DEST/work/ccache.tar.gz" "$CCACHE_SHA256" \
        "https://github.com/ccache/ccache/releases/download/v$CCACHE_VERSION/ccache-$CCACHE_VERSION-darwin.tar.gz"
    tar xzf "$DEST/work/ccache.tar.gz" -C "$DEST/work"
    cp "$DEST/work/ccache-$CCACHE_VERSION-darwin/ccache" "$DEST/bin/ccache"
    chmod 755 "$DEST/bin/ccache"
fi

if [ ! -x "$DEST/bin/bash" ]; then
    fetch "$DEST/work/bash.tar.gz" "$BASH_SHA256" \
        "https://ftpmirror.gnu.org/gnu/bash/bash-$BASH_VERSION_WANTED.tar.gz" \
        "https://ftp.gnu.org/gnu/bash/bash-$BASH_VERSION_WANTED.tar.gz"
    tar xzf "$DEST/work/bash.tar.gz" -C "$DEST/work"
    (
        cd "$DEST/work/bash-$BASH_VERSION_WANTED"
        ./configure --prefix="$DEST" --disable-nls --without-bash-malloc > "$DEST/work/bash-configure.log" 2>&1
        make -j"$(sysctl -n hw.ncpu)" > "$DEST/work/bash-make.log" 2>&1
        cp bash "$DEST/bin/bash"
    ) || { tail -n 40 "$DEST/work/bash-configure.log" "$DEST/work/bash-make.log" 2>/dev/null; exit 1; }
fi
rm -rf "$DEST/work"

"$DEST/bin/ccache" --version | head -n1
"$DEST/bin/bash" --version | head -n1
if [ -n "${GITHUB_PATH:-}" ]; then
    echo "$DEST/bin" >> "$GITHUB_PATH"
fi
