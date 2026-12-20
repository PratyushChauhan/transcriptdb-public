// Golden values come from Bun 1.4.4 running capture.ts, store.ts and collect.ts of the last TS commit with kKeyHex as
// the redaction key (scratch golden.ts); see "Capture" in docs/cpp-port.md.
#include <doctest/doctest.h>
#include <httplib.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "core/capture.hpp"
#include "core/db.hpp"
#include "core/fsx.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "core/proc.hpp"
#include "core/redact.hpp"
#include "core/store.hpp"
#include "core/text.hpp"
#include "uploader.hpp"

using namespace tdb;
using namespace std::chrono_literals;
using Record = std::tuple<std::string, int64_t, std::string>;  // key, seq, bytes

namespace {

constexpr std::string_view kKeyHex = "132783c1eef81ea7fce2a1eabcaa1222138cad687e5dab610b93ce5644a0e102";
const std::string kGhp = "ghp_" + std::string("a1B2a1B2a1B2a1B2a1B2a1B2a1B2a1B2a1B2");
// Fake password and apiKey built from parts: secret scanners flag a whole fake secret in a test literal.
const std::string kFake16 = std::string("Zx9QpL2m") + "N8vR4tY7";
const std::string kFake20 = kFake16 + "wK3s";

/** A temp folder, removed at the end of the test. */
struct TempDir {
  std::string path;
  TempDir() {
    auto d = fsx::make_temp_dir("tdb-capture-test-");
    REQUIRE(d);
    path = *d;
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::permissions(path + "/ro", std::filesystem::perms::owner_all, ec);  // a failed test may leave it read-only
    CHECK(fsx::remove_all(path));
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
};

/** Writes the key file and makes the redactor. */
Redactor make_redactor(Log& log, const std::string& dir) {
  REQUIRE(fsx::write_file(dir + "/key", kKeyHex));
  auto r = Redactor::create(log, dir + "/key");
  REQUIRE(r);
  return std::move(*r);
}

/** Opens an in-memory archive with one machine. */
db::Db make_archive(Log& log) {
  auto d = db::open_archive(":memory:", log);
  REQUIRE(d);
  REQUIRE(d->exec("insert into machines (hostname, os) values ('t', 'linux')"));
  return std::move(*d);
}

/** A temp folder with a redactor, an in-memory archive and a debug logger whose lines go to a file. */
struct Env {
  TempDir dir;
  Log log{Log::Level::debug};
  bool log_ready = init_log(log, dir.path);
  Redactor red = make_redactor(log, dir.path);
  db::Db db = make_archive(log);

