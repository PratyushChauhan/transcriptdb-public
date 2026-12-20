// Port of src/ingest.ts. See ingest.hpp.
#include "ingest.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <format>
#include <mutex>
#include <set>
#include <source_location>
#include <string>
#include <utility>

#include "core/capture.hpp"
#include "core/crypto.hpp"
#include "core/fsx.hpp"
#include "core/store.hpp"
#include "core/text.hpp"

namespace tdb {
namespace {

using Clock = std::chrono::steady_clock;

/** Returns: ms since the epoch, like `Date.now()`. */
int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

/** Returns: ms since `start`, like `performance.now() - started`. */
double elapsed_ms(Clock::time_point start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); }

/** Returns: an error for a broken invariant, naming this file and line (AGENTS.md rule 5). */
std::unexpected<Error> broken(std::string_view what, std::source_location at = std::source_location::current()) {
  return fail(std::format("{} ({}:{})", what, at.file_name(), at.line()));
}

/**
 * Runs `f` in an IMMEDIATE transaction, like TS `tx`: commits when it succeeds, rolls back when it (or the commit)
 * fails.
 *
 * Args:
 *   db: The open archive.
 *   log: Logger (a failed rollback is logged; the first error is returned).
 *   f: Returns a Result.
 *
 * Returns:
 *   What `f` returned, or the begin or commit error.
 */
template <class F>
auto in_tx(db::Db& db, Log& log, F&& f) -> decltype(f()) {
  if (auto ok = db.exec("begin immediate"); !ok) return std::unexpected(ok.error());
  auto out = f();
  if (out) {
    auto ok = db.exec("commit");
    if (ok) return out;
    out = std::unexpected(ok.error());
  }
  // SQLite may have rolled back already (for example after SQLITE_FULL); the first error matters more.
  if (auto rb = db.exec("rollback"); !rb) log.warn("db", "rollback failed", json::object({{"error", rb.error().message}}));
  return out;
}

/** Prepares, binds and runs one write statement, like `db.prepare(sql).run(...args)`. Returns: nothing, or an error. */
template <class... A>
Result<void> run(db::Db& db, std::string_view sql, const A&... args) {
  auto st = db.prepare(sql);
  if (!st) return std::unexpected(st.error());
  if (auto ok = st->bind_all(args...); !ok) return ok;
  return st->run();
}

/** Runs a query and reads the first column of its first row as an integer. Returns: the value, or an error. */
template <class... A>
Result<int64_t> query_int(db::Db& db, std::string_view sql, const A&... args) {
  auto st = db.prepare(sql);
  if (!st) return std::unexpected(st.error());
  if (auto ok = st->bind_all(args...); !ok) return std::unexpected(ok.error());
  auto row = st->step();
  if (!row) return std::unexpected(row.error());
  if (!*row) return broken(std::format("no row from: {}", sql));
  return st->col_int(0);
}

/** Reads `id, cursor, adapter, path, normalized_upto` from the current row. Returns: the row. */
FileRow file_row(const db::Stmt& st) {
  FileRow f;
  f.id = st.col_int(0);
  if (st.col_type(1) != db::Type::null) f.cursor = st.col_text(1);
  f.adapter = st.col_text(2);
  f.path = st.col_text(3);
  f.normalized_upto = st.col_int(4);
  return f;
}

/** Parses a stored cursor like `file.cursor ? JSON.parse(file.cursor) : null`. Returns: the cursor, or a parse error. */
Result<json::Value> parse_cursor(const std::optional<std::string>& cursor) {
  if (!cursor || cursor->empty()) return json::Value(nullptr);
  return json::parse(*cursor);
}

/**
 * Stores a source's cursor; stamps last_seen_at only when records were added, so an unchanged source keeps its old
 * time. Returns: nothing, or an error.
 */
Result<void> save_cursor(db::Db& db, int64_t file_id, const std::optional<std::string>& cursor, int64_t added) {
  const std::optional<int64_t> seen = added > 0 ? std::optional<int64_t>(now_ms()) : std::nullopt;
  return run(db, "update source_files set cursor = ?, last_seen_at = coalesce(?, last_seen_at) where id = ?", cursor,
             seen, file_id);
}

/**
 * Captures and normalizes one local source in one transaction. Adds to `t` like TS: the record counts are added
 * before normalizing, so a source whose normalize fails (and rolls back) still counts them.
 *
 * Returns:
 *   Nothing, or the first error (the transaction is then rolled back).
 */
Result<void> ingest_source(db::Db& db, int64_t machine, const adapters::Adapter& a, const norm::Source& src,
                           const Redactor& red, Log& log, IngestTotals& t) {
  return in_tx(db, log, [&]() -> Result<void> {
    auto file = source_file(db, machine, a.name, src.kind, src.path);
    if (!file) return std::unexpected(file.error());
    auto w = store::RecordWriter::create(db, file->id, log);
    if (!w) return std::unexpected(w.error());
    auto cursor = parse_cursor(file->cursor);
    if (!cursor) return std::unexpected(cursor.error());
    auto next = capture::capture(capture_source(src), *cursor, *w, red, log);
    if (!next) return std::unexpected(next.error());
    if (auto ok = w->flush(); !ok) return ok;
    if (auto ok = save_cursor(db, file->id, json::stringify(*next), w->added()); !ok) return ok;
    t.skipped += w->skipped();
    if (w->added() > 0) {
      ++t.changed;
      t.added += w->added();
    }
    auto n = normalize_if_dirty(db, *file, a, false, log);
    if (!n) return std::unexpected(n.error());
    t.sessions += n->sessions;
    t.messages += n->messages;
    t.parts += n->parts;
    return {};
  });
}

/** Adds the counts (and events) of one adapter to the pass totals, like `total[k] += t[k]`. */
void add_totals(IngestTotals& total, IngestTotals&& t) {
  total.sources += t.sources;
  total.changed += t.changed;
  total.added += t.added;
  total.skipped += t.skipped;
  total.sessions += t.sessions;
  total.messages += t.messages;
  total.parts += t.parts;
  total.failed += t.failed;
  total.events.insert(total.events.end(), std::make_move_iterator(t.events.begin()), std::make_move_iterator(t.events.end()));
}

/**
 * Decodes one batch record (`{key, seq, data, hits}`). Collectors always send these types; anything else is a broken
 * batch (TS would coerce some values and fail on others).
 *
 * Returns:
 *   The record (data decoded like `Buffer.from(data, 'base64')`), or an error.
 */
Result<store::NewRecord> batch_record(const json::Value& r) {
  const json::Value& seq = r["seq"];
  if (!r["key"].is_string() || !seq.is_number() || !r["data"].is_string() || !r["hits"].is_array())
    return fail("TypeError: a batch record needs a string key, a number seq, string data and a hits array");
  if (!(std::abs(seq.num()) < 0x1p63)) return fail(std::format("TypeError: batch record seq {} is out of range", text::js_number(seq.num())));
  store::NewRecord out{std::string(r["key"].str()), static_cast<int64_t>(seq.num()), text::base64_decode(r["data"].str()), {}};
  out.hits.reserve(r["hits"].arr().size());
  for (const json::Value& h : r["hits"].arr()) {
    if (!h["rule"].is_string() || !h["tag"].is_string()) return fail("TypeError: a batch hit needs a string rule and tag");
    out.hits.push_back({std::string(h["rule"].str()), std::string(h["tag"].str())});
  }
  return out;
}

/** One stored record of a chunk being rescrubbed, with its re-redacted bytes and new hits. */
struct ScrubRow {
  int64_t id = 0;
  std::string key;
  int64_t fid = 0;  // source_files.id
  std::string bytes;
  std::vector<Hit> hits;
};

/** Reads and re-redacts every record of one chunk, in offset order. Returns: the rows, or an error. */
Result<std::vector<ScrubRow>> scrub_rows(db::Db& db, int64_t chunk_id, const Redactor& red) {
  auto data = db.prepare("select data from chunks where id = ?");
  if (!data) return std::unexpected(data.error());
  if (auto ok = data->bind_all(chunk_id); !ok) return std::unexpected(ok.error());
  auto found = data->step();
  if (!found) return std::unexpected(found.error());
  if (!*found) return fail(std::format("rescrub: chunk {} is missing", chunk_id));
  const auto buf = zstd::decompress(data->col_blob(0), store::kMaxChunkBytes);
  if (!buf) return std::unexpected(Error{std::format("rescrub: chunk {}: {}", chunk_id, buf.error().message)});
  auto st = db.prepare(
      "select r.id, r.off, r.len, r.key, r.source_file_id fid, f.kind, f.path from records r join source_files f "
      "on f.id = r.source_file_id where r.chunk_id = ? order by r.off");
  if (!st) return std::unexpected(st.error());
  if (auto ok = st->bind_all(chunk_id); !ok) return std::unexpected(ok.error());
  std::vector<ScrubRow> rows;
  for (uint64_t n = 0; n < db::kMaxSteps; ++n) {
    auto more = st->step();
    if (!more) return std::unexpected(more.error());
    if (!*more) return rows;
    const int64_t off = st->col_int(1);
    const int64_t len = st->col_int(2);
    // TS's subarray would silently cut a record that runs past its chunk; that means a corrupt archive.
    if (off < 0 || len < 0 || static_cast<uint64_t>(off) + static_cast<uint64_t>(len) > buf->size())
      return fail(std::format("rescrub: record {} (off {}, len {}) is outside chunk {}", st->col_int(0), off, len, chunk_id));
    // reredact treats every kind other than "sqlite" and "file" like "jsonl".
    const auto kind = capture::parse_kind(st->col_text(5)).value_or(capture::Kind::jsonl);
    const std::string_view bytes = std::string_view(*buf).substr(static_cast<size_t>(off), static_cast<size_t>(len));
    auto r = capture::reredact(kind, st->col_text(6), bytes, red);
    if (!r) return std::unexpected(r.error());
    rows.push_back({st->col_int(0), st->col_text(3), st->col_int(4), std::move(r->bytes), std::move(r->hits)});
  }
  return broken(std::format("rescrub: chunk {} has more than {} records", chunk_id, db::kMaxSteps));
}

/**
 * Drops each changed record that now equals another version of its key (in this chunk or in the database): two
 * versions that differed only in a secret are now the same record, so the older one is kept.
 *
 * Returns:
 *   The indexes of the kept rows with their new raw SHA-256, or an error.
 */
Result<std::vector<std::pair<size_t, std::string>>> drop_duplicates(db::Db& db, const std::vector<ScrubRow>& rows,
                                                                    int64_t& dropped) {
  auto dup = db.prepare("select id from records where source_file_id = ? and key = ? and sha256 = ? and id != ?");
  if (!dup) return std::unexpected(dup.error());
  std::set<std::string> seen;  // new hashes in this chunk; the db still holds the old ones until updated
  std::vector<std::pair<size_t, std::string>> keep;
  keep.reserve(rows.size());
  for (size_t i = 0; i < rows.size(); ++i) {
    const ScrubRow& r = rows[i];
    std::string sha = crypto::sha256(r.bytes);
    std::string id = std::to_string(r.fid) + '\0' + r.key + '\0' + text::hex_encode(sha);
    bool drop = !r.hits.empty() && seen.contains(id);
    if (!r.hits.empty() && !drop) {
      if (auto ok = dup->bind_all(r.fid, r.key, db::BlobRef{sha}, r.id); !ok) return std::unexpected(ok.error());
      auto found = dup->step();
      if (!found) return std::unexpected(found.error());
      drop = *found;
      dup->reset();
    }
    if (!drop) {
      keep.emplace_back(i, std::move(sha));
      seen.insert(std::move(id));
      continue;
    }
    if (auto ok = run(db, "delete from redactions where record_id = ?", r.id); !ok) return std::unexpected(ok.error());
    if (auto ok = run(db, "delete from records where id = ?", r.id); !ok) return std::unexpected(ok.error());
    ++dropped;
  }
  return keep;
}

/**
 * Rewrites one chunk with its re-redacted records (the TS db.transaction body): drops new duplicates, moves the kept
 * records to their new offsets and hashes, adds their new hits and recompresses the chunk. Call inside a transaction.
 *
 * Returns:
 *   How many records were dropped, or an error.
 */
Result<int64_t> rewrite_chunk(db::Db& db, int64_t chunk_id, const std::vector<ScrubRow>& rows) {
  int64_t dropped = 0;
  const auto keep = drop_duplicates(db, rows, dropped);
  if (!keep) return std::unexpected(keep.error());
  auto upd = db.prepare("update records set off = ?, len = ?, sha256 = ?, redaction_version = ? where id = ?");
  if (!upd) return std::unexpected(upd.error());
  auto hit = db.prepare("insert into redactions (record_id, rule, tag) values (?, ?, ?)");
  if (!hit) return std::unexpected(hit.error());
  std::string raw;
  for (const auto& [i, sha] : *keep) {
    const ScrubRow& r = rows[i];
    const auto len = static_cast<int64_t>(r.bytes.size());
    const auto off = static_cast<int64_t>(raw.size());
    if (auto ok = upd->bind_all(off, len, db::BlobRef{sha}, kRedactionVersion, r.id); !ok) return std::unexpected(ok.error());
    if (auto ok = upd->run(); !ok) return std::unexpected(ok.error());
    for (const Hit& h : r.hits) {
      if (auto ok = hit->bind_all(r.id, h.rule, h.tag); !ok) return std::unexpected(ok.error());
      if (auto ok = hit->run(); !ok) return std::unexpected(ok.error());
    }
    raw += r.bytes;
  }
  const auto data = zstd::compress(raw, store::kZstdLevel);
  if (!data) return std::unexpected(data.error());
  const auto ok = run(db, "update chunks set data = ?, raw_size = ?, n = ? where id = ?", db::BlobRef{*data},
                      static_cast<int64_t>(raw.size()), static_cast<int64_t>(keep->size()), chunk_id);
  if (!ok) return std::unexpected(ok.error());
  return dropped;
}

/** Returns: the ids of chunks that hold records under an older redaction version, ascending, or an error. */
Result<std::vector<int64_t>> stale_chunks(db::Db& db) {
  auto st = db.prepare("select distinct chunk_id id from records where redaction_version < ? order by 1");
  if (!st) return std::unexpected(st.error());
  if (auto ok = st->bind_all(kRedactionVersion); !ok) return std::unexpected(ok.error());
  std::vector<int64_t> ids;
  for (uint64_t n = 0; n < db::kMaxSteps; ++n) {
    auto more = st->step();
    if (!more) return std::unexpected(more.error());
    if (!*more) return ids;
    ids.push_back(st->col_int(0));
  }
  return broken("rescrub: too many chunks");
}

/** Returns: every source_files row, by id, or an error. */
Result<std::vector<FileRow>> all_files(db::Db& db) {
  auto st = db.prepare("select id, cursor, adapter, path, normalized_upto from source_files order by id");
  if (!st) return std::unexpected(st.error());
  std::vector<FileRow> files;
  for (uint64_t n = 0; n < db::kMaxSteps; ++n) {
    auto more = st->step();
    if (!more) return std::unexpected(more.error());
    if (!*more) return files;
    files.push_back(file_row(*st));
  }
  return broken("rebuild: too many source files");
}

/** Re-normalizes the given source files (ascending id), one transaction each. Returns: nothing, or the first error. */
Result<void> renormalize(db::Db& db, const std::set<int64_t>& files, Log& log) {
  auto st = db.prepare("select id, cursor, adapter, path, normalized_upto from source_files where id = ?");
  if (!st) return std::unexpected(st.error());
  for (const int64_t id : files) {
    if (auto ok = st->bind_all(id); !ok) return ok;
    auto found = st->step();
    if (!found) return std::unexpected(found.error());
    if (!*found) continue;
    const FileRow f = file_row(*st);
    st->reset();
    const auto n = in_tx(db, log, [&] { return normalize_if_dirty(db, f, adapters::by_name(f.adapter), true, log); });
    if (!n) return std::unexpected(n.error());
  }
  return {};
}

/** Returns: rescrub totals as TS logs them (`{...t, files, version}`). */
json::Value rescrub_json(const RescrubTotals& t, size_t files) {
  json::Object rules;
  for (const auto& [rule, n] : t.rules) json::set(rules, rule, n);
  return json::object({{"chunks", t.chunks},
                       {"rewritten", t.rewritten},
                       {"records", t.records},
                       {"dropped", t.dropped},
                       {"rules", std::move(rules)},
                       {"files", files},
                       {"version", kRedactionVersion}});
}

}  // namespace

