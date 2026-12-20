# Bug notes

One entry per fixed bug: what broke, the fix, and how often it happened. Newest first.

## 2026-12-19: GitGuardian failed PR #19 on fake secrets in a test

- **Broke:** `tests/capture_test.cpp` had a fake apiKey (20 chars) and a fake password (its first 16 chars) as
  whole string literals, and the password JSON as one hex literal. GitGuardian reported 2 findings on PR #19
  (Generic High Entropy Secret, Generic Password). gitleaks and detect-secrets also found the hex literal. All 105
  secret-shaped values in the PR were checked: each is made up, and none occurs in real transcript data.
- **Fix:** the test builds the values from parts (`kFake16`, `kFake20`) and the hex with `text::hex_encode`. One
  expected output also uses `kGhp` now, not a whole fake GitHub token. The runtime bytes do not change, so the
  golden tags stay the same.
- **Frequency:** first occurrence; found by the GitGuardian check on PR #19.

## 2026-12-18: 1,100 idle connections made the server's local pass fail with EMFILE

- **Broke:** keep-alive parking (the fix for "32 idle keep-alive connections") removed the only cap on open
  connections. With the soft limit of 1,024 descriptors of a systemd user service, 1,100 idle connections took
  every descriptor, and the local ingest pass failed with EMFILE.
- **Fix:** on POSIX, the accept handler closes a new connection whose descriptor is 768 or higher, so files and
  SQLite keep 256 descriptors. The refusal is logged at the 1st, 2nd, 4th, 8th... time: a client that reconnects at
  once made 25,698 log lines in 40 s before that, and 15 after. With 1,100 connections held, the server stays at 768
  descriptors, the local pass stores all new records and logs no EMFILE (`build/scratch/check-review/bin/fdrun.sh`).
- **Frequency:** first occurrence; found by the review of the fix round before release.

## 2026-12-18: an upload held the db lock while it waited for the flow view

- **Broke:** the server noted each upload in the flow view and logged `[serve] batch stored` with the db lock held.
  `Flow::snapshot` holds the flow mutex during its SQL (about 1 s on the live db), so an upload, and every writer
  behind it, could wait for a flow view. TS notes and logs after `withDb` returns.
- **Fix:** `store_batch` returns the event and the log data, and `upload` records them after it releases the lock.
- **Frequency:** first occurrence; found by the review of the fix round before release.

## 2026-12-18: the idle-limit test failed on 8 of 19 wine runs

- **Broke:** "the idle limit ends a silent request but not a slow one" (`tests/platform_test.cpp`) used a 1 s idle
  limit with 1 byte each 250 ms. Under wine, curl's speed check sometimes saw a 1 s gap and ended the slow request.
  `dist.sh` stops on any test failure, so a release could fail at random.
- **Fix:** a 2 s idle limit and 20 bytes over 5 s. Passed 10 of 10 runs (5 wine, 5 Linux).
- **Frequency:** recurring in test runs (8 of 19 wine runs); found by the fix round.

## 2026-12-18: the C++ server kept 3.7 GB after large uploads

- **Broke:** during a full-home upload test, the C++ `serve` (pre-release port) grew to 3.7 GB RSS and stayed
  there. Normalizing a big source (OpenCode, 101k records) needs about 1.1 GB, and glibc kept the freed memory in
  each worker thread's arena, so every worker that handled a large batch held its own peak.
- **Fix:** the server limits glibc to 2 malloc arenas and calls `malloc_trim(0)` after each upload and each local
  ingest pass. Measured on the OpenCode upload: peak 1.1 GB in both builds; after the upload 1.1 GB before the fix,
  19 MB after. The keep-alive idle timeout is now 10 s with no request cap, like Bun.serve (httplib: 5 s, 100).
- **Frequency:** first occurrence; found by the verification run before release.

## 2026-12-18: the Windows collector could not open its `--log` file under a non-ASCII profile