  /** Sends log lines to a file (keeps test output clean) and queues them for checks. */
  static bool init_log(Log& log, const std::string& dir) {
    REQUIRE(log.to_file(dir + "/log"));
    log.enable_queue(100000);
    return true;
  }
  /** Returns: a path in the temp folder. */
  [[nodiscard]] std::string at(std::string_view name) const { return dir.path + "/" + std::string(name); }
  /** Adds a source_files row and returns its id. */
  int64_t file(const std::string& path, std::string_view kind) {
    auto st = db.prepare("insert into source_files (machine_id, adapter, kind, path) values (1, 'x', ?, ?)");
    REQUIRE(st);
    REQUIRE(st->bind_all(kind, path));
    REQUIRE(st->run());
    return db.last_insert_rowid();
  }
  /** Captures one source into a RecordWriter (like the TS test's run()) and returns [cursor, added]. */
  std::pair<json::Value, int64_t> run(int64_t id, const capture::Source& src, const json::Value& cursor) {
    auto w = store::RecordWriter::create(db, id, log);
    REQUIRE(w);
    auto next = capture::capture(src, cursor, *w, red, log);
    REQUIRE_MESSAGE(next, (next ? "" : next.error().message));
    REQUIRE(w->flush());
    return {*next, w->added()};
  }
  /** Returns: the stored records of a source file in read_records order. */
  std::vector<Record> records(int64_t id) {
    auto rs = store::read_records(db, id);
    REQUIRE(rs);
    std::vector<Record> out;
    for (auto& r : *rs) out.emplace_back(r.key, r.seq, r.bytes);
    return out;
  }
  /** Returns: the latest stored version of each key, as bytes. */
  std::vector<std::string> latest(int64_t id) {
    auto rs = store::read_records(db, id);
    REQUIRE(rs);
    std::vector<std::string> out;
    for (auto& r : store::latest_by_key(std::move(*rs))) out.push_back(r.bytes);
    return out;
  }
  /** Returns: the stored hits of a source file as "key rule tag". */
  std::vector<std::string> hits(int64_t id) {
    auto st = db.prepare(
        "select r.key, x.rule, x.tag from redactions x join records r on r.id = x.record_id where r.source_file_id = ? "
        "order by x.rowid");
    REQUIRE(st);
    REQUIRE(st->bind_all(id));
    std::vector<std::string> out;
    for (auto more = st->step(); more && *more; more = st->step()) {
      out.push_back(std::format("{} {} {}", st->col_text(0), st->col_text(1), st->col_text(2)));
    }
    return out;
  }
  /** Returns: the queued log lines as "level [scope] msg data". */
  std::vector<std::string> logs() {
    std::vector<std::string> out;
    for (const auto& e : log.drain()) {
      out.push_back(std::format("{} [{}] {} {}", Log::name(e.level), e.scope, e.msg, json::stringify(e.data).value_or("")));
    }
    return out;
  }
};

/** Opens (creating) a source database and runs SQL on it. */
void sql(const std::string& path, const std::string& statements) {
  auto d = db::Db::open(path);
  REQUIRE(d);
  const auto ok = d->exec(statements);
  REQUIRE_MESSAGE(ok, (ok ? "" : ok.error().message));
}

/** Returns: the cursor with mtime set to 0, so the next sqlite capture reads again (TS `{...c, mtime: 0}`). */
json::Value stale(json::Value c) {
  if (json::Object* o = c.mutable_obj()) json::set(*o, "mtime", 0);
  return c;
}

/** Returns: whether `logs` has a line that starts with `prefix`. */
bool has_log(const std::vector<std::string>& logs, std::string_view prefix) {
  return std::ranges::any_of(logs, [&](const std::string& l) { return l.starts_with(prefix); });
}

}  // namespace

TEST_CASE("jsonl capture is incremental, waits for complete lines, and dedupes re-reads") {
  Env env;
  const capture::Source src{.kind = capture::Kind::jsonl, .path = env.at("s.jsonl"), .tables = {}, .ignore = {}};
  REQUIRE(fsx::write_file(src.path, "{\"a\":1}\n{\"a\":2}\n{\"a\":"));
  const int64_t id = env.file(src.path, "jsonl");
  auto [c, added] = env.run(id, src, nullptr);
  CHECK(added == 2);
  REQUIRE(fsx::append_file(src.path, "3}\n{\"a\":4}\n"));
  std::tie(c, added) = env.run(id, src, c);
  CHECK(added == 2);
  CHECK(env.run(id, src, nullptr).second == 0);  // full re-read from scratch
  const std::vector<Record> want{{"0", 0, R"({"a":1})"}, {"8", 8, R"({"a":2})"}, {"16", 16, R"({"a":3})"}, {"24", 24, R"({"a":4})"}};
  CHECK(env.records(id) == want);
}

TEST_CASE("sqlite capture keeps every version of an updated row; latest_by_key picks the newest") {
  Env env;
  const capture::Source src{.kind = capture::Kind::sqlite, .path = env.at("src.db"), .tables = {}, .ignore = {}};
  sql(src.path, "create table kv (k text primary key, v blob); insert into kv values ('a', 'one'), ('b', x'0a0201ff')");
  const int64_t id = env.file(src.path, "sqlite");
  auto [c, added] = env.run(id, src, nullptr);
  CHECK(added == 2);
  sql(src.path, "update kv set v = 'two' where k = 'a'");
  std::tie(c, added) = env.run(id, src, stale(c));
  CHECK(added == 1);
  // An in-place UPDATE keeps the rowid, so 'a' still sorts first.
  const std::vector<std::string> want{R"({"t":"kv","r":{"k":"a","v":"two"}})", R"({"t":"kv","r":{"k":"b","v":{"$b64":"CgIB/w=="}}})"};
  CHECK(env.latest(id) == want);
}

#ifndef _WIN32  // folder permissions: Windows has no mode bits
TEST_CASE("a WAL sqlite file in a read-only folder is read from a temp copy") {
  Env env;
  const std::string p = env.at("wal.db");
  const std::string ro = env.at("ro");
  REQUIRE(fsx::mkdirs(ro));
  {
    auto d = db::Db::open(p);
    REQUIRE(d);
    REQUIRE(d->exec("pragma journal_mode = wal; pragma wal_autocheckpoint = 0; create table kv (k text primary key, v text); "
                    "insert into kv values ('a', 'in-wal')"));
    // Copy the db and its -wal (no -shm) into a folder SQLite cannot write to, like some Cursor chat folders on macOS.
    REQUIRE(fsx::copy_file(p, ro + "/store.db"));
    REQUIRE(fsx::copy_file(p + "-wal", ro + "/store.db-wal"));
  }
  std::error_code ec;
  std::filesystem::permissions(ro, std::filesystem::perms(0555), ec);
  REQUIRE(!ec);
  const std::string tmp = env.at("tmp");  // the temp copy goes here and must be gone afterwards
  REQUIRE(fsx::mkdirs(tmp));
  const char* old_tmpdir = std::getenv("TMPDIR");
  const std::string saved = old_tmpdir == nullptr ? "" : old_tmpdir;
  REQUIRE(::setenv("TMPDIR", tmp.c_str(), 1) == 0);
  const capture::Source src{.kind = capture::Kind::sqlite, .path = ro + "/store.db", .tables = {}, .ignore = {}};
  const auto [c, added] = env.run(env.file(src.path, "sqlite"), src, nullptr);
  CHECK((old_tmpdir == nullptr ? ::unsetenv("TMPDIR") : ::setenv("TMPDIR", saved.c_str(), 1)) == 0);
  std::filesystem::permissions(ro, std::filesystem::perms::owner_all, ec);
  CHECK(added == 1);
  CHECK(has_log(env.logs(), "warn [capture] cannot open sqlite in place; reading a temp copy {\"path\":" + json::quote(src.path) + ",\"error\":\"SQLiteError: "));
  CHECK(std::filesystem::is_empty(tmp, ec));
}
#endif

TEST_CASE("a sqlite source under a path of more than 300 characters is captured (Windows: the \\\\?\\ form)") {
  Env env;
  const std::string dir = env.at(std::string(100, 'a') + "/" + std::string(100, 'b') + "/" + std::string(100, 'c'));
  REQUIRE(fsx::mkdirs(dir));
  const capture::Source src{.kind = capture::Kind::sqlite, .path = dir + "/store.db", .tables = {}, .ignore = {}};
  sql(src.path, "pragma journal_mode = wal; create table kv (k text primary key, v text); insert into kv values ('a', 'one')");
  CHECK(env.run(env.file(src.path, "sqlite"), src, nullptr).second == 1);
}

TEST_CASE("ignored sqlite columns never make a new version on their own") {
  Env env;
  const capture::Source src{.kind = capture::Kind::sqlite, .path = env.at("oc.db"), .tables = std::vector<std::string>{"project"},
                            .ignore = {{"project", {"time_active"}}}};
  sql(src.path, "create table project (id text primary key, worktree text, time_active integer); insert into project values ('p1', '/w', 1)");
  const int64_t id = env.file(src.path, "sqlite");
  auto [c, added] = env.run(id, src, nullptr);
  CHECK(added == 1);
  sql(src.path, "update project set time_active = 2");  // the opencode server bumps this on every client connect
  std::tie(c, added) = env.run(id, src, stale(c));
  CHECK(added == 0);
  sql(src.path, "update project set worktree = '/w2'");
  std::tie(c, added) = env.run(id, src, stale(c));
  CHECK(added == 1);
  const std::vector<Record> want{{"project:p1", 1, R"({"t":"project","r":{"id":"p1","worktree":"/w"}})"},
                                 {"project:p1", 1, R"({"t":"project","r":{"id":"p1","worktree":"/w2"}})"}};
  CHECK(env.records(id) == want);
}

TEST_CASE("golden: sqlite values, keys, hits and cursor match Bun") {
  Env env;
  const capture::Source src{.kind = capture::Kind::sqlite, .path = env.at("g.db"), .tables = {}, .ignore = {}};
  sql(src.path, R"(create table v (id integer primary key, a, b);
insert into v values (1, 9007199254740993, -0.0);
insert into v values (2, 1e999, 0.1);
insert into v values (3, cast(x'41ff42' as text), x'');
insert into v values (4, '{"apiKey":")" + kFake20 + R"("}', x'7b2261223a226768705f613142326131423261314232613142326131423261314232613142326131423261314232227d');
insert into v values (5, ')" + text::hex_encode(R"({"password":")" + kFake16 + R"("})") + R"(', x'00ff206768705f6131423261314232613142326131423261314232613142326131423261314232613142322001');
insert into v values (6, '[1,2]', '7B22616263646566');
insert into v values (7, '7b22616263646566', '7b2261');
insert into v values (8, '7b2261626364656', zeroblob(2));
insert into v values (9, 'Bearer abcdefghij1234567890xyz', x'7bff7d');
create table m ("b" text, "a" integer, "1" text, "0" blob, primary key (a, b));
insert into m values (NULL, 2, 'one', x'01ff'), ('x', NULL, NULL, NULL);
create table bk (id blob primary key, v);
insert into bk values (x'0102ff', 1), (x'', 2), (x'05', 3);
create table w (k text primary key, v) without rowid;
insert into w values ('b', 1), ('a', 2);
create table r ("rowid" text, v);
insert into r values ('12', 'x'), ('1e2', 'y');
create table "7" (z);
insert into "7" values ('seven');
create table u ("__rowid" text, w);
insert into u values ('5', 'q');)");
  const int64_t id = env.file(src.path, "sqlite");
  const auto [c, added] = env.run(id, src, nullptr);
  CHECK(added == 20);
  const std::vector<Record> want{
      {"w:a", 0, R"({"t":"w","r":{"k":"a","v":2}})"},
      {"w:b", 0, R"({"t":"w","r":{"k":"b","v":1}})"},
      {"v:1", 1, R"({"t":"v","r":{"id":1,"a":9007199254740992,"b":0}})"},
      {"m:2|null", 1, R"({"t":"m","r":{"0":{"$b64":"Af8="},"1":"one","b":null,"a":2}})"},
      {"bk:1,2,255", 1, R"({"t":"bk","r":{"id":{"$b64":"AQL/"},"v":1}})"},
      {"7:1", 1, R"({"t":"7","r":{"z":"seven"}})"},
      {"v:2", 2, R"({"t":"v","r":{"id":2,"a":null,"b":0.1}})"},
      {"m:null|x", 2, R"({"t":"m","r":{"0":null,"1":null,"b":"x","a":null}})"},
      {"bk:", 2, R"({"t":"bk","r":{"id":{"$b64":""},"v":2}})"},
      {"v:3", 3, "{\"t\":\"v\",\"r\":{\"id\":3,\"a\":\"A\xEF\xBF\xBD" "B\",\"b\":{\"$b64\":\"\"}}}"},
      {"bk:5", 3, R"({"t":"bk","r":{"id":{"$b64":"BQ=="},"v":3}})"},
      {"v:4", 4, R"({"t":"v","r":{"id":4,"a":"{\"apiKey\":\"<REDACTED:json_secret_field:f2914756>\"}","b":{"$utf8":"{\"a\":\"<REDACTED:github_token:2f36c754>\"}"}}})"},
      {"v:5", 5, R"({"t":"v","r":{"id":5,"a":{"$hexjson":"{\"password\":\"<REDACTED:json_secret_field:c26303fd>\"}"},"b":{"$b64":"AP8gPFJFREFDVEVEOmdpdGh1Yl90b2tlbjoyZjM2Yzc1NCoqKioqKioqPiAB"}}})"},
      {"u:5", 5, R"({"t":"u","r":{"w":"q"}})"},
      {"v:6", 6, R"({"t":"v","r":{"id":6,"a":"[1,2]","b":"7B22616263646566"}})"},
      {"v:7", 7, R"({"t":"v","r":{"id":7,"a":{"$hexjson":"{\"abcdef"},"b":"7b2261"}})"},
      {"v:8", 8, R"({"t":"v","r":{"id":8,"a":{"$hexjson":"{\"abcde"},"b":{"$b64":"AAA="}}})"},
      {"v:9", 9, R"({"t":"v","r":{"id":9,"a":"Bearer <REDACTED:bearer_token:21653bb2>","b":{"$b64":"e/99"}}})"},
      {"r:12", 12, R"({"t":"r","r":{"rowid":"12","v":"x"}})"},
      {"r:100", 100, R"({"t":"r","r":{"rowid":"1e2","v":"y"}})"},
  };
  CHECK(env.records(id) == want);
  const std::vector<std::string> hits{
      "v:4 json_secret_field <REDACTED:json_secret_field:f2914756>", "v:4 github_token <REDACTED:github_token:2f36c754>",
      "v:5 json_secret_field <REDACTED:json_secret_field:c26303fd>", "v:5 github_token <REDACTED:github_token:2f36c754********>",
      "v:9 bearer_token <REDACTED:bearer_token:21653bb2>"};
  CHECK(env.hits(id) == hits);
  CHECK(json::stringify(c["tables"]) == R"({"7":1,"v":9,"m":2,"bk":3,"r":100,"u":5})");
  const auto st = fsx::stat(src.path);
  REQUIRE(st);
  CHECK(c["mtime"].num() == st->mtime_ms);
  const auto logs = env.logs();
  CHECK(has_log(logs, R"(debug [capture] sqlite table {"path":)" + json::quote(src.path) + R"(,"table":"v","rows":9,"from":-1})"));
  // Unchanged file: the cursor comes back as it is and nothing is read.
  const auto again = env.run(id, src, c);
  CHECK(json::stringify(again.first) == json::stringify(c));
  CHECK(!has_log(env.logs(), "debug [capture] sqlite table"));
}

