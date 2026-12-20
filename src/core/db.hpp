#pragma once
// SQLite access (port of src/core/db.ts) with bun:sqlite's value rules, so stored rows and records match the TS
// version: see "Capture" and "Normalize" in docs/cpp-port.md.
//
// Reading (`col_js`): INTEGER and REAL become doubles (big integers round), TEXT is decoded like
// `Buffer.toString('utf8')` (each invalid UTF-8 subpart becomes U+FFFD; NUL bytes and a BOM stay), a BLOB stays
// bytes (an empty BLOB is an empty Uint8Array, not null), NULL is null.
// Binding (`bind`, bun:sqlite with `strict: true`): a number binds as INTEGER when it is a safe integer
// (|n| < 2^53) other than -0, else as REAL (NaN becomes NULL); booleans bind as 1 and 0; undefined binds NULL; a
// string binds as UTF-8 (lone surrogates and invalid bytes become U+FFFD); an object or array is an error.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "core/common.hpp"
#include "core/json.hpp"
#include "core/log.hpp"

struct sqlite3;
struct sqlite3_stmt;

namespace tdb::db {

/** A BLOB value read from a column (bun:sqlite returns a Uint8Array). */
struct Blob {
  std::string bytes;
};

/** Bytes to bind as a BLOB without copying them first (SQLite still copies them on bind). */
struct BlobRef {
  std::string_view bytes;
};

/** A column value as bun:sqlite returns it: null, number, string (UTF-8) or bytes. */
using Cell = std::variant<std::nullptr_t, double, std::string, Blob>;

/** A row as bun:sqlite's `get()` object: JS property order, a repeated column name keeps its first place and last value. */
using Row = std::vector<std::pair<std::string, Cell>>;

/** SQLite's storage classes (the SQLITE_INTEGER ... SQLITE_NULL values). */
enum class Type : uint8_t { integer = 1, real = 2, text = 3, blob = 4, null = 5 };

/** Most rows one statement may step through before it fails (AGENTS.md rule 2). */
inline constexpr uint64_t kMaxSteps = uint64_t{1} << 40;

/** Finalizes a statement handle. */
struct StmtCloser {
  /** Args: s: The handle (may be null). */
  void operator()(sqlite3_stmt* s) const noexcept;
};

/** Closes a connection handle (sqlite3_close_v2: waits for statements that are still open). */
struct DbCloser {
  /** Args: d: The handle (may be null). */
  void operator()(sqlite3* d) const noexcept;
};

/** A prepared statement. Bind, then step() for rows or run() for writes. It must not outlive its Db. */
class Stmt {
 public:
  /**
   * Binds one parameter. C++ integers and bool bind as INTEGER, floating point values follow the JS number rule,
   * strings bind as text, Blob and BlobRef as BLOB, nullptr and an empty optional as NULL, a json::Value by the
   * bun:sqlite rules (see the file comment).
   *
   * Args:
   *   i: Parameter index, from 1.
   *   v: The value.
   *
   * Returns:
   *   Nothing, or an error (an object or array, or a bad index).
   */
  template <class T>
  [[nodiscard]] Result<void> bind(int i, const T& v);

  /**
   * Resets the statement and binds every parameter, like the arguments of bun's `run()`/`get()`/`all()`. With no
   * arguments the earlier bindings stay, as in bun.
   *
   * Args:
   *   args: One value per parameter (see bind()).
   *
   * Returns:
   *   Nothing, or an error ("SQLite query expected 2 values, received 1" when the count is wrong).
   */
  template <class... A>
  [[nodiscard]] Result<void> bind_all(const A&... args);

  /**
   * Runs the statement up to its next row.
   *
   * Returns:
   *   True when a row is ready to read, false when the statement is done, or an error.
   */
  [[nodiscard]] Result<bool> step();

  /**
   * Runs the statement to the end, skipping any rows (like bun's `run()`). Read Db::last_insert_rowid() after it.
   *
   * Returns:
   *   Nothing, or an error.
   */
  [[nodiscard]] Result<void> run();

  /** Rewinds the statement so it can run again (bindings stay). Errors were already returned by step(). */
  void reset();

  /** Returns: the number of result columns. */
  [[nodiscard]] int col_count() const;

  /**
   * Args:
   *   i: Column index, from 0.
   *
   * Returns:
   *   The column's name, decoded like TEXT.
   */
  [[nodiscard]] std::string col_name(int i) const;

  /**
   * Args:
   *   i: Column index, from 0.
   *
   * Returns:
   *   The storage class of the value in the current row.
   */
  [[nodiscard]] Type col_type(int i) const;

  /**
   * Args:
   *   i: Column index, from 0.
   *
   * Returns:
   *   The value as an exact 64-bit integer (SQLite's conversion for other types; NULL is 0).
   */
  [[nodiscard]] int64_t col_int(int i) const;

  /**
   * Args:
   *   i: Column index, from 0.
   *
   * Returns:
   *   The value as a double (SQLite's conversion for other types; NULL is 0).
   */
  [[nodiscard]] double col_double(int i) const;

  /**
   * Args:
   *   i: Column index, from 0.
   *
   * Returns:
   *   The value as text, decoded like bun:sqlite (invalid UTF-8 becomes U+FFFD). NULL is "".
   */
  [[nodiscard]] std::string col_text(int i) const;

  /**
   * Args:
   *   i: Column index, from 0.
   *
   * Returns:
   *   The value's raw bytes (TEXT is not decoded). NULL is "".
   */
  [[nodiscard]] std::string col_blob(int i) const;

  /**
   * Args:
   *   i: Column index, from 0.
   *
   * Returns:
   *   The value as bun:sqlite returns it (see the file comment).
   */
  [[nodiscard]] Cell col_js(int i) const;

