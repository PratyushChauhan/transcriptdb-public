# C++ port: layout and compatibility contract

transcriptdb moved from Bun/TypeScript to C++23 (2026-12). This file says how the C++ code is laid out, which
TypeScript behaviors it copies byte for byte, and where it differs on purpose. Read it before you change capture,
redaction, JSON or normalize code.

The verification run (2026-12-18) compared the port with the TS version on real data. A full-home ingest (1,952
sources, 783,811 records) gave byte-identical chunks and equal normalized tables. An old TS collector that uploaded
to the C++ server gave the same archive.

## Why the output must match byte for byte

- **Records** dedupe by `(source_file_id, key, sha256(bytes))`. If the C++ capture makes different bytes for the same
  source record (other JSON number format, key order, escaping, redaction), every record is stored again as a new
  version. The archive doubles and is never cleaned.
- **Sources** are keyed by `(machine, path)`. A different path string makes a new source and stores everything again.
- **Cursors** (`source_files.cursor`, `collector-state.json`) written by the TS version must be read and compared the
  same way. A mismatch only causes a full re-read (dedupe makes it free), but large sources make that slow.
- **Normalized rows** can be rebuilt, but identical output lets `rebuild` on a copy of the live archive prove that the
  normalizers match the TS ones.
- **Old collectors** (TS binaries on the MacBook and Windows) keep uploading to the C++ server until they are replaced,
  so the wire formats below must stay the same.

## Build

- CMake 3.28+ and Ninja. The presets are in `CMakePresets.json`:
  - `dev` (Debug) and `release` use the system clang.
  - `linux-x64` (glibc 2.28, stripped), `darwin-arm64`, `darwin-x64` and `windows-x64` cross-compile with zig
    (Release). `scripts/zig.sh` downloads the pinned zig to `.toolchain/zig`.
  - The darwin presets set macOS 13.0 as the minimum (`aarch64-macos.13.0`), like the Bun binaries. zig's default is
    15.0.
  - A build dir keeps the compiler wrapper of its first configure, and the zig target is in that wrapper. After a
    preset's target changes, configure with `cmake --preset <name> --fresh`. Without `--fresh` the old target stays,
    with no warning.
- Dependencies are pinned in `cmake/deps.cmake` (FetchContent, hash-checked; the first configure downloads them):
  SQLite (FTS5), zstd, PCRE2 (16-bit), cpp-httplib, doctest.
- One static library per module (`tdb_module` in `CMakeLists.txt`) and one test executable per module
  (`tests/<name>_test.cpp` -> `test_<name>`). `ctest --preset dev` runs all 10.
- Windows tests run under wine: `cmake --preset windows-x64 && cmake --build --preset windows-x64 -j 4`, then
  `WINEDEBUG=-all wine build/windows-x64/test_<name>.exe`. The curl tests skip when wine finds no `curl.exe`. To run
  them, set `WINEPATH` to the `bin` folder of the official curl for Windows (curl.se/windows).
- Lint: `clang-tidy -p build/dev <files>` must print no warnings (`.clang-tidy` maps checks to the safety rules).
- `src/core/fsx.cpp` builds with `-ffp-contract=off` (no fused multiply-add), so `mtimeMs` rounds twice, as in Bun.
- `scripts/dist.sh` configures each zig preset with `--fresh` and builds with `-j 4` (the host shares its RAM with the
  live server). It runs the `linux-x64` tests, and the `windows-x64` tests under wine (skipped when wine is missing).
  Only then does it publish: it copies each binary to a temp name in the dist dir and renames it into place. A test
  failure publishes nothing. A run takes 5 to 10 minutes.

## Conventions

- Errors are values: `tdb::Result<T>` (`std::expected<T, tdb::Error>`) from `src/core/common.hpp`. Do not throw.
  `main` catches anything the standard library throws, logs it and exits 1 (like an uncaught Bun exception).
- Bytes live in `std::string`. Text is UTF-8. JSON strings are WTF-8 (UTF-8 that can also hold lone surrogates), because
  `JSON.parse` can produce lone surrogates from `\udXXX` escapes. UTF-16 text is `std::vector<uint16_t>`.
