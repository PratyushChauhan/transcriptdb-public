#pragma once
// Local ingest, collector batches, rebuild and rescrub (port of src/ingest.ts).
//
// One writer at a time (TS `withDb`): every function here needs exclusive use of the Db for the whole call, so a caller
// that shares one Db between threads (the server) holds its FifoMutex around each call. ingest() is the exception: it
// takes that lock itself, once per source, so a collector batch that waits goes in right after the current source.

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "adapters/adapters.hpp"
#include "core/capture.hpp"
#include "core/common.hpp"
#include "core/db.hpp"
#include "core/fifo_mutex.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "core/normalize.hpp"
#include "core/redact.hpp"

namespace tdb {

/** A source_files row (TS `FileRow`). */
struct FileRow {
  int64_t id = 0;
  std::optional<std::string> cursor;  // JSON text, or nullopt for NULL
  std::string adapter;
  std::string path;
  int64_t normalized_upto = 0;
};

/** One upload or failed upload for the flow view: the argument of TS `noteBatch`, plus when it happened. */
struct BatchEvent {
  double at = 0;  // ms since the epoch
  std::string host;
  std::string adapter;
  int64_t records = 0;
  std::optional<std::string> error;  // set for a failure (the JS `e.message` form)
};

/** Totals of one ingest pass (TS `ingest` result), plus the flow events that TS sent to noteBatch. */
struct IngestTotals {
  int64_t sources = 0;
  int64_t changed = 0;  // sources that stored new records
  int64_t added = 0;
  int64_t skipped = 0;
  int64_t sessions = 0;
  int64_t messages = 0;
  int64_t parts = 0;
  int64_t failed = 0;
  std::vector<BatchEvent> events;  // one per failed source, one per adapter that stored records
};

/** What one collector batch did (TS `applyBatch` result). */
struct BatchResult {
  int64_t added = 0;
  int64_t skipped = 0;
  int64_t sessions = 0;
  int64_t messages = 0;
  int64_t parts = 0;
};

/** Totals of a rebuild (TS `rebuild` result). */
struct RebuildTotals {
  int64_t files = 0;
  int64_t sessions = 0;
  int64_t messages = 0;
  int64_t parts = 0;
  int64_t failed = 0;
};

/** Totals of a rescrub (TS `rescrub` result). */
struct RescrubTotals {
  int64_t chunks = 0;     // chunks with records under an older redaction version
  int64_t rewritten = 0;  // chunks written again
  int64_t records = 0;    // records whose bytes changed
  int64_t dropped = 0;    // changed records that became duplicates
  std::vector<std::pair<std::string, int64_t>> rules;  // hits per rule, in order of first hit
};

/**
 * Converts ingest totals to the JSON object TS logs (`{sources, changed, added, skipped, sessions, messages, parts,
 * failed}`; events are left out).
 *
 * Args:
 *   t: The totals.
 *
 * Returns:
 *   The object, in TS key order.
 */
[[nodiscard]] json::Value to_json(const IngestTotals& t);

/**
 * Converts a batch result to the server's answer (`{added, skipped, sessions, messages, parts}`).
 *
 * Args:
 *   r: The result.
 *
 * Returns:
 *   The object, in TS key order.
 */
[[nodiscard]] json::Value to_json(const BatchResult& r);

/**
 * Strips the JS error name from an error text (`TypeError: x` gives `x`), so it reads like TS `e.message`.
 *
 * Args:
 *   text: An error text from any module.
 *
 * Returns:
 *   The text without a leading `Error: `, `TypeError: `, `SyntaxError: `, `RangeError: `, `SQLiteError: ` or
 *   `TypeError [CODE]: `.
 */
[[nodiscard]] std::string js_message(std::string_view text);

/**
 * Turns a discovered source into a capture source.
 *
 * Args:
 *   s: The source as an adapter discovered it.
 *
 * Returns:
 *   The same source with its kind parsed; any kind other than "jsonl" and "file" reads as sqlite, as in TS capture().
 */
[[nodiscard]] capture::Source capture_source(const norm::Source& s);

/**
 * Ensures a machines row exists for `host` (its os updated), like `machineId`.
 *
 * Args:
 *   db: The open archive.
 *   host: Host name.
 *   os: OS name; bound like bun:sqlite (a batch's `os` can be any JSON value).
 *
 * Returns:
 *   The machine id, or an error.
 */
[[nodiscard]] Result<int64_t> machine_id(db::Db& db, std::string_view host, const json::Value& os);

/**
 * Ensures a source_files row exists for (machine, path) and returns it, like `sourceFile` (an existing row gets the
 * new adapter and kind).
 *
 * Args:
 *   db: The open archive.
 *   machine: machines.id.
 *   adapter: Adapter name.
 *   kind: Reader type ("jsonl", "file", "sqlite"); bound like bun:sqlite.
 *   path: Source path; bound like bun:sqlite.
 *
 * Returns:
 *   The row, or an error.
 */
[[nodiscard]] Result<FileRow> source_file(db::Db& db, int64_t machine, std::string_view adapter, const json::Value& kind,
                                          const json::Value& path);

/**
 * Re-normalizes one source file if records arrived since its last normalization, like `normalizeIfDirty`. Call
 * inside a transaction. Logs `[normalize] file normalized` at debug.
 *
 * Args:
 *   db: The open archive.
 *   file: The source file, as read before its new records were stored.
 *   adapter: Its adapter (nullopt or raw-only: nothing to do).
 *   force: Normalize even when no new records arrived.
 *   log: Logger.
 *
 * Returns:
 *   Counts of the rows now derived from this file (zeros when nothing changed or the adapter is raw-only), or an error.
 */
[[nodiscard]] Result<norm::Counts> normalize_if_dirty(db::Db& db, const FileRow& file,
                                                      const std::optional<adapters::Adapter>& adapter, bool force, Log& log);

/**
 * Captures new records from every source the adapters discover under `home`, then re-normalizes each source that
 * gained records, like `ingest`. Each source commits atomically with its cursor in one IMMEDIATE transaction, with
 * `db_lock` held. A failed source is logged (`[ingest] source failed; will retry next run`), counted and retried next
 * run; `[ingest] adapter done` is logged for each adapter with changes or failures.
 *
 * Args:
 *   db: The open archive.
 *   list: Adapters to run, in order.
 *   home: Home folder to discover sources under.
 *   red: Redactor.
 *   log: Logger.
 *   db_lock: Held while this pass uses the Db (per source). It is FIFO, so a thread that waits for it gets the Db
 *     after the current source.
 *
 * Returns:
 *   Totals across all sources (failures included) and the flow events, or an error when the machine row cannot be
 *   written.
 */
[[nodiscard]] Result<IngestTotals> ingest(db::Db& db, std::span<const adapters::Adapter> list, const std::string& home,
                                          const Redactor& red, Log& log, FifoMutex& db_lock);

/**
 * Stores one collector batch for `host` (the machine its token belongs to), like `applyBatch`. On the final batch
 * of a source, saves the cursor and normalizes. Idempotent: re-sent records dedupe by (key, content hash). One
 * IMMEDIATE transaction; the caller notes the flow event and logs `[serve] batch stored`.
 *
 * Args:
 *   db: The open archive.
 *   host: The uploading machine.
 *   batch: The parsed batch: `{os, source: {path, kind, tables?, ignore?, adapter}, records: [{key, seq, data, hits}],
 *     cursor?, final}`.
 *   log: Logger.
 *
 * Returns:
 *   What was stored, or an error ("unknown adapter X", a malformed batch, or a SQLite or normalize error).
 */
[[nodiscard]] Result<BatchResult> apply_batch(db::Db& db, std::string_view host, const json::Value& batch, Log& log);

/**
 * Re-normalizes every stored source (optionally only some adapters) without touching the raw archive, like
 * `rebuild`. One transaction per file; a failure is logged (`[rebuild] normalize failed`) and counted. Logs
 * `[rebuild] done` with the totals.
 *
 * Args:
 *   db: The open archive.
 *   only: Adapter names to rebuild (nullopt: all).
 *   log: Logger.
 *
 * Returns:
 *   The totals, or an error when the source files cannot be listed.
 */
[[nodiscard]] Result<RebuildTotals> rebuild(db::Db& db, const std::optional<std::vector<std::string>>& only, Log& log);

/**
 * Re-applies the current redaction rules to records stored under an older kRedactionVersion, like `rescrub`. A
 * chunk is rewritten only when one of its records changes (in one transaction); a changed record that now equals
 * another version of the same key is dropped. Then the affected source files are re-normalized. Logs
 * `[rescrub] chunk rewritten` per chunk and `[rescrub] done` (or `dry run done`). Run VACUUM afterwards.
 *
 * Args:
 *   db: The open archive (stop `serve` first).
 *   dry_run: Count what would change without writing.
 *   red: Redactor.
 *   log: Logger.
 *
 * Returns:
 *   The totals, or the first error (chunks rewritten before it stay rewritten).
 */
[[nodiscard]] Result<RescrubTotals> rescrub(db::Db& db, bool dry_run, const Redactor& red, Log& log);

}  // namespace tdb