  /**
   * Reads the current row like bun's `get()`, so `Object.entries(row)` order can be copied.
   *
   * Returns:
   *   Name and value pairs: integer-like names first in numeric order, then the others in column order; a repeated
   *   name keeps its first position and its last value.
   */
  [[nodiscard]] Row js_row() const;

 private:
  friend class Db;
  /** Args: s: A prepared statement handle, owned from now on. */
  explicit Stmt(sqlite3_stmt* s) : s_(s) {}
  // The typed binders behind bind(). Args: i: parameter index, from 1; the value. Returns: nothing, or an error.
  [[nodiscard]] Result<void> bind_null(int i);
  [[nodiscard]] Result<void> bind_int(int i, int64_t v);
  [[nodiscard]] Result<void> bind_double(int i, double v);
  [[nodiscard]] Result<void> bind_num(int i, double v);
  [[nodiscard]] Result<void> bind_text(int i, std::string_view s);
  [[nodiscard]] Result<void> bind_blob(int i, std::string_view bytes);
  [[nodiscard]] Result<void> bind_js(int i, const json::Value& v);
  /** Args: n: The number of values given. Returns: an error when it is not the statement's parameter count. */
  [[nodiscard]] Result<void> check_count(int n) const;

  std::unique_ptr<sqlite3_stmt, StmtCloser> s_;
};

/** An open SQLite connection. Use one connection from one thread at a time. */
class Db {
 public:
  /** How to open the file: read-write and created if missing (bun's default), or read-only. */
  enum class Mode : uint8_t { create, read_only };

  /**
   * Opens a database file, like `new Database(path, {create: true})` or `{readonly: true}`.
   *
   * Args:
   *   path: The file (UTF-8), or ":memory:".
   *   mode: Read-write (created if missing) or read-only.
   *
   * Returns:
   *   The connection, or an error.
   */
  [[nodiscard]] static Result<Db> open(const std::string& path, Mode mode = Mode::create);

  /**
   * Runs one or more SQL statements, like `db.exec(sql)`.
   *
   * Args:
   *   sql: The statements.
   *
   * Returns:
   *   Nothing, or the first statement's error.
   */
  [[nodiscard]] Result<void> exec(const std::string& sql);

  /**
   * Compiles one statement, like `db.prepare(sql)`.
   *
   * Args:
   *   sql: Exactly one statement (only spaces and `;` may follow it).
   *
   * Returns:
   *   The statement, or an error.
   */
  [[nodiscard]] Result<Stmt> prepare(std::string_view sql);

  /** Returns: the rowid of the last inserted row (bun's `lastInsertRowid`). */
  [[nodiscard]] int64_t last_insert_rowid() const;

  /** Returns: the rows changed by the last insert, update or delete (bun's `changes`). */
  [[nodiscard]] int64_t changes() const;

  /** Returns: the path given to open(). */
  [[nodiscard]] const std::string& path() const { return path_; }

 private:
  /** Args: h: An open connection handle, owned from now on (may be null); path: The path it was opened with. */
  Db(sqlite3* h, std::string path) : h_(h), path_(std::move(path)) {}

  std::unique_ptr<sqlite3, DbCloser> h_;
  std::string path_;
};

/**
 * Opens (creating if needed) the transcriptdb archive and applies pending migrations, like `openDb`. Creates the
 * parent folder unless the path is ":memory:"; sets WAL mode, synchronous = normal, foreign keys and a 10 s busy
 * timeout; runs each pending migration in its own transaction and logs `[db] applied migration {version, path}`.
 *
 * Args:
 *   path: The database file (Paths::db), or ":memory:".
 *   log: Logger.
 *
 * Returns:
 *   The open archive, or an error.
 */
[[nodiscard]] Result<Db> open_archive(const std::string& path, Log& log);

namespace detail {
template <class T>
inline constexpr bool kIsOptional = false;
template <class T>
inline constexpr bool kIsOptional<std::optional<T>> = true;
template <class T>
inline constexpr bool kAlwaysFalse = false;
}  // namespace detail

template <class T>
Result<void> Stmt::bind(int i, const T& v) {
  if constexpr (std::is_same_v<T, std::nullptr_t>) {
    return bind_null(i);
  } else if constexpr (std::is_same_v<T, bool>) {
    return bind_int(i, v ? 1 : 0);
  } else if constexpr (std::is_integral_v<T>) {
    return bind_int(i, static_cast<int64_t>(v));
  } else if constexpr (std::is_floating_point_v<T>) {
    return bind_num(i, static_cast<double>(v));
  } else if constexpr (std::is_same_v<T, Blob>) {
    return bind_blob(i, v.bytes);
  } else if constexpr (std::is_same_v<T, BlobRef>) {
    return bind_blob(i, v.bytes);
  } else if constexpr (std::is_same_v<T, json::Value>) {
    return bind_js(i, v);
  } else if constexpr (detail::kIsOptional<T>) {
    return v.has_value() ? bind(i, *v) : bind_null(i);
  } else if constexpr (std::is_convertible_v<const T&, std::string_view>) {
    return bind_text(i, v);
  } else {
    static_assert(detail::kAlwaysFalse<T>, "Stmt::bind: unsupported type");
  }
}

template <class... A>
Result<void> Stmt::bind_all(const A&... args) {
  reset();
  if constexpr (sizeof...(A) > 0) {
    if (auto ok = check_count(static_cast<int>(sizeof...(A))); !ok) return ok;
    Result<void> out;
    int i = 0;
    // Binds in order and stops at the first error.
    const auto one = [&](const auto& v) {
      ++i;
      if (out) out = bind(i, v);
    };
    (one(args), ...);
    return out;
  }
  return {};
}

}  // namespace tdb::db
