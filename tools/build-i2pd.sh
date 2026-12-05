#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build octomx-i2p, the I2P router OctoMX ships beside the program (src/i2p_router, around i2pd).
#
#   tools/build-i2pd.sh [linux] [win]     (default: both)
#   tools/build-i2pd.sh mac               (on a Mac, called by tools/mac/deps.sh)
#
# i2pd is fetched as the release named here and checked against the SHA-256 below. Needs the
# libraries of tools/build-third-party.sh (OpenSSL, zlib, the Boost sources). Result, about 10 MB:
#   third_party/i2pd/<linux|win|mac>/octomx-i2p[.exe], third_party/i2pd/LICENSE
# The build of OctoMX copies it next to octomx; without it OctoMX builds too, I2P then needs a
# router of the user's own. Works with the bash 3.2 of macOS.
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
I2PD_VER=3.0.0
I2PD_SHA256=3bebc9567658944d388c382fbec61b7bc583dfa9982028b42b96eeb354f79bd3

if [ "${1:-}" = version ]; then echo "$I2PD_VER"; exit 0; fi
if [ "${1:-}" = mac ]; then source "$ROOT/tools/mac/env.sh"; else source "$ROOT/toolchain/env.sh"; fi
JOBS=${JOBS:-8}
BOOST_VER=$(sed -n 's/^BOOST_VER=\([^ ]*\).*/\1/p' "$ROOT/tools/build-third-party.sh")
BOOST_SRC=$ROOT/third_party/src/boost-$BOOST_VER
TOP=$ROOT/third_party/i2pd
SRC=$TOP/src/i2pd-$I2PD_VER
TGZ=$TOP/src/i2pd-$I2PD_VER.tar.gz

[ -d "$BOOST_SRC/libs/program_options/src" ] || { echo "no Boost sources in $BOOST_SRC (tools/build-third-party.sh fetch)" >&2; exit 1; }
mkdir -p "$TOP/src"
[ -s "$TGZ" ] || { curl -fsSL --retry 3 -o "$TGZ.part" "https://github.com/PurpleI2P/i2pd/archive/refs/tags/$I2PD_VER.tar.gz"; mv "$TGZ.part" "$TGZ"; }
if command -v sha256sum > /dev/null; then GOT=$(sha256sum "$TGZ"); else GOT=$(shasum -a 256 "$TGZ"); fi
[ "${GOT%% *}" = "$I2PD_SHA256" ] || { echo "SHA-256 mismatch for $TGZ" >&2; exit 1; }
[ -f "$SRC/libi2pd/version.h" ] || tar -C "$TOP/src" -xzf "$TGZ"
cp "$SRC/LICENSE" "$TOP/LICENSE"

build() { # <platform> <prefix of the libraries> [cmake arguments]
  local t=$1 p=$2 bd=$TOP/build/$1; shift 2
  echo ">> octomx-i2p for $t (i2pd $I2PD_VER)"
  cmake -S "$ROOT/src/i2p_router" -B "$bd" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$bd/out" \
        -DI2PD_SRC="$SRC" -DBOOST_SRC="$BOOST_SRC" -DCMAKE_PREFIX_PATH="$p" \
        -DOPENSSL_ROOT_DIR="$p" -DOPENSSL_USE_STATIC_LIBS=ON -DZLIB_ROOT="$p" -DZLIB_USE_STATIC_LIBS=ON "$@" > "$bd.cmake.log" 2>&1 \
    || { tail -n 30 "$bd.cmake.log"; exit 1; }
  cmake --build "$bd" -j"$JOBS" > "$bd.build.log" 2>&1 || { grep -m5 -A5 -E 'error' "$bd.build.log"; exit 1; }
  cmake --install "$bd" --strip > "$bd.install.log" 2>&1 || { tail -n 10 "$bd.install.log"; exit 1; }
  mkdir -p "$TOP/$t"
  cp -f "$bd"/out/bin/octomx-i2p* "$TOP/$t/"
  [ "${KEEP_BUILD:-0}" = 1 ] || rm -rf "$bd"
  ls -l "$TOP/$t"
}

mkdir -p "$TOP/build"
[ $# -gt 0 ] || set -- linux win
for t in "$@"; do
  case "$t" in
    linux) build linux "$TP_LINUX" ;;
    win)   build win "$TP_WIN" -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/toolchain-win64.cmake" ;;
    mac)   build mac "$TP_MAC" "-DCMAKE_OSX_ARCHITECTURES=$MX_MAC_ARCHS" "-DCMAKE_OSX_DEPLOYMENT_TARGET=$MACOSX_DEPLOYMENT_TARGET" ;;
    *) echo "usage: $0 [linux] [win] | mac" >&2; exit 2 ;;
  esac
done