- No global state. Pass `Log&`, `Redactor&` and `const Paths&` to the functions that need them.
- No virtual functions or `std::function` for our own dispatch: adapters dispatch with a `switch` on their id; capture
  is a function template over its sink type (`RecordWriter` or `Uploader`), instantiated in `capture.cpp`.
- Log lines keep the TS scopes, messages and fields (operators grep journalctl for them; Sentry groups by them).
- Google-style doc comments (`Args:` / `Returns:`) on every function in a header.
- **Error text form.** Errors that copy a JS error (adapters, normalize, batch checks) use the `String(e)` form
  (`TypeError: x is not a function`, `Error: truncated varint`). Where TS used `e.message` (flow events, the 500
  body of a failed request, collector errors in the heartbeat), pass the text through `js_message()` (`ingest.hpp`).
  It removes the `Name: ` prefix.
- **Glob order.** `fsx::glob` returns paths sorted bytewise. `adapters::discover` merges the patterns of one source
  kind and sorts again with `text::code_unit_compare` (UTF-16 order, like `util.ts`). Keep that second sort.
- **Missing paths.** `fsx::is_missing(e)` is true only for ENOENT, like `statSync(p, {throwIfNoEntry: false})`.
  ENOTDIR, EACCES and the other codes are real errors. `fsx::glob` gives an empty list for a missing home or base
  folder. It fails the whole pattern when a folder cannot be read; `discover` then logs a warning and continues.
- **Redaction prefilter.** Before PCRE2 runs, `candidates()` in `redact.cpp` scans the bytes once and sets a bit for
  each rule whose necessary ASCII condition holds. Only those rules run (about 7% of real bytes reach PCRE2). A new or
  changed rule needs its condition in `candidates()`, or it never runs. After such a change, run the prefilter fuzz
  (0 missed matches on generated and real inputs) and the Bun comparison.
- **db lock.** One `FifoMutex` (`core/fifo_mutex.hpp`, a ticket lock) guards the server's `db::Db`. It serves
  `lock()` calls in arrival order, like the TS `withDb` queue (`std::mutex` is not fair).
  - The caller holds it for `apply_batch`, `rebuild` and `rescrub`.
  - `ingest()` takes it itself: once for `machine_id`, then once per source. A waiting upload goes in after the
    current source.
  - An upload holds it from zstd decoding to the `[serve] batch stored` line, so only one decoded batch exists.
  - Lock order: `flow_lock`, then `db_lock`, then `Flow`'s own mutex. Never take them in another order.

## Module map

| TS file | C++ files | Library |
|---|---|---|
| (JS runtime: strings, numbers, dates) | `core/text` | `tdb_base` |
| (JSON.parse / JSON.stringify) | `core/json` | `tdb_base` |
| `core/log.ts` | `core/log` | `tdb_base` |
| (node:crypto, node:fs, Bun.Glob, Bun.spawn, fetch) | `core/crypto`, `core/fsx`, `core/proc`, `core/http`, `core/paths` | `tdb_platform` |
| `core/db.ts`, `core/store.ts` | `core/db`, `core/store` | `tdb_store` |
| `core/redact.ts` | `core/redact` | `tdb_redact` |
| `core/capture.ts`, `Uploader` in `collect.ts` | `core/capture`, `uploader` | `tdb_capture` |
| `core/normalize.ts`, `adapters/*.ts` | `core/normalize`, `adapters/*` | `tdb_adapters` |
| `core/config.ts`, `core/sentry.ts`, `service.ts` | `core/config`, `core/sentry`, `service` | `tdb_ops` |
| `ingest.ts`, `collect.ts` | `ingest`, `collect` (with the header-only `core/fifo_mutex.hpp`) | `tdb_ingest` |
| `server.ts`, `flow.ts`, `ui/flow.html` | `server`, `flow`, generated `flow_html.cpp` | `tdb_server` |
| `cli.ts` | `main.cpp` | `transcriptdb` |

Outbound HTTP (collector uploads, heartbeats, `setup`'s health check, Sentry) runs the system `curl` (present on
Linux, macOS and Windows 10+), so the binary needs no TLS library and cross-compiles with zig. Secrets never go on the
command line: headers go in a mode-0600 temp file (`-H @file`) and the body on stdin (`--data-binary @-`). The curl
flags and limits are under "Deviations from the TS version".

