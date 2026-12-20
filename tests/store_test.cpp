// Golden values come from Bun 1.4.4 (bun:sqlite, Bun.zstd*, and db.ts/store.ts of the last TS commit); see
// "Capture" and "Normalize" in docs/cpp-port.md.
#include <doctest/doctest.h>
#include <zstd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/crypto.hpp"
#include "core/db.hpp"
#include "core/fsx.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "core/store.hpp"
#include "core/text.hpp"

using namespace tdb;
using namespace std::string_literals;

namespace {

// An archive written by the TS openDb + RecordWriter (scratch mk_fixture.ts), compressed with `zstd -19`, in base64.
// Sources: 1 /a.jsonl, 2 /b.db, 3 /c.json. Expected contents are in the "reads an archive written by TS" test.
constexpr std::string_view kTsArchive =
    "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"
    "yrR3HbB3RA7ytDEqa0Qe6w==";

/** A temp folder, removed at the end of the test. */
struct TempDir {
  std::string path;
  TempDir() {
    auto d = fsx::make_temp_dir("tdb-store-test-");
    REQUIRE(d);
    path = *d;
  }
  ~TempDir() {
    const auto ok = fsx::remove_all(path);
    CHECK(ok);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
};

/** Shows a value the way the tests spell bun:sqlite's: null, num:<JS number>, str:<text>, blob:<hex>. */
std::string show(const db::Cell& c) {
  if (std::holds_alternative<std::nullptr_t>(c)) return "null";
  if (const auto* d = std::get_if<double>(&c)) return "num:" + text::js_number(*d) + (*d == 0 && std::signbit(*d) ? "(-0)" : "");
  if (const auto* s = std::get_if<std::string>(&c)) return "str:" + *s;
  return "blob:" + text::hex_encode(std::get<db::Blob>(c).bytes);
}

/** Runs a one-row query. */
db::Stmt row(db::Db& d, std::string_view sql) {
  auto st = d.prepare(sql);
  REQUIRE(st);
  const auto more = st->step();
  REQUIRE(more);
  REQUIRE(*more);
  return std::move(*st);
}

/** Every row of a query, columns shown with show() and joined by spaces, rows by " | ". */
std::string rows(db::Db& d, std::string_view sql) {
  auto st = d.prepare(sql);
  REQUIRE(st);
  std::string out;
  for (int n = 0; n < 100000; ++n) {
    const auto more = st->step();
    REQUIRE(more);
    if (!*more) break;
    if (!out.empty()) out += " | ";
    for (int i = 0; i < st->col_count(); ++i) out += (i ? " " : "") + show(st->col_js(i));
  }
  return out;
}

/** A fresh in-memory archive with one machine and source files 1 and 2. */
db::Db memory_archive(Log& log) {
  auto d = db::open_archive(":memory:", log);
  REQUIRE(d);
  REQUIRE(d->exec("insert into machines (hostname, os) values ('h', 'linux');"
                  "insert into source_files (machine_id, adapter, kind, path) values (1, 'a', 'jsonl', '/1'), (1, 'a', 'jsonl', '/2')"));
  return std::move(*d);
}

/** The record ids, keys and bytes of read_records, as "id:key=bytes" joined by spaces. */
std::string listing(const std::vector<store::StoredRecord>& recs) {
  std::string out;
  for (const auto& r : recs) out += std::to_string(r.id) + ":" + r.key + "=" + r.bytes + " ";
  return out;
}

/** Compresses into one frame without a content size, as a streaming writer (the zstd CLI on a pipe) does. */
std::string stream_frame(std::string_view data) {
  struct Free {
    void operator()(ZSTD_CCtx* c) const noexcept { static_cast<void>(ZSTD_freeCCtx(c)); }  // 0 for a ZSTD_createCCtx context
  };
  const std::unique_ptr<ZSTD_CCtx, Free> cctx(ZSTD_createCCtx());
  REQUIRE_FALSE(ZSTD_isError(ZSTD_CCtx_setParameter(cctx.get(), ZSTD_c_checksumFlag, 1)));
  REQUIRE_FALSE(ZSTD_isError(ZSTD_CCtx_setParameter(cctx.get(), ZSTD_c_contentSizeFlag, 0)));
  std::string out(ZSTD_compressBound(data.size()) + 64, '\0');
  ZSTD_inBuffer in{data.data(), data.size(), 0};
  ZSTD_outBuffer o{out.data(), out.size(), 0};
  REQUIRE(ZSTD_compressStream2(cctx.get(), &o, &in, ZSTD_e_end) == 0);
  out.resize(o.pos);
  REQUIRE(ZSTD_getFrameContentSize(out.data(), out.size()) == ZSTD_CONTENTSIZE_UNKNOWN);
  return out;
}

}  // namespace

TEST_CASE("bind follows bun:sqlite with strict: true") {
  auto d = db::Db::open(":memory:");
  REQUIRE(d);
  auto st = d->prepare("select typeof(?2), ?2, hex(?2), ?1");
  REQUIRE(st);
  // What bun stores for a JS value: typeof, then the exact INTEGER, the REAL, or the UTF-8 bytes in hex.
  const auto check = [&](const json::Value& v, std::string_view want) {
    REQUIRE(st->bind_all(0, v));
    REQUIRE(st->step().value_or(false));
    const std::string type = st->col_text(0);
    const std::string got = type == "integer" ? std::to_string(st->col_int(1))
                            : type == "real"  ? text::js_number(st->col_double(1))
                                              : st->col_text(2);
    CHECK(type + " " + got == want);
  };
  check(0, "integer 0");
  check(-0.0, "real 0");
  check(1.5, "real 1.5");
  check(9007199254740991.0, "integer 9007199254740991");
  check(-9007199254740991.0, "integer -9007199254740991");
  check(9007199254740992.0, "real 9007199254740992");
  check(-9007199254740992.0, "real -9007199254740992");
  check(std::ldexp(1.0, 63), "real 9223372036854776000");
  check(std::nan(""), "null ");
  check(std::numeric_limits<double>::infinity(), "real Infinity");
  check(true, "integer 1");
  check(false, "integer 0");
  check(nullptr, "null ");
  check(json::Undefined{}, "null ");
  check("", "text ");
  check("a\0b"s, "text 610062");
  check("\xED\xA0\x80", "text EFBFBD");             // '\ud800': a lone surrogate becomes U+FFFD
  check("x\xED\xB0\x80y", "text 78EFBFBD79");       // '\udc00'
  check("\xF0\x9F\x98\x80", "text F09F9880");       // a surrogate pair stays
  check("\xFF", "text EFBFBD");                     // invalid bytes too (JS strings never hold them)
  for (const auto& bad : {json::Value(json::Array{1}), json::object({{"a", 1}})}) {
    const auto r = st->bind_all(0, bad);
    REQUIRE_FALSE(r);
    CHECK(r.error().message == "TypeError: Binding expected string, TypedArray, boolean, number, bigint or null");
  }
}

TEST_CASE("bind maps C++ types and checks the parameter count") {
  auto d = db::Db::open(":memory:");
  REQUIRE(d);
  auto st = d->prepare("select typeof(?1), quote(?1), ?2");
  REQUIRE(st);
  const auto check = [&](const auto& v, std::string_view want) {
    REQUIRE(st->bind_all(v, 0));
    REQUIRE(st->step().value_or(false));
    CHECK(st->col_text(0) + " " + st->col_text(1) == want);
  };
  check(int64_t{9223372036854775807}, "integer 9223372036854775807");  // exact, unlike a JS number
  check(2.0, "integer 2");                                             // doubles follow the JS rule
  check(db::Blob{""}, "blob X''");                                     // an empty BLOB is not NULL
  check(db::BlobRef{"\x01\x02"}, "blob X'0102'");
  check(std::optional<int>{}, "null NULL");
  check(std::optional<int>{7}, "integer 7");
  check(std::string_view("it's"), "text 'it''s'");
  check(true, "integer 1");
  const auto few = st->bind_all(1);
  REQUIRE_FALSE(few);
  CHECK(few.error().message.starts_with("SQLite query expected 2 values, received 1"));
  // With no arguments the earlier bindings stay, as in bun.
  REQUIRE(st->bind_all(5, 6));
  REQUIRE(st->bind_all());
  REQUIRE(st->step().value_or(false));
  CHECK(st->col_int(2) == 6);
}

TEST_CASE("col_js reads values like bun:sqlite") {
  auto d = db::Db::open(":memory:");
  REQUIRE(d);
  const std::pair<std::string_view, std::string> cases[] = {
      {"9007199254740993", "num:9007199254740992"},
      {"9223372036854775807", "num:9223372036854776000"},
      {"-0.0", "num:0(-0)"},
      {"1e308*10", "num:Infinity"},
      {"''", "str:"},
      {"cast(x'610062' as text)", "str:a\0b"s},
      {"cast(x'ff' as text)", "str:\xEF\xBF\xBD"},
      {"cast(x'eda080' as text)", "str:\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD"},
      {"cast(x'f4908080' as text)", "str:\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD"},
      {"cast(x'c0af' as text)", "str:\xEF\xBF\xBD\xEF\xBF\xBD"},
      {"cast(x'61e282' as text)", "str:a\xEF\xBF\xBD"},
      {"cast(x'efbbbf61' as text)", "str:\xEF\xBB\xBF" "a"},  // the BOM stays
      {"x''", "blob:"},
      {"zeroblob(3)", "blob:000000"},
      {"null", "null"},
  };
  for (const auto& [expr, want] : cases) {
    CAPTURE(expr);
    CHECK(show(row(*d, "select " + std::string(expr)).col_js(0)) == want);
  }
  CHECK(row(*d, "select 9223372036854775807").col_int(0) == INT64_MAX);
}

TEST_CASE("js_row orders columns like a bun row object") {
  auto d = db::Db::open(":memory:");
  REQUIRE(d);
  const auto names = [&](std::string_view sql) {
    std::string out;
    for (const auto& [name, value] : row(*d, sql).js_row()) out += name + "=" + show(value) + " ";
    return out;
  };
  CHECK(names(R"(select 1 b, 2 "2", 3 "1", 4 "01", 5 a, 6 "4294967295", 7 "4294967294", 8 "-1")") ==
        "1=num:3 2=num:2 4294967294=num:7 b=num:1 01=num:4 a=num:5 4294967295=num:6 -1=num:8 ");
  CHECK(names("select 1 a, 2 a, 3 b") == "a=num:2 b=num:3 ");
  CHECK(names(R"(select 1 "1", 2 a, 3 "1")") == "1=num:3 a=num:2 ");
  // Column names are decoded like TEXT.
  REQUIRE(d->exec("create table t (\"a\xFF" "b\" text, \"x\xED\xA0\x80\" int); insert into t values ('v', 1)"));
  CHECK(names("select * from t") == "a\xEF\xBF\xBD" "b=str:v x\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD=num:1 ");
}

TEST_CASE("Db reports errors as values") {
  TempDir tmp;
  const auto missing = db::Db::open(tmp.path + "/none.db", db::Db::Mode::read_only);
  REQUIRE_FALSE(missing);
  CHECK(missing.error().message.starts_with("SQLiteError: unable to open database file"));
  auto d = db::Db::open(":memory:");
  REQUIRE(d);
  const auto bad = d->exec("select * from nope");
  REQUIRE_FALSE(bad);
  CHECK(bad.error().message == "SQLiteError: no such table: nope (select * from nope)");
  CHECK_FALSE(d->prepare(""));
  CHECK_FALSE(d->prepare("select 1; select 2"));
  CHECK(d->prepare("select 1; "));
  REQUIRE(d->exec("create table u (x unique)"));
  auto ins = d->prepare("insert into u values (?)");
  REQUIRE(ins);
  REQUIRE(ins->bind_all(1));
  REQUIRE(ins->run());
  CHECK(d->last_insert_rowid() == 1);
  CHECK(d->changes() == 1);
  REQUIRE(ins->bind_all(1));
  const auto dup = ins->run();
  REQUIRE_FALSE(dup);
  CHECK(dup.error().message == "SQLiteError: UNIQUE constraint failed: u.x (insert into u values (?))");
}

TEST_CASE("open_archive creates an archive like openDb") {
  TempDir tmp;
  const std::string path = tmp.path + "/sub/d\xC3\xAFr/t.db";  // the parent folders are created (UTF-8 names too)
  Log log(Log::Level::debug);
  log.enable_queue(16);
  {
    auto d = db::open_archive(path, log);
    REQUIRE(d);
    CHECK(rows(*d, "select * from pragma_user_version, pragma_journal_mode, pragma_foreign_keys") == "num:3 str:wal num:1");
    CHECK(rows(*d, "pragma busy_timeout") == "num:10000");
  }
  const auto entries = log.drain();
  REQUIRE(entries.size() == 3);
  for (size_t i = 0; i < 3; ++i) {
    CHECK(entries[i].level == Log::Level::info);
    CHECK(entries[i].scope == "db");
    CHECK(entries[i].msg == "applied migration");
    CHECK(json::stringify(entries[i].data) == std::format(R"({{"version":{},"path":{}}})", i + 1, json::quote(path)));
  }
  REQUIRE(db::open_archive(path, log));  // nothing left to apply
  CHECK(log.drain().empty());
  auto mem = db::open_archive(":memory:", log);
  REQUIRE(mem);
  CHECK(rows(*mem, "select * from pragma_user_version") == "num:3");
}

TEST_CASE("open_archive migrates older archives like openDb") {
  TempDir tmp;
  const std::string path = tmp.path + "/old.db";
  Log log(Log::Level::info);
  log.enable_queue(16);
  {
    // A v1 archive (before normalized_upto): records observed at different times, one file without records.
    auto d = db::open_archive(path, log);
    REQUIRE(d);
    REQUIRE(d->exec(
        "alter table source_files drop column normalized_upto; pragma user_version = 1;"
        "insert into machines (hostname, os) values ('a', 'linux'), ('b', 'win32');"
        "insert into source_files (machine_id, adapter, kind, path, last_seen_at) values"
        "  (2, 'c', 'jsonl', '/s/1', 1001), (1, 'c', 'jsonl', '/s/2', 1002), (2, 'c', 'jsonl', '/s/3', 1003), (1, 'c', 'jsonl', '/s/4', null);"
        "insert into chunks (data, raw_size, n) values (x'28b52ffd2000010000', 0, 0);"
        "insert into records (source_file_id, key, seq, sha256, chunk_id, off, len, observed_at, redaction_version) values"
        "  (1, 'k0', 0, x'00', 1, 0, 0, 1700000000001, 1), (1, 'k1', 1, x'01', 1, 0, 0, 1700000000005, 1),"
        "  (2, 'k2', 2, x'02', 1, 0, 0, 1700000000003, 1), (1, 'k3', 3, x'03', 1, 0, 0, 1700000000002, 1),"
        "  (3, 'k4', 4, x'04', 1, 0, 0, 1700000000009, 1)"));
  }
  static_cast<void>(log.drain());  // the v1-v3 lines of the fresh archive
  auto d = db::open_archive(path, log);
  REQUIRE(d);
  // Golden values from bun's openDb on the same v1 archive.
  CHECK(rows(*d, "select id, last_seen_at, normalized_upto from source_files order by id") ==
        "num:1 num:1700000000005 num:4 | num:2 num:1700000000003 num:3 | num:3 num:1700000000009 num:5 | num:4 null num:0");
  const auto entries = log.drain();
  REQUIRE(entries.size() == 2);
  CHECK(json::stringify(entries[0].data) == std::format(R"({{"version":2,"path":{}}})", json::quote(path)));
  CHECK(json::stringify(entries[1].data) == std::format(R"({{"version":3,"path":{}}})", json::quote(path)));
  // A negative user_version counts from the end like MIGRATIONS.slice(-1): only v3 runs, and it sets version 0.
  REQUIRE(d->exec("pragma user_version = -1"));
  REQUIRE(db::open_archive(path, log));
  CHECK(json::stringify(log.drain().at(0).data) == std::format(R"({{"version":0,"path":{}}})", json::quote(path)));
  // Then v1 fails (its tables exist) and its transaction rolls back.
  const auto again = db::open_archive(path, log);
  REQUIRE_FALSE(again);
  CHECK(again.error().message.starts_with("SQLiteError: table machines already exists"));
  CHECK(rows(*d, "select * from pragma_user_version") == "num:0");
}

TEST_CASE("reads an archive written by the TS RecordWriter") {
  TempDir tmp;
  const std::string path = tmp.path + "/ts.db";
  const auto file = zstd::decompress(text::base64_decode(kTsArchive), size_t{1} << 20);
  REQUIRE(file);
  REQUIRE(fsx::write_file(path, *file));
  Log log(Log::Level::debug);
  log.enable_queue(16);
  auto d = db::open_archive(path, log);
  REQUIRE(d);
  CHECK(log.drain().empty());  // already at version 3
  const auto read = [&](int64_t f) {
    auto recs = store::read_records(*d, f);
    REQUIRE(recs);
    return std::move(*recs);
  };
  CHECK(listing(read(1)) == R"(1:0={"n":0} 2:8={"n":1} 5:8={"n":1,"v":2} 3:16={"n":2} 4:24={"n":3} )");
  CHECK(listing(read(2)) == "9:empty= 10:bin=\xFF\xFE\0A"s + R"( 7:part:p1|x={"t":"part","r":{"id":"p1"}} )" +
                                R"(6:session:abc={"t":"session","r":{"id":"abc"}} 8:session:abc={"t":"session","r":{"id":"abc","title":"t2"}} )");
  CHECK(listing(read(3)) == "12:\xC3\xA9=x 11:file={\"\xC3\xA9\":\"\xC3\xBC\"} ");
  CHECK(read(3).at(1).seq == 9007199254740991);
  CHECK(read(3).at(0).seq == -5);
  const auto ids = [](const std::vector<store::StoredRecord>& recs) {
    std::string out;
    for (const auto& r : recs) out += std::to_string(r.id) + " ";
    return out;
  };
  CHECK(ids(store::latest_by_key(read(1))) == "1 5 3 4 ");
  CHECK(ids(store::latest_by_key(read(2))) == "9 10 7 8 ");
  CHECK(ids(store::latest_by_key(read(3))) == "12 11 ");
  CHECK(rows(*d, "select record_id, rule, tag from redactions") ==
        "num:7 str:aws str:[REDACTED:aws:1a2b] | num:7 str:jwt str:[REDACTED:jwt:3c4d]");
  CHECK(rows(*d, "select id, raw_size, n from chunks") == "num:1 num:21 num:3 | num:2 num:20 num:2 | num:3 num:109 num:5 | num:4 num:12 num:2");
  // The C++ zstd writes the very bytes Bun wrote.
  auto chunks = d->prepare("select data from chunks");
  REQUIRE(chunks);
  for (int n = 0; n < 4; ++n) {
    REQUIRE(chunks->step().value_or(false));
    const std::string data = chunks->col_blob(0);
    const auto raw = zstd::decompress(data, 1000);
    REQUIRE(raw);
    CHECK(zstd::compress(*raw, store::kZstdLevel) == data);
  }
  // The C++ writer dedupes against records the TS writer stored.
  auto w = store::RecordWriter::create(*d, 1, log);
  REQUIRE(w);
  REQUIRE(w->add({"24", 24, R"({"n":3})", {}}));
  REQUIRE(w->add({"32", 32, R"({"n":4})", {}}));
  REQUIRE(w->flush());
  CHECK(w->added() == 1);
  CHECK(w->skipped() == 1);
  CHECK(listing(read(1)).ends_with(R"( 13:32={"n":4} )"));
}

TEST_CASE("a fresh C++ archive has the TS archive's schema") {
  TempDir tmp;
  const auto file = zstd::decompress(text::base64_decode(kTsArchive), size_t{1} << 20);
  REQUIRE(file);
  REQUIRE(fsx::write_file(tmp.path + "/ts.db", *file));
  Log log(Log::Level::warn);
  auto ts = db::open_archive(tmp.path + "/ts.db", log);
  auto cpp = db::open_archive(tmp.path + "/cpp.db", log);
  REQUIRE(ts);
  REQUIRE(cpp);
  const std::string_view sql = "select type, name, tbl_name, sql from sqlite_master order by name";
  const std::string schema = rows(*ts, sql);
  CHECK(schema.size() > 3000);
  CHECK(rows(*cpp, sql) == schema);
}

TEST_CASE("RecordWriter dedupes, packs and indexes records like store.ts") {
  Log log(Log::Level::debug);
  log.enable_queue(64);
  auto d = memory_archive(log);
  static_cast<void>(log.drain());  // the v1-v3 lines of the fresh archive
  const auto before = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  {
    auto w = store::RecordWriter::create(d, 1, log);
    REQUIRE(w);
    REQUIRE(w->flush());  // nothing queued: no chunk
    REQUIRE(w->add({"a", 2, "xx", {{"aws", "[REDACTED:aws:1]"}, {"jwt", "[REDACTED:jwt:2]"}}}));
    REQUIRE(w->add({"a", 2, "xx", {}}));  // same key and bytes in this writer: skipped
    REQUIRE(w->add({"b", 1, "", {}}));
    REQUIRE(w->flush());
    CHECK(w->added() == 2);
    CHECK(w->skipped() == 1);
  }
  auto w = store::RecordWriter::create(d, 1, log);
  REQUIRE(w);
  REQUIRE(w->add({"a", 2, "xx", {}}));  // stored by the first writer: skipped
  REQUIRE(w->add({"a", 3, "yyy", {}}));  // same key, new bytes: a new version
  REQUIRE(w->add({"c", 0, "xx", {}}));   // same bytes, other key
  auto other = store::RecordWriter::create(d, 2, log);
  REQUIRE(other);
  REQUIRE(other->add({"a", 2, "xx", {}}));  // other file: stored
  REQUIRE(w->flush());
  REQUIRE(other->flush());
  CHECK(w->added() == 2);
  CHECK(w->skipped() == 1);
  const auto after = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  CHECK(rows(d, "select id, source_file_id, key, seq, chunk_id, off, len, redaction_version from records") ==
        "num:1 num:1 str:a num:2 num:1 num:0 num:2 num:3 | num:2 num:1 str:b num:1 num:1 num:2 num:0 num:3 | "
        "num:3 num:1 str:a num:3 num:2 num:0 num:3 num:3 | num:4 num:1 str:c num:0 num:2 num:3 num:2 num:3 | "
        "num:5 num:2 str:a num:2 num:3 num:0 num:2 num:3");
  auto sha = d.prepare("select sha256 from records where id = 3");
  REQUIRE(sha);
  REQUIRE(sha->step().value_or(false));
  CHECK(sha->col_blob(0) == crypto::sha256("yyy"));
  auto times = row(d, "select min(observed_at), max(observed_at) from records");
  CHECK(times.col_int(0) >= before);
  CHECK(times.col_int(1) <= after);
  CHECK(rows(d, "select rowid, record_id, rule, tag from redactions") == "num:1 num:1 str:aws str:[REDACTED:aws:1] | num:2 num:1 str:jwt str:[REDACTED:jwt:2]");
  CHECK(rows(d, "select id, raw_size, n, hex(data) from chunks where id = 1") == "num:1 num:2 num:2 str:28B52FFD20021100007878");
  const auto entries = log.drain();
  REQUIRE(entries.size() == 3);
  CHECK(entries[0].level == Log::Level::debug);
  CHECK(entries[0].scope == "store");
  CHECK(entries[0].msg == "chunk written");
  CHECK(json::stringify(entries[0].data) == R"({"chunkId":1,"records":2,"raw":2,"stored":11})");
  CHECK(json::stringify(entries[1].data) == R"({"chunkId":2,"records":2,"raw":5,"stored":14})");
}

TEST_CASE("RecordWriter writes a chunk every 4 MiB") {
  Log log(Log::Level::warn);
  auto d = memory_archive(log);
  auto w = store::RecordWriter::create(d, 1, log);
  REQUIRE(w);
  for (int i = 0; i < 9; ++i) {
    std::string bytes(size_t{1} << 20, static_cast<char>('a' + i));  // 1 MiB each: the 4th reaches the target
    REQUIRE(w->add({std::to_string(i), i, std::move(bytes), {}}));
  }
  CHECK(rows(d, "select id, raw_size, n from chunks") == "num:1 num:4194304 num:4 | num:2 num:4194304 num:4");
  CHECK(w->added() == 8);
  REQUIRE(w->flush());
  CHECK(w->added() == 9);
  CHECK(rows(d, "select n from chunks where id = 3") == "num:1");
  CHECK(rows(d, "select chunk_id, off from records where key in ('3', '4')") == "num:1 num:3145728 | num:2 num:0");
}

TEST_CASE("read_records orders by seq then id across many chunks") {
  Log log(Log::Level::warn);
  auto d = memory_archive(log);
  auto w = store::RecordWriter::create(d, 1, log);
  REQUIRE(w);
  // 12 chunks of 3 records; seqs interleave the chunks, so reading jumps between them (more than the 8 cached).
  for (int c = 0; c < 12; ++c) {
    for (int k = 0; k < 3; ++k) REQUIRE(w->add({std::format("k{}", (c * 3 + k) % 7), k * 12 + c, std::format("c{}r{}", c, k), {}}));
    REQUIRE(w->flush());
  }
  REQUIRE(w->add({"late", 0, "first by seq, last by id", {}}));
  REQUIRE(w->flush());
  const auto recs = store::read_records(d, 1);
  REQUIRE(recs);
  REQUIRE(recs->size() == 37);
  CHECK(recs->at(0).bytes == "c0r0");
  CHECK(recs->at(1).bytes == "first by seq, last by id");
  CHECK(recs->at(2).bytes == "c1r0");
  CHECK(recs->at(13).bytes == "c0r1");
  CHECK(recs->back().bytes == "c11r2");
  const bool sorted = std::ranges::is_sorted(*recs, {}, [](const store::StoredRecord& r) { return std::pair(r.seq, r.id); });
  CHECK(sorted);
  // latestByKey (golden from the TS oracle): the last record of each key in read order wins, then seq, then id.
  std::string latest;
  for (const auto& r : store::latest_by_key(*recs)) latest += r.key + ":" + r.bytes + " ";
  CHECK(latest == "late:first by seq, last by id k3:c5r2 k6:c6r2 k2:c7r2 k5:c8r2 k1:c9r2 k4:c10r2 k0:c11r2 ");
}

TEST_CASE("latest_by_key copies Map and sort semantics") {
  std::vector<store::StoredRecord> recs = {{3, "a", 2, "a1"}, {1, "b", 1, "b1"}, {2, "a", 0, "a2"}, {4, "c", 1, "c1"}, {9, "b", 1, "b2"}};
  std::string out;
  for (const auto& r : store::latest_by_key(recs)) out += r.bytes + " ";
  CHECK(out == "a2 c1 b2 ");
  CHECK(store::latest_by_key({}).empty());
}

TEST_CASE("read_records reports a corrupt archive") {
  Log log(Log::Level::warn);
  auto d = memory_archive(log);
  auto w = store::RecordWriter::create(d, 1, log);
  REQUIRE(w);
  REQUIRE(w->add({"a", 1, "abc", {}}));
  REQUIRE(w->flush());
  REQUIRE(d.exec("update records set len = 4"));
  auto r = store::read_records(d, 1);
  REQUIRE_FALSE(r);
  CHECK(r.error().message == "store: record 1 (off 0, len 4) is outside its 3-byte chunk");
  REQUIRE(d.exec("pragma foreign_keys = off; update records set len = 3, chunk_id = 99"));
  r = store::read_records(d, 1);
  REQUIRE_FALSE(r);
  CHECK(r.error().message == "store: chunk 99 is missing");
  REQUIRE(d.exec("update records set chunk_id = 1; update chunks set data = x'00112233'"));
  r = store::read_records(d, 1);
  REQUIRE_FALSE(r);
  CHECK(r.error().message.starts_with("store: chunk 1: zstd: decompress failed"));
  CHECK(store::read_records(d, 2).value_or(std::vector<store::StoredRecord>{{}}).empty());
}

TEST_CASE("zstd matches Bun.zstdCompressSync and Bun.zstdDecompressSync") {
  const auto hex = [](std::string_view data, int level) { return text::hex_encode(zstd::compress(data, level).value_or("ERR")); };
  CHECK(hex("", 9) == "28b52ffd2000010000");
  CHECK(hex("a", 9) == "28b52ffd200109000061");
  CHECK(hex("hello hello hello hello", 3) == "28b52ffd20176500003068656c6c6f200100994b11");
  CHECK(hex(R"({"n":0}{"n":1}{"n":2})", 9) == "28b52ffd2015950000507b226e223a307d31327d02006084ae6204");
  std::string big(size_t{1} << 20, '\0');
  for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>((i * 7 + (i >> 9)) & 0xff);
  const auto packed = zstd::compress(big, 9);
  REQUIRE(packed);
  CHECK(packed->size() == 927);
  CHECK(text::hex_encode(crypto::sha256(*packed)) == "1f8723fd33d7678763869ef4ab7628b9dc286bfaf6e643d3e3bfc7715cfb6180");
  CHECK((zstd::decompress(*packed, big.size()) == big));
  const auto bad = zstd::decompress(*packed, big.size() - 1);
  REQUIRE_FALSE(bad);
  CHECK(bad.error().message == "zstd: decompressed data is over 1048575 bytes");
}

TEST_CASE("zstd decompress handles streamed, joined and broken frames like Bun") {
  const auto un = [](std::string_view hex, size_t max = 1000) {
    const auto r = zstd::decompress(text::hex_decode(hex), max);
    return r ? *r : "ERR";
  };
  const std::string abc = "28b52ffd2003190000616263";
  CHECK(un("") == "");
  CHECK(un("28b52ffd2000010000") == "");
  CHECK(un(abc) == "abc");
  CHECK(un("28b52ffd0458190000616263990977ad") == "abc");  // `zstd` on a pipe: no content size, a checksum
  CHECK(un("28b52ffd0458190000616263990977ae") == "ERR");  // bad checksum
  CHECK(un(abc + abc) == "abcabc");
  CHECK(un(abc + "28b52ffd0458190000616263990977ad") == "abcabc");
  CHECK(un("502a4d1804000000deadbeef" + abc) == "abc");  // skippable frames are skipped
  CHECK(un(abc + "502a4d180400000000000000") == "abc");
  CHECK(un(abc.substr(0, abc.size() - 2)) == "ERR");  // truncated
  CHECK(un(abc + "00") == "ERR");                     // trailing junk
  CHECK(un("28b52ffd") == "ERR");
  CHECK(un("00112233") == "ERR");
  CHECK(un(abc, 3) == "abc");
  CHECK(un(abc, 2) == "ERR");
  CHECK(un(abc + abc, 5) == "ERR");
  // A large streamed frame grows the output step by step, up to the cap.
  std::string big(3'000'000, '\0');
  for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>("abcdefgh"[(i * i) % 8]);
  const std::string frame = stream_frame(big);
  CHECK((zstd::decompress(frame, big.size()) == big));
  CHECK((zstd::decompress(frame + frame, 2 * big.size()) == big + big));
  CHECK_FALSE(zstd::decompress(frame, big.size() - 1));
}

TEST_CASE("zstd decompress trusts a frame's content size only as far as the data goes") {
  // A frame header alone (single segment, 8-byte content size) that claims 2^60 bytes. A buffer of that size would
  // throw std::bad_alloc; the error must come from zstd instead, before any big buffer exists.
  const std::string claim = text::hex_decode("28b52ffde00000000000000010");
  const auto r = zstd::decompress(claim, std::numeric_limits<size_t>::max());
  REQUIRE_FALSE(r);
  CHECK(r.error().message == "zstd: decompress failed: Frame requires too much memory for decoding");
  // A true content size far above 64 times the input: the output starts small and doubles until the data fits.
  const std::string zeros(size_t{16} << 20, '\0');
  const auto packed = zstd::compress(zeros, 3);
  REQUIRE(packed);
  CHECK(packed->size() * 64 < zeros.size());
  CHECK((zstd::decompress(*packed, zeros.size()) == zeros));
  CHECK_FALSE(zstd::decompress(*packed, zeros.size() - 1));
}
