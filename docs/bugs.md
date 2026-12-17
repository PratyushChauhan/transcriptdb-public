# Bug notes

One entry per fixed bug: what broke, the fix, and how often it happened. Newest first.

## 2026-11-14: opencode looked active although nobody used it

- **Broke:** the flow view showed opencode "new 3m ago" on archlinux and the MacBook. A background
  `opencode serve --service` (on archlinux since 5 Nov, likely started for T3 Code) bumps the home project's
  `project.time_active` whenever a client connects. The `project` table is re-read whole each pass, so every bump
  stored a new version of that row (~300 bytes): 8-9 per 2 hours per machine, no sessions or messages.
- **Fix:** a source can list columns to leave out (`ignore`); the opencode adapter leaves out
  `project.time_active`. A bump alone no longer makes a version; other column changes still do. Test in
  `test/capture.test.ts`. The first pass after the update stores each project row once more, without the column.
- **Frequency:** first occurrence; reported by the user from the flow view.

## 2026-11-14: archlinux showed every source as changed on every pass

- **Broke:** the flow view said every archlinux source changed "2m ago", although only Claude was in use. The
  server's local pass wrote `source_files.last_seen_at = now` for every source on every pass, changed or not.
  Collectors only stamp a file when they upload, so their rows were right.
- **Fix:** `last_seen_at` now means "new records last stored": both local passes and uploads keep the old value
  when nothing new was stored. Migration v3 backfills it from `max(records.observed_at)`. The view labels it
  "new … ago". Test in `test/flow.test.ts` (a re-sent batch keeps the time).
- **Frequency:** first occurrence; reported by the user from the flow view.

## 2026-11-14: the flow view showed working collectors as dead

- **Broke:** the MacBook and desktop cards were grey ("no heartbeat yet") with quiet edges, although both
  uploaded every 5 minutes. They run builds from before heartbeats, and the server's upload counter restarts
  with the server, so the view had no sign of their uploads.
- **Fix:** without a heartbeat, a collector card uses when its files were last stored (from the database):
  amber "uploading, old build" within 30 minutes, animated edges. "records since restart" in the first hour.
- **Frequency:** first occurrence; reported by the user right after the first deploy.

## 2026-11-14: 130 records kept older redaction rules after the v3 rescrub

- **Broke:** 130 archlinux records (claude, opencode) were stamped `redaction_version = 2`. The server ran its
  old v2 binary for a moment between the end of `rescrub` and the restart on the v3 binary, and its local pass
  stored them. A v3 dry run found no secret in them, so only the stamps were wrong.
- **Fix:** run `rescrub` again (it only updates the stamps here). Upgrade order: stop serve, replace the binary,
  run `rescrub`, start serve. The flow view now shows records under older rules on the "Secrets hidden" card.
- **Frequency:** first occurrence; found by the new flow view on its first run.

## 2026-11-14: a test wrote tokens into the real server.json

- **Broke:** `test/flow.test.ts` set `HOME` to a temp folder, but Bun's `homedir()` ignores a `HOME` change made
  at runtime. The test added 5 throwaway `mac` tokens to `~/.config/transcriptdb/server.json` and read the real
  Sentry DSN.
- **Fix:** `TRANSCRIPTDB_CONFIG` overrides the config folder; the test sets it. The 5 tokens were removed.
- **Frequency:** first occurrence; found during development, before any commit.

## 2026-11-14: the Windows collector would not have started at logon

- **Broke:** `install-service` on Windows used `schtasks /SC ONLOGON`. That needs admin rights, so it fails with
  "Access is denied" in a normal PowerShell. The task would also have kept a console window open, and its logs had
  nowhere to go.
- **Fix:** an `HKCU\Software\Microsoft\Windows\CurrentVersion\Run` entry that runs `conhost.exe --headless
  transcriptdb.exe collect --every 300 --log <file>` (no admin, no window). The new global `--log FILE` option
  appends log lines to a file. The setup script stops a running collector before it replaces the exe, hides the
  download progress bar (it makes `Invoke-WebRequest` very slow) and stops if `setup` fails.