## JavaScript behaviors to copy

### Text (`core/text`)

- `isUtf8` (node:buffer): strict UTF-8 (no overlongs, no encoded surrogates, max U+10FFFF).
- `Buffer.toString('utf8')` and `TextDecoder`: WHATWG UTF-8 decoding, each maximal invalid subpart becomes U+FFFD.
  `TextDecoder` (used by `json()` in normalize) also drops one leading BOM; `Buffer.toString` keeps it.
- `Buffer.from(string)`: UTF-8 encoding where a lone surrogate becomes U+FFFD (EF BF BD).
- `Buffer.from(b).toString('latin1')` maps each byte to one UTF-16 code unit; `Buffer.from(s, 'latin1')` keeps the
  low byte of each code unit.
- `Buffer.from(s, 'base64')` is lenient (skips invalid characters, accepts base64url and missing padding);
  `toString('base64')` pads. `base64url` (tokens, onboarding codes) has no padding.
- `Buffer.from(s, 'hex')` stops at the first pair that is not hex; an odd last nibble is dropped.
- Number to string (`String(n)`, `JSON.stringify`): ECMAScript `Number::toString` — shortest round-trip digits; plain
  notation for 1e-7 <= |n| < 1e21, else `1.5e-7` / `1e+21`; `-0` prints `0`; NaN and Infinity print `null` in JSON.
- `Number(string)` (`text::string_to_number`): JS trim first, then `""` is 0, `[+-]Infinity`, `0x`/`0o`/`0b` without a
  sign, else a decimal literal (`5.`, `.5`, `1e3`); anything else is NaN.
- `Date.parse`: ISO forms `YYYY`, `YYYY-MM`, `YYYY-MM-DD` (UTC; also `±YYYYYY`), with `T` or a space and `HH:mm`,
  `:ss`, `.sss` (any number of digits), and `Z`, `±HH:mm` or `±HHmm`; a date-time with no offset is local time.
  `ts()` turns NaN and 0 into "no value". Other forms are a deviation.
- `Date.prototype.toISOString`: `YYYY-MM-DDTHH:mm:ss.sssZ`.
- Default `Array.prototype.sort` order for strings: UTF-16 code unit order (not UTF-8 byte order).
- `localeCompare` (OpenCode tie-break on ids): Bun uses ICU collation as en-US, whatever `LANG` says.
  `text::locale_compare` copies it for ASCII (equal on all 65,536 ASCII pairs). Non-ASCII text is a deviation.

### JSON (`core/json`)

- Values: undefined, null, boolean, number (double), string (WTF-8), array, object. `undefined` matters: object
  properties whose value is undefined are left out by `JSON.stringify`, and undefined array items print `null`.
- Objects keep JS property order: integer-like keys (canonical numeric strings below 2^32 - 1) first in numeric
  order, then other keys in insertion order. A repeated key in `JSON.parse` keeps its first position and last value.
- `JSON.parse`: numbers become doubles (big integers lose precision exactly as in JS; `1e400` is Infinity); `\udXXX`
  escapes can make lone surrogates; a leading BOM is a syntax error.
- `JSON.stringify`: escapes `"` `\\` `\b` `\f` `\n` `\r` `\t`, other code points below 0x20 as `\u00xx` (lowercase
  hex), lone surrogates as `\udxxx`; everything else is written as is (no `\/`, U+2028 unescaped). With indent 2
  (`JSON.stringify(v, null, 2)`, config files), empty arrays and objects print `[]` and `{}`.
- No recursion (rule 1): parse, stringify and value walks use explicit stacks with a depth limit of 10,000 levels.

### Redaction (`core/redact`)

- The rules are JavaScript regexes without the `u` flag, so they run on UTF-16 code units. PCRE2 16-bit without
  UTF mode matches that: `{n,m}` counts code units, lookbehinds are fixed length. Each `\s` is the JS whitespace set
  (`[\t\n\v\f\r \x{a0}\x{1680}\x{2000}-\x{200a}\x{2028}\x{2029}\x{202f}\x{205f}\x{3000}\x{feff}]`), JS `$` is
  `PCRE2_DOLLAR_ENDONLY`, and case-insensitive rules (`gi`) do not fold non-ASCII characters to ASCII ones.
