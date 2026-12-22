# transcriptdb plan

A self-hosted, permanent store for coding-agent transcripts (Claude Code, Codex, Cursor, OpenCode, Gemini),
collected from every machine on the tailnet. The data should be complete and faithful enough to train a model on later.

## Decisions

| Topic | Decision |
|---|---|
| Server | `archlinux` (100.x.y.z), reachable only over Tailscale |
| Scope | All agents and all transcript sources from v1 |
| Purpose | Long-term storage first. Possible later uses: training data, search, analytics |
| Machines | archlinux (server), macbook-air (Cursor CLI + Claude) and windows-desktop (Windows). backup-server is not collected (decided 2026-11-14). Anything from a coding session on a collected machine is included |
| Secrets | Credentials are redacted at import, before data leaves the source machine. Personal details (emails, names) are **not** redacted |
| Completeness | Lossless: every source record is kept, including Cursor's tree nodes |
| Stack | C++23 (CMake + Ninja), SQLite with FTS5, zstd, PCRE2, cpp-httplib; outbound HTTP runs the system `curl`. Ported from Bun 1.4 + TypeScript; the database, CLI output, logs and wire formats stay the same ([cpp-port.md](cpp-port.md)) |
| Distribution | One binary with subcommands (`serve`, `collect`, `ingest`, `export`, `verify`); `scripts/dist.sh` cross-compiles the `linux-x64`, `darwin-arm64`, `darwin-x64` and `windows-x64` presets with zig (`windows-x64` for the desktop, `darwin-arm64` for the MacBook), runs the Linux and Windows (wine) tests, then publishes |

## Source inventory (archlinux, measured 2026-11-13)

| Source | Location | Format | On disk | Dates |
|---|---|---|---|---|
| **Cursor CLI** (main tool) | `~/.config/cursor/chats/<workspace>/<chat>/store.db` and `~/.config/cursor/acp-sessions/*/store.db` | SQLite: `meta` (hex JSON, `latestRootBlobId`) + `blobs` (sha256 id -> JSON message or binary tree node) | 5.3 GB in 532 chats (1.9 GB message JSON, 3.4 GB tree nodes) | Jun 13 - Oct 30 |
| Cursor CLI transcripts | `~/.cursor/projects/*/agent-transcripts/<id>/<id>.jsonl` | Incomplete JSONL: user/assistant text and tool calls only; no tool results, reasoning, timestamps or model | 75 MB, 475 files | Jun 13 - Nov 5 |
| Cursor SDK (via T3) | `~/.cursor/projects/*/sdk-agent-store/*.db` | SQLite, not yet examined | 193 MB, 18 DBs | |
| Cursor IDE | `~/.config/Cursor/User/globalStorage/state.vscdb` | VS Code key-value SQLite | 155 MB | |
| Claude Code | `~/.claude/projects/<cwd>/<id>.jsonl` and `<id>/subagents/*.jsonl`, `<id>/tool-results/` | Append-only JSONL with about 20 record types; messages form a tree via `parentUuid` | 140 MB, 70 + 42 subagent files | Nov 5 - 13 (older sessions already deleted) |
| Codex | `~/.codex/sessions/YYYY/MM/DD/rollout-*.jsonl` | JSONL: `{timestamp, type, payload}` | 180 MB, 221 files | Feb 13 - Jul 17 |
| OpenCode | `~/.local/share/opencode/opencode.db` | SQLite: `session` / `message` / `part` | 497 MB, 192 sessions | |
| Gemini CLI | `~/.gemini/tmp/<hash>/chats/session-*.json` and newer `.jsonl` | Old: full JSON rewritten on each save. New: JSONL | small | |
| Prompt histories | `~/.claude/history.jsonl`, `~/.codex/history.jsonl`, `~/.config/cursor/prompt_history.json` | JSONL / JSON | < 2 MB | |