json::Value to_json(const IngestTotals& t) {
  return json::object({{"sources", t.sources},
                       {"changed", t.changed},
                       {"added", t.added},
                       {"skipped", t.skipped},
                       {"sessions", t.sessions},
                       {"messages", t.messages},
                       {"parts", t.parts},
                       {"failed", t.failed}});
}

json::Value to_json(const BatchResult& r) {
  return json::object({{"added", r.added}, {"skipped", r.skipped}, {"sessions", r.sessions}, {"messages", r.messages}, {"parts", r.parts}});
}

std::string js_message(std::string_view text) {
  constexpr std::array<std::string_view, 5> kNames{"Error", "TypeError", "SyntaxError", "RangeError", "SQLiteError"};
  for (const std::string_view name : kNames) {
    if (!text.starts_with(name)) continue;
    std::string_view rest = text.substr(name.size());
    if (rest.starts_with(" [ERR_") && rest.find("]: ") != std::string_view::npos) rest = rest.substr(rest.find("]: ") + 1);
    if (rest.starts_with(": ")) return std::string(rest.substr(2));
  }
  return std::string(text);
}

capture::Source capture_source(const norm::Source& s) {
  // TS capture() reads every kind other than "jsonl" and "file" as sqlite.
  return {capture::parse_kind(s.kind).value_or(capture::Kind::sqlite), s.path, s.tables, s.ignore};
}