TEST_CASE("golden: jsonl offsets, CRLF, invalid UTF-8, the JSON fallback and restarts match Bun") {
  Env env;
  const capture::Source src{.kind = capture::Kind::jsonl, .path = env.at("g.jsonl"), .tables = {}, .ignore = {}};
  const std::string content = "{\"a\":1}\n\n{\"t\":\"sk-ant-api03-A1b2A1b2A1b2A1b2A1b2A1b2A1b2A1b2A1b2A1b2A1b2A1b2A1b2\"}\r\n\xFF " + kGhp +
                              "\n{\"x\":\"\\npm_Ab12Ab12Ab12Ab12Ab12Ab12Ab12Ab12Ab12\"}\n"
                              "\xF0\x9F\x98\x80 not json Bearer abcdefghij1234567890xyz\n{\"p\":";
  REQUIRE(fsx::write_file(src.path, content));
  const int64_t id = env.file(src.path, "jsonl");
  auto [c, added] = env.run(id, src, nullptr);
  const std::vector<Record> want{
      {"0", 0, R"({"a":1})"},
      {"9", 9, "{\"t\":\"<REDACTED:anthropic_api_key:bb2aff72>\"}\r"},
      {"84", 84, "\xFF <REDACTED:github_token:2f36c754********>"},  // bytes mode keeps the invalid byte
      {"127", 127, R"({"x":"\npm_Ab12Ab12Ab12Ab12Ab12Ab12Ab12Ab12Ab12"})"},
      {"177", 177, "\xF0\x9F\x98\x80 not json Bearer <REDACTED:bearer_token:21653bb2>"},
  };
  CHECK(env.records(id) == want);
  const std::vector<std::string> hits{"9 anthropic_api_key <REDACTED:anthropic_api_key:bb2aff72>",
                                      "84 github_token <REDACTED:github_token:2f36c754********>",
                                      "177 bearer_token <REDACTED:bearer_token:21653bb2>"};
  CHECK(env.hits(id) == hits);
  const auto st = fsx::stat(src.path);
  REQUIRE(st);
  CHECK(json::stringify(c) == std::format(R"({{"ino":{},"off":222}})", text::js_number(st->ino)));
  CHECK(has_log(env.logs(), "debug [redact] raw-text redaction broke JSON; falling back to value walk"));
  // The partial last line is read once it is complete; nothing new returns the same cursor without reading.
  REQUIRE(fsx::append_file(src.path, "1}\n"));
  std::tie(c, added) = env.run(id, src, c);
  CHECK(added == 1);
  CHECK(c["off"].num() == 230);
  CHECK(json::stringify(env.run(id, src, c).first) == json::stringify(c));
  // A truncated file (off > size) and another inode restart at 0; re-read lines dedupe.
  REQUIRE(fsx::write_file(src.path, content.substr(0, 10)));
  std::tie(c, added) = env.run(id, src, c);
  CHECK(added == 0);
  CHECK(c["off"].num() == 9);
  json::Value other = json::object({{"ino", st->ino + 1}, {"off", 9}});
  CHECK(env.run(id, src, other).first["off"].num() == 9);
  CHECK(env.records(id).size() == 6);
}

