#include "core/db.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <format>
#include <source_location>

#include "core/fsx.hpp"
#include "core/text.hpp"

namespace tdb::db {
namespace {

// Append-only list, copied byte for byte from db.ts (sqlite_master keeps this text): never edit a shipped
// migration, add a new one.
constexpr std::array<std::string_view, 3> kMigrations = {
    R"sql(
  create table machines (id integer primary key, hostname text not null unique, os text not null);
  create table source_files (
    id integer primary key, machine_id integer not null references machines, adapter text not null,
    kind text not null, path text not null, cursor text, last_seen_at integer, unique (machine_id, path));

  -- Raw archive: redacted source records packed into zstd chunks. Normalization never rewrites it.
  create table chunks (id integer primary key, data blob not null, raw_size integer not null, n integer not null);
  create table records (
    id integer primary key, source_file_id integer not null references source_files, key text not null,
    seq integer not null, sha256 blob not null, chunk_id integer not null references chunks, off integer not null,
    len integer not null, observed_at integer not null, redaction_version integer not null,
    unique (source_file_id, key, sha256));
  create index records_by_file on records (source_file_id, seq, id);
  create table redactions (record_id integer not null references records, rule text not null, tag text not null);

  -- Normalized layer: derived from records, replaced per source file on every (re)build.
  create table sessions (
    id integer primary key, source_file_id integer not null references source_files, agent text not null,
    external_id text not null, parent_external_id text, cwd text, git_branch text, title text, model text,
    agent_version text, started_at integer, ended_at integer, meta text);
  create index sessions_by_file on sessions (source_file_id);
  create index sessions_by_ext on sessions (agent, external_id);
  create table messages (
    id integer primary key, session_id integer not null references sessions on delete cascade, seq integer not null,
    external_id text, parent_external_id text, role text not null, model text, created_at integer, usage text,
    meta text, record_id integer);
  create index messages_by_session on messages (session_id, seq);
  create table parts (
    id integer primary key, message_id integer not null references messages on delete cascade, idx integer not null,
    kind text not null, tool_name text, tool_call_id text, text text, data text, opaque integer not null default 0);
  create index parts_by_message on parts (message_id);
  create virtual table parts_fts using fts5 (text, content = 'parts', content_rowid = 'id');
  create trigger parts_ai after insert on parts begin insert into parts_fts (rowid, text) values (new.id, new.text); end;
  create trigger parts_ad after delete on parts begin
    insert into parts_fts (parts_fts, rowid, text) values ('delete', old.id, old.text); end;
  )sql",
    // v2: track how far each source is normalized, so remote batches can normalize once after the final batch.
    R"sql(
  alter table source_files add column normalized_upto integer not null default 0;
  update source_files set normalized_upto = coalesce((select max(id) from records r where r.source_file_id = source_files.id), 0);
  )sql",
    // v3: last_seen_at means "new records last stored" (local passes used to stamp every source on every pass).
    R"sql(
  update source_files set last_seen_at = (select max(observed_at) from records r where r.source_file_id = source_files.id);
  )sql",
};

constexpr double kMaxSafeInteger = 9007199254740991.0;  // Number.MAX_SAFE_INTEGER (2^53 - 1)

/** SQLITE_TRANSIENT: SQLite copies a bound value at once, so callers may pass temporaries. */
sqlite3_destructor_type transient() {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-cstyle-cast) -- SQLITE_TRANSIENT is defined as a C cast in sqlite3.h
  return SQLITE_TRANSIENT;
}

/** Frees memory that SQLite allocated (sqlite3_exec's error message). */
struct SqliteFree {
  void operator()(char* p) const noexcept { sqlite3_free(p); }
};

/** Formats a SQLite failure like bun's SQLiteError, plus what was being done. */
Error sql_error(sqlite3* h, std::string_view what) {
  const char* msg = h != nullptr ? sqlite3_errmsg(h) : "out of memory";
  return Error{std::format("SQLiteError: {} ({})", msg, what)};
}

