#pragma once
// One collector pass (port of collectOnce in src/collect.ts): capture every discovered source here (redacted), upload
// it to the server with an Uploader, keep each source's cursor in <state_dir>/collector-state.json once the server has
// its final batch, and report the pass to the server as a heartbeat.

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "adapters/adapters.hpp"
#include "core/common.hpp"
#include "core/log.hpp"
#include "core/paths.hpp"
#include "core/redact.hpp"
#include "uploader.hpp"

namespace tdb {

/** One failed source of a pass. */
struct CollectError {
  std::string path;
  std::string error;  // the JS `e.message` form
};

/** Totals of one collector pass (TS `collectOnce` result). */
struct CollectTotals {
  int64_t sources = 0;
  int64_t uploaded = 0;  // sources that sent records
  int64_t records = 0;   // records the server acknowledged
  int64_t failed = 0;
  std::vector<CollectError> errors;  // every failure; the heartbeat sends the first 20
};

/**
 * Runs one collection pass, like `collectOnce`. Each source's cursor is saved only after the server acknowledged
 * its final batch; a failed source is logged (`[collect] source failed; will retry next pass`), counted and retried
 * next pass. Logs `[collect] pass done`, then posts `{sources, uploaded, records, failed, errors (first 20), every}`
 * to /v1/heartbeat; a heartbeat failure only logs `[collect] heartbeat not accepted` at warn.
 *
 * Args:
 *   cfg: Server URL and token (collector.json).
 *   list: Adapters to run, in order.
 *   home: Home folder to discover sources under.
 *   every: Seconds until the next pass (0 for a one-off), sent in the heartbeat.
 *   paths: File locations (key_path must exist; collector-state.json is in state_dir).
 *   red: Redactor (with the server's key).
 *   log: Logger.
 *
 * Returns:
 *   The totals, or an error: no redaction key, an unreadable collector-state.json, or a server URL that does not
 *   parse.
 */
[[nodiscard]] Result<CollectTotals> collect_once(const CollectorConfig& cfg, std::span<const adapters::Adapter> list,
                                                 const std::string& home, double every, const Paths& paths,
                                                 const Redactor& red, Log& log);

}  // namespace tdb