- **Broke:** `Log::to_file` built the path through the ANSI code page. The logon entry runs
  `collect --log C:\Users\<name>\AppData\Local\transcriptdb\…`, so for `C:\Users\José` it tried to make
  `C:\Users\JosÃ©\…` (`日本` became `æ—¥æœ¬`). A standard user cannot make folders in `C:\Users`, so the collector
  exited 1 at every logon and uploaded nothing. Where the folder could be made, the logs went to the wrong folder.
- **Fix:** `Log::to_file` takes the UTF-8 string and builds the path from `std::u8string`. Under wine, `José`, `日本`
  and an existing `José` under a read-only folder (like `C:\Users`) each get their log file, with empty stderr.
  Test: "Log::to_file reads its path as UTF-8, also on Windows" (`tests/json_test.cpp`).
- **Frequency:** first occurrence; found by the verification run before release (R2-03, R4-01).

## 2026-12-18: Windows uploads failed when `%TEMP%` had characters outside the ANSI code page

- **Broke:** curl.exe reads its argv in the ANSI code page, so it could not open `-H @<temp>\…\headers` under
  `C:\users\Zoë-日本\Temp`. Every upload and every heartbeat failed with `curl exited 26`. `setup` passed, because
  its health check sends no headers. The TS collector (fetch) was not affected.
- **Fix:** on Windows, curl runs in the header temp folder and reads `-H @headers` (`proc::run` has a `cwd`
  argument). Repro under wine: before, exit 1 and 0 records stored; after, exit 0, 3 of 3 records and the heartbeat
  stored, no temp folder left. Test: "http request: the header file works in a temp folder whose name is not ASCII"
  (`tests/platform_test.cpp`).
- **Frequency:** first occurrence; found by the verification run before release (Windows with the official curl).

## 2026-12-18: Windows paths of 260 characters or more dropped whole adapter patterns