The MacBook isn't measured yet. Expected macOS paths, to confirm in Phase 2: Claude `~/.claude/projects`; Cursor CLI
`~/.cursor/chats` (macOS doesn't use `~/.config`); Cursor IDE
`~/Library/Application Support/Cursor/User/globalStorage/state.vscdb`.

About 6.5 GB on disk on archlinux today. Deduplication and zstd should shrink this a lot; Phase 1 will measure by how much.

**Never collected:** credentials (`auth.json`, `.credentials.json`, `oauth_creds.json`, `mcp-oauth-tokens*`), caches,
logs (`logs_2.sqlite`), extensions/plugins, shell snapshots and `session-env` (these contain environment dumps).

Cursor's 34k reasoning blocks are mostly unreadable: 3.9k have plaintext, the rest carry only an encrypted signature, and
another 6.6k are `redacted-reasoning`. They are stored as-is but flagged as opaque.

## Architecture

```
 archlinux (server)    macbook-air         backup-server      windows-desktop (Windows)
 [collect] -> local    [collect (arm64)]   [collect]          [collect.exe]
        \                   |                  |                   /
         `---------- HTTPS over tailnet (tailscale serve) --------'
                               v
                  transcriptdb serve  (archlinux)
                  |- chunks       redacted source records packed into ~4 MB zstd frames
                  |- records      index: one row per source record (lossless copy)
                  |- normalized   sessions / messages / parts (rebuildable)
                  |- parts_fts    full-text search
                  `- (later) web UI, MCP search, training export
```

## Storage design

Keep the original records and build clean tables from them. The original layer is the permanent archive.
The normalized layer can always be rebuilt from it (`transcriptdb rebuild`), so parser fixes never require re-collecting.

```
machines      (id, hostname, os)
source_files  (id, machine_id, adapter, kind, path, cursor, last_seen_at)
chunks        (id, data zstd, raw_size, n)                   -- ~4 MB of records per zstd frame
records       (id, source_file_id, key, seq, sha256, chunk_id, off, len, observed_at, redaction_version)
redactions    (record_id, rule, tag)                         -- what was removed, never the secret
sessions      (id, source_file_id, agent, external_id, parent_external_id, cwd, git_branch, title, model,
               agent_version, started_at, ended_at, meta)
messages      (id, session_id, seq, external_id, parent_external_id, role, model, created_at, usage, meta, record_id)
parts         (id, message_id, idx, kind, tool_name, tool_call_id, text, data, opaque)
parts_fts     FTS5 over parts.text (kept in sync by triggers)
```

- A record is one source line (JSONL), one file version (whole files), or one table row (SQLite, encoded as
  `{t, r}` with BLOBs as `$utf8`/`$b64` and Cursor's hex JSON as `$hexjson`). `key` identifies it at the source
  (byte offset, `table:pk`); `(source_file_id, key, sha256)` is unique, so re-reads are free and in-place updates
  keep every version.
- Records are packed into chunks instead of being compressed one by one. Cursor writes each conversation snapshot
  as a near-copy of the previous one, and Claude lines repeat heavily; a 4 MB zstd frame captures that redundancy.
- Projects (one repo across machines via its git remote) are deferred; sessions keep `cwd`, `git_branch` and,
  for Codex, the git remote in `meta`.

- `kind`: text | reasoning | tool_call | tool_result | image | file | system | summary | data.
- `parent_external_id` on messages preserves Claude's branches, rewinds and compactions; on sessions it links
  subagents to their parent.
- Keep the full context the model saw: Claude `api-request-blob` (system prompt + tool definitions), Codex
  `base_instructions` / `turn_context`, Cursor `system` messages. These are the most valuable parts for training,
  and deduplication makes them cheap to keep.

## Source adapters

Each adapter (`src/adapters/`) has `discover()` (find sources for this platform) and, unless the source is
raw-only, `normalize(records)` (build sessions, messages and parts). Readers (`src/core/capture.cpp`) come in three types:

| Reader | Sources | Cursor |
|---|---|---|
| Append-only JSONL | Claude, Codex, Gemini (new), Cursor transcripts, histories | `(inode, byte offset)`; only complete lines |
| Whole file | Gemini (old), Claude tool-results/workflows, OpenCode diffs, prompt history | `(mtime, size)`; each content version kept |
| SQLite | Cursor CLI, Cursor SDK, Cursor IDE, OpenCode | db + WAL mtime; tables over 5,000 rows read by `time_updated` or rowid; an adapter can leave out columns that change without new content (OpenCode `project.time_active`) |

Source databases are opened read-only. Notes per source:

- **Cursor CLI**: store every blob, both JSON messages and binary nodes, so the archive stays lossless. Blob ids are
  sha256 of the content. A root node lists one context window's message ids in protobuf field 1; field 13 points to
  other roots (likely subagents) and field 21 holds `(cwd, branch)`. Compaction starts a new window holding only a
  summary plus recent turns, so the latest root alone covers about a quarter of the messages in a long chat; the full
  history is the union of all roots. Roots that share a non-system message form one conversation (others become
  subagent sessions), and messages are ordered by blob rowid, which is creation order (it agrees with in-root
  order for 95% of adjacent pairs; the rest are compaction). `meta.blobEncryptionKey` is redacted. The incomplete
  `agent-transcripts` JSONL is normalized too, flagged `lossy`.
- **Cursor SDK and Cursor IDE**: captured raw; normalizers still to write (`run_events`; `composerData`/`bubbleId`).
- **OpenCode**: v1 tables are primary; the 7 sessions that exist only in the v2 schema come from `session_message`.
  Account and credential tables are never read.
- **Claude**: subagent files become sessions whose parent is the main session. Spilled `tool-results/` files are
  captured raw (inlining them into tool results is still to do).
- **Codex**: the envelope type plus `payload.type` decides the part kind; `event_msg` duplicates `response_item`, so
  keep both raw and normalize only one.

## Secret redaction

- **Runs in the collector**, so secrets never reach the server, backups or exports.
- **Credentials only.** Personal details such as emails, names and phone numbers are kept (decided 2026-11-13).
- **Precise rules only**, adapted from gitleaks' default ruleset: known key prefixes (`sk-ant-`, `sk-`/`sk-proj-`,
  `ghp_`/`github_pat_`, `AKIA`, `AIza`, `xox[bap]-`, `sk_live_`, ...), PEM private keys, JWTs,
  `Authorization: Bearer`, URLs and connection strings with passwords, and `KEY=`/`TOKEN=`/`SECRET=`/`PASSWORD=`
  assignments.
- **No generic high-entropy detector.** It would destroy commit SHAs, UUIDs and hashes, which matter for training.
  A redaction is permanent, so false positives are permanent too. The keyword rule (`KEY=value`) only fires when
  the value looks random: 16+ chars, 2+ digits and 2+ letters, entropy of at least 3.5 bits, and not a camelCase
  identifier or UUID. A UUID counts only when the key name says API key (`EXA_API_KEY=<uuid>`): some providers
  use UUIDs as keys.
- **Env var lists in JSON** (Render, Vercel and similar APIs): the `value` of `{"key":"X_API_KEY","value":"..."}`
  is redacted when the key name contains KEY, TOKEN, SECRET or PASSWORD (v3).
- **JSON-aware:** rules run on raw JSON text with a word boundary that also treats `\n`, `\t`, `\r` and `\"` as
  separators. If a replacement would break the JSON, the record is redacted value by value instead.
- **Binary-safe:** inside binary data (Cursor's protobuf nodes) a secret is overwritten with a marker of the same
  byte length, so length prefixes stay valid.
- **Consistent tags:** `<REDACTED:anthropic_api_key:3f9a2c1b>`, where the suffix is an HMAC of the secret under a
  local key. The same secret gets the same tag everywhere, which keeps conversations readable and links repeated
  leaks, without storing the value.
- **Versioned rules:** each record stores the `redaction_version` it was checked with (now 3).
  `transcriptdb rescrub [--dry-run]` applies new rules to stored records: it rewrites only the chunks that change,
  re-normalizes the affected sources, and must run with `serve` stopped. Run `VACUUM` afterwards so the old pages
  leave the database file. Redaction can always be tightened later but never undone.
- **Audit (2026-11-13):** a scan for ~40 key formats the rules did not know found real ElevenLabs, Exa, Brave
  Search, Browser Use, Langfuse and PostHog keys plus hex tokens in env var JSON. v3 covers them.

## Collectors and transport

As built: `transcriptdb onboard <host>` creates a token (only its sha256 is stored, in `~/.config/transcriptdb/server.json`)
and a one-time setup script at `/v1/onboard/<code>.sh|.ps1` (deleted on first fetch, 24h expiry). The script downloads
the right binary from `/v1/dist/`, runs `setup` (token + redaction key), does a first `collect`, and installs the
service. Collectors poll every 5 minutes and upload ~8 MB zstd batches to `POST /v1/ingest`; the server normalizes a
source once its final batch arrives. All database writes take one in-process lock in arrival order (`FifoMutex`); the
local pass takes it once per source, so an upload does not wait for the rest of the pass.

- One collector per machine (systemd user service on Linux; launchd agent on macOS; on Windows an `HKCU\…\Run` logon entry that starts
  `conhost --headless` with no window and no admin rights, logging to `%LOCALAPPDATA%\transcriptdb\transcriptdb-collect.log`). It watches the source paths
  and sends batches to `POST /v1/ingest`.
- A cursor advances only after the server acknowledges the batch. If archlinux is off or asleep, the source files act
  as the buffer and the collector catches up later. Sending the same data twice is harmless.
- `tailscale serve` provides HTTPS at `https://archlinux.<tailnet>.ts.net`. Collectors also send a per-machine
  token, because tagged devices don't get Tailscale identity headers.
- Set `cleanupPeriodDays` high on every machine so the source files last longer than any collector outage.

## Flow view and Sentry

As built (2026-11-14):

- **Flow view** at `GET /` on the server (`https://archlinux.<tailnet>.ts.net:7745/`). A pannable, zoomable canvas:
  machines → Upload / Local pass → Secrets hidden → Records → Sessions → Search index. Each card has a status
  (ok, quiet, needs a look, failing); edges animate when data moved in the last 10 minutes; click a card for
  details (failing sources and their errors, redaction hits by rule, sources not yet normalized). Cards can be
  dragged; positions stay in the browser. It polls `GET /v1/flow` every 10 s (counts, names and paths only, no
  transcript text, no auth: tailnet only; cached 10 s).
- **Heartbeats:** after each pass a collector posts its result (sources, records, failures with errors) to
  `POST /v1/heartbeat`. Heartbeats are kept in memory; until a collector's next pass (or for collectors built
  before heartbeats) its card is judged by when its files were last stored: amber "uploading, old build" when
  that was in the last 30 minutes, grey otherwise. Upload counts restart with the server ("records since
  restart" in the first hour).
- **Sentry** (project `doppl/transcriptdb-server`, DSN in `server.json` as `sentryDsn`, or `$SENTRY_DSN`). Only
  the server talks to Sentry; collectors report through it:
  - every `log.error` becomes an issue; collector failures arrive as `[collect] source failed on collector` with
    `host` and `adapter` tags;
  - every log line goes to Sentry Logs;
  - one cron monitor per machine (`collect-<host>`, `ingest-archlinux`), so Sentry alerts after two missed or
    failed passes, including when the server itself is down;
  - tracing at `$SENTRY_TRACES_SAMPLE_RATE` (0.1), sent as classic transactions; the flow view's polling is not
    traced;
  - no request bodies, headers, query strings or user info; events, logs, check-ins and transactions pass through
    the redaction rules.
- The C++ server sends envelopes with `curl` and has no Sentry SDK, so issues have no stack traces. The log scope,
  message and fields name the failing code ([cpp-port.md](cpp-port.md), "Ops module").

## Durability

- Continuous replication with Litestream to backup-server over SFTP on the tailnet. An encrypted off-site copy
  (e.g. R2) is optional.
- `transcriptdb verify` re-hashes blobs, checks that every record resolves, and compares counts with the sources.
  Runs weekly.
- Schema migrations are versioned and never edit the original layer.

## Training export (later)

`transcriptdb export --format jsonl|parquet --agent ... --model ... --since ...` writes one session per row in
OpenAI-chat style (system, tools, messages with tool calls and results). Each row includes provenance: agent and version,
model, machine, project, timestamps, `redaction_version`, and flags for opaque reasoning.

## Phases

| Phase | Scope | Done when |
|---|---|---|
| **0. Prevent data loss** | Set `cleanupPeriodDays` on all machines. Make a one-off cold snapshot of every path above with `tar` + `zstd`. The snapshot is unredacted and stays local; delete it after Phase 1 is verified. | **Done on archlinux 2026-11-13:** `cleanupPeriodDays: 3650`; `~/archive/transcripts-snapshot-20261113-190621.tar.zst` (7.3 GB -> 552 MB, 553 SQLite DBs copied via the backup API). MacBook, backup-server and desktop still to do. |
| **1. Core, local** | Schema, chunked record store, redaction, all adapters (Cursor CLI first: it's the main dataset and the hardest format), CLI `ingest/rebuild/stats/search/verify` | **Done on archlinux 2026-11-13:** 1,932 sources, 773,855 records, 1,826 sessions, 263,057 messages. 7.69 GB raw -> 844 MB archive (2.06 GB db with search index). Message counts match the sources; `verify` passes: hashes, zero secret patterns, no rebuild drift. Cursor IDE + SDK stay raw only (not needed; #1 closed). Still to do: inline Claude `tool-results/` (#2), per-session OpenCode normalize (#3). |
| **2. Network** | `serve` behind `tailscale serve`, `collect` (polls every 5 min), systemd units, launchd agent (macOS), Windows `.exe`, one-time onboarding scripts | **Server live on archlinux 2026-11-13:** systemd user unit `transcriptdb-serve` (also imports archlinux every 5 min), `https://archlinux.<tailnet>.ts.net:7745`. Collector path tested end to end locally. **MacBook onboarded 2026-11-13** (launchd agent, 181 sources). **Windows desktop onboarded 2026-11-14** (HKCU Run entry + `conhost --headless`; Claude, Cursor IDE, Cursor transcripts, history). backup-server is not onboarded: not needed. |
| **3. Durability + export** (#4) | Litestream, scheduled `verify`, `export` to JSONL and Parquet | Restore drill passes from the backup-server replica |
| **4. Extras** | Web UI (flow view done 2026-11-14), MCP search for agents, usage/cost dashboards, semantic search | |

## Layout

```
src/
  core/        text, json, log, platform (fs, processes, curl), db + schema, chunk store, redaction, capture,
               normalize, config, sentry
  adapters/    claude, codex, cursor (CLI, transcripts, SDK, IDE), gemini, opencode; adapters.cpp: the list + history
  ingest.cpp   local passes, collector batches, rebuild, rescrub
  collect.cpp  collector passes; uploader.cpp sends the batches
  server.cpp   HTTP API (cpp-httplib); flow.cpp + ui/flow.html: flow view
  service.cpp  systemd unit, launchd agent, Windows logon entry
  main.cpp     subcommands
tests/         one doctest executable per module
cmake/         pinned dependencies, zig cross toolchain
scripts/       dist.sh (cross-build, test, publish), zig.sh (pinned zig)
docs/          PLAN.md, cpp-port.md (port contract and deviations), public-snapshot.md (public repo), bugs.md
```

The Bun/TypeScript version was removed after the port. Commit `349cb80` holds it; [cpp-port.md](cpp-port.md) says
how to run it as the oracle.

## Open items

Follow-ups were tracked as GitHub issues in the original private repository, so `#N` references point there.


1. The macOS source paths are confirmed by the MacBook onboarding. The Windows paths for Claude, Cursor IDE and
   history are confirmed by the desktop onboarding (2026-11-14).