/** Names a failed invariant check with its source line (AGENTS.md rule 5). */
Error broken(std::string_view what, std::source_location loc = std::source_location::current()) {
  return Error{std::format("{}:{}: {}", loc.file_name(), loc.line(), what)};
}

/** The statement's SQL text, shortened for error messages. */
std::string sql_of(sqlite3_stmt* s) {
  const char* sql = sqlite3_sql(s);
  return std::string(std::string_view(sql != nullptr ? sql : "").substr(0, 200));
}

/** Checks a bind call's result code. */
Result<void> bound(sqlite3_stmt* s, int rc, int i) {
  if (rc == SQLITE_OK) return {};
  return std::unexpected(sql_error(sqlite3_db_handle(s), std::format("bind parameter {} of: {}", i, sql_of(s))));
}

/** Node's path.dirname for a database path: "." without a separator, the root for a file in the root. */
std::string dirname(std::string_view path) {
#ifdef _WIN32  // Windows paths may use either separator
  const size_t cut = path.find_last_of("/\\");
#else
  const size_t cut = path.rfind('/');
#endif
  if (cut == std::string_view::npos) return ".";
  return std::string(path.substr(0, cut == 0 ? 1 : cut));
}

/** Reads `pragma user_version`. */
Result<int64_t> user_version(Db& db) {
  auto st = db.prepare("pragma user_version");
  if (!st) return std::unexpected(st.error());
  auto row = st->step();
  if (!row) return std::unexpected(row.error());
  if (!*row) return std::unexpected(broken("pragma user_version returned no row"));
  return st->col_int(0);
}

/** Applies one migration and its user_version in one transaction, like bun's `db.transaction(fn)()`. */
Result<void> migrate(Db& db, std::string_view sql, int64_t version) {
  if (auto ok = db.exec("begin"); !ok) return ok;
  auto ok = db.exec(std::string(sql));
  if (ok) ok = db.exec(std::format("pragma user_version = {}", version));
  if (ok) ok = db.exec("commit");
  if (ok) return ok;
  if (auto rb = db.exec("rollback"); !rb) return fail(std::format("{}; rollback failed: {}", ok.error().message, rb.error().message));
  return ok;
}

}  // namespace

void StmtCloser::operator()(sqlite3_stmt* s) const noexcept {
  static_cast<void>(sqlite3_finalize(s));  // returns the last step's error, which step() already reported
}

void DbCloser::operator()(sqlite3* d) const noexcept {
  static_cast<void>(sqlite3_close_v2(d));  // only fails for a bad handle; open statements delay the close
}

Result<void> Stmt::bind_null(int i) { return bound(s_.get(), sqlite3_bind_null(s_.get(), i), i); }

Result<void> Stmt::bind_int(int i, int64_t v) { return bound(s_.get(), sqlite3_bind_int64(s_.get(), i, v), i); }

Result<void> Stmt::bind_double(int i, double v) { return bound(s_.get(), sqlite3_bind_double(s_.get(), i, v), i); }

Result<void> Stmt::bind_num(int i, double v) {
  // bun binds a safe integer (not -0) as INTEGER and every other number as REAL (SQLite stores NaN as NULL).
  const bool safe = std::trunc(v) == v && std::fabs(v) <= kMaxSafeInteger && !(v == 0 && std::signbit(v));
  return safe ? bind_int(i, static_cast<int64_t>(v)) : bind_double(i, v);
}

Result<void> Stmt::bind_text(int i, std::string_view s) {
  // JS strings are WTF-8 here; bun encodes them as UTF-8 with lone surrogates (and invalid bytes) as U+FFFD.
  const bool valid = text::is_utf8(s);
  const std::string fixed = valid ? std::string() : text::to_utf8(s);
  const std::string_view utf8 = valid ? s : std::string_view(fixed);
  const char* data = utf8.empty() ? "" : utf8.data();  // a null pointer would bind NULL instead of ''
  return bound(s_.get(), sqlite3_bind_text64(s_.get(), i, data, utf8.size(), transient(), SQLITE_UTF8), i);
}