TEST_CASE("golden: whole files (.json, text, binary) match Bun; unchanged files are not read") {
  Env env;
  const std::string secret = R"({"password": ")" + kFake16 + R"("})";
  REQUIRE(fsx::write_file(env.at("g.json"), secret));
  REQUIRE(fsx::write_file(env.at("g.txt"), secret + " " + kGhp));
  REQUIRE(fsx::write_file(env.at("g.bin"), std::string("\xFF\x00 ", 3) + kGhp + " \xFE"));
  const std::vector<std::pair<std::string, std::string>> want{
      {"g.json", R"({"password": "<REDACTED:json_secret_field:c26303fd>"})"},
      {"g.txt", R"({"password": "<REDACTED:json_secret_field:c26303fd>"} <REDACTED:github_token:2f36c754>)"},
      {"g.bin", std::string("\xFF\x00 <REDACTED:github_token:2f36c754********> \xFE", 45)},
  };
  for (const auto& [name, bytes] : want) {
    const capture::Source src{.kind = capture::Kind::file, .path = env.at(name), .tables = {}, .ignore = {}};
    const int64_t id = env.file(src.path, "file");
    const auto [c, added] = env.run(id, src, nullptr);
    const auto st = fsx::stat(src.path);
    REQUIRE(st);
    REQUIRE(env.records(id).size() == 1);
    CHECK(env.records(id)[0] == Record{"file", static_cast<int64_t>(st->mtime_ms), bytes});
    CHECK(json::stringify(c) == std::format(R"({{"mtime":{},"size":{}}})", text::js_number(st->mtime_ms), text::js_number(st->size)));
    CHECK(env.run(id, src, c).second == 0);
    // Another mtime with the same bytes: read again, and the record dedupes.
    const json::Value older = json::object({{"mtime", 1}, {"size", st->size}});
    auto w = store::RecordWriter::create(env.db, id, env.log);
    REQUIRE(w);
    REQUIRE(capture::capture(src, older, *w, env.red, env.log));
    REQUIRE(w->flush());
    CHECK(w->skipped() == 1);
  }
  CHECK(env.hits(1) == std::vector<std::string>{"file json_secret_field <REDACTED:json_secret_field:c26303fd>"});
  CHECK(env.hits(2) == std::vector<std::string>{"file github_token <REDACTED:github_token:2f36c754>",
                                                "file json_secret_field <REDACTED:json_secret_field:c26303fd>"});
}

