#!/usr/bin/env bash
# Downloads the pinned zig (the C/C++ cross compiler for the macOS and Windows collectors) into .toolchain/zig.
set -euo pipefail
cd "$(dirname "$0")/.."
V=0.17.1
SHA=3581863e3cbcfd0fce0efc682ce7e9e93da96668a977791d356a26d2a7e9b17a
[[ -x .toolchain/zig/zig && "$(.toolchain/zig/zig version)" == "$V" ]] && exit 0
mkdir -p .toolchain
curl -fsSLo .toolchain/zig.tar.xz "https://ziglang.org/download/$V/zig-x86_64-linux-$V.tar.xz"
echo "$SHA  .toolchain/zig.tar.xz" | sha256sum -c --quiet
rm -rf .toolchain/zig && mkdir .toolchain/zig
tar -xJf .toolchain/zig.tar.xz -C .toolchain/zig --strip-components=1
rm .toolchain/zig.tar.xz
echo "[zig] $(.toolchain/zig/zig version) in .toolchain/zig"
