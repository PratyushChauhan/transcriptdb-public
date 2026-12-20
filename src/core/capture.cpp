// Port of src/core/capture.ts. See capture.hpp and "Capture" in docs/cpp-port.md.
#include "core/capture.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "core/db.hpp"
#include "core/fsx.hpp"
#include "core/store.hpp"
#include "core/text.hpp"
#include "uploader.hpp"

namespace tdb::capture {
namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

/** Returns: whether `s` holds `lower` at byte `at`, ASCII case-insensitively (a JS `/i` regex without `u` folds
 * no other character to an ASCII letter). */
bool starts_ci(std::string_view s, size_t at, std::string_view lower) {
  if (at > s.size() || s.size() - at < lower.size()) return false;
  for (size_t i = 0; i < lower.size(); ++i) {
    const char c = s[at + i];
    if ((c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c) != lower[i]) return false;
  }
  return true;
}

/** Returns: whether `/VIRTUAL TABLE/i` matches a table's SQL. */
bool virtual_table(std::string_view sql) {
  for (size_t i = 0; i < sql.size(); ++i) {
    if (starts_ci(sql, i, "virtual table")) return true;
  }
  return false;
}

/** Returns: whether `/WITHOUT\s+ROWID/i` matches a table's SQL (`\s` is the JS white space set). */
bool without_rowid(std::string_view sql) {
  for (size_t i = 0; i < sql.size(); ++i) {
    if (!starts_ci(sql, i, "without")) continue;
    size_t j = i + 7;
    while (j < sql.size()) {  // each pass consumes at least one byte
      const text::CodePoint c = text::next_wtf8(sql, j);
      if (!text::js_space(c.cp)) break;
      j += c.len;
    }
    if (j > i + 7 && starts_ci(sql, j, "rowid")) return true;
  }
  return false;
}

/** Returns: the row's value for `name`, or nullptr when it has none (JS undefined). */
const db::Cell* find(const db::Row& row, std::string_view name) {
  for (const auto& [k, v] : row) {
    if (k == name) return &v;
  }
  return nullptr;
}

/** Returns: `String(v)` of a bun:sqlite value: `null`, a JS number, the text, or the bytes joined by ","
 * (Uint8Array); nullptr gives `undefined`. */
std::string string_of(const db::Cell* v) {
  if (v == nullptr) return "undefined";
  if (const auto* d = std::get_if<double>(v)) return text::js_number(*d);
  if (const auto* s = std::get_if<std::string>(v)) return *s;
  const auto* b = std::get_if<db::Blob>(v);
  if (b == nullptr) return "null";
  std::string out;
  for (size_t i = 0; i < b->bytes.size(); ++i) {
    out += (i == 0 ? "" : ",") + std::to_string(static_cast<uint8_t>(b->bytes[i]));
  }
  return out;
}

/** Returns: `Number(v)` of a bun:sqlite value: undefined (nullptr) is NaN, null 0, text and bytes via their String(). */
double number_of(const db::Cell* v) {
  if (v == nullptr) return kNaN;
  if (const auto* d = std::get_if<double>(v)) return *d;
  if (std::holds_alternative<std::nullptr_t>(*v)) return 0;
  return text::string_to_number(string_of(v));
}

/** Returns: `Math.max(a, b)` (NaN when either is NaN). */
double js_max(double a, double b) { return std::isnan(a) || std::isnan(b) ? kNaN : std::max(a, b); }

/** Returns: a JS number as NewRecord::seq: truncated, NaN as 0, saturated to int64 (2^63 converts back to 2^63). */
int64_t to_seq(double v) {
  if (std::isnan(v)) return 0;
  if (v >= 0x1p63) return std::numeric_limits<int64_t>::max();
  if (v < -0x1p63) return std::numeric_limits<int64_t>::min();
  return static_cast<int64_t>(v);
}

/** Returns: the text of a redaction, after moving its hits onto `hits`. */
std::string take(Redacted&& r, std::vector<Hit>& hits) {
  hits.insert(hits.end(), std::make_move_iterator(r.hits.begin()), std::make_move_iterator(r.hits.end()));
  return std::move(r.text);
}

/** Returns: `{[key]: value}`, moving the value (json::object would copy it). */
json::Value one(std::string_view key, json::Value value) {
  json::Object o;
  o.emplace_back(key, std::move(value));
  return o;
}

/**
 * Redacts one record's bytes the way capture.ts does: UTF-8 as JSON or as text, then `Buffer.from(r.text)` (lone
 * surrogates become U+FFFD); anything else as bytes. Without hits the bytes come back unchanged.
 */
Result<RedactedBytes> redact_record(const Redactor& red, std::string_view b, bool as_json) {
  if (!text::is_utf8(b)) return red.redact_bytes(b);
  auto r = as_json ? red.redact_json(b) : red.redact_text(b);
  if (!r) return std::unexpected(r.error());
  return RedactedBytes{text::to_utf8(r->text), std::move(r->hits)};
}

/** Encodes one SQLite value as JSON-safe data, like `encodeValue`, redacting secrets. Binary keeps its length. */
Result<json::Value> encode_value(const db::Cell& v, std::vector<Hit>& hits, const Redactor& red) {
  if (const auto* b = std::get_if<db::Blob>(&v)) {
    if (!b->bytes.empty() && (b->bytes[0] == '{' || b->bytes[0] == '[') && text::is_utf8(b->bytes)) {
      auto r = red.redact_json(b->bytes);
      if (!r) return std::unexpected(r.error());
      return one("$utf8", take(std::move(*r), hits));
    }
    auto r = red.redact_bytes(b->bytes);
    if (!r) return std::unexpected(r.error());
    hits.insert(hits.end(), std::make_move_iterator(r->hits.begin()), std::make_move_iterator(r->hits.end()));
    return one("$b64", text::base64_encode(r->bytes));
  }
  const auto* s = std::get_if<std::string>(&v);
  if (s == nullptr) {
    const auto* d = std::get_if<double>(&v);
    return d == nullptr ? json::Value(nullptr) : json::Value(*d);
  }
  // Hex-encoded JSON (Cursor's meta table): decode so redaction can see inside. Only ASCII passes the hex test, so
  // the byte length is the JS length.
  if (s->size() > 8 && s->starts_with("7b22") && s->find_first_not_of("0123456789abcdef") == std::string::npos) {
    auto r = red.redact_json(text::decode_utf8(text::hex_decode(*s)));
    if (!r) return std::unexpected(r.error());
    return one("$hexjson", take(std::move(*r), hits));
  }
  auto r = s->starts_with('{') || s->starts_with('[') ? red.redact_json(*s) : red.redact_text(*s);
  if (!r) return std::unexpected(r.error());
  return json::Value(take(std::move(*r), hits));
}

/** Steps through every row of `st`, calling `f()` (returns Result<void>) on each; stops at the first error. */
template <class F>
Result<void> each_row(db::Stmt& st, F&& f) {
  for (uint64_t n = 0; n < db::kMaxSteps; ++n) {
    auto more = st.step();
    if (!more) return std::unexpected(more.error());
    if (!*more) return {};
    auto ok = f();
    if (!ok) return ok;
  }
  return fail("capture: a statement returned more than 2^40 rows");
}

/** How one table's rows are keyed and followed. */
struct TableInfo {
  std::vector<std::string> pk;  // primary key columns, in key order
  bool rowid = true;            // not a WITHOUT ROWID table
  bool by_time = false;         // has a time_updated column
};

/** Reads a table's primary key and columns (`pragma table_info`), like captureSqlite. */
Result<TableInfo> table_info(db::Db& src, const std::string& name, std::string_view sql) {
  auto st = src.prepare(std::format("pragma table_info(\"{}\")", name));
  if (!st) return std::unexpected(st.error());
  TableInfo info{.pk = {}, .rowid = !without_rowid(sql), .by_time = false};
  std::vector<std::pair<double, std::string>> keys;
  auto ok = each_row(*st, [&]() -> Result<void> {
    std::string col = st->col_text(1);  // columns: cid, name, type, notnull, dflt_value, pk
    info.by_time = info.by_time || col == "time_updated";
    const double pk = st->col_double(5);
    if (pk != 0) keys.emplace_back(pk, std::move(col));
    return {};
  });
  if (!ok) return std::unexpected(ok.error());
  std::ranges::stable_sort(keys, {}, &std::pair<double, std::string>::first);
  for (auto& k : keys) info.pk.push_back(std::move(k.second));
  return info;
}

/** Lists `[name, sql]` of the tables to read: the allowlist, else every table that is not virtual. */
Result<std::vector<std::pair<std::string, std::string>>> list_tables(db::Db& src, const Source& s) {
  auto st = src.prepare("select name, sql from sqlite_master where type = 'table' and name not like 'sqlite_%'");
  if (!st) return std::unexpected(st.error());
  std::vector<std::pair<std::string, std::string>> out;
  auto ok = each_row(*st, [&]() -> Result<void> {
    const db::Cell name = st->col_js(0);
    const db::Cell sql = st->col_js(1);
    std::string table = string_of(&name);
    std::string text = string_of(&sql);  // a NULL sql tests as "null", like a JS regex
    const bool keep = s.tables ? std::ranges::find(*s.tables, table) != s.tables->end() : !virtual_table(text);
    if (keep) out.emplace_back(std::move(table), std::move(text));
    return {};
  });
  if (!ok) return std::unexpected(ok.error());
  return out;
}

/** Returns: the columns to leave out of `table` (`ignore[name] ?? []`). */
std::span<const std::string> ignored(const Ignore& ignore, std::string_view table) {
  for (const auto& [t, cols] : ignore) {
    if (t == table) return cols;
  }
  return {};
}

/** One captured row: its record and the value it adds to the table cursor with Math.max. */
struct RowRecord {
  store::NewRecord rec;
  double mark = 0;
};

/** Turns one row (bun's `get()` object) into a record `{"t":table,"r":row}` keyed by table and primary key. */
Result<RowRecord> row_record(db::Row row, const std::string& table, const TableInfo& info,
                             std::span<const std::string> ignore, const Redactor& red) {
  const db::Cell* rid = find(row, "__rowid");
  const double seq = rid == nullptr ? 0 : number_of(rid);  // Number(row.__rowid ?? 0)
  std::erase_if(row, [](const auto& m) { return m.first == "__rowid"; });
  for (const std::string& c : ignore) std::erase_if(row, [&](const auto& m) { return m.first == c; });
  const double mark = info.by_time ? number_of(find(row, "time_updated")) : seq;
  std::vector<Hit> hits;
  json::Object r;
  r.reserve(row.size());
  for (const auto& [k, v] : row) {  // js_row() order is Object.entries order
    auto e = encode_value(v, hits, red);
    if (!e) return std::unexpected(e.error());
    r.emplace_back(k, std::move(*e));
  }
  std::string key = table + ':';
  if (info.pk.empty()) key += text::js_number(seq);
  for (size_t i = 0; i < info.pk.size(); ++i) key += (i == 0 ? "" : "|") + string_of(find(row, info.pk[i]));
  json::Object o;
  o.emplace_back("t", table);
  o.emplace_back("r", std::move(r));
  std::string bytes = json::stringify(json::Value(std::move(o))).value_or("");  // an object always serializes
  return RowRecord{{std::move(key), to_seq(seq), std::move(bytes), std::move(hits)}, mark};
}

/**
 * Captures one table: every row, or for a table over kFullScanMaxRows rows the rows from its cursor on (by
 * time_updated, else by rowid). Updates the table's entry in `tables`.
 */
template <class Sink>
Result<void> capture_table(db::Db& src, const Source& s, const std::string& name, std::string_view sql,
                           json::Object& tables, Sink& w, const Redactor& red, Log& log) {
  const auto info = table_info(src, name, sql);
  if (!info) return std::unexpected(info.error());
  auto count_st = src.prepare(std::format("select count(*) n from \"{}\"", name));
  if (!count_st) return std::unexpected(count_st.error());
  const auto has = count_st->step();
  if (!has) return std::unexpected(has.error());
  const double count = *has ? count_st->col_double(0) : 0;
  double last = -1;  // next.tables[name] ?? -1; a value that is not a number (never written) also reads as -1
  for (const auto& [k, v] : tables) {
    if (count > kFullScanMaxRows && k == name && v.is_number()) last = v.num();
  }
  const std::string sel = info->rowid ? std::format("select rowid as __rowid, * from \"{}\"", name)
                                      : std::format("select * from \"{}\"", name);
  const std::string_view where = last < 0       ? ""
                                 : info->by_time ? " where time_updated >= ?"
                                 : info->rowid   ? " where rowid > ?"
                                                 : "";
  auto st = src.prepare(sel + std::string(where));
  if (!st) return std::unexpected(st.error());
  if (!where.empty()) {
    auto bound = st->bind_all(last);
    if (!bound) return bound;
  }
  double max = last;
  auto ok = each_row(*st, [&]() -> Result<void> {
    auto row = row_record(st->js_row(), name, *info, ignored(s.ignore, name), red);
    if (!row) return std::unexpected(row.error());
    max = js_max(max, row->mark);
    return w.add(std::move(row->rec));
  });
  if (!ok) return ok;
  if (info->by_time || info->rowid) json::set(tables, name, max);
  log.debug("capture", "sqlite table", json::object({{"path", s.path}, {"table", name}, {"rows", count}, {"from", last}}));
  return {};
}

/** Returns: the newer mtime of a database and its -wal file (a missing file counts as 0), like captureSqlite. */
Result<double> sqlite_mtime(const std::string& path) {
  std::array<double, 2> m{};
  for (size_t i = 0; i < m.size(); ++i) {
    const auto st = fsx::stat(i == 0 ? path : path + "-wal");
    if (!st && !fsx::is_missing(st.error())) return std::unexpected(st.error());
    m.at(i) = st ? st->mtime_ms : 0;
  }
  return js_max(m[0], m[1]);
}

/** Returns: nothing once a query can read the database (a WAL db opens its -shm file at the first read). */
Result<void> probe(db::Db& d) {
  auto st = d.prepare("select 1 from sqlite_master");
  if (!st) return std::unexpected(st.error());
  const auto row = st->step();
  if (!row) return std::unexpected(row.error());
  return {};
}

/**
 * Opens a SQLite file read-only, like `openReadonly`. Some WAL databases cannot be opened read-only: the folder is
 * not writable (no -shm file can be made), or the -wal file is missing and the SQLite build will not create it
 * read-only. Then this opens a temporary copy of the database and its -wal file read-write instead.
 *
 * Args:
 *   path: The database file.
 *   tmp: Set to the temp folder as soon as one is made; the caller removes it after closing the database.
 *   log: Logger.
 */
Result<db::Db> open_readonly(const std::string& path, std::string& tmp, Log& log) {
  std::string error;
  {  // the failed connection closes before the copy, like `src?.close()`
    auto src = db::Db::open(path, db::Db::Mode::read_only);
    const auto ok = src ? probe(*src) : std::unexpected(src.error());
    if (ok) return src;
    error = ok.error().message;
  }
  const auto dir = fsx::make_temp_dir("tdb-copy-");
  if (!dir) return std::unexpected(dir.error());
  tmp = *dir;
  for (const char* suffix : {"", "-wal"}) {
    if (!fsx::exists(path + suffix)) continue;
    const auto copied = fsx::copy_file(path + suffix, tmp + "/db" + suffix);
    if (!copied) return std::unexpected(copied.error());
  }
  log.warn("capture", "cannot open sqlite in place; reading a temp copy", json::object({{"path", path}, {"error", error}}));
  return db::Db::open(tmp + "/db");  // read-write is safe: it is our own copy
}

/** Opens the database, captures every listed table and closes it again (before the caller removes `tmp`). */
template <class Sink>
Result<void> read_tables(const Source& s, json::Object& tables, Sink& w, const Redactor& red, Log& log, std::string& tmp) {
  auto src = open_readonly(s.path, tmp, log);
  if (!src) return std::unexpected(src.error());
  const auto list = list_tables(*src, s);
  if (!list) return std::unexpected(list.error());
  for (const auto& [name, sql] : *list) {
    auto ok = capture_table(*src, s, name, sql, tables, w, red, log);
    if (!ok) return ok;
  }
  return {};
}

/** Captures rows from a SQLite database opened read-only, like `captureSqlite`. */
template <class Sink>
Result<json::Value> capture_sqlite(const Source& s, const json::Value& cursor, Sink& w, const Redactor& red, Log& log) {
  const auto mtime = sqlite_mtime(s.path);
  if (!mtime) return std::unexpected(mtime.error());
  if (cursor.truthy() && cursor["mtime"].num() == *mtime) return cursor;
  json::Object tables = cursor["tables"].obj();  // { ...cursor?.tables }
  std::string tmp;
  const auto ok = read_tables(s, tables, w, red, log, tmp);
  if (!tmp.empty()) {
    const auto removed = fsx::remove_all(tmp);
    if (!removed) log.warn("capture", "cannot remove temp copy", json::object({{"path", tmp}, {"error", removed.error().message}}));
  }
  if (!ok) return std::unexpected(ok.error());
  return json::object({{"mtime", *mtime}, {"tables", json::Value(std::move(tables))}});
}

/**
 * Captures complete new lines appended since the cursor, like `captureJsonl`. A replaced or truncated file restarts
 * at 0 (so does an offset that is not a whole number, which capture never writes); re-read lines dedupe by (offset
 * key, content hash). A trailing partial line waits for the next run.
 */
template <class Sink>
Result<json::Value> capture_jsonl(const std::string& path, const json::Value& cursor, Sink& w, const Redactor& red) {
  const auto st = fsx::stat(path);
  if (!st) return std::unexpected(st.error());
  const double off = cursor["off"].num();
  const bool keep = cursor.truthy() && cursor["ino"].num() == st->ino && off <= st->size && off >= 0 && off == std::trunc(off);
  const double start = keep ? off : 0;
  if (start == st->size) return json::object({{"ino", st->ino}, {"off", start}});
  const auto buf = fsx::read_file(path, static_cast<uint64_t>(start));
  if (!buf) return std::unexpected(buf.error());
  const std::string_view all(*buf);
  size_t pos = 0;
  for (size_t nl = all.find('\n'); nl != std::string_view::npos; nl = all.find('\n', pos)) {  // pos only grows
    const std::string_view line = all.substr(pos, nl - pos);
    const double at = start + static_cast<double>(pos);
    pos = nl + 1;
    if (line.empty()) continue;
    auto r = redact_record(red, line, true);
    if (!r) return std::unexpected(r.error());
    auto added = w.add({text::js_number(at), static_cast<int64_t>(at), std::move(r->bytes), std::move(r->hits)});
    if (!added) return std::unexpected(added.error());
  }
  return json::object({{"ino", st->ino}, {"off", start + static_cast<double>(pos)}});
}

/** Captures a whole file as one record per distinct content, like `captureFile`. */
template <class Sink>
Result<json::Value> capture_file(const std::string& path, const json::Value& cursor, Sink& w, const Redactor& red) {
  const auto st = fsx::stat(path);
  if (!st) return std::unexpected(st.error());
  json::Value next = json::object({{"mtime", st->mtime_ms}, {"size", st->size}});
  if (cursor.truthy() && cursor["mtime"].num() == st->mtime_ms && cursor["size"].num() == st->size) return next;
  const auto buf = fsx::read_file(path);
  if (!buf) return std::unexpected(buf.error());
  auto r = redact_record(red, *buf, path.ends_with(".json"));
  if (!r) return std::unexpected(r.error());
  auto added = w.add({"file", to_seq(std::trunc(st->mtime_ms)), std::move(r->bytes), std::move(r->hits)});
  if (!added) return std::unexpected(added.error());
  return next;
}

/** Re-redacts each column of a sqlite record, like reredact()'s value walk. */
Result<json::Value> reredact_value(const json::Value& v, std::vector<Hit>& hits, const Redactor& red) {
  if (v.is_string()) {
    auto r = v.str().starts_with('{') || v.str().starts_with('[') ? red.redact_json(v.str()) : red.redact_text(v.str());
    if (!r) return std::unexpected(r.error());
    return json::Value(take(std::move(*r), hits));
  }
  if (!v.is_object()) return v;  // arrays have none of the keys below
  for (const char* key : {"$utf8", "$hexjson"}) {
    if (!v.has(key)) continue;
    if (!v[key].is_string()) return one(key, v[key]);  // TS redacts String(v) and keeps v when no rule matches
    auto r = red.redact_json(v[key].str());
    if (!r) return std::unexpected(r.error());
    return one(key, take(std::move(*r), hits));
  }
  if (!v.has("$b64")) return v;
  if (!v["$b64"].is_string()) return fail("TypeError: $b64 is not a string");
  auto r = red.redact_bytes(text::base64_decode(v["$b64"].str()));
  if (!r) return std::unexpected(r.error());
  hits.insert(hits.end(), std::make_move_iterator(r->hits.begin()), std::make_move_iterator(r->hits.end()));
  return one("$b64", text::base64_encode(r->bytes));
}

}  // namespace