- **Broke:** Win32 file calls refuse paths of MAX_PATH (260) characters or more without the `\\?\` form, and the exe
  has no `longPathAware` manifest. One long path under a discover pattern failed the whole glob, so every source of
  that pattern was dropped. SQLite could not open a long source path either (for example a deep `sdk-agent-store` db).
- **Fix:** `fsx::win_path` gives absolute paths of 248 characters or more the `\\?\` form (`\\?\UNC\` for a share).
  Every fsx call and `sqlite3_open_v2` use it; keys keep the `C:/…` form. Tests: "paths of more than 300
  characters" and "win_path gives …" (`tests/platform_test.cpp`), and "a sqlite source under a path of more than 300
  characters" (`tests/capture_test.cpp`). wine does not enforce MAX_PATH, so the tests show that the form works but
  cannot show the old failure.
- **Frequency:** first occurrence; found by the verification run before release (R3-03, R4-03).

## 2026-12-18: Windows uploads depended on certificate revocation checks

- **Broke:** curl on Windows uses Schannel, which checks certificate revocation and fails when it cannot reach the
  CRL or OCSP server (offline, behind a firewall). Bun (BoringSSL) made no such check, so a machine that uploaded
  with the TS collector could fail with the C++ one.
- **Fix:** curl gets `--ssl-no-revoke` on Windows only. The revocation failure itself could not be reproduced here;
  every curl test passes with the flag under wine.
- **Frequency:** first occurrence; found by the verification run before release (R4-04).

## 2026-12-18: slow uploads failed after 300 s on every pass

- **Broke:** each upload had a fixed `--max-time 300` for the whole request. On a slow link, or behind a long wait
  for the server's db lock, the same batch failed on every pass. A 32 MiB body at 80 KB/s failed after 300.1 s.
  Bun's fetch ends only a silent request.
- **Fix:** uploads and heartbeats end after 300 s in which no byte moves (`--speed-limit 1 --speed-time 300`,
  `--connect-timeout 300`), with a hard limit of 1 h. The same upload now gets HTTP 200 after 411 s (Bun: 416 s). A
  silent server still ends it after 307 s. Test: "the idle limit ends a silent request but not a slow one"
  (`tests/platform_test.cpp`).
- **Frequency:** first occurrence; found by the verification run before release (R3-02).

## 2026-12-18: uploads waited for a whole adapter of the local pass

- **Broke:** the server's db lock was a `std::mutex`, which is not fair. The local pass unlocks and locks again
  between sources, so it usually got the lock back, and an upload waited for the whole adapter. With 400 large
  sources, 3 uploads waited 15.9 to 16.9 s, until the Claude adapter was done. The TS `withDb` queue serves in
  arrival order.
- **Fix:** the db lock is a `FifoMutex` (`src/core/fifo_mutex.hpp`), a ticket lock that serves in arrival order.
  The same uploads now wait 0.009 to 0.043 s. Test: the FIFO order case in `tests/ingest_test.cpp`.
- **Frequency:** first occurrence; found by the verification run before release (R3-01).

## 2026-12-18: 32 idle keep-alive connections blocked the server

- **Broke:** an idle keep-alive connection kept one of the 32 workers for up to 10 s, and a client could renew it.
  32 idle connections, with no token, kept every worker: a new health check got no answer in 20 s, and a heartbeat
  took 12 s. Bun.serve is not affected.
- **Fix:** httplib's keep-alive parking is on, so idle connections wait in its event loop, not on a worker. With 32
  or 64 idle connections, a new health check takes 0.5 ms and a heartbeat 0.7 ms. Test: 40 keep-alive clients, then
  a health check, all in less than 5 s (`tests/server_test.cpp`). Parked connections got a cap later (see "1,100
  idle connections").
- **Frequency:** first occurrence; found by the verification run before release (R2-02).

## 2026-12-18: one long heartbeat error kept a worker busy for seconds or hours

- **Broke:** the heartbeat handler built `{host, ...e}` for each error with a helper whose time grew with the square
  of the item's size. One error string of 40,000 characters took 5.5 s (10,000: 0.5 s); bigger items took minutes or
  hours. Any token holder could send one.
- **Fix:** `with_host()` builds the same object in one pass. 40,000 characters now take 6 ms, an array of 40,000
  items 16 ms. The output and the log lines are byte-equal. Test: 18 new Bun 1.4.4 goldens (`tests/server_test.cpp`).
- **Frequency:** first occurrence; found by the verification run before release (R2-04).

## 2026-12-18: a 13-byte upload made the server allocate up to 2 GiB

- **Broke:** `zstd::decompress` allocated and zero-filled the content size that the frame header claims (up to 2 GiB)
  before it decoded a byte. A header-only frame that claimed 512 MiB took the server's peak (VmHWM) to 530,616 kB,
  and 3 such frames at once to 1,573,496 kB. Uploads also decoded outside the db lock, so each of the 32 workers
  could hold a decoded batch.
- **Fix:** the first buffer is at most 64 times the input and 64 MiB; it grows by doubling only as data decodes. An
  upload now decodes under the db lock, so one decoded batch exists at a time. Peak for the 512 MiB claim: 6,516 kB.
  4 valid 64 MiB uploads at once: 724,768 kB before, 238,372 kB after. Tests: a frame that claims 2^60 bytes, and
  16 MiB of zeros through the doubling path (`tests/store_test.cpp`).
- **Frequency:** first occurrence; found by the verification run before release (R1-01, R2-01).

## 2026-12-18: an unreadable folder hid a whole adapter pattern without a warning

- **Broke:** when one folder under a pattern could not be read (EACCES), `fsx::glob` failed the whole pattern (as
  Bun's `scanSync` does), and `discover` logged it only at debug. At the default level, the machine looked as if it
  had nothing to collect for that pattern.
- **Fix:** `[discover] pattern scan failed; no sources from it {home, pattern, error}` is now a warning. A missing
  folder gives no warning. Test: "discover warns when one unreadable folder hides a whole pattern"
  (`tests/adapters_test.cpp`, POSIX only). Still open: the glob still drops the whole pattern (issue #15).
- **Frequency:** first occurrence; found by the verification run before release (R1-02, R3-04).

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