TEST_CASE("large tables are read from the cursor on: time_updated >= last, else rowid > last") {
  Env env;
  const capture::Source src{.kind = capture::Kind::sqlite, .path = env.at("big.db"), .tables = {}, .ignore = {}};
  sql(src.path, R"(create table t1 (id integer primary key, time_updated, v);
create table t2 (v);
create table t3 (k text primary key, v) without rowid;
with recursive c(i) as (select 1 union all select i + 1 from c where i < 5001)
  insert into t1 (time_updated, v) select i, 'r' || i from c;
insert into t2 (v) select v from t1;
insert into t3 select v, id from t1;)");
  const int64_t id = env.file(src.path, "sqlite");
  const std::string head = R"(debug [capture] sqlite table {"path":)" + json::quote(src.path) + R"(,"table":")";
  auto [c, added] = env.run(id, src, nullptr);
  CHECK(added == 15003);
  CHECK(json::stringify(c["tables"]) == R"({"t1":5001,"t2":5001})");
  auto logs = env.logs();
  CHECK(has_log(logs, head + R"(t1","rows":5001,"from":-1})"));
  CHECK(has_log(logs, head + R"(t3","rows":5001,"from":-1})"));
  // Rows at the cursor's time are read again (>=); edits that keep the time, or an old rowid, are not seen.
  sql(src.path, R"(insert into t1 (time_updated, v) values (5001, 'same time'), (6000, 'new');
update t1 set v = 'changed' where id = 10;
insert into t2 (v) values ('new');
update t2 set v = 'changed' where rowid = 10;
insert into t3 values ('zzz', 1);)");
  std::tie(c, added) = env.run(id, src, stale(c));
  CHECK(added == 4);  // t1: 2 new rows (5001 again dedupes), t2: 1, t3: re-read whole, 1 new
  CHECK(json::stringify(c["tables"]) == R"({"t1":6000,"t2":5002})");
  logs = env.logs();
  CHECK(has_log(logs, head + R"(t1","rows":5003,"from":5001})"));
  CHECK(has_log(logs, head + R"(t2","rows":5002,"from":5001})"));
  CHECK(has_log(logs, head + R"(t3","rows":5002,"from":-1})"));
  // Number('abc') is NaN, so Math.max makes the table cursor NaN; JSON stores null, which reads as -1 (full read).
  sql(src.path, "update t1 set time_updated = 'abc' where id = 5003");
  std::tie(c, added) = env.run(id, src, stale(c));
  CHECK(added == 1);
  CHECK(json::stringify(c["tables"]) == R"({"t1":null,"t2":5002})");
  auto parsed = json::parse(json::stringify(stale(c)).value_or(""));
  REQUIRE(parsed);
  std::tie(c, added) = env.run(id, src, *parsed);
  CHECK(added == 1);  // the full read finds the edit of row 10, which kept its time
  CHECK(has_log(env.logs(), head + R"(t1","rows":5003,"from":-1})"));
}