Result<int64_t> machine_id(db::Db& db, std::string_view host, const json::Value& os) {
  const auto ok = run(db, "insert into machines (hostname, os) values (?, ?) on conflict (hostname) do update set os = excluded.os",
                      host, os);
  if (!ok) return std::unexpected(ok.error());
  return query_int(db, "select id from machines where hostname = ?", host);
}

Result<FileRow> source_file(db::Db& db, int64_t machine, std::string_view adapter, const json::Value& kind,
                            const json::Value& path) {
  auto st = db.prepare(
      "insert into source_files (machine_id, adapter, kind, path) values (?, ?, ?, ?) "
      "on conflict (machine_id, path) do update set adapter = excluded.adapter, kind = excluded.kind "
      "returning id, cursor, adapter, path, normalized_upto");
  if (!st) return std::unexpected(st.error());
  if (auto ok = st->bind_all(machine, adapter, kind, path); !ok) return std::unexpected(ok.error());
  auto row = st->step();  // RETURNING: the upsert is done in the first step
  if (!row) return std::unexpected(row.error());
  if (!*row) return broken("source_files upsert returned no row");
  return file_row(*st);
}

Result<norm::Counts> normalize_if_dirty(db::Db& db, const FileRow& file, const std::optional<adapters::Adapter>& adapter,
                                        bool force, Log& log) {
  const auto max = query_int(db, "select coalesce(max(id), 0) max from records where source_file_id = ?", file.id);
  if (!max) return std::unexpected(max.error());
  if (!adapter || !adapter->has_normalize || (!force && *max <= file.normalized_upto)) return norm::Counts{};
  const auto started = Clock::now();
  auto records = store::read_records(db, file.id);
  if (!records) return std::unexpected(records.error());
  const auto sessions = adapters::normalize(adapter->id, std::move(*records), file.path, log);
  if (!sessions) return std::unexpected(sessions.error());
  const auto n = norm::replace_sessions(db, file.id, adapter->agent, *sessions);
  if (!n) return std::unexpected(n.error());
  if (auto ok = run(db, "update source_files set normalized_upto = ? where id = ?", *max, file.id); !ok)
    return std::unexpected(ok.error());
  log.debug("normalize", "file normalized",
            json::object({{"adapter", adapter->name},
                          {"path", file.path},
                          {"sessions", n->sessions},
                          {"messages", n->messages},
                          {"parts", n->parts},
                          {"ms", std::round(elapsed_ms(started))}}));
  return *n;
}

