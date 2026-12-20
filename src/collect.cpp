// Port of collectOnce in src/collect.ts (the Uploader is in uploader.cpp). See collect.hpp.
#include "collect.hpp"

#include <algorithm>
#include <cstddef>
#include <format>
#include <string_view>
#include <utility>

#include "core/capture.hpp"
#include "core/config.hpp"
#include "core/fsx.hpp"
#include "core/http.hpp"
#include "core/json.hpp"
#include "ingest.hpp"

namespace tdb {
namespace {

constexpr std::string_view kStateFile = "collector-state.json";
constexpr size_t kHeartbeatErrors = 20;  // errors sent with a heartbeat

/** Returns: the `cursors` object of the collector state, or nullptr when it has none. */
json::Object* state_cursors(json::Value& state) {
  json::Object* top = state.mutable_obj();
  if (top == nullptr) return nullptr;
  for (auto& [k, v] : *top) {
    if (k == "cursors") return v.mutable_obj();
  }
  return nullptr;
}

/**
 * Captures and uploads one source; once the server has its final batch, stores the new cursor in `state` and saves
 * collector-state.json. Adds to `t` when records went out.
 *
 * Returns:
 *   Nothing, or the first error (capture, upload or save).
 */
Result<void> collect_source(const CollectorConfig& cfg, const adapters::Adapter& a, const norm::Source& src,
                            json::Value& state, const Paths& paths, const Redactor& red, Log& log, CollectTotals& t) {
  json::Object* cursors = state_cursors(state);
  // TS throws a TypeError here too (reading or writing state.cursors[path] of a missing object).
  if (cursors == nullptr) return fail(std::format("TypeError: {} has no \"cursors\" object", kStateFile));
  json::Value prev = nullptr;
  for (const auto& [path, cursor] : *cursors) {
    if (path == src.path) prev = cursor;
  }
  const capture::Source cs = capture_source(src);
  Uploader up(cfg, cs, a.name, log);
  auto cursor = capture::capture(cs, prev, up, red, log);
  if (!cursor) return std::unexpected(cursor.error());
  if (auto ok = up.finish(*cursor); !ok) return ok;
  json::set(*cursors, src.path, std::move(*cursor));
  if (auto ok = config::save(paths.state_dir, kStateFile, state); !ok) return ok;
  if (up.sent() > 0) {
    ++t.uploaded;
    t.records += up.sent();
  }
  return {};
}

/**
 * Posts the pass totals to /v1/heartbeat as `{...t, every, errors: t.errors.slice(0, 20)}`. Older servers answer 404,
 * and the heartbeat only feeds the flow view and alerts, so a failure only logs a warning.
 *
 * Returns:
 *   Nothing, or an error for a server URL that does not parse (TS `new URL` throws there).
 */
Result<void> heartbeat(const CollectorConfig& cfg, const CollectTotals& t, double every, Log& log) {
  json::Array errors;
  errors.reserve(std::min(t.errors.size(), kHeartbeatErrors));
  for (size_t i = 0; i < t.errors.size() && i < kHeartbeatErrors; ++i)
    errors.push_back(json::object({{"path", t.errors[i].path}, {"error", t.errors[i].error}}));
  const json::Value body = json::object({{"sources", t.sources},
                                         {"uploaded", t.uploaded},
                                         {"records", t.records},
                                         {"failed", t.failed},
                                         {"errors", std::move(errors)},
                                         {"every", every}});
  const auto url = http::url_join(cfg.server, "/v1/heartbeat");
  if (!url) return std::unexpected(url.error());
  const http::Headers headers{{"authorization", "Bearer " + cfg.token}, {"content-type", "application/json"}};
  const auto res = http::request("POST", *url, headers, json::stringify(body).value_or("{}"), kUploadMaxS, kUploadIdleS);
  if (!res) {
    log.warn("collect", "heartbeat not accepted", json::object({{"status", res.error().message}}));
  } else if (res->status < 200 || res->status > 299) {
    log.warn("collect", "heartbeat not accepted", json::object({{"status", res->status}}));
  }
  return {};
}

}  // namespace

Result<CollectTotals> collect_once(const CollectorConfig& cfg, std::span<const adapters::Adapter> list,
                                   const std::string& home, double every, const Paths& paths, const Redactor& red,
                                   Log& log) {
  if (!fsx::exists(paths.key_path))
    return fail(std::format("no redaction key at {}; run \"transcriptdb setup\" with the server's key first", paths.key_path));
  auto state = config::load(paths.state_dir, kStateFile, json::object({{"cursors", json::Object{}}}));
  if (!state) return std::unexpected(state.error());
  CollectTotals t;
  for (const adapters::Adapter& a : list) {
    for (const norm::Source& src : adapters::discover(a.id, home, fsx::platform(), log)) {
      ++t.sources;
      const auto ok = collect_source(cfg, a, src, *state, paths, red, log, t);
      if (ok) continue;
      std::string error = js_message(ok.error().message);
      ++t.failed;
      log.error("collect", "source failed; will retry next pass",
                json::object({{"adapter", a.name}, {"path", src.path}, {"error", error}}));
      t.errors.push_back({src.path, std::move(error)});
    }
  }
  log.info("collect", "pass done",
           json::object({{"sources", t.sources},
                         {"uploaded", t.uploaded},
                         {"records", t.records},
                         {"failed", t.failed},
                         {"errors", t.errors.size()}}));
  if (auto ok = heartbeat(cfg, t, every, log); !ok) return std::unexpected(ok.error());
  return t;
}

}  // namespace tdb
