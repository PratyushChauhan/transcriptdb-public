#pragma once
// Normalized sessions (port of src/core/normalize.ts) and the JavaScript value rules that the adapters copy: `??`,
// `||`, typeof, String(), Number(), `===`, Map keys and TypeErrors. See "Normalize" in docs/cpp-port.md.
//
// Every field that TS fills from source data is a json::Value, because the source decides its type: a title can be
// a number, a role can be missing. bun:sqlite then binds undefined and null as NULL, numbers as numbers, and fails
// the insert for an object or array; replace_sessions() binds the same way (db::Stmt::bind of a json::Value).

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/common.hpp"
#include "core/db.hpp"
#include "core/json.hpp"

namespace tdb::norm {

/** What a part holds (the `kind` column). */
enum class PartKind : uint8_t { text, reasoning, tool_call, tool_result, image, file, system, summary, data };

/** One content block of a message (TS `Part`). */
struct Part {
  PartKind kind = PartKind::data;
  json::Value text{};          // stored as `text ?? null`
  json::Value tool_name{};     // stored as `toolName ?? null`
  json::Value tool_call_id{};  // stored as `toolCallId ?? null`
  json::Value data{};          // stored as JSON.stringify(data), or NULL when undefined
  bool opaque = false;
};

/** One message (TS `Message`). `role` is NOT NULL: undefined or null fails the insert, as in TS. */
struct Message {
  json::Value role{};
  json::Value external_id{};
  json::Value parent_external_id{};
  json::Value model{};
  json::Value created_at{};
  json::Value usage{};  // stored as JSON
  json::Value meta{};   // stored as JSON
  std::optional<int64_t> record_id{};
  std::vector<Part> parts{};
};

/** One session (TS `Session`). Unset fields stay undefined. */
struct Session {
  json::Value external_id{};
  json::Value parent_external_id{};
  json::Value cwd{};
  json::Value git_branch{};
  json::Value title{};
  json::Value model{};
  json::Value agent_version{};
  json::Value started_at{};  // when nullish, the earliest truthy message time is stored
  json::Value ended_at{};    // when nullish, the latest truthy message time is stored
  json::Value meta{};        // stored as JSON
  std::vector<Message> messages{};
};

/** One discovered source (TS `Source`). */
struct Source {
  std::string path{};  // absolute, with '/' separators
  std::string kind{};  // "jsonl", "file" or "sqlite"
  std::optional<std::vector<std::string>> tables{};                         // sqlite table allowlist
  std::vector<std::pair<std::string, std::vector<std::string>>> ignore{};  // columns left out per table; empty: unset
};

/** Rows that replace_sessions() inserted. */
struct Counts {
  int64_t sessions = 0;
  int64_t messages = 0;
  int64_t parts = 0;
};

/** A SQLite value as capture.ts encoded it, decoded back (TS `decodeValue`). */
struct Decoded {
  json::Value value;                 // the value (a string for $utf8 and $hexjson); unused when bytes is set
  std::optional<std::string> bytes;  // set for $b64: the bytes (a Buffer in TS)
};

/**
 * Names a part kind.
 *
 * Args:
 *   k: The kind.
 *
 * Returns:
 *   The `kind` column text, e.g. "tool_call".
 */
[[nodiscard]] std::string_view kind_name(PartKind k);

/**
 * Parses a stored record as JSON, like `json(r)`: TextDecoder (drops a BOM, invalid UTF-8 becomes U+FFFD), then
 * JSON.parse.
 *
 * Args:
 *   bytes: The record's bytes.
 *
 * Returns:
 *   The value, or undefined when the record is not JSON.
 */
[[nodiscard]] json::Value parse_record(std::string_view bytes);

/**
 * Turns a value into text like `str(v)`: null and undefined stay null, a string stays itself, anything else
 * becomes JSON.stringify(v).
 *
 * Args:
 *   v: Any value.
 *
 * Returns:
 *   null or a string.
 */
[[nodiscard]] json::Value str(const json::Value& v);

/**
 * Reads a time like `ts(v)`: a number stays itself, a string goes through Date.parse (NaN and 0 become undefined).
 *
 * Args:
 *   v: Any value.
 *
 * Returns:
 *   A number, or undefined.
 */
[[nodiscard]] json::Value ts(const json::Value& v);

/**
 * Converts a value like `String(v)` (and template literals): arrays join their items with ",", objects give
 * "[object Object]".
 *
 * Args:
 *   v: Any value.
 *
 * Returns:
 *   The WTF-8 text.
 */
[[nodiscard]] std::string to_string(const json::Value& v);

/**
 * Converts a value like `Number(v)` (also used by `-` and Math.min): strings are trimmed and parsed as JS numeric
 * literals ("" is 0), objects give NaN, arrays go through String().
 *
 * Args:
 *   v: Any value.
 *
 * Returns:
 *   The number (NaN when it does not parse).
 */
[[nodiscard]] double to_number(const json::Value& v);

/**
 * Compares like `a === b`. Two objects or arrays are never equal here, because every value comes from its own
 * JSON.parse.
 *
 * Args:
 *   a: First value.
 *   b: Second value.
 *
 * Returns:
 *   Whether the values are strictly equal.
 */
[[nodiscard]] bool strict_equals(const json::Value& a, const json::Value& b);

/**
 * Builds a Map/Set key with SameValueZero semantics (`-0` equals `0`, `5` differs from `"5"`).
 *
 * Args:
 *   v: Any value.
 *
 * Returns:
 *   The key, or nullopt for an object or array (its identity is unique, so no other key ever equals it).
 */
[[nodiscard]] std::optional<std::string> same_value_key(const json::Value& v);

/**
 * Checks a property access `v.x` like JS: reading a property of null or undefined throws a TypeError.
 *
 * Args:
 *   v: The value whose property is read.
 *   expr: The JS expression, for the error text.
 *
 * Returns:
 *   Nothing, or "TypeError: null is not an object (evaluating '<expr>')".
 */
[[nodiscard]] Result<void> need_object(const json::Value& v, std::string_view expr);

/**
 * Gets the items of `(v ?? []).map(...)`: null and undefined give no items, an array its items, anything else
 * throws a TypeError (a string has no map).
 *
 * Args:
 *   v: The value.
 *   expr: The JS expression, for the error text.
 *
 * Returns:
 *   The items, or "TypeError: <expr> is not a function".
 */
[[nodiscard]] Result<std::span<const json::Value>> array_items(const json::Value& v, std::string_view expr);

/**
 * Gets the items of `for (x of v ?? [])` or `[...(v ?? [])]`: null and undefined give no items, an array its
 * items, a string one string per code point; anything else throws a TypeError.
 *
 * Args:
 *   v: The value.
 *   chars: Storage for the code point strings of a string value.
 *   spread: True for a spread `[...v]`, false for `for...of` (they throw different JSC texts).
 *
 * Returns:
 *   The items (they may point into `chars`), or JSC's TypeError: "Spread syntax requires
 *   ...iterable[Symbol.iterator] to be a function", or "<number|true|false|{}> is not iterable".
 */
[[nodiscard]] Result<std::span<const json::Value>> iterate(const json::Value& v, json::Array& chars, bool spread);

/**
 * Takes the first UTF-16 code units of a string, like `s.slice(0, n)` (a split surrogate pair leaves a lone high
 * surrogate).
 *
 * Args:
 *   s: WTF-8 text.
 *   n: Number of code units.
 *
 * Returns:
 *   The prefix.
 */
[[nodiscard]] std::string slice_units(std::string_view s, size_t n);

/**
 * Reads one '/'-separated piece of a path, like `path.split('/').at(-from_end)`.
 *
 * Args:
 *   path: The path.
 *   from_end: 1 for the last piece, 2 for the one before, and so on.
 *
 * Returns:
 *   The piece as a string, or undefined when the path has fewer pieces.
 */
[[nodiscard]] json::Value path_piece(std::string_view path, size_t from_end);

/**
 * Decodes a SQLite value that capture encoded, like `decodeValue`: `{$utf8}` and `{$hexjson}` give their text,
 * `{$b64}` gives bytes (Buffer.from(s, 'base64')), anything else stays as it is.
 *
 * Args:
 *   v: The encoded value.
 *
 * Returns:
 *   The decoded value, or a TypeError when `$b64` is not a string (Buffer.from throws).
 */
[[nodiscard]] Result<Decoded> decode_value(const json::Value& v);

/**
 * Replaces every normalized row derived from one source file, like `replaceSessions`. Call inside a transaction.
 * Values bind like bun:sqlite (strict mode). A session without started_at/ended_at gets the earliest/latest truthy
 * message time (Math.min/Math.max when there are two or more).
 *
 * Args:
 *   db: The open archive (foreign keys on, so deleting sessions deletes their messages and parts).
 *   file_id: The source_files row.
 *   agent: Agent label of the adapter.
 *   sessions: The adapter's sessions.
 *
 * Returns:
 *   Counts of inserted sessions, messages and parts, or the first SQLite or binding error.
 */
[[nodiscard]] Result<Counts> replace_sessions(db::Db& db, int64_t file_id, std::string_view agent,
                                              const std::vector<Session>& sessions);

}  // namespace tdb::norm