Result<IngestTotals> ingest(db::Db& db, std::span<const adapters::Adapter> list, const std::string& home,
                            const Redactor& red, Log& log, FifoMutex& db_lock) {
  const std::string_view os = fsx::platform();
  const std::string host = fsx::hostname();
  const auto machine = [&] {
    const std::lock_guard hold(db_lock);
    return machine_id(db, host, os);
  }();
  if (!machine) return std::unexpected(machine.error());
  IngestTotals total;
  for (const adapters::Adapter& a : list) {
    const auto sources = adapters::discover(a.id, home, os, log);
    IngestTotals t;
    t.sources = static_cast<int64_t>(sources.size());
    const auto started = Clock::now();
    for (const norm::Source& src : sources) {
      const auto ok = [&] {
        const std::lock_guard hold(db_lock);
        return ingest_source(db, *machine, a, src, red, log, t);
      }();
      if (ok) continue;
      ++t.failed;
      t.events.push_back({static_cast<double>(now_ms()), host, std::string(a.name), 0, js_message(ok.error().message)});
      log.error("ingest", "source failed; will retry next run",
                json::object({{"adapter", a.name}, {"path", src.path}, {"error", ok.error().message}}));
    }
    if (t.changed > 0) t.events.push_back({static_cast<double>(now_ms()), host, std::string(a.name), t.added, std::nullopt});
    if (t.changed > 0 || t.failed > 0) {
      json::Object data{{"adapter", a.name}};
      for (const auto& [k, v] : to_json(t).obj()) json::set(data, k, v);
      json::set(data, "s", std::round(elapsed_ms(started) / 100) / 10);  // like +(ms / 1000).toFixed(1)
      log.info("ingest", "adapter done", json::Value(std::move(data)));
    }
    add_totals(total, std::move(t));
  }
  return total;
}

