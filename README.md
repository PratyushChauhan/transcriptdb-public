<img src="assets/icon.svg" width="64" height="64" alt="">

# transcriptDB

A permanent, secret-redacted archive of coding-agent transcripts (Cursor, Claude Code, Codex, OpenCode, Gemini),
with a searchable normalized layer. See [docs/PLAN.md](docs/PLAN.md) for the design.

It is one C++23 binary, `transcriptdb` (ported from the Bun/TypeScript version; see
[docs/cpp-port.md](docs/cpp-port.md)). Building needs CMake 3.28+, Ninja and clang. The first configure downloads
the pinned dependencies.

```sh
cmake --preset dev && cmake --build --preset dev   # build/dev/transcriptdb
ctest --preset dev                                 # the tests of every module
clang-tidy -p build/dev src/core/text.cpp          # lint the files you changed: must print no warnings
build/dev/transcriptdb ingest            # capture new records from this machine, then normalize them
build/dev/transcriptdb stats             # per-adapter counts, archive size, redactions
build/dev/transcriptdb search "query"    # full-text search (FTS5 syntax)
build/dev/transcriptdb verify            # integrity, leftover-secret scan, rebuild spot-check
build/dev/transcriptdb rebuild           # re-derive sessions/messages/parts from the raw archive
```

Cross builds use zig (presets `linux-x64`, `darwin-arm64`, `darwin-x64`, `windows-x64`). The Windows tests run under
wine; set `WINEPATH` to the folder of a Windows `curl.exe` to run the curl tests too.

```sh
scripts/zig.sh                                     # once: the pinned zig, in .toolchain/zig
cmake --preset windows-x64 && cmake --build --preset windows-x64 -j 4
WINEDEBUG=-all wine build/windows-x64/test_text.exe
```

## Server and collectors

```sh
scripts/dist.sh                                   # cross-build (zig), test, then publish to the server's dist dir
transcriptdb install-service serve                # archlinux: systemd user unit, also ingests this machine every 5 min
tailscale serve --bg --https=7745 http://127.0.0.1:7745
transcriptdb onboard <hostname>                   # prints a one-time curl|sh (or irm|iex) line for the new machine
journalctl --user -u transcriptdb-serve -f        # server logs
```

- Database: `~/.local/share/transcriptdb/transcripts.db` (override with `--db` or `TRANSCRIPTDB_DB`).
- Redaction key: `~/.config/transcriptdb/redaction.key`. Copy it to every collector machine so tags match.
- Logs go to stderr; `LOG_LEVEL=debug` shows per-file detail.