Result<void> Stmt::bind_blob(int i, std::string_view bytes) {
  // A zero-length BLOB still needs a non-null pointer, else SQLite binds NULL (bun binds X'').
  const char* data = bytes.empty() ? "" : bytes.data();
  return bound(s_.get(), sqlite3_bind_blob64(s_.get(), i, data, bytes.size(), transient()), i);
}

Result<void> Stmt::bind_js(int i, const json::Value& v) {
  switch (v.kind()) {
    case json::Value::Kind::undefined:
    case json::Value::Kind::null:
      return bind_null(i);
    case json::Value::Kind::boolean:
      return bind_int(i, v.boolean() ? 1 : 0);
    case json::Value::Kind::number:
      return bind_num(i, v.num());
    case json::Value::Kind::string:
      return bind_text(i, v.str());
    case json::Value::Kind::array:
    case json::Value::Kind::object:
      break;
  }
  return fail("TypeError: Binding expected string, TypedArray, boolean, number, bigint or null");
}

Result<void> Stmt::check_count(int n) const {
  const int want = sqlite3_bind_parameter_count(s_.get());
  if (n == want) return {};
  return fail(std::format("SQLite query expected {} values, received {} ({})", want, n, sql_of(s_.get())));
}

Result<bool> Stmt::step() {
  const int rc = sqlite3_step(s_.get());
  if (rc == SQLITE_ROW) return true;
  if (rc == SQLITE_DONE) return false;
  return std::unexpected(sql_error(sqlite3_db_handle(s_.get()), sql_of(s_.get())));
}

Result<void> Stmt::run() {
  for (uint64_t n = 0; n < kMaxSteps; ++n) {
    auto row = step();
    if (!row) return std::unexpected(row.error());
    if (!*row) return {};
  }
  return std::unexpected(broken(std::format("statement returned more than {} rows: {}", kMaxSteps, sql_of(s_.get()))));
}

void Stmt::reset() {
  static_cast<void>(sqlite3_reset(s_.get()));  // returns the last step's error, which step() already reported
}

int Stmt::col_count() const { return sqlite3_column_count(s_.get()); }

std::string Stmt::col_name(int i) const {
  const char* name = sqlite3_column_name(s_.get(), i);
  return text::decode_utf8(name != nullptr ? name : "");
}

Type Stmt::col_type(int i) const { return static_cast<Type>(sqlite3_column_type(s_.get(), i)); }

int64_t Stmt::col_int(int i) const { return sqlite3_column_int64(s_.get(), i); }

double Stmt::col_double(int i) const { return sqlite3_column_double(s_.get(), i); }

std::string Stmt::col_text(int i) const {
  // sqlite3_column_text converts a UTF-16 database's text to UTF-8; call it before sqlite3_column_bytes.
  const void* p = sqlite3_column_text(s_.get(), i);
  const auto n = static_cast<size_t>(sqlite3_column_bytes(s_.get(), i));
  if (p == nullptr || n == 0) return {};
  return text::decode_utf8(std::string_view(static_cast<const char*>(p), n));
}

std::string Stmt::col_blob(int i) const {
  const void* p = sqlite3_column_blob(s_.get(), i);
  const auto n = static_cast<size_t>(sqlite3_column_bytes(s_.get(), i));
  if (p == nullptr || n == 0) return {};
  return {static_cast<const char*>(p), n};
}

Cell Stmt::col_js(int i) const {
  switch (col_type(i)) {
    case Type::integer:
      return static_cast<double>(col_int(i));
    case Type::real:
      return col_double(i);
    case Type::text:
      return col_text(i);
    case Type::blob:
      return Blob{col_blob(i)};
    case Type::null:
      break;
  }
  return nullptr;
}

