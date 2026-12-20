#pragma once
// Reads new records from transcript sources (port of src/core/capture.ts). See "Capture" in docs/cpp-port.md.
// The archive dedupes by (key, SHA-256 of the bytes), so keys, bytes and cursors must match the TS version exactly.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/common.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "core/redact.hpp"

namespace tdb::capture {

/** Reader type of a source (TS `SourceKind`). */
enum class Kind : uint8_t { jsonl, file, sqlite };

/** Columns to leave out per table (TS `Record<string, string[]>`), in the adapter's key order. */
using Ignore = std::vector<std::pair<std::string, std::vector<std::string>>>;

/** One source to capture (TS `Source`). */
struct Source {
  Kind kind = Kind::jsonl;
  std::string path;                                // absolute path
  std::optional<std::vector<std::string>> tables;  // sqlite: table allowlist (unset: every non-virtual table)
  Ignore ignore;                                   // sqlite: columns that alone must never make a new version
};

/** Tables with more rows are read incrementally; smaller ones are re-read whole (dedupe makes that free). */
inline constexpr double kFullScanMaxRows = 5000;

/**
 * Reads a kind name.
 *
 * Args:
 *   name: "jsonl", "file" or "sqlite".
 *
 * Returns:
 *   The kind, or nullopt for another name (TS capture() read any other name as sqlite, reredact() as jsonl).
 */
[[nodiscard]] std::optional<Kind> parse_kind(std::string_view name);

/**
 * Names a kind.
 *
 * Args:
 *   kind: The kind.
 *
 * Returns:
 *   "jsonl", "file" or "sqlite".
 */
[[nodiscard]] std::string_view kind_name(Kind kind);

/**
 * Captures new records from one source into `w`, like `capture`. Sinks: store::RecordWriter and Uploader (the
 * explicit instantiations in capture.cpp); each has `Result<void> add(store::NewRecord)`.
 *
 * - jsonl: complete new lines since the cursor (a replaced or truncated file restarts at 0); key and seq are the
 *   line's byte offset. UTF-8 lines are redacted as JSON, other lines as bytes. Cursor `{"ino","off"}`.
 * - file: the whole file as one record keyed "file" when its mtime or size changed; seq is trunc(mtimeMs).
 *   Cursor `{"mtime","size"}`.
 * - sqlite: each row as `{"t":table,"r":row}`, keyed `table:pk1|pk2` (or `table:rowid`); tables over
 *   kFullScanMaxRows rows are read from the cursor on (by time_updated, else rowid). Cursor `{"mtime","tables"}`.
 *
 * Args:
 *   src: The source.
 *   cursor: The cursor returned by the previous capture of this source (null or undefined: first run).
 *   w: Sink for the redacted records.
 *   red: Redactor.
 *   log: Logger (`[capture] sqlite table` debug lines, the temp-copy warning).
 *
 * Returns:
 *   The cursor to store once the sink's records are committed, or the first error (stat, read, SQLite, redaction or
 *   sink).
 */
template <class Sink>
[[nodiscard]] Result<json::Value> capture(const Source& src, const json::Value& cursor, Sink& w, const Redactor& red,
                                          Log& log);

/**
 * Re-applies the current rules to one stored record that an older rule set redacted, the same way its reader
 * redacted it at capture time, like `reredact`. Tags from the older pass stay as they are.
 *
 * Args:
 *   kind: Reader type of the record's source.
 *   path: Source path (a `file` source is JSON when it ends in ".json").
 *   bytes: Stored record bytes.
 *   red: Redactor.
 *
 * Returns:
 *   The new bytes and hits (no hits: the bytes unchanged), or an error (redaction, or a sqlite record that is not
 *   `{"t":…,"r":{…}}` JSON).
 */
[[nodiscard]] Result<RedactedBytes> reredact(Kind kind, std::string_view path, std::string_view bytes, const Redactor& red);

}  // namespace tdb::capture