Result<BatchResult> apply_batch(db::Db& db, std::string_view host, const json::Value& batch, Log& log) {
  const json::Value& source = batch["source"];
  if (source.is_nullish()) {
    return fail(std::format("TypeError: {} is not an object (evaluating 'b.source.adapter')",
                            source.is_null() ? "null" : "undefined"));
  }
  const auto a = source["adapter"].is_string() ? adapters::by_name(source["adapter"].str()) : std::nullopt;
  if (!a) return fail(std::format("unknown adapter {}", norm::to_string(source["adapter"])));
  const json::Value& records = batch["records"];
  return in_tx(db, log, [&]() -> Result<BatchResult> {
    const auto machine = machine_id(db, host, batch["os"]);
    if (!machine) return std::unexpected(machine.error());
    const auto file = source_file(db, *machine, a->name, source["kind"], source["path"]);
    if (!file) return std::unexpected(file.error());
    auto w = store::RecordWriter::create(db, file->id, log);
    if (!w) return std::unexpected(w.error());
    // Same text as Bun's `for (const r of b.records)` on a nullish value; other non-arrays are refused too.
    if (records.is_nullish()) {
      return fail(std::format("TypeError: {} is not an object (evaluating 'r of b.records')",
                              records.is_null() ? "null" : "undefined"));
    }
    if (!records.is_array()) return fail("TypeError: batch records are not an array");
    for (const json::Value& r : records.arr()) {
      auto rec = batch_record(r);
      if (!rec) return std::unexpected(rec.error());
      if (auto ok = w->add(std::move(*rec)); !ok) return std::unexpected(ok.error());
    }
    if (auto ok = w->flush(); !ok) return std::unexpected(ok.error());
    norm::Counts n;
    if (batch["final"].truthy()) {
      const json::Value& c = batch["cursor"];
      const auto cursor = c.is_nullish() ? std::optional<std::string>("null") : json::stringify(c);  // b.cursor ?? null
      if (auto ok = save_cursor(db, file->id, cursor, w->added()); !ok) return std::unexpected(ok.error());
      const auto counts = normalize_if_dirty(db, *file, a, false, log);
      if (!counts) return std::unexpected(counts.error());
      n = *counts;
    }
    return BatchResult{w->added(), w->skipped(), n.sessions, n.messages, n.parts};
  });
}