Row Stmt::js_row() const {
  // json::set applies JS property order; each member's value is the last column index with that name.
  json::Object order;
  const int n = col_count();
  for (int i = 0; i < n; ++i) json::set(order, col_name(i), i);
  Row row;
  row.reserve(order.size());
  for (auto& [name, index] : order) row.emplace_back(std::move(name), col_js(static_cast<int>(index.num())));
  return row;
}

Result<Db> Db::open(const std::string& path, Mode mode) {
  sqlite3* raw = nullptr;  // C API out-parameter; owned by the Db below even when the open fails
  const int flags = mode == Mode::read_only ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;
#ifdef _WIN32  // SQLite hands the name to CreateFileW as is, so a long path needs the \\?\ form (see fsx::win_path)
  const std::string name = fsx::narrow(fsx::win_path(path));
#else
  const std::string& name = path;
#endif
  const int rc = sqlite3_open_v2(name.c_str(), &raw, flags, nullptr);
  Db db(raw, path);
  if (rc != SQLITE_OK) return std::unexpected(sql_error(raw, std::format("open '{}'", path)));
  return db;
}

Result<void> Db::exec(const std::string& sql) {
  char* msg = nullptr;  // C API out-parameter, freed by sqlite3_free below
  const int rc = sqlite3_exec(h_.get(), sql.c_str(), nullptr, nullptr, &msg);
  const std::unique_ptr<char, SqliteFree> owned(msg);
  if (rc == SQLITE_OK) return {};
  const std::string_view head = std::string_view(sql).substr(0, 200);
  return fail(std::format("SQLiteError: {} ({})", owned ? owned.get() : sqlite3_errstr(rc), head));
}

Result<Stmt> Db::prepare(std::string_view sql) {
  if (sql.size() > INT_MAX) return std::unexpected(broken("SQL text over 2 GiB"));
  sqlite3_stmt* raw = nullptr;  // C API out-parameter; owned by the Stmt below
  const int rc = sqlite3_prepare_v2(h_.get(), sql.data(), static_cast<int>(sql.size()), &raw, nullptr);
  Stmt st(raw);
  if (rc != SQLITE_OK) return std::unexpected(sql_error(h_.get(), std::string(sql.substr(0, 200))));
  if (raw == nullptr) return std::unexpected(broken(std::format("no SQL statement in '{}'", sql)));
  const size_t used = std::string_view(sqlite3_sql(raw)).size();  // the text SQLite compiled, up to its tail
  if (sql.substr(std::min(used, sql.size())).find_first_not_of(" \t\r\n;") != std::string_view::npos)
    return std::unexpected(broken(std::format("more than one SQL statement in '{}'", sql)));
  return st;
}

int64_t Db::last_insert_rowid() const { return sqlite3_last_insert_rowid(h_.get()); }

int64_t Db::changes() const { return sqlite3_changes64(h_.get()); }

Result<Db> open_archive(const std::string& path, Log& log) {
  if (path != ":memory:") {
    if (auto ok = fsx::mkdirs(dirname(path)); !ok) return std::unexpected(ok.error());
  }
  auto db = Db::open(path, Db::Mode::create);
  if (!db) return db;
  auto ok = db->exec("pragma journal_mode = wal; pragma synchronous = normal; pragma foreign_keys = on; pragma busy_timeout = 10000");
  if (!ok) return std::unexpected(ok.error());
  auto version = user_version(*db);
  if (!version) return std::unexpected(version.error());
  // MIGRATIONS.slice(user_version): a negative version counts from the end, as Array.prototype.slice does.
  const auto n = static_cast<int64_t>(kMigrations.size());
  const int64_t start = *version < 0 ? std::max<int64_t>(0, n + *version) : std::min(*version, n);
  for (int64_t i = start; i < n; ++i) {
    const int64_t next = *version + (i - start) + 1;
    if (auto m = migrate(*db, kMigrations[static_cast<size_t>(i)], next); !m) return std::unexpected(m.error());
    log.info("db", "applied migration", json::object({{"version", next}, {"path", path}}));
  }
  return db;
}

}  // namespace tdb::db