- `String.prototype.replace` with a global regex: scan left to right, matches do not overlap, a callback that returns
  the match unchanged keeps scanning after it. Rules run in order on the output of the previous rule.
- `tagFor` hashes the secret's UTF-8 encoding (`Buffer.from(string)` rules, lone surrogates as U+FFFD). In binary
  mode the secret is a latin1 string, so bytes 0x80-0xFF are hashed as 2-byte UTF-8 sequences.
- The entropy check sums over code points in `Object.values` order and divides by the UTF-16 length, with separate
  statements so that no FMA forms.
- `redactJson`'s fallback re-serializes with `JSON.stringify(walk(JSON.parse(s)))`, so it uses the JSON module.

### Capture (`core/capture`)

- `fs.statSync`: `mtimeMs = sec * 1000 + nsec / 1e6` as a double (two roundings), `ino` and `size` as doubles. They
  are compared with `===` against stored cursors; the tests hold Bun's values. On Windows, libuv floors 100 ns ticks
  since 1601 into seconds and nanoseconds since 1970, and Bun wraps both through i32 to u32.
- JSONL: read from the cursor offset to EOF; each `\n`-terminated non-empty line is one record (a `\r` stays); key
  and seq are the byte offset; the cursor is `{"ino":…,"off":…}`.
- SQLite rows become `JSON.stringify({t: table, r: row})`. bun:sqlite gives INTEGER and REAL as doubles (so big
  integers lose precision), TEXT as a string, BLOB as bytes, NULL as null. The record key is
  `table:` + the primary key values joined by `|` (`String(v)`: `null`, numbers in JS format) or the rowid. The
  bun:sqlite read and bind rules are in the file comment of `db.hpp`; `tests/store_test.cpp` holds Bun's values.
- `reredact` follows `Object.entries(row.r)`: an array `r` is walked by index; a number, boolean or `""` gives the
  bytes back unchanged; a null or missing `r`, a non-object top level or a non-empty string `r` is an error. A
  jsonl or file record with no hit comes back as its original bytes.

### Normalize (`core/normalize`, `adapters/*`)

- Copy JS truthiness (`||`, `??`, `!x`), `typeof` checks and `str()` exactly. `JSON.stringify` of meta/usage/data
  drops undefined properties.
- Values bind into the normalized tables by the bun:sqlite rules in `db.hpp`: a safe integer other than -0 is
  INTEGER, other numbers are REAL, NaN is NULL, booleans are 1 and 0, undefined is NULL, and an object or array fails
  with Bun's TypeError.
- `Array.prototype.sort` is stable; comparators that return NaN count as 0.
- `{host, ...e}` on heartbeat errors (`with_host` in `server.cpp`): integer-like keys first, then `host` (`e.host`
  replaces its value, not its place), then e's other keys; strings and arrays spread by index.

## Wire formats (unchanged)

- `POST /v1/ingest`: `Authorization: Bearer <token>`, `x-tdb-encoding: zstd` (level 3), body
  `{"os","source":{"path","kind","tables"?,"ignore"?,"adapter"},"records":[{"key","seq","data"(base64),"hits":[{"rule","tag"}]}],"cursor"?,"final"}`.
  The answer is `{"added","skipped","sessions","messages","parts"}`. Batches are about 8 MB of raw record bytes.
- `POST /v1/heartbeat`: `{"sources","uploaded","records","failed","errors":[{"path","error"}],"every"}` (at most 20
  errors).
- `GET /v1/health`: `{"ok":true,"version":"…"}`. `GET /v1/flow`: see `src/flow.cpp` and `src/ui/flow.html`.
- Config files: `server.json` (`{"tokens":{sha256hex: host},"sentryDsn"?}`), `collector.json` (`{"server","token"}`),
  `collector-state.json` (`{"cursors":{path: cursor}}`), all written as `JSON.stringify(v, null, 2) + "\n"`, mode 0600.