Result<RebuildTotals> rebuild(db::Db& db, const std::optional<std::vector<std::string>>& only, Log& log) {
  const auto files = all_files(db);
  if (!files) return std::unexpected(files.error());
  RebuildTotals total;
  for (const FileRow& f : *files) {
    const auto a = adapters::by_name(f.adapter);
    if (!a || !a->has_normalize || (only && std::ranges::find(*only, a->name) == only->end())) continue;
    const auto n = in_tx(db, log, [&] { return normalize_if_dirty(db, f, a, true, log); });
    if (!n) {
      ++total.failed;
      log.error("rebuild", "normalize failed", json::object({{"adapter", f.adapter}, {"path", f.path}, {"error", n.error().message}}));
      continue;
    }
    ++total.files;
    total.sessions += n->sessions;
    total.messages += n->messages;
    total.parts += n->parts;
  }
  log.info("rebuild", "done",
           json::object({{"files", total.files}, {"sessions", total.sessions}, {"messages", total.messages}, {"parts", total.parts}, {"failed", total.failed}}));
  return total;
}

Result<RescrubTotals> rescrub(db::Db& db, bool dry_run, const Redactor& red, Log& log) {
  const auto ids = stale_chunks(db);
  if (!ids) return std::unexpected(ids.error());
  RescrubTotals t;
  t.chunks = static_cast<int64_t>(ids->size());
  std::set<int64_t> files;
  for (size_t i = 0; i < ids->size(); ++i) {
    const int64_t chunk = (*ids)[i];
    const auto rows = scrub_rows(db, chunk, red);
    if (!rows) return std::unexpected(rows.error());
    int64_t changed = 0;
    for (const ScrubRow& r : *rows) {
      changed += r.hits.empty() ? 0 : 1;
      for (const Hit& h : r.hits) {
        auto it = std::ranges::find(t.rules, h.rule, &std::pair<std::string, int64_t>::first);
        if (it == t.rules.end()) it = t.rules.insert(it, {h.rule, 0});
        ++it->second;
      }
    }
    t.records += changed;
    if (changed == 0 || dry_run) {
      const auto ok = dry_run ? Result<void>{} : run(db, "update records set redaction_version = ? where chunk_id = ?", kRedactionVersion, chunk);
      if (!ok) return std::unexpected(ok.error());
      continue;
    }
    const auto dropped = in_tx(db, log, [&] { return rewrite_chunk(db, chunk, *rows); });
    if (!dropped) return std::unexpected(dropped.error());
    t.dropped += *dropped;
    ++t.rewritten;
    for (const ScrubRow& r : *rows) {
      if (!r.hits.empty()) files.insert(r.fid);
    }
    log.info("rescrub", "chunk rewritten",
             json::object({{"chunk", chunk}, {"changed", changed}, {"progress", std::format("{}/{}", i + 1, ids->size())}}));
  }
  if (!dry_run) {
    if (auto ok = renormalize(db, files, log); !ok) return std::unexpected(ok.error());
  }
  log.info("rescrub", dry_run ? "dry run done" : "done", rescrub_json(t, files.size()));
  return t;
}

}  // namespace tdb
