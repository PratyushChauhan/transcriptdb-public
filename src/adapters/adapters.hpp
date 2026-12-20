#pragma once
// Source adapters (port of src/adapters/*.ts): where each agent keeps its transcripts (discover) and how its stored
// records become sessions (normalize). Adapters dispatch with a switch on their Id (no virtual functions).

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/common.hpp"
#include "core/log.hpp"
#include "core/normalize.hpp"
#include "core/store.hpp"

namespace tdb::adapters {

/** One adapter per kind of source. */
enum class Id : uint8_t {
  cursor_cli,
  cursor_transcripts,
  cursor_sdk,
  cursor_ide,
  claude,
  claude_files,
  codex,
  opencode,
  opencode_files,
  gemini,
  history,
};

/** What the registry knows about an adapter (TS `Adapter` without its functions). */
struct Adapter {
  Id id;
  std::string_view name;   // unique, stored on source_files.adapter
  std::string_view agent;  // agent label of its sessions
  bool has_normalize;      // false: raw-only source
};

/** Every known adapter, in ingest order (main dataset first), like `ADAPTERS`. */
inline constexpr std::array<Adapter, 11> kAdapters{{
    {Id::cursor_cli, "cursor-cli", "cursor-cli", true},
    {Id::cursor_transcripts, "cursor-transcripts", "cursor-cli", true},
    {Id::cursor_sdk, "cursor-sdk", "cursor-cli", false},
    {Id::cursor_ide, "cursor-ide", "cursor-ide", false},
    {Id::claude, "claude", "claude", true},
    {Id::claude_files, "claude-files", "claude", false},
    {Id::codex, "codex", "codex", true},
    {Id::opencode, "opencode", "opencode", true},
    {Id::opencode_files, "opencode-files", "opencode", false},
    {Id::gemini, "gemini", "gemini", true},
    {Id::history, "history", "history", false},
}};

/**
 * Finds an adapter by name, like `byName.get(name)`.
 *
 * Args:
 *   name: The adapter name, e.g. "claude".
 *
 * Returns:
 *   The adapter, or nullopt for an unknown name.
 */
[[nodiscard]] std::optional<Adapter> by_name(std::string_view name);

/**
 * Lists an adapter's sources under `home`, like `adapter.discover(home, platform)`. Each pattern's matches are merged
 * without duplicates and sorted in UTF-16 code unit order (JS default sort); gemini and history concatenate two such
 * lists. A pattern whose scan fails (unreadable folder) gives no sources, as in TS; the failure is logged at debug.
 *
 * Args:
 *   id: The adapter.
 *   home: Home folder to scan.
 *   platform: "linux", "darwin" or "win32" (picks the Cursor IDE path).
 *   log: Logger.
 *
 * Returns:
 *   The sources (absolute paths with '/' separators).
 */
[[nodiscard]] std::vector<norm::Source> discover(Id id, const std::string& home, std::string_view platform, Log& log);

/**
 * Turns every stored record of one source into sessions, like `adapter.normalize(records, {path})`. Deterministic.
 * Fails where the TS normalizer throws (for example a null item in a content array, or a malformed Cursor root).
 *
 * Args:
 *   id: The adapter (one with has_normalize).
 *   records: The source's records in read_records order (moved in: OpenCode keeps only the latest per key).
 *   path: The source path.
 *   log: Logger (Cursor logs at debug when the latest root is missing).
 *
 * Returns:
 *   The sessions, or an error (also for a raw-only adapter).
 */
[[nodiscard]] Result<std::vector<norm::Session>> normalize(Id id, std::vector<store::StoredRecord> records,
                                                           std::string_view path, Log& log);

namespace detail {

/** One protobuf field (TS `{f, w, v}`). Numbers are doubles, as JS computes them. */
struct Field {
  double f = 0;            // field number: Math.floor(key / 8) (NaN or Infinity for absurd keys)
  int w = 0;               // wire type: key & 7
  double num = 0;          // the value of a varint field (w = 0)
  std::string_view bytes;  // the bytes of other fields (a view into the decoded buffer)
};

/**
 * Decodes one level of protobuf wire format exactly like `protoFields` (varints summed as doubles, fixed-size fields
 * cut at the end of the buffer).
 *
 * Args:
 *   b: The buffer; fields point into it.
 *
 * Returns:
 *   The fields, or "Error: truncated varint", "Error: length overrun" or "Error: wire type N" (TS Error texts).
 */
[[nodiscard]] Result<std::vector<Field>> proto_fields(std::string_view b);

// The normalizers behind normalize(). Args: records and path (and log) as in normalize(). Returns: the sessions,
// or an error where TS throws.
[[nodiscard]] Result<std::vector<norm::Session>> claude(const std::vector<store::StoredRecord>& records,
                                                        std::string_view path);
[[nodiscard]] Result<std::vector<norm::Session>> codex(const std::vector<store::StoredRecord>& records,
                                                       std::string_view path);
[[nodiscard]] Result<std::vector<norm::Session>> cursor_cli(const std::vector<store::StoredRecord>& records,
                                                            std::string_view path, Log& log);
[[nodiscard]] Result<std::vector<norm::Session>> cursor_transcripts(const std::vector<store::StoredRecord>& records,
                                                                    std::string_view path);
[[nodiscard]] Result<std::vector<norm::Session>> gemini(const std::vector<store::StoredRecord>& records,
                                                        std::string_view path);
[[nodiscard]] Result<std::vector<norm::Session>> opencode(std::vector<store::StoredRecord> records);

}  // namespace detail
}  // namespace tdb::adapters