## Deviations from the TS version

Each line says what C++ does differently and why. Everything else matches TS. A difference in error text changes
only log lines, error bodies and heartbeat errors: the same inputs fail.

### Base module (`text`, `json`, `log`)

- **`Date.parse` legacy forms** (`Jan 2, 2024`, `2024/01/02`, `2024-1-02`, 5-digit years, years 0-99 after a space)
  give no value. Transcript times are ISO, and Bun's fallback parser has no spec.
- **`localeCompare` on non-ASCII text** uses UTF-16 order (Bun: ICU, so `é` < `f`). The binary has no ICU.
- **JSON depth:** `json::parse` refuses nesting deeper than 10,000 levels (rules 1 and 3). Bun's `JSON.stringify`
  fails between 10k and 100k levels anyway.
- **JSON error text** is `JSON Parse error: <what> at offset N`, not JSC's wording.
- **Raw bytes into `json::parse`:** encoded surrogates (ED A0 80) stay lone surrogates. Callers call
  `text::decode_utf8` first, as JS decodes before it parses.
- **Log file errors:** a failed append to the `--log` file writes the line to stderr (TS threw). A log write must not
  stop a collector.
- **`LOG_LEVEL`** with a prototype name (`constructor`) gives info. TS logged everything (a lookup quirk).
- **No JS stacks:** errors are `Name: message` strings (rule 7).
- **Windows local time** uses the C runtime's TZ rules, clamped to 1970-3000. It was not compared with Bun.

### Platform module (`crypto`, `fsx`, `proc`, `http`, `paths`)

- **Private files:** `write_file(..., private_file=true)` also sets mode 0600 on a file that exists. Node sets the
  mode only when it creates the file. This is stricter.
