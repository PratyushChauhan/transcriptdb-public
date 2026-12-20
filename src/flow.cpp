// Port of src/flow.ts. See flow.hpp.
#include "flow.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <format>
#include <initializer_list>
#include <variant>
#include <vector>

#include "adapters/adapters.hpp"
#include "core/fsx.hpp"
#include "core/text.hpp"

namespace tdb {
namespace {

constexpr size_t kMaxRows = 1'000'000;  // most rows one flow query returns (AGENTS.md rule 2); sources number thousands
constexpr size_t kMaxDirty = 50;        // dirty sources listed (`dirty.slice(0, 50)`)
constexpr size_t kMaxErrors = 20;       // upload errors listed (`.slice(-20)`)

/** Returns: ms since the epoch, like `Date.now()`. */
double now_ms() {
  using std::chrono::duration_cast, std::chrono::milliseconds, std::chrono::system_clock;
  return static_cast<double>(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

/** Returns: a column value as bun:sqlite gives it to JS (a BLOB never occurs in these queries; it reads as text). */
json::Value cell_value(const db::Cell& c) {
  if (const auto* n = std::get_if<double>(&c)) return *n;
  if (const auto* s = std::get_if<std::string>(&c)) return *s;
  if (const auto* b = std::get_if<db::Blob>(&c)) return text::decode_utf8(b->bytes);
  return nullptr;
}

/** Runs the snapshot's queries and keeps the first error, so the snapshot is built first and checked once. */
struct Reader {
  db::Db& db;
  std::optional<Error> err;

  /** Returns: the rows of `sql` (`db.query(sql).all()`), or none after an error. */
  json::Array all(std::string_view sql) {
    auto st = err ? Result<db::Stmt>(std::unexpected(*err)) : db.prepare(sql);
    auto rows = st ? all_rows(*st) : Result<json::Array>(std::unexpected(st.error()));
    if (rows) return std::move(*rows);
    err = err.value_or(rows.error());
    return {};
  }

  /** Returns: the first column of the first row (`Object.values(db.query(sql).get())[0]`), or undefined. */
  json::Value one(std::string_view sql) {
    const json::Array rows = all(sql);
    return rows.empty() || rows.front().obj().empty() ? json::Value() : rows.front().obj().front().second;
  }

  /** Returns: an object of one count per (key, query), in the given order. */
  json::Value counts(std::initializer_list<std::pair<std::string_view, std::string_view>> fields) {
    json::Object out;
    for (const auto& [key, sql] : fields) json::set(out, key, one(sql));
    return out;
  }
};

/** Returns: the size of the archive file plus its -wal file (a missing file counts 0), or a stat error. */
Result<double> file_bytes(const std::string& db_path) {
  double n = 0;
  for (const std::string& p : {db_path, db_path + "-wal"}) {
    const auto st = fsx::stat(p);
    if (st) n += st->size;
    if (!st && !fsx::is_missing(st.error())) return std::unexpected(st.error());
  }
  return n;
}

/** Returns: one upload event as JSON, `{at, host, adapter, records, error?}` (TS `{at: Date.now(), ...e}`). */
json::Value event_json(const BatchEvent& e) {
  json::Value v = json::object({{"at", e.at}, {"host", e.host}, {"adapter", e.adapter}, {"records", e.records}});
  if (e.error) json::set(*v.mutable_obj(), "error", *e.error);
  return v;
}

/** Returns: sources with records not yet normalized, raw-only adapters left out (they never normalize). */
json::Array dirty_sources(Reader& r) {
  json::Array out;
  for (json::Value& d : r.all(R"(select m.hostname host, f.adapter, f.path from source_files f join machines m on m.id = f.machine_id
     where (select max(id) from records r where r.source_file_id = f.id) > f.normalized_upto)")) {
    const auto a = d["adapter"].is_string() ? adapters::by_name(d["adapter"].str()) : std::nullopt;
    if (a && a->has_normalize) out.push_back(std::move(d));
  }
  return out;
}

}  // namespace

Result<json::Array> all_rows(db::Stmt& st) {
  json::Array out;
  for (size_t i = 0; i < kMaxRows; ++i) {
    const auto more = st.step();
    if (!more) return std::unexpected(more.error());
    if (!*more) return out;
    json::Object row;
    for (const auto& [name, cell] : st.js_row()) row.emplace_back(name, cell_value(cell));  // js_row is in JS order
    out.emplace_back(std::move(row));
  }
  return fail(std::format("query returned more than {} rows", kMaxRows));
}

Flow::Flow(Log& log) : log_(log), started_at_(now_ms()) {}

void Flow::set_pass(const std::string& host, json::Value pass) {
  const std::scoped_lock lock(mu_);
  if (passes_.size() >= kMaxFlowHosts && !passes_.contains(host)) {
    log_.warn("flow", "too many machines; pass not kept", json::object({{"host", host}, {"max", kMaxFlowHosts}}));
    return;
  }
  passes_.insert_or_assign(host, std::move(pass));
}

void Flow::note(BatchEvent e) {
  const std::scoped_lock lock(mu_);
  const double now = now_ms();
  // A local pass hands over its events when it ends, after uploads that came later; keep the list in time order.
  const auto at = std::ranges::upper_bound(events_, e.at, {}, &BatchEvent::at);
  events_.insert(at, std::move(e));
  while (!events_.empty() && events_.front().at < now - kFlowWindowMs) events_.pop_front();
  if (events_.size() > kMaxFlowEvents) {
    log_.warn("flow", "too many upload events; oldest dropped", json::object({{"max", kMaxFlowEvents}}));
    events_.pop_front();
  }
}

json::Array Flow::machines(const json::Array& files) const {
  struct Machine {
    json::Value host;
    json::Value os;
    json::Value pass;
    json::Array adapters;
  };
  std::vector<Machine> list;
  std::map<std::string, size_t, std::less<>> index;  // host -> position in list (TS Map order: first appearance)
  for (const json::Value& f : files) {
    const std::string_view host = f["host"].str();
    const auto [it, fresh] = index.try_emplace(std::string(host), list.size());
    if (fresh) {
      const auto p = passes_.find(it->first);
      list.push_back({f["host"], f["os"], p == passes_.end() ? json::Value(nullptr) : p->second, {}});
    }
    double records = 0;
    json::Value last = nullptr;
    for (const BatchEvent& e : events_) {
      if (e.host != host || e.adapter != f["adapter"].str()) continue;
      records += static_cast<double>(e.records);
      last = e.at;
    }
    list[it->second].adapters.push_back(json::object({{"name", f["adapter"]}, {"files", f["files"]},
                                                      {"lastSeen", f["last_seen"]}, {"records1h", records},
                                                      {"lastBatch", last}}));
  }
  json::Array out;
  out.reserve(list.size());
  for (Machine& m : list) {
    out.push_back(json::object({{"host", m.host}, {"os", m.os}, {"pass", m.pass}, {"adapters", std::move(m.adapters)}}));
  }
  return out;
}

json::Value Flow::uploads() const {
  int64_t batches = 0;
  double records = 0;
  json::Array errors;
  for (const BatchEvent& e : events_) {
    records += static_cast<double>(e.records);
    if (e.error && !e.error->empty()) {  // `e.error` is truthy
      errors.push_back(event_json(e));
    } else {
      ++batches;
    }
  }
  if (errors.size() > kMaxErrors) errors.erase(errors.begin(), errors.end() - kMaxErrors);
  return json::object({{"batches1h", batches}, {"records1h", records}, {"errors", std::move(errors)}});
}

Result<json::Value> Flow::snapshot(db::Db& db, const std::string& db_path, std::string_view version, bool sentry) {
  const std::scoped_lock lock(mu_);
  if (cache_ && now_ms() - cache_->first < kFlowCacheMs) return cache_->second;
  Reader r{db, std::nullopt};
  const json::Array files = r.all(
      "select m.hostname host, m.os, f.adapter, count(*) files, max(f.last_seen_at) last_seen from source_files f join "
      "machines m on m.id = f.machine_id group by 1, 2, 3");
  json::Array dirty = dirty_sources(r);
  const size_t dirty_count = dirty.size();
  if (dirty.size() > kMaxDirty) dirty.resize(kMaxDirty);
  json::Value redaction = json::object(
      {{"version", kRedactionVersion},
       {"rules", r.all("select rule, count(*) n from redactions group by 1 order by 2 desc")},
       {"stale", r.one(std::format("select count(*) from records where redaction_version < {}", kRedactionVersion))}});
  json::Value archive = r.counts({{"chunks", "select count(*) from chunks"}, {"records", "select count(*) from records"}});
  json::Value normalized = r.counts({{"sessions", "select count(*) from sessions"},
                                     {"messages", "select count(*) from messages"},
                                     {"parts", "select count(*) from parts"}});
  json::Value search = r.counts({{"indexed", "select count(*) from parts_fts_docsize"}});
  if (r.err) return std::unexpected(*r.err);
  const auto bytes = file_bytes(db_path);
  if (!bytes) return std::unexpected(bytes.error());
  json::set(*archive.mutable_obj(), "bytes", *bytes);
  json::set(*normalized.mutable_obj(), "dirty", std::move(dirty));
  json::set(*normalized.mutable_obj(), "dirtyCount", dirty_count);
  const double now = now_ms();
  json::Value v = json::object({
      {"now", now},
      {"server", json::object({{"version", version}, {"startedAt", started_at_}, {"host", fsx::hostname()}, {"sentry", sentry}})},
      {"machines", machines(files)},
      {"uploads", uploads()},
      {"redaction", std::move(redaction)},
      {"archive", std::move(archive)},
      {"normalized", std::move(normalized)},
      {"search", std::move(search)},
  });
  cache_ = {now, v};
  return v;
}

}  // namespace tdb
