#pragma once
// The flow view's data (port of src/flow.ts): the last pass of each machine, the upload events of the last hour, and a
// snapshot of the archive for GET /v1/flow (counts, names and paths only; no transcript text). There is no global
// state: the server owns one Flow and passes it the events that TS sent to `noteBatch`.

#include <cstddef>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "core/common.hpp"
#include "core/db.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "ingest.hpp"

namespace tdb {

/** Upload events this old leave the list when the next event arrives (TS `HOUR`). */
inline constexpr double kFlowWindowMs = 3600'000;
/** Most upload events kept (AGENTS.md rule 3); past it the oldest go first. */
inline constexpr size_t kMaxFlowEvents = 100'000;
/** Most machines whose last pass is kept; hosts come from server.json tokens, so this is never reached in practice. */
inline constexpr size_t kMaxFlowHosts = 1000;
/** A snapshot is reused for this long (TS: 10 s). */
inline constexpr double kFlowCacheMs = 10'000;

/**
 * Steps a prepared (and bound) statement to its end, like bun:sqlite's `all()`.
 *
 * Args:
 *   st: The statement.
 *
 * Returns:
 *   One object per row (JS property order; values as bun:sqlite gives them, a BLOB as its bytes decoded as UTF-8), or
 *   a SQLite error.
 */
[[nodiscard]] Result<json::Array> all_rows(db::Stmt& st);

/** In-memory activity since the server started, and the snapshot behind the flow view. Thread-safe. */
class Flow {
 public:
  /**
   * Starts empty; `startedAt` is now.
   *
   * Args:
   *   log: Logger (warns when a limit drops data); must outlive the Flow.
   */
  explicit Flow(Log& log);

  /**
   * Keeps a machine's last pass, like `passes.set(host, pass)`.
   *
   * Args:
   *   host: The machine.
   *   pass: The heartbeat body with `at` added, or the server's own pass `{at, every, sources, records, failed, errors}`.
   */
  void set_pass(const std::string& host, json::Value pass);

  /**
   * Records one upload or failed upload, like `noteBatch`: kept in time order; then events older than an hour are
   * dropped (only here, as in TS, so an idle server keeps showing its last hour).
   *
   * Args:
   *   e: The event; `at` says when it happened.
   */
  void note(BatchEvent e);

  /**
   * Builds the data behind the flow view, like `flowSnapshot`: machines and their sources, uploads in the last hour,
   * redaction hits, the raw archive, the normalized layer and the search index. Reused for kFlowCacheMs.
   *
   * Args:
   *   db: A connection to the archive that only this call uses while it runs.
   *   db_path: The archive file (its size and its -wal file's size are reported).
   *   version: The server version.
   *   sentry: Whether Sentry is on.
   *
   * Returns:
   *   `{now, server, machines, uploads, redaction, archive, normalized, search}` in the TS shape, or a SQLite or stat
   *   error.
   */
  [[nodiscard]] Result<json::Value> snapshot(db::Db& db, const std::string& db_path, std::string_view version,
                                             bool sentry);

 private:
  /** Returns: the machines with their adapters, in order of first appearance. Args: files: rows of the files query. */
  [[nodiscard]] json::Array machines(const json::Array& files) const;
  /** Returns: `{batches1h, records1h, errors}` of the kept events. */
  [[nodiscard]] json::Value uploads() const;

  Log& log_;
  const double started_at_;
  mutable std::mutex mu_;
  std::map<std::string, json::Value> passes_;  // host -> last pass
  std::deque<BatchEvent> events_;              // oldest first
  std::optional<std::pair<double, json::Value>> cache_;  // when it was built, and the snapshot
};

}  // namespace tdb