std::optional<Kind> parse_kind(std::string_view name) {
  if (name == "jsonl") return Kind::jsonl;
  if (name == "file") return Kind::file;
  if (name == "sqlite") return Kind::sqlite;
  return std::nullopt;
}

std::string_view kind_name(Kind kind) {
  switch (kind) {
    case Kind::jsonl: return "jsonl";
    case Kind::file: return "file";
    case Kind::sqlite: break;
  }
  return "sqlite";
}

template <class Sink>
Result<json::Value> capture(const Source& src, const json::Value& cursor, Sink& w, const Redactor& red, Log& log) {
  switch (src.kind) {
    case Kind::jsonl: return capture_jsonl(src.path, cursor, w, red);
    case Kind::file: return capture_file(src.path, cursor, w, red);
    case Kind::sqlite: break;
  }
  return capture_sqlite(src, cursor, w, red, log);
}

template Result<json::Value> capture<store::RecordWriter>(const Source&, const json::Value&, store::RecordWriter&,
                                                          const Redactor&, Log&);
template Result<json::Value> capture<Uploader>(const Source&, const json::Value&, Uploader&, const Redactor&, Log&);

Result<RedactedBytes> reredact(Kind kind, std::string_view path, std::string_view bytes, const Redactor& red) {
  if (kind != Kind::sqlite || !text::is_utf8(bytes)) {
    auto r = redact_record(red, bytes, kind != Kind::file || path.ends_with(".json"));
    if (r && r->hits.empty()) r->bytes = std::string(bytes);  // TS keeps the input bytes when nothing matched
    return r;
  }
  auto row = json::parse(bytes);
  if (!row) return std::unexpected(row.error());
  json::Value* cols = nullptr;
  if (json::Object* top = row->mutable_obj()) {
    for (auto& [k, v] : *top) {
      if (k == "r") cols = &v;
    }
  }
  // Like Object.entries(row.r): null or undefined throws, a write to a string index throws, and numbers,
  // booleans and arrays are walked by their own entries.
  if (cols == nullptr || cols->is_nullish()) return fail("TypeError: reredact: the sqlite record has no row");
  if (cols->is_string() && !cols->str().empty()) return fail("TypeError: reredact: the sqlite row is a string");
  std::vector<json::Value*> vals;
  if (json::Object* o = cols->mutable_obj()) {
    for (auto& [k, v] : *o) vals.push_back(&v);
  }
  if (json::Array* a = cols->mutable_arr()) {
    for (auto& v : *a) vals.push_back(&v);
  }
  std::vector<Hit> hits;
  for (json::Value* v : vals) {
    auto next = reredact_value(*v, hits, red);
    if (!next) return std::unexpected(next.error());
    *v = std::move(*next);
  }
  if (hits.empty()) return RedactedBytes{std::string(bytes), {}};
  return RedactedBytes{json::stringify(*row).value_or(""), std::move(hits)};  // an object always serializes
}

}  // namespace tdb::capture