- **Windows error texts** end in ` (win32 error N)`, for debugging.
- **Glob syntax:** `? [ ] { } ! ( \`, `.` and `..` names, absolute patterns and a trailing `/` give an error. No
  adapter uses them.
- **Glob input and output:** the home is normalized before it is opened (with a missing `x`, `x/../home` works here
  and fails in Bun). Non-UTF-8 names come back as raw bytes (Bun: U+FFFD). A scan stops with an error after
  2,000,000 entries (rule 2).
- **`url_join`** keeps the case of scheme and host and the default ports, and refuses `http:/h` and `file:` URLs.
  curl treats both forms the same.
- **curl, not `fetch`:** curl's User-Agent, `-g` (IPv6 hosts), no redirects, no HEAD, and errors like
  `curl exited 7: curl: (7) Failed to connect …`. The binary has no TLS library, so zig can cross-compile it.
- **Upload limits:** uploads and heartbeats end after 300 s in which no byte moves
  (`--speed-limit 1 --speed-time 300`, `--connect-timeout 300`), and after 1 h in total. `setup`'s health check has
  300 s in total, Sentry 10 s. TS set no timeout, and rule 2 needs a bound. curl sees silence after 300-307 s (Bun:
  about 360 s). An upload that still moves after 1 h fails (Bun has no total limit).
- **Windows `--ssl-no-revoke`:** Schannel checks certificate revocation and fails when it cannot reach the CRL
  server. Bun (BoringSSL) made no such check.
- **Windows curl working folder:** curl runs in its header temp folder and reads `-H @headers`. curl.exe reads its
  argv in the ANSI code page, so a `%TEMP%` outside that code page broke every upload. A `%TEMP%` of more than about
  240 characters now fails the spawn (the error names the folder).
- **Windows long paths:** absolute paths of 248 characters or more get the `\\?\` form (`fsx::win_path`) in every
  fsx call and in SQLite opens, because Win32 refuses longer plain paths and the exe has no `longPathAware` manifest.
  Keys keep the `C:/…` form. Under `\\?\`, a name that ends in a dot or a space keeps it (Win32 removes it).
- **Windows `normalize_path`** does not handle UNC paths, and `home_dir` is empty when `USERPROFILE` is not set
  (libuv asks the profile API).

### Store module (`db`, `store`)

- **`prepare()`** refuses empty SQL and any text after the first statement (Bun ignores it). This catches mistakes.
- **Bind** is by position only. There is no named-parameter object.
- **Error texts:** `SQLiteError: <errmsg> (<SQL or context>)` (Bun has no context) and
  `zstd: decompress failed: <zstd error>` (Bun: `Decompression failed: InvalidZstdData`). The context helps debugging.
- **`read_records`** returns an error for a record that runs past its chunk. TS cut it without a word.
- **Caps (rules 2 and 3):** a chunk decompresses to at most 4 GiB, and a statement stops after 2^40 rows.
- **zstd first buffer:** at most 64 times the input and 64 MiB. It grows only as data decodes, because a 13-byte
  upload could claim 2 GiB. Such a frame now fails with `Frame requires too much memory for decoding`.
- **`seq` is an exact int64** (Bun reads a double). It differs only above 2^53. A REAL seq of 2^63 or more reads as
  the saturated value.

### Redaction module (`redact`)

- **Errors are values:** a key read, write or create failure and a PCRE2 error return an error where TS threw. As in
  TS, a key error shows only when there is a hit.
- **Key file:** at most 1 MiB (rule 3). The caller gives the path (`Paths::key_path`, which reads
  `TRANSCRIPTDB_REDACTION_KEY`); TS found it itself.
- **Very deep JSON:** when the value-walk fallback is needed and the input is deeper than 10,000 levels, the
  raw-pass result is returned.
- **Input** must be WTF-8. Binary data goes through `redact_bytes`.
- **PCRE2 limits** are `UINT32_MAX` (JS has none). A JIT stack-limit error retries without JIT.
- **New log lines:** `loaded redaction key` (debug), `PCRE2 JIT unavailable; using the interpreter` (warn, once),
  the JIT retry and the JSON fallback (debug), `PCRE2 match failed` (error).

### Capture module (`capture`, `uploader`)

- **int64 seq:** a TEXT "rowid" column with NaN or a fraction is truncated (NaN becomes 0). TS stored 3.5, or failed
  the insert for NaN.
- **Tables named like `Object.prototype` members** (`constructor`, `toString`) do not throw.
- **Cursor fields that are not numbers** count as a mismatch (or as -1 for a table), so the source is read again.
- **SQLite temp copy** is removed also when opening the copy fails. A failed removal logs `cannot remove temp copy`.
- **Error texts:** SQLite context, `TypeError: reredact: …`, and curl texts in `batch sent` failures.
- **`batch sent` log** adds the server's reply fields only when the reply is an object.
- **`Number()`** of hex, octal or binary text above 2^53 can differ in the last bit.

### Adapters module (`normalize`, `adapters/*`)

- **Error wording:** `.map`/`.flatMap` errors have no JSC `(In '…')` tail. JSON, SQLite and zstd wording comes from
  the modules above. The set of files that fail is the same.
- **OpenCode tie-break** with non-ASCII ids uses UTF-16 order (see `localeCompare`). It matters only for equal or NaN
  `time_created` values. Real OpenCode ids are ASCII.
- **A comparator that returns NaN:** with 8 or more items the order can differ from JSC's sort. Consistent
  comparators give the same order.
- **`$b64` as an array-like object** (`{length: 2}`) is a TypeError (Bun: zero bytes). Capture never writes it.
- **`discover`** logs a failed pattern scan as a warning (`[discover] pattern scan failed; no sources from it`). TS
  was silent, so an unreadable folder hid every source of its pattern. The warning repeats each pass while the folder
  stays unreadable (up to 288 lines a day per pattern).

### Ops module (`config`, `sentry`, `service`)

- **Sentry without the SDK:** events have no stack traces, contexts, breadcrumbs or sessions. `extra` is not cut at
  depth 3. The platform is `native` and the SDK name `transcriptdb.cpp`. There is no Sentry SDK for this build.
- **Tracing:** requests go out as classic `transaction` items (SDK 11.12 sends spans v2), with one trace id per
  process. Logs are not linked to spans.
- **Redaction:** check-ins and transactions also pass through the redactor. TS did not redact them. This is safer.
- **No feedback loop:** log lines of scope `sentry` go to Sentry only at info level, so a failed send does not send
  more.
- **Startup:** an invalid DSN logs `off: invalid DSN` (TS said "on"). A `null` `server.json` turns Sentry off (TS
  threw). `SENTRY_TRACES_SAMPLE_RATE` takes decimal text only (no `0x` or `Infinity`).
- **Sending (rule 3):** after a 429, a 5xx or a network error, sending stops for 60 s and items are dropped
  (Retry-After is ignored). Queues are capped: 1,000 log lines, 100 items, 100 logs per envelope, 64 events per pass.
  Drops are logged every 60 s. The last flush has only the 10 s request limit. A NaN or infinite check-in interval
  is left out (TS sent `null`).
- **config:** `add_token` returns an error when `tokens` is missing (TS threw a TypeError). Mode 0600 is set on files
  that exist too. Reads are capped (config 64 MiB, onboarding script 1 MiB). An expired onboarding script logs
  `onboarding script expired (now deleted)`.
- **service:** each command times out after 2 minutes. A step that may fail logs `ignored failure`. `plan()` joins
  paths with this host's separator.

### Ingest module (`ingest`, `collect`)

- **Transactions:** `rebuild` and `rescrub` use `BEGIN IMMEDIATE` (TS: deferred), so a lock is never upgraded.
- **Malformed batch fields** are errors where TS coerced them or failed at another point: a key or data that is not a
  string, a seq that is not a number or has |seq| >= 2^63, hits that are not `{rule, tag}` objects, and records that
  are not an array. Batch seq is truncated to int64.
- **`rescrub`** returns an error for a record outside its chunk (TS read garbage).
- **`collector-state.json` without a `cursors` object:** each source fails before it uploads (TS crashed later).
- **A failed rollback** logs a warning (`[db] rollback failed`) and returns the first error.
- **Flow events** carry their time (`BatchEvent::at`) and come back in `IngestTotals::events`, because there is no
  global flow state.

### Server module (`server`, `flow`, `main`)

- **A failed command** logs one line, `ERROR [cli] command failed {command?, error}`, and exits 1. TS printed Bun's
  uncaught-exception report with a stack.
- **`[serve] request failed`** logs `Name: message`, not the Error with its stack.
- **`GET /v1/dist/<folder>`** gives 404 `{"error":"not found"}` (TS: 500 with Bun's HTML page). **HEAD on a dist file**
  sends Content-Type and Content-Disposition (Bun sent neither).
- **Version:** `/v1/health` and `/v1/flow` show the CMake project version (0.2.0). TS showed 0.1.0.
- **`serve` port checks** run before Sentry starts and copy Bun's RangeError texts. A privileged port gives
  `Failed to start server. Is port N in use?`.
- **Port reuse:** `SO_REUSEADDR` on POSIX and `SO_EXCLUSIVEADDRUSE` on Windows, not httplib's `SO_REUSEPORT`. A second
  `serve` then fails, like Bun.
- **Size caps (rule 3):** a request body is at most 1 GiB and a decoded batch at most 2 GiB (TS: none). httplib reads
  and drops an over-limit body before the 413, so a bad token there gets 401 (Bun: 413).
- **An upload whose raw target is not normal** (`/v1/./ingest`) gets a 500 without its body read. TS stored the
  batch. curl and fetch never send such paths.
- **Connections:** read, write and keep-alive idle timeouts are 10 s (Bun's `idleTimeout`), with no request cap per
  connection. 8 to 32 workers and a queue of 256; a connection that finds the queue full is closed (rule 3). Idle
  keep-alive connections wait in httplib's event loop (`set_keep_alive_parking`, experimental in httplib 0.69), not
  on a worker. On POSIX, a new connection whose descriptor is 768 or higher is closed at once, so files and SQLite
  keep 256 of the usual 1,024 descriptors. `[serve] too many open connections: refused one {fd, refused}` logs the
  1st, 2nd, 4th, 8th... refusal. Bun has no such cap.
- **Uploads note the flow event and log `[serve] batch stored` after the db lock is released**, as TS does after
  `withDb`.
- **Uploads decode under the db lock** (see Conventions). So a malformed upload also waits its turn.
- **glibc memory:** at most 2 malloc arenas, and `malloc_trim(0)` after each upload and each local pass. Without
  this, each worker kept its peak.
- **New log line:** `[serve] local ingest pass recorded {sources, records, failed}` (debug) after each local pass.
- **`console.table`** counts code points for column widths (Bun counts a wide CJK character as 2).
- **Windows console:** stdout and stderr are in binary mode, so lines end in `\n` as in Bun. While the exe runs, a
  console uses code page 65001, so UTF-8 shows right. The old code page comes back at exit, but not after Ctrl+C.

### Build and release

- **macOS minimum 13.0**, like the Bun binaries (zig's default is 15.0).
- **`dist.sh`** tests before it publishes and renames each binary into place. It no longer copies to the repo's
  `dist/`, which keeps the Bun reference binaries.

## Known gaps (follow-ups)

File each one as a GitHub issue and cite its number here.

- Up to 32 workers can each read a raw body of up to 1 GiB before they wait for the db lock. Fix: lower
  `kMaxBodyBytes` (real compressed batches are a few MB). Issue #14.
- `fsx::glob` still drops a whole pattern when one folder cannot be read, as Bun does. Only the warning is new.
  Issue #15.
- The curl header file (it holds the token) stays in the temp folder when the collector is killed during a request.
  Issue #16.
- `verify` takes 11 to 14 min on the live db, in TS too: `records.chunk_id` has no index. Issue #17.
- Normalizing OpenCode reads its whole database (peak about 1.1 GB in `serve`). Issue #3.
- The macOS and Windows binaries ran only under cross-builds and wine, not on real machines. Issue #18.

## Checking against the TS version

The TS code at commit `349cb80` (the last TS commit, removed after the port) is the oracle. Bun 1.4.4 runs it. Make
a checkout outside the repo and install its packages there:

```sh
git worktree add --detach ../ts-oracle 349cb80 && (cd ../ts-oracle && bun install)
```

- **Functions:** run the TS function with `bun <script>.ts` and the C++ function from a small driver that links the
  module's library. Give both the same generated inputs, with the same redaction key, and compare the outputs by
  sha256. The unit tests hold golden values made this way.
- **Commands:** run `bun ../ts-oracle/src/cli.ts <cmd>` and `transcriptdb <cmd>` on the same home, each with its own db
  and config folder. Compare the archives with SQL per table (`EXCEPT` both ways, or a hash per table). Leave out the
  time columns (`observed_at`, `last_seen_at`) and the SQLite version in the file header.
- **Use one home for both sides.** Two copies of a home get different inode numbers, and the first read-only open of
  a WAL database makes its `-wal` file, which moves the mtime that both cursors use. Open each SQLite source once
  before either run.
- **Private data:** copies of real transcripts stay under `build/` (git-ignored). Print counts and hashes only, never
  content. Delete the copies when you are done.
- Never point a test or a driver at the real `~/.config/transcriptdb`, the live database or the live dist folder.
  Set `HOME`, `TRANSCRIPTDB_CONFIG`, `TRANSCRIPTDB_DB`, `TRANSCRIPTDB_DIST` and `TRANSCRIPTDB_REDACTION_KEY` to a temp
  folder, and leave `SENTRY_DSN` unset.

## Memory rules for heavy jobs

archlinux has 13 GB of RAM, shared with the live server, and `/tmp` is in RAM. An out-of-memory kill once stopped
the whole session that started the job.

- Write scratch files under `build/` (set `TMPDIR` there), not under `/tmp`.
- Compare big files with `cmp`, `sha256sum` or SQL. Do not `diff` them or load them whole.
- Build with `-j 4` to `-j 6`. One optimized compile of `sqlite3.c` takes up to 1 GB.
- Run each job that can use more than about 500 MB in its own capped scope, so the kernel stops that job first:
  `systemd-run --user --scope --quiet --collect -p MemoryMax=2G -p MemorySwapMax=0 -- choom -n 1000 -- <cmd>`.
- Full-home jobs (an ingest of the real home: 1.1 GB peak; a server fed by a full collector: 1.1 GB peak; a rebuild
  of a live copy) run one at a time, under `flock` on one lock file, with `MemoryMax=5G`.