- **Frequency:** first occurrence; found by code review before the first Windows onboarding. The fixed path worked on
  windows-desktop on 2026-11-14: first upload, then a background pass 5 minutes later.

## 2026-11-13: some API key formats were stored unredacted (redaction v3)

- **Broke:** an audit of the archive for ~40 key formats outside the rules found real keys in plain text:
  - an ElevenLabs key (`sk_` + 48 hex; no rule for it);
  - an Exa key written as `EXA_API_KEY=<uuid>` (the generic rule skips UUIDs);
  - values in env var lists such as `{"key":"BRAVE_API_KEY","value":"..."}` (Render/Vercel API calls). The key
    name is a JSON value there, so neither key/value rule saw it.
- **Fix:** rules `elevenlabs_api_key` and `env_var_field`; `generic_secret` accepts a UUID when the key name says
  API key. `REDACTION_VERSION` is 3. The new `rescrub` command re-redacts stored records. Tests in
  `test/redact.test.ts` (v3) and `test/rescrub.test.ts`.
- **Frequency:** first occurrence; found by a manual audit, not by `verify` (it only knows the current rules).
  About 250 hits across ~30 distinct secrets, all from archlinux sources. Rotate the keys: they also exist in the
  source transcripts and were sent to model providers.

## 2026-11-13: some Cursor chat databases could not be opened read-only on macOS

- **Broke:** `collect` on the MacBook logged `unable to open database file` for 3 of 17 Cursor CLI `store.db`
  files. They are WAL-mode databases with no `-wal` file next to them. On macOS, `bun:sqlite` uses the system
  SQLite, which does not open such a file read-only. (A WAL db in a folder that is not writable fails the same
  way on every OS, because no `-shm` file can be made.) Those chats were not uploaded; the collector retried
  every pass.
- **Fix:** `openReadonly` in `src/core/capture.ts` opens the file in place. If that fails, it copies the db and its
  `-wal` to a temp folder, opens the copy read-write, reads it, and deletes it. The first fix opened the copy
  read-only, which failed again on macOS. Test: "a WAL sqlite file in a read-only folder".
- **Frequency:** first occurrence; first macOS onboarding (3 files). Not seen on archlinux.

## 2026-11-13: empty `.env` value made the next line look like a secret

- **Broke:** in `KEY=\nNEXT_VAR...` (JSON-escaped newline), the `generic_secret` rule let a backslash in front of
  the value without needing a quote after it. It took the `n` of `\n` plus the next variable name as the value.
  Effect: a few variable names could be redacted by mistake (data loss, not a leak).
- **Fix:** backslashes before a value count only when they escape a quote (`(?:\\{0,7}["'])?`). Values that start
  with `[` are placeholders (e.g. an agent's own `[REDACTED_...]`). Tests in `test/redact.test.ts`.
- **Frequency:** first occurrence; found by `verify` on the first real import. Archive rebuilt from scratch.

## 2026-11-13: tokens in JSON nested inside a JSON string were not redacted

- **Broke:** `json_secret_field` and `generic_secret` allowed only one escaping backslash before a quote. Tool
  output that held a JSON config inside a JSON string (`\\\"access_token\\\": \\\"...`) kept real Discord, Google
  Drive and Fathom OAuth tokens in plain text.
- **Fix:** key/value rules accept up to 7 escaping backslashes. Test: "JSON nested in JSON strings".
- **Frequency:** first occurrence; found by `verify` on the trial import (75 hits in one session). The trial
  database was deleted; the real archive was built with the fix.

## 2026-11-13: key/value rules matched across line breaks

- **Broke:** `\s` around `=` and `:` matched newlines. In decoded text, `APIFY_TOKEN=` followed by a newline took
  the next line as the value. `verify` reported false alarms; the raw archive was not affected (newlines are
  escaped there).
- **Fix:** match only spaces and tabs (`[ \t]{0,3}`) around `=` and `:`.
- **Frequency:** first occurrence; 21 false alarms on the trial import.
