#pragma once
// Where transcriptdb keeps its files: CONFIG_DIR, STATE_DIR, DIST_DIR (config.ts), DEFAULT_DB (db.ts), KEY_PATH
// (redact.ts). Computed once at startup and passed around as `const Paths&` (no globals).

#include <string>
#include <string_view>

namespace tdb {

/** The archive's file locations. */
struct Paths {
  std::string home;        // os.homedir()
  std::string config_dir;  // TRANSCRIPTDB_CONFIG ?? <home>/.config/transcriptdb
  std::string state_dir;   // <home>/.local/state/transcriptdb
  std::string dist_dir;    // TRANSCRIPTDB_DIST ?? <home>/.local/share/transcriptdb/dist
  std::string db;          // TRANSCRIPTDB_DB ?? <home>/.local/share/transcriptdb/transcripts.db
  std::string key_path;    // TRANSCRIPTDB_REDACTION_KEY ?? <home>/.config/transcriptdb/redaction.key (not CONFIG_DIR)

  /**
   * Reads the locations from the environment like the TS modules do at load time. A set variable is used as is,
   * even when empty (`??`); defaults are `path.join(os.homedir(), …)`.
   *
   * Returns:
   *   The locations.
   */
  [[nodiscard]] static Paths from_env();
};

/**
 * Normalizes a path lexically like Node's `path.normalize` (posix, or win32 on Windows) and drops a trailing
 * separator: repeated separators collapse, `.` segments go, `..` removes the segment before it. On Windows '/'
 * becomes '\' and a drive prefix ("C:") is kept; UNC prefixes are not handled.
 *
 * Args:
 *   path: The path.
 *
 * Returns:
 *   The normalized path ("." for an empty relative result).
 */
[[nodiscard]] std::string normalize_path(std::string_view path);

/**
 * Joins two paths like Node's `path.join` (posix, or win32 on Windows): an empty `dir` is skipped, then the result
 * goes through normalize_path.
 *
 * Args:
 *   dir: The first part (may be empty).
 *   name: The part to append.
 *
 * Returns:
 *   The joined, normalized path.
 */
[[nodiscard]] std::string path_join(std::string_view dir, std::string_view name);

}  // namespace tdb