TEST_CASE("missing and broken sources") {
  Env env;
  const capture::Source missing{.kind = capture::Kind::jsonl, .path = env.at("nope.jsonl"), .tables = {}, .ignore = {}};
  auto w = store::RecordWriter::create(env.db, env.file(missing.path, "jsonl"), env.log);
  REQUIRE(w);
  const auto r1 = capture::capture(missing, nullptr, *w, env.red, env.log);
  REQUIRE(!r1);
  CHECK(r1.error().message.starts_with("ENOENT: no such file or directory, stat '" + missing.path + "'"));  // Windows adds the win32 code
  // A missing database: TS opens an empty temp copy, so the cursor is {mtime: 0, tables: {}} (after a warning).
  const capture::Source nodb{.kind = capture::Kind::sqlite, .path = env.at("nodb.db"), .tables = {}, .ignore = {}};
  const auto r2 = capture::capture(nodb, nullptr, *w, env.red, env.log);
  REQUIRE(r2);
  CHECK(json::stringify(*r2) == R"({"mtime":0,"tables":{}})");
  CHECK(has_log(env.logs(), "warn [capture] cannot open sqlite in place; reading a temp copy"));
  REQUIRE(fsx::write_file(env.at("bad.db"), std::string(200, 'x')));
  const capture::Source bad{.kind = capture::Kind::sqlite, .path = env.at("bad.db"), .tables = {}, .ignore = {}};
  const auto r3 = capture::capture(bad, nullptr, *w, env.red, env.log);
  REQUIRE(!r3);
  CHECK(r3.error().message.contains("file is not a database"));
  CHECK(w->added() == 0);
}

TEST_CASE("reredact matches Bun") {
  Env env;
  const auto rr = [&](capture::Kind kind, std::string_view path, const std::string& bytes) {
    auto r = capture::reredact(kind, path, bytes, env.red);
    REQUIRE(r);
    std::string hits;
    for (const auto& h : r->hits) hits += h.rule + " " + h.tag + ";";
    return std::pair{r->bytes, hits};
  };
  const std::string tok_json = R"({"a":")" + kGhp + R"("})";
  const std::pair<std::string, std::string> ghp{R"({"a":"<REDACTED:github_token:2f36c754>"})", "github_token <REDACTED:github_token:2f36c754>;"};
  CHECK(rr(capture::Kind::jsonl, "/x.jsonl", tok_json) == ghp);
  CHECK(rr(capture::Kind::file, "/x.txt", tok_json) == ghp);
  const std::string fallback = R"({"a":"\npm_Ab12Ab12Ab12Ab12Ab12Ab12Ab12Ab12Ab12"})";
  CHECK(rr(capture::Kind::file, "/x.json", fallback) == std::pair<std::string, std::string>{fallback, ""});
  CHECK(rr(capture::Kind::sqlite, "/x.db", "\xFF " + kGhp) ==
        std::pair<std::string, std::string>{"\xFF <REDACTED:github_token:2f36c754********>", "github_token <REDACTED:github_token:2f36c754********>;"});
  const std::string b64 = text::base64_encode(" " + kGhp + "\xFF");
  const std::string row = R"({"t":"kv","r":{"k":"{\"apiKey\":\")" + kFake20 + R"(\"}","s":")" + kGhp + R"(","n":1.5,"z":null,"u":{"$utf8":"[\")" +
                          kGhp + R"(\"]"},"h":{"$hexjson":"{\"k\":\")" + kGhp + R"(\"}"},"b":{"$b64":")" + b64 + R"("},"o":{"other":")" + kGhp +
                          R"("},"q":{"$utf8":5}}})";
  const auto [bytes, hits] = rr(capture::Kind::sqlite, "/x.db", row);
  CHECK(bytes == R"({"t":"kv","r":{"k":"{\"apiKey\":\"<REDACTED:json_secret_field:f2914756>\"}","s":"<REDACTED:github_token:2f36c754>","n":1.5,"z":null,"u":{"$utf8":"[\"<REDACTED:github_token:2f36c754>\"]"},"h":{"$hexjson":"{\"k\":\"<REDACTED:github_token:2f36c754>\"}"},"b":{"$b64":"IDxSRURBQ1RFRDpnaXRodWJfdG9rZW46MmYzNmM3NTQqKioqKioqKj7/"},"o":{"other":")" + kGhp + R"("},"q":{"$utf8":5}}})");
  CHECK(hits == "json_secret_field <REDACTED:json_secret_field:f2914756>;github_token <REDACTED:github_token:2f36c754>;"
                "github_token <REDACTED:github_token:2f36c754>;github_token <REDACTED:github_token:2f36c754>;"
                "github_token <REDACTED:github_token:2f36c754********>;");
  // No hits: the stored bytes come back unchanged (1e21 is not re-serialized).
  const std::string plain = R"({"t":"kv","r":{"k":"plain","n":1e21}})";
  CHECK(rr(capture::Kind::sqlite, "/x.db", plain) == std::pair<std::string, std::string>{plain, ""});
  const std::string spaced = R"({ "k": "plain" })";
  CHECK(rr(capture::Kind::jsonl, "/x.jsonl", spaced) == std::pair<std::string, std::string>{spaced, ""});
  // Row shapes follow Object.entries(row.r): arrays are walked, numbers and "" have no entries, the rest throw.
  CHECK(rr(capture::Kind::sqlite, "/x.db", R"({"t":"x","r":[")" + kGhp + R"(",2]})") ==
        std::pair<std::string, std::string>{R"({"t":"x","r":["<REDACTED:github_token:2f36c754>",2]})",
                                            "github_token <REDACTED:github_token:2f36c754>;"});
  for (const std::string ok : {R"({"r":5})", R"({"r":""})", R"({"r":false})"}) {
    CHECK(rr(capture::Kind::sqlite, "/x.db", ok) == std::pair<std::string, std::string>{ok, ""});
  }
  for (const std::string bad : {"[1]", "null", R"({"t":"x"})", R"({"r":null})", R"({"r":"ab"})"}) {
    CHECK(!capture::reredact(capture::Kind::sqlite, "/x.db", bad, env.red));
  }
}

