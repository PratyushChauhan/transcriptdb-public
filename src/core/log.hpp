#pragma once
// Leveled logger (port of src/core/log.ts). One line per event:
//   <ISO time> <LEVEL padded to 5> [scope] msg <JSON data>
// to stderr or appended to a file. Optionally keeps a bounded queue of entries for the Sentry sender.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "core/common.hpp"
#include "core/json.hpp"

namespace tdb {

/** Thread-safe leveled logger. Pass it by reference; there is no global instance. */
class Log {
 public:
  enum class Level : uint8_t { debug, info, warn, error };

  /** One written line, kept for a later sender (Sentry). */
  struct Entry {
    Level level;
    std::string scope;
    std::string msg;
    json::Value data;  // undefined when the call had no data
    double time_ms;    // ms since the epoch
  };

  /** Uses LOG_LEVEL (debug|info|warn|error); anything else means info. */
  Log();

  /**
   * Writes lines at `min` and above (LOG_LEVEL is not read).
   *
   * Args:
   *   min: Lowest level that is written.
   */
  explicit Log(Level min);

  /**
   * Appends every later line to `path` instead of stderr, creating its parent folders (like `logTo`).
   *
   * Args:
   *   path: Log file, as UTF-8 (also on Windows, where a narrow std::filesystem::path means the ANSI code page).
   *
   * Returns:
   *   An error when the parent folders cannot be created (lines then still go to stderr).
   */
  [[nodiscard]] Result<void> to_file(const std::string& path);

  /**
   * Starts keeping written entries for drain(). When full, the oldest entry is dropped and counted.
   *
   * Args:
   *   capacity: Most entries kept (at least 1).
   */
  void enable_queue(size_t capacity);

  /**
   * Takes the queued entries.
   *
   * Returns:
   *   The entries written since the last drain, oldest first.
   */
  [[nodiscard]] std::vector<Entry> drain();

  /**
   * Counts the entries the full queue dropped.
   *
   * Returns:
   *   How many queued entries were dropped because the queue was full, since the start.
   */
  [[nodiscard]] uint64_t dropped() const;

  /**
   * Checks a level against the minimum.
   *
   * Args:
   *   level: A level.
   *
   * Returns:
   *   Whether lines at that level are written.
   */
  [[nodiscard]] bool enabled(Level level) const { return level >= min_; }

  /**
   * Writes one line (when the level is enabled) and queues it.
   *
   * Args:
   *   level: Severity.
   *   scope: Subsystem, e.g. `ingest`.
   *   msg: What happened.
   *   data: Fields printed as JSON after the message; undefined prints nothing. Convert errors to strings first.
   */
  void write(Level level, std::string_view scope, std::string_view msg, const json::Value& data = {});

  /** Calls write(Level::debug, ...). Args: scope, msg and data as in write(). */
  void debug(std::string_view scope, std::string_view msg, const json::Value& data = {}) {
    write(Level::debug, scope, msg, data);
  }
  /** Calls write(Level::info, ...). Args: scope, msg and data as in write(). */
  void info(std::string_view scope, std::string_view msg, const json::Value& data = {}) {
    write(Level::info, scope, msg, data);
  }
  /** Calls write(Level::warn, ...). Args: scope, msg and data as in write(). */
  void warn(std::string_view scope, std::string_view msg, const json::Value& data = {}) {
    write(Level::warn, scope, msg, data);
  }
  /** Calls write(Level::error, ...). Args: scope, msg and data as in write(). */
  void error(std::string_view scope, std::string_view msg, const json::Value& data = {}) {
    write(Level::error, scope, msg, data);
  }

  /**
   * Names a level.
   *
   * Args:
   *   level: A level.
   *
   * Returns:
   *   Its lowercase name (`debug`, `info`, `warn`, `error`), as Sentry's logger methods are named.
   */
  [[nodiscard]] static std::string_view name(Level level);

  /**
   * Formats one line like log.ts (with the trailing newline).
   *
   * Args:
   *   time_ms: Ms since the epoch.
   *   level: Severity.
   *   scope: Subsystem.
   *   msg: Message.
   *   data: Fields, or undefined.
   *
   * Returns:
   *   The line.
   */
  [[nodiscard]] static std::string format(double time_ms, Level level, std::string_view scope, std::string_view msg,
                                          const json::Value& data);

 private:
  const Level min_;
  mutable std::mutex mu_;
  std::filesystem::path file_;  // empty: stderr
  std::deque<Entry> queue_;
  size_t capacity_ = 0;  // 0: no queue
  uint64_t dropped_ = 0;
};

}  // namespace tdb
