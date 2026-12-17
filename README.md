<img src="assets/icon.svg" width="64" height="64" alt="">

# transcriptDB

A permanent, secret-redacted archive of coding-agent transcripts (Cursor, Claude Code, Codex, OpenCode, Gemini),
with a searchable normalized layer. See [docs/PLAN.md](docs/PLAN.md) for the design.

```sh
bun install
bun src/cli.ts ingest            # capture new records from this machine, then normalize them
bun src/cli.ts stats             # per-adapter counts, archive size, redactions
bun src/cli.ts search "query"    # full-text search (FTS5 syntax)
bun src/cli.ts verify            # integrity, leftover-secret scan, rebuild spot-check
bun src/cli.ts rebuild           # re-derive sessions/messages/parts from the raw archive
bun test
```

## Server and collectors

```sh
scripts/dist.sh                                   # build binaries for linux/macOS/windows into the server's dist dir
transcriptdb install-service serve                # archlinux: systemd user unit, also ingests this machine every 5 min
tailscale serve --bg --https=7745 http://127.0.0.1:7745
transcriptdb onboard <hostname>                   # prints a one-time curl|sh (or irm|iex) line for the new machine
journalctl --user -u transcriptdb-serve -f        # server logs
```

- Database: `~/.local/share/transcriptdb/transcripts.db` (override with `--db` or `TRANSCRIPTDB_DB`).
- Redaction key: `~/.config/transcriptdb/redaction.key`. Copy it to every collector machine so tags match.
- Logs go to stderr; `LOG_LEVEL=debug` shows per-file detail.