TEST_CASE("kind names") {
  for (const auto k : {capture::Kind::jsonl, capture::Kind::file, capture::Kind::sqlite}) {
    CHECK(capture::parse_kind(capture::kind_name(k)) == k);
  }
  CHECK(!capture::parse_kind("SQLITE"));
}

// ---- uploader ----

namespace {

/** One request the ingest server saw. */
struct Seen {
  std::string headers;  // authorization|content-type|x-tdb-encoding
  std::string body;     // decompressed
  size_t size = 0;      // compressed bytes
};

/** A local /v1/ingest: answers like the server (with an extra `path` key), 503 or non-JSON for chosen sources. */
class IngestServer {
 public:
  IngestServer() {
    srv_.Post("/v1/ingest", [this](const httplib::Request& req, httplib::Response& res) {
      const auto body = zstd::decompress(req.body, size_t{1} << 30);
      const auto batch = json::parse(body.value_or(""));
      const std::string path(batch ? (*batch)["source"]["path"].str() : "");
      {
        const std::lock_guard lock(mu_);
        seen_.push_back({std::format("{}|{}|{}", req.get_header_value("authorization"), req.get_header_value("content-type"),
                                     req.get_header_value("x-tdb-encoding")),
                         body.value_or("<bad zstd>"), req.body.size()});
      }
      if (path.ends_with("fail503.jsonl")) {
        res.status = 503;
        std::string text = "\xEF\xBB\xBFnope ";  // the BOM is dropped, and the message keeps 300 UTF-16 units
        for (int i = 0; i < 150; ++i) text += "\xF0\x9F\x98\x80\xC3\xA9";
        res.set_content(text + "tail", "text/plain");
      } else if (path.ends_with("failjson.jsonl")) {
        res.set_content("not json", "text/plain");
      } else {
        const size_t n = batch ? (*batch)["records"].arr().size() : 0;
        res.set_content(std::format(R"({{"added":{},"skipped":0,"sessions":0,"messages":0,"parts":0,"path":"overridden"}})", n),
                        "application/json");
      }
    });
    port_ = srv_.bind_to_any_port("127.0.0.1");
    thread_ = std::jthread([this] { static_cast<void>(srv_.listen_after_bind()); });  // ends when stop() is called
    srv_.wait_until_ready();
  }
  IngestServer(const IngestServer&) = delete;
  IngestServer& operator=(const IngestServer&) = delete;
  ~IngestServer() { srv_.stop(); }
  /** Returns: a collector config for this server (its path part is ignored, as with `new URL('/v1/ingest', base)`). */
  [[nodiscard]] CollectorConfig cfg() const { return {std::format("http://127.0.0.1:{}/ignored", port_), "tok"}; }
  /** Returns: the requests seen so far, and forgets them. */
  std::vector<Seen> take() {
    const std::lock_guard lock(mu_);
    return std::exchange(seen_, {});
  }

 private:
  httplib::Server srv_;
  int port_ = 0;
  std::jthread thread_;
  std::mutex mu_;
  std::vector<Seen> seen_;
};

/** Whether curl can run here (wine has no curl.exe). */
bool have_curl() {
  const auto r = proc::run({"curl", "--version"}, {}, 30s);
  return r && r->code == 0;
}

/** Captures `src` into an Uploader and finishes it, like collectOnce. Returns the error text, or "" with `sent`. */
std::string upload(Env& env, const CollectorConfig& cfg, const capture::Source& src, std::string_view adapter, int64_t& sent) {
  Uploader up(cfg, src, adapter, env.log);
  const auto c = capture::capture(src, nullptr, up, env.red, env.log);
  if (!c) return c.error().message;
  const auto f = up.finish(*c);
  sent = up.sent();
  return f ? "" : f.error().message;
}

}  // namespace

