#pragma once
// Shared conventions: errors are values (AGENTS.md rule 7), never exceptions.

#include <expected>
#include <string>
#include <utility>

namespace tdb {

/** What went wrong, with enough context to debug it (path, table, key). */
struct Error {
  std::string message;
};

/** The result of an operation that can fail. */
template <class T>
using Result = std::expected<T, Error>;

/**
 * Builds a failed Result.
 *
 * Args:
 *   message: What went wrong, with context.
 *
 * Returns:
 *   A value that converts to any Result<T>.
 */
[[nodiscard]] inline std::unexpected<Error> fail(std::string message) {
  return std::unexpected(Error{std::move(message)});
}

/** Bump whenever the redaction rules change, so stored records can be found and rescanned. */
inline constexpr int kRedactionVersion = 3;  // v2: transcriptdb tokens and --key args; v3: ElevenLabs, env var JSON, API-key UUIDs

/** One replaced secret: the rule that found it and the tag that replaced it (never the secret). */
struct Hit {
  std::string rule;
  std::string tag;
};

}  // namespace tdb
