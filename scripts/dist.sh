#!/usr/bin/env bash
# Cross-builds standalone transcriptdb binaries for every collector platform (the zig presets in CMakePresets.json),
# runs the unit tests built with the same toolchain, then publishes the binaries to the server's dist dir.
# Set WINEPATH to the bin folder of a Windows curl to run the curl tests under wine too (they skip without it).
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=${TRANSCRIPTDB_DIST:-$HOME/.local/share/transcriptdb/dist}
JOBS=4  # this host shares 13 GB with the live server, and one -O3 compile takes up to 1 GB (sqlite3.c)
TESTS=$(cd tests && for f in *_test.cpp; do printf 'test_%s ' "${f%_test.cpp}"; done)
WINE=$(command -v wine || true)
mkdir -p "$OUT"
scripts/zig.sh

# Runs every unit test of a preset; on the first failure prints its output and stops. Args: preset, exe suffix, runner.
run_tests() {
  local t=$1 ext=$2
  shift 2
  for x in $TESTS; do
    echo "[dist] testing $t: $x"
    if ! "$@" "build/$t/$x$ext" >"build/$t/$x.log" 2>&1; then
      cat "build/$t/$x.log"
      echo "[dist] $x failed on $t; nothing published"
      exit 1
    fi
  done
}

for t in linux-x64 darwin-arm64 darwin-x64 windows-x64; do
  targets=transcriptdb
  # Tests run on this host for linux-x64, and for windows-x64 under wine; the macOS tests would need a Mac.
  if [[ $t == linux-x64 || ($t == windows-x64 && -n $WINE) ]]; then targets="transcriptdb $TESTS"; fi
  echo "[dist] building $t: $targets"
  # --fresh: a build dir keeps the compiler of its first configure, and the zig target (with the macOS floor) is in
  # that compiler wrapper, so a changed preset would not apply. zig caches compiles, so the rebuild stays short.
  cmake --preset "$t" --fresh >/dev/null
  # shellcheck disable=SC2086  # $targets is a list of target names, split on purpose
  cmake --build --preset "$t" -j "$JOBS" --target $targets >/dev/null
done
run_tests linux-x64 ""
if [[ -n $WINE ]]; then
  run_tests windows-x64 .exe env WINEDEBUG=-all "$WINE"
else
  echo "[dist] wine not found: skipping the windows-x64 tests"
fi
for t in linux-x64 darwin-arm64 darwin-x64 windows-x64; do
  ext=""; [[ $t == windows-* ]] && ext=".exe"
  # Copy to a temp name, then rename: a download in progress keeps reading the old file, whole.
  cp "build/$t/transcriptdb$ext" "$OUT/.transcriptdb-$t$ext.tmp"
  mv -f "$OUT/.transcriptdb-$t$ext.tmp" "$OUT/transcriptdb-$t$ext"
done
ls -la "$OUT"