TEST_CASE("uploader: batch JSON, headers, the 8 MB split, the final batch and server errors") {
  if (!have_curl()) {
    MESSAGE("skipped: no curl here (wine has none)");
    return;
  }
  Env env;
  IngestServer srv;
  int64_t sent = 0;
  const capture::Source small{.kind = capture::Kind::jsonl, .path = env.at("s.jsonl"), .tables = {}, .ignore = {}};
  REQUIRE(fsx::write_file(small.path, "{\"a\":1}\n{\"b\":\"" + kGhp + "\"}\n"));
  CHECK(upload(env, srv.cfg(), small, "claude", sent).empty());
  CHECK(sent == 2);
  auto seen = srv.take();
  REQUIRE(seen.size() == 1);
  CHECK(seen[0].headers == "Bearer tok|application/json|zstd");
  const auto st = fsx::stat(small.path);
  REQUIRE(st);
  CHECK(seen[0].body == std::format(R"({{"os":"{}","source":{{"path":{},"kind":"jsonl","adapter":"claude"}},"records":[)"
                                    R"({{"key":"0","seq":0,"data":"eyJhIjoxfQ==","hits":[]}},)"
                                    R"({{"key":"8","seq":8,"data":"eyJiIjoiPFJFREFDVEVEOmdpdGh1Yl90b2tlbjoyZjM2Yzc1ND4ifQ==",)"
                                    R"("hits":[{{"rule":"github_token","tag":"<REDACTED:github_token:2f36c754>"}}]}}],)"
                                    R"("cursor":{{"ino":{},"off":57}},"final":true}})",
                                    fsx::platform(), json::quote(small.path), text::js_number(st->ino)));
  // `...out` overrides `path` in place, as the object spread does.
  CHECK(has_log(env.logs(), std::format(R"(debug [collect] batch sent {{"path":"overridden","records":2,"bytes":{},"final":true,"added":2,)",
                                        seen[0].size)));

  // 9 records of 1 MiB: 8 MiB go out at once (no cursor, final false), the last one with the cursor.
  const capture::Source big{.kind = capture::Kind::jsonl, .path = env.at("big.jsonl"), .tables = {}, .ignore = {}};
  std::string lines;
  for (int i = 0; i < 9; ++i) lines += "{\"x\":\"" + std::string((size_t{1} << 20) - 8, 'a') + "\"}\n";
  REQUIRE(fsx::write_file(big.path, lines));
  CHECK(upload(env, srv.cfg(), big, "codex", sent).empty());
  CHECK(sent == 9);
  seen = srv.take();
  REQUIRE(seen.size() == 2);
  CHECK(seen[0].body.ends_with("]}],\"final\":false}"));
  const auto big_st = fsx::stat(big.path);
  REQUIRE(big_st);
  CHECK(seen[1].body.ends_with(std::format(R"("cursor":{{"ino":{},"off":9437193}},"final":true}})", text::js_number(big_st->ino))));

  // Nothing captured and nothing sent: no request at all.
  const capture::Source empty{.kind = capture::Kind::jsonl, .path = env.at("e.jsonl"), .tables = {}, .ignore = {}};
  REQUIRE(fsx::write_file(empty.path, ""));
  CHECK(upload(env, srv.cfg(), empty, "claude", sent).empty());
  CHECK(sent == 0);
  CHECK(srv.take().empty());

  // The source object keeps the adapter's key order; integer-like ignore keys come first.
  const capture::Source db{.kind = capture::Kind::sqlite, .path = env.at("o.db"), .tables = std::vector<std::string>{"kv", "5"},
                           .ignore = {{"kv", {"n"}}, {"5", {"y"}}}};
  sql(db.path, R"(create table kv (k text primary key, n); insert into kv values ('a', 1); create table "5" (x, y);)");
  CHECK(upload(env, srv.cfg(), db, "opencode", sent).empty());
  seen = srv.take();
  REQUIRE(seen.size() == 1);
  CHECK(seen[0].body.contains(std::format(R"("source":{{"path":{},"kind":"sqlite","tables":["kv","5"],"ignore":{{"5":["y"],"kv":["n"]}},"adapter":"opencode"}})",
                                          json::quote(db.path))));

  // Server errors: the status and the first 300 UTF-16 units of the decoded body (the cut splits a surrogate pair).
  const capture::Source f503{.kind = capture::Kind::jsonl, .path = env.at("fail503.jsonl"), .tables = {}, .ignore = {}};
  REQUIRE(fsx::write_file(f503.path, "{\"x\":1}\n"));
  std::string want = "server 503: nope ";
  for (int i = 0; i < 98; ++i) want += "\xF0\x9F\x98\x80\xC3\xA9";
  CHECK(upload(env, srv.cfg(), f503, "claude", sent) == want + "\xED\xA0\xBD");
  const capture::Source fjson{.kind = capture::Kind::jsonl, .path = env.at("failjson.jsonl"), .tables = {}, .ignore = {}};
  REQUIRE(fsx::write_file(fjson.path, "{\"x\":1}\n"));
  CHECK(upload(env, srv.cfg(), fjson, "claude", sent).starts_with("JSON Parse error: "));
  const CollectorConfig nowhere{"http://127.0.0.1:1", "tok"};
  CHECK(upload(env, nowhere, small, "claude", sent).starts_with("curl exited 7: "));
}
