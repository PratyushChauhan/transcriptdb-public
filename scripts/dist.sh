#!/usr/bin/env bash
# Builds standalone transcriptdb binaries for every collector platform and publishes them to the server's dist dir.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=${TRANSCRIPTDB_DIST:-$HOME/.local/share/transcriptdb/dist}
mkdir -p dist "$OUT"
for t in linux-x64 darwin-arm64 darwin-x64 windows-x64; do
  ext=""; [[ $t == windows-* ]] && ext=".exe"
  echo "[dist] building bun-$t"
  # --sourcemap embeds source maps, so stack traces (and Sentry issues) point at src/ lines.
  bun build --compile --minify --sourcemap --target="bun-$t" src/cli.ts --outfile "dist/transcriptdb-$t$ext" >/dev/null
done
cp dist/transcriptdb-*-x64 dist/transcriptdb-*-arm64 dist/transcriptdb-*.exe "$OUT/"  # .map files are embedded already
ls -la "$OUT"
