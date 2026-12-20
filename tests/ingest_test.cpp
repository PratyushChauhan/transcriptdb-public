// Golden values come from Bun 1.4.4 running ingest.ts, collect.ts and store.ts of the last TS commit with kKeyHex as
// the redaction key: the rescrub values from the scratch rescrub_golden.ts (the scenario of test/rescrub.test.ts), the
// ingest values from the scratch drv.cpp, which builds the sample home below twice, runs the TS ingest on one copy and
// this module on the other, and dumps both archives with dump().
#include <doctest/doctest.h>
#include <httplib.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "adapters/adapters.hpp"
#include "collect.hpp"
#include "core/config.hpp"
#include "core/crypto.hpp"
#include "core/db.hpp"
#include "core/fifo_mutex.hpp"
#include "core/fsx.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "core/paths.hpp"
#include "core/proc.hpp"
#include "core/redact.hpp"
#include "core/store.hpp"
#include "core/text.hpp"
#include "ingest.hpp"

using namespace tdb;
using namespace std::chrono_literals;

namespace {

constexpr std::string_view kKeyHex = "132783c1eef81ea7fce2a1eabcaa1222138cad687e5dab610b93ce5644a0e102";
constexpr int64_t kT0 = 1700000000;  // mtime of the sample sources, in seconds
const std::string kGhp = "ghp_" + std::string("a1B2a1B2a1B2a1B2a1B2a1B2a1B2a1B2a1B2");  // a GitHub token shape

/** A temp folder, removed at the end of the test. */
struct TempDir {
  std::string path;
  TempDir() {
    auto d = fsx::make_temp_dir("tdb-ingest-test-");
    REQUIRE(d);
    path = d.value_or("");
  }
  ~TempDir() {
    const auto ok = fsx::remove_all(path);
    CHECK(ok);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
};

/** A temp folder, a debug logger whose lines go to a file and are kept, and a redactor with kKeyHex. */
struct Env {
  TempDir dir;
  Log log{Log::Level::debug};
  bool log_ready = init_log(log, dir.path);
  Redactor red = make_redactor(log, dir.path);

  /** Sends log lines to a file (keeps test output clean) and queues them for checks. Returns: true. */
  static bool init_log(Log& log, const std::string& dir) {
    const auto ok = log.to_file(dir + "/log");
    REQUIRE(ok);
    log.enable_queue(100000);
    return true;
  }
  /** Writes the key file and makes the redactor. Returns: the redactor. */
  static Redactor make_redactor(Log& log, const std::string& dir) {
    const auto ok = fsx::write_file(dir + "/key", kKeyHex);
    REQUIRE(ok);
    auto r = Redactor::create(log, dir + "/key");
    REQUIRE(r);
    return std::move(*r);
  }
  /** Returns: the log lines since the last call, as "level [scope] msg data". */
  std::vector<std::string> logs() {
    std::vector<std::string> out;
    for (const auto& e : log.drain()) {
      out.push_back(std::format("{} [{}] {} {}", Log::name(e.level), e.scope, e.msg, json::stringify(e.data).value_or("")));
    }
    return out;
  }
};

/** Returns: the log lines of one scope since the last call, without a trailing `s` field (a duration). */
std::vector<std::string> scope_logs(Env& env, std::string_view scope) {
  std::vector<std::string> out;
  for (std::string line : env.logs()) {
    if (!line.contains(std::format(" [{}] ", scope))) continue;
    if (const size_t s = line.rfind(",\"s\":"); s != std::string::npos) line.erase(s, line.size() - s - 1);
    out.push_back(std::move(line));
  }
  return out;
}

/** Opens a fresh in-memory archive. Returns: the archive. */
db::Db archive(Log& log) {
  auto d = db::open_archive(":memory:", log);
  REQUIRE(d);
  return std::move(*d);
}

/** Parses JSON the test knows is valid. Returns: the value. */
json::Value parse(std::string_view s) {
  auto v = json::parse(s);
  REQUIRE(v);
  return v.value_or(json::Value());
}

/** Returns: a value as JSON text. */
std::string js(const json::Value& v) { return json::stringify(v).value_or("undefined"); }

/** Runs a query and returns its rows as "cell | cell" lines (see cell()). */
std::vector<std::string> rows(db::Db& d, const std::string& sql);

// ---- sample home ----

/** Sets a file's mtime to `sec` seconds since the epoch, so file seqs and cursors are the same on every run. */
void set_mtime(const std::string& path, int64_t sec) {
  std::error_code ec;
  const auto at = std::chrono::file_clock::from_sys(std::chrono::sys_seconds(std::chrono::seconds(sec)));
  std::filesystem::last_write_time(std::filesystem::path(path), at, ec);
  REQUIRE_MESSAGE(!ec, ec.message());
}

/** Writes a file under `home` (creating its folders) with mtime `sec`. */
void put(const std::string& home, std::string_view rel, std::string_view data, int64_t sec) {
  const std::string path = home + "/" + std::string(rel);
  const auto dir = fsx::mkdirs(path.substr(0, path.rfind('/')));
  REQUIRE(dir);
  const auto ok = fsx::write_file(path, data);
  REQUIRE(ok);
  set_mtime(path, sec);
}

/** Runs SQL on a SQLite source under `home` (creating it and its folders), then sets its mtime to `sec`. */
void put_db(const std::string& home, std::string_view rel, const std::string& sql, int64_t sec) {
  const std::string path = home + "/" + std::string(rel);
  const auto dir = fsx::mkdirs(path.substr(0, path.rfind('/')));
  REQUIRE(dir);
  {
    auto d = db::Db::open(path);
    REQUIRE(d);
    const auto ok = d->exec(sql);
    REQUIRE_MESSAGE(ok, (ok ? "" : ok.error().message));
  }
  set_mtime(path, sec);
}

/** Returns: SQL that creates a Cursor CLI store.db with one chat (a root blob that lists four message blobs). */
std::string cursor_store() {
  const std::string meta = text::hex_encode(
      R"({"agentId":"agent-1","latestRootBlobId":"rootB","name":"Chat","lastUsedModel":"gpt-5","createdAt":1700000000000,"mode":"agent"})");
  std::string sql = "create table meta (key text primary key, value text); create table blobs (id text primary key, data blob);"
                    "insert into meta values ('0', '" + meta + "');";
  const auto blob = [&](std::string_view id, std::string_view bytes) {
    sql += std::format("insert into blobs values ('{}', x'{}');", id, text::hex_encode(bytes));
  };
  blob(text::hex_encode(std::string(32, '\x01')), R"({"role":"system","content":"sys"})");
  blob(text::hex_encode(std::string(32, '\x02')), R"({"role":"user","content":[{"type":"text","text":"q AKIAQWERTYUIOPASDFGH"}]})");
  blob(text::hex_encode(std::string(32, '\x03')),
       R"({"role":"assistant","content":[{"type":"text","text":"a","providerOptions":{"cursor":{"modelName":"m1"}}},{"type":"tool-call","toolName":"read","toolCallId":"k1","args":{"p":1}}]})");
  blob(text::hex_encode(std::string(32, '\x04')),
       R"({"role":"tool","content":[{"type":"tool-result","toolName":"read","toolCallId":"k1","result":"ok"}]})");
  blob("rootB", text::base64_decode("CiABAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQogAgICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgIKIAMDAwMDAwMDAwMDAwMDAwMDAwMDAwMDAwMDAwMDAwMDCiAEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBKoBDQoFL3JlcG8SBG1haW4="));
  return sql;
}

/** Returns: SQL that creates an OpenCode database (one session; `account` is not on the table allowlist). */
std::string opencode_db() {
  return R"(create table project (id text primary key, worktree text, time_active integer);
insert into project values ('p1', '/w', 5);
create table session (id text primary key, parent_id text, directory text, title text, version text, time_created integer,
  time_updated integer, slug text, project_id text);
insert into session values ('s1', null, '/w', 'Old', '1.0', 100, 200, 'sl', 'p1');
create table message (id text primary key, session_id text, time_created integer, data text);
insert into message values ('m1', 's1', 110, '{"role":"user","model":{"modelID":"mm","providerID":"pp"}}'),
  ('m2', 's1', 120, '{"role":"assistant","parentID":"m1","modelID":"big","providerID":"prov","cost":0.5,"agent":"build"}');
create table part (id text primary key, message_id text, time_created integer, data text);
insert into part values ('a', 'm2', 121, '{"type":"step-finish","tokens":{"output":9}}'),
  ('b', 'm2', 121, '{"type":"text","text":"B"}'), ('d', 'm1', 111, '{"type":"text","text":"hello"}');
create table account (id integer primary key, token text);
insert into account values (1, 'never captured');)";
}

/** Writes the sample sources: one or more for every adapter except cursor-ide (whose path depends on the OS). */
void make_home(const std::string& h) {
  put(h, ".claude/projects/p/s1.jsonl",
      R"({"type":"summary","summary":"first summary","sessionId":"s1","cwd":"/w","gitBranch":"main","version":"2.0"}
{"type":"user","uuid":"u1","parentUuid":null,"timestamp":"2025-01-02T03:04:05.678Z","message":{"role":"user","content":"hello, my token is )" + kGhp + R"("},"isMeta":true}
{"type":"assistant","uuid":"u2","parentUuid":"u1","timestamp":"2025-01-02T03:04:06Z","message":{"role":"assistant","model":"claude-x","usage":{"input_tokens":5},"content":[{"type":"thinking","thinking":"hmm"},{"type":"text","text":"hi there"},{"type":"tool_use","id":"t1","name":"Bash","input":{"command":"ls"}}]}}
{"type":"user","uuid":"u3","parentUuid":"u2","timestamp":"2025-01-02T03:04:07Z","message":{"content":[{"type":"tool_result","tool_use_id":"t1","content":"a.txt\nb.txt"}]}}
not json
)", kT0);
  put(h, ".claude/projects/p/s1/subagents/agent-a1.jsonl",
      R"({"type":"user","sessionId":"s1","agentId":"a1","uuid":"x1","message":{"role":"user","content":"sub"},"timestamp":"2025-01-02T03:04:05Z"})" "\n", kT0);
  put(h, ".claude/projects/p/bad.jsonl", R"({"type":"user","message":{"content":[{"type":"tool_result","content":[null]}]}})" "\n", kT0);
  put(h, ".claude/projects/p/empty.jsonl", "{\"type\":\"progress\"}\r\n", kT0);
  put(h, ".claude/projects/p/s1/tool-results/r1.txt", "result text, db at postgres://u:pw1234@h/db\n", kT0 + 1);
  put(h, ".claude/projects/p/s1.meta.json", R"({"agentType":"general","token":")" + kGhp + "\"}", kT0 + 2);
  put(h, ".codex/sessions/2025/01/02/rollout-a.jsonl",
      R"({"timestamp":"2025-01-02T03:04:05Z","type":"session_meta","payload":{"id":"cx1","cwd":"/w","cli_version":"0.5","git":{"branch":"dev","sha":"abc"},"originator":"cli"}}
{"timestamp":"2025-01-02T03:04:06Z","type":"turn_context","payload":{"model":"gpt-5"}}
{"timestamp":"2025-01-02T03:04:07Z","type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"hi"}]}}
{"timestamp":"2025-01-02T03:04:08Z","type":"response_item","payload":{"type":"function_call","name":"shell","call_id":"c1","arguments":"{\"cmd\":\"ls\"}","status":"completed"}}
)", kT0);
  put(h, ".cursor/projects/ws1/agent-transcripts/t1.jsonl",
      R"({"role":"user","message":{"content":"hello"}}
{"role":"assistant","message":{"content":[{"type":"text","text":"x"},{"type":"tool_use","name":"Read","id":"i1","input":{"a":1}}]}}
)", kT0);
  put_db(h, ".cursor/chats/w/agent-1/store.db", cursor_store(), kT0 + 3);
  put_db(h, ".cursor/projects/ws1/sdk-agent-store/x/agent.db",
         "create table kv (k text primary key, v); insert into kv values ('a', 1), ('b', x'00ff');", kT0 + 4);
  put_db(h, ".local/share/opencode/opencode.db", opencode_db(), kT0 + 5);
  put(h, ".local/share/opencode/storage/session_diff/s1.json", R"([{"file":"a.ts","additions":1}])", kT0 + 6);
  put(h, ".gemini/tmp/ph/chats/session-1.json",
      R"({"sessionId":"g1","projectHash":"ph","startTime":"2025-01-02T03:04:05Z","lastUpdated":"2025-01-02T04:00:00Z","messages":[{"id":"m1","type":"user","content":[{"text":"hi"}],"timestamp":"2025-01-02T03:04:05Z"},{"id":"m2","type":"gemini","content":"answer","model":"gemini-pro","tokens":{"input":3}}]})",
      kT0 + 7);
  put(h, ".gemini/tmp/ph/chats/session-2.jsonl",
      R"({"sessionId":"g2","projectHash":"ph","startTime":"2025-01-02T03:04:05Z"}
{"id":"m1","type":"user","content":"first"}
{"id":"m1","type":"user","content":"edited"}
)", kT0);
  put(h, ".claude/history.jsonl", "{\"display\":\"ls\",\"timestamp\":1}\n\xFF\xFE binary " + kGhp + std::string(" \x00 line\n", 8), kT0);
  put(h, ".cursor/prompt_history.json", R"(["a","b"])", kT0 + 8);
  put(h, ".gemini/history/h1/bin", std::string("\x00\x01\xFF ", 4) + kGhp, kT0 + 9);
}

/** Changes the sample home for a second pass: appends, rewrites, replaces, touches and deletes sources. */
void change_home(const std::string& h) {
  // A complete line (with a secret) and a partial one that waits for the next pass.
  const auto app = fsx::append_file(h + "/.claude/projects/p/s1.jsonl",
                                    R"({"type":"assistant","uuid":"u4","parentUuid":"u3","timestamp":"2025-01-02T03:04:08Z","message":{"role":"assistant","content":[{"type":"text","text":"done with sk_0123456789abcdef0123456789abcdef0123456789abcdef"}]}})"
                                    "\n{\"type\":\"user\"");
  REQUIRE(app);
  put(h, ".claude/projects/p/s1/tool-results/r1.txt", "second version\n", kT0 + 100);
  put_db(h, ".local/share/opencode/opencode.db",
         "update session set title = 'New', time_updated = 300; update project set time_active = 6;"
         "insert into part values ('e', 'm1', 112, '{\"type\":\"reasoning\",\"text\":\"think\"}');",
         kT0 + 100);
  // Replaced (new inode): read again from the start; the old lines are duplicates.
  put(h, ".claude/history.jsonl.new", "{\"display\":\"ls\",\"timestamp\":1}\n{\"display\":\"pwd\",\"timestamp\":2}\n", kT0);
  std::error_code ec;
  std::filesystem::rename(h + "/.claude/history.jsonl.new", h + "/.claude/history.jsonl", ec);
  REQUIRE(!ec);
  set_mtime(h + "/.gemini/tmp/ph/chats/session-1.json", kT0 + 100);  // same bytes: read again, stored once
  std::filesystem::remove(h + "/.claude/projects/p/s1/subagents/agent-a1.jsonl", ec);
  REQUIRE(!ec);
}

// ---- archive dump ----

/** Every archive table as a canonical query: run-specific values (host, os, inode, times, temp paths) are left out. */
constexpr std::array<std::pair<std::string_view, std::string_view>, 9> kTables{{
    {"machines", "select id from machines order by id"},
    {"source_files",
     "select id, machine_id, adapter, kind, replace(replace(path, '\\', '/'), %HOME%, '~'), json_remove(cursor, '$.ino'), "
     "last_seen_at is null, normalized_upto from source_files order by id"},
    {"chunks", "select id, data, raw_size, n from chunks order by id"},
    {"records",
     "select id, source_file_id, key, seq, sha256, chunk_id, off, len, observed_at > 0, redaction_version from records order by id"},
    {"redactions", "select rowid, record_id, rule, tag from redactions order by rowid"},
    {"sessions", "select * from sessions order by id"},
    {"messages", "select * from messages order by id"},
    {"parts", "select * from parts order by id"},
    {"search", "select rowid from parts_fts where parts_fts match 'hello OR hi OR think' order by rowid"},
}};

/** Returns: one cell as text: N, an integer, `<double>r`, a JSON-quoted string (hex for invalid UTF-8) or x'<hex>'. */
std::string cell(const db::Stmt& st, int i) {
  switch (st.col_type(i)) {
    case db::Type::null: return "N";
    case db::Type::integer: return std::to_string(st.col_int(i));
    case db::Type::real: return std::format("{}r", st.col_double(i));
    case db::Type::text: {
      const std::string b = st.col_blob(i);
      return text::is_utf8(b) ? json::quote(b) : "t'" + text::hex_encode(b) + "'";
    }
    case db::Type::blob: break;
  }
  return "x'" + text::hex_encode(st.col_blob(i)) + "'";
}

std::vector<std::string> rows(db::Db& d, const std::string& sql) {
  auto st = d.prepare(sql);
  REQUIRE_MESSAGE(st, (st ? "" : st.error().message));
  std::vector<std::string> out;
  for (auto more = st->step(); more && *more; more = st->step()) {
    std::string line;
    for (int i = 0; i < st->col_count(); ++i) line += (i > 0 ? " | " : "") + cell(*st, i);
    out.push_back(std::move(line));
  }
  return out;
}

/** Returns: a path with '/' separators, as discover() gives them on Windows too. */
std::string slashes(std::string path) {
  std::ranges::replace(path, '\\', '/');
  return path;
}

/** Returns: a SQL string literal. */
std::string sql_quote(std::string_view s) {
  std::string out = "'";
  for (const char c : s) out += c == '\'' ? std::string("''") : std::string(1, c);
  return out + "'";
}

/** Dumps every archive table canonically. Returns: (table, rows joined by newlines) pairs. */
std::vector<std::pair<std::string, std::string>> dump(db::Db& d, const std::string& home) {
  const std::string home_fwd = slashes(home);
  std::vector<std::pair<std::string, std::string>> out;
  for (const auto& [table, query] : kTables) {
    std::string sql(query);
    if (const size_t at = sql.find("%HOME%"); at != std::string::npos) sql.replace(at, 6, sql_quote(home_fwd));
    std::string text;
    for (const std::string& r : rows(d, sql)) text += r + "\n";
    out.emplace_back(table, std::move(text));
  }
  return out;
}

/** Returns: "<table> <rows> <first 16 hex digits of the dump's SHA-256>" per table. */
std::string hashes(const std::vector<std::pair<std::string, std::string>>& tables) {
  std::string out;
  for (const auto& [table, text] : tables) {
    out += std::format("{} {} {}\n", table, std::ranges::count(text, '\n'), text::hex_encode(crypto::sha256(text)).substr(0, 16));
  }
  return out;
}

}  // namespace

// ---- rescrub (port of test/rescrub.test.ts, with Bun's bytes) ----

namespace {

/** Stores records (key, seq, bytes; no hits) for one source file in one chunk. */
void store_records(db::Db& d, Log& log, int64_t file, const std::vector<std::tuple<std::string, int64_t, std::string>>& recs) {
  auto w = store::RecordWriter::create(d, file, log);
  REQUIRE(w);
  for (const auto& [key, seq, bytes] : recs) {
    const auto ok = w->add({key, seq, bytes, {}});
    REQUIRE(ok);
  }
  const auto ok = w->flush();
  REQUIRE(ok);
}

/** Returns: the stored bytes of two source files, in read_records order. */
std::vector<std::string> stored(db::Db& d, int64_t a, int64_t b) {
  std::vector<std::string> out;
  for (const int64_t f : {a, b}) {
    auto rs = store::read_records(d, f);
    REQUIRE(rs);
    for (const auto& r : rs.value_or(std::vector<store::StoredRecord>{})) out.push_back(r.bytes);
  }
  return out;
}

/** Simulates records stored by an older rule set that did not know two secret formats. */
void old_records(db::Db& d, Log& log, const std::string& key) {
  const auto setup = d.exec(
      "insert into machines (hostname, os) values ('t', 'linux');"
      "insert into source_files (machine_id, adapter, kind, path) values (1, 'x', 'jsonl', '/a.jsonl'), (1, 'y', 'sqlite', '/b.db')");
  REQUIRE(setup);
  store_records(d, log, 1, {{"0", 0, R"({"plain":"hello"})"}, {"1", 1, R"({"env":"X=)" + key + "\"}"}});
  const auto kv = [](std::string_view k, std::string_view raw) {
    return std::format(R"({{"t":"kv","r":{{"k":"{}","v":{{"$b64":"{}"}}}}}})", k, text::base64_encode(raw));
  };
  // Short secrets in binary become same-length '*' runs, so these two versions collapse into one.
  const auto pw = [](std::string_view p) { return "\x0a\x20postgres://u:" + std::string(p) + "@h/db"; };
  store_records(d, log, 2,
                {{"kv:a", 1, kv("a", "\x0a\x40x " + key + " y")}, {"kv:b", 2, kv("b", pw("pw1234"))}, {"kv:b", 2, kv("b", pw("pw5678"))}});
  const auto old = d.exec("update records set redaction_version = 2");
  REQUIRE(old);
}

}  // namespace

TEST_CASE("rescrub re-redacts old records, drops duplicates, and keeps other records intact") {
  Env env;
  db::Db d = archive(env.log);
  const std::string key = "sk" "_" + std::string("0123456789abcdef0123456789abcdef0123456789abcdef");
  old_records(d, env.log, key);
  static_cast<void>(env.logs());  // only the rescrub lines are checked

  const auto dry = rescrub(d, true, env.red, env.log);
  REQUIRE(dry);
  CHECK(dry->records == 4);
  CHECK(dry->rewritten == 0);
  CHECK(stored(d, 1, 2)[1].contains(key));  // a dry run writes nothing
  CHECK(scope_logs(env, "rescrub") == std::vector<std::string>{
                          R"(info [rescrub] dry run done {"chunks":2,"rewritten":0,"records":4,"dropped":0,"rules":{"elevenlabs_api_key":2,"url_password":2},"files":0,"version":3})"});

  const auto t = rescrub(d, false, env.red, env.log);
  REQUIRE(t);
  CHECK(t->chunks == 2);
  CHECK(t->rewritten == 2);
  CHECK(t->records == 4);
  CHECK(t->dropped == 1);
  CHECK(t->rules == std::vector<std::pair<std::string, int64_t>>{{"elevenlabs_api_key", 2}, {"url_password", 2}});
  CHECK(stored(d, 1, 2) ==
        std::vector<std::string>{
            R"({"plain":"hello"})", R"({"env":"X=<REDACTED:elevenlabs_api_key:78365a8d>"})",
            R"({"t":"kv","r":{"k":"a","v":{"$b64":"CkB4IDxSRURBQ1RFRDplbGV2ZW5sYWJzX2FwaV9rZXk6NzgzNjVhOGQqKioqKioqKioqKioqPiB5"}}})",
            R"({"t":"kv","r":{"k":"b","v":{"$b64":"CiBwb3N0Z3JlczovL3U6KioqKioqQGgvZGI="}}})"});
  // The dropped record's hit is gone; the binary tag keeps the secret's length.
  CHECK(rows(d, "select record_id, rule, tag from redactions order by rowid") ==
        std::vector<std::string>{R"(2 | "elevenlabs_api_key" | "<REDACTED:elevenlabs_api_key:78365a8d>")",
                                 R"(3 | "elevenlabs_api_key" | "<REDACTED:elevenlabs_api_key:78365a8d*************>")",
                                 R"(4 | "url_password" | "******")"});
  CHECK(rows(d, "select id, source_file_id, key, seq, hex(sha256), chunk_id, off, len, redaction_version from records") ==
        std::vector<std::string>{
            R"(1 | 1 | "0" | 0 | "8246139338CA259614B670775640446777F4C749040C72450F65D4A2581D0171" | 1 | 0 | 17 | 3)",
            R"(2 | 1 | "1" | 1 | "F4558BEDC26CAD438CE62842272E7EA768602323512D08EC97F3CDE6A1BEA32B" | 1 | 17 | 50 | 3)",
            R"(3 | 2 | "kv:a" | 1 | "1FE9E980326D4C70837CFA0DC8DB9C7847162DB41C9B5AF42833830F5168B98D" | 2 | 0 | 116 | 3)",
            R"(4 | 2 | "kv:b" | 2 | "0F3BAC94BE78401E45E8A6D8626A67860AEBD01AC6C90F9B5950D45292D8ED82" | 2 | 116 | 76 | 3)"});
  CHECK(rows(d, "select id, hex(data), raw_size, n from chunks") ==
        std::vector<std::string>{
            R"(1 | "28B52FFD20431902007B22706C61696E223A2268656C6C6F227D7B22656E76223A22583D3C52454441435445443A656C6576656E6C6162735F6170695F6B65793A37383336356138643E227D" | 67 | 2)",
            R"(2 | "28B52FFD20C075040032C81E2030ED1603407089DF84AB48B185A8308ACEBB6BB43F2BF986044ED4414941411CDD7D82342BDE66F558CC017B99D14D4C0D508C052567BBFB8EE4121E67805413D1B81C54DE32F5DCAC7E834B03A325CB13B68838585DAE69BB0744232AA824B5A86202498DBC85C7378F05E02BD71E7F1FC67F578EEFE3250F03050097400440C41D681676778260E201" | 192 | 2)"});
  CHECK(scope_logs(env, "rescrub") == std::vector<std::string>{
                          R"(info [rescrub] chunk rewritten {"chunk":1,"changed":1,"progress":"1/2"})",
                          R"(info [rescrub] chunk rewritten {"chunk":2,"changed":3,"progress":"2/2"})",
                          R"(info [rescrub] done {"chunks":2,"rewritten":2,"records":4,"dropped":1,"rules":{"elevenlabs_api_key":2,"url_password":2},"files":2,"version":3})"});
  const auto again = rescrub(d, false, env.red, env.log);
  REQUIRE(again);
  CHECK(again->chunks == 0);  // nothing left to do
}

TEST_CASE("rescrub stops at a corrupt chunk and keeps the chunks rewritten before it") {
  Env env;
  db::Db d = archive(env.log);
  old_records(d, env.log, "sk" "_" + std::string("0123456789abcdef0123456789abcdef0123456789abcdef"));
  const auto broken = d.exec("update records set len = 1000 where id = 3");
  REQUIRE(broken);
  const auto t = rescrub(d, false, env.red, env.log);
  REQUIRE(!t);
  CHECK(t.error().message == "rescrub: record 3 (off 0, len 1000) is outside chunk 2");
  CHECK(rows(d, "select chunk_id, min(redaction_version), max(redaction_version) from records group by 1") ==
        std::vector<std::string>{"1 | 3 | 3", "2 | 2 | 2"});
}

// ---- ingest (goldens: the TS ingest of the same sample home) ----

namespace {

// to_json() of the totals Bun's ingest() and rebuild() returned for the sample home.
constexpr std::string_view kPass1 =
    R"({"sources":17,"changed":17,"added":40,"skipped":0,"sessions":8,"messages":17,"parts":21,"failed":1})";
constexpr std::string_view kPass2 =
    R"({"sources":16,"changed":5,"added":6,"skipped":8,"sessions":2,"messages":6,"parts":9,"failed":1})";
constexpr std::string_view kRebuild = "4 3 7 10 0";  // files sessions messages parts failed
// hashes() of Bun's archive after both passes and the rebuild.
constexpr std::string_view kArchive = R"(machines 1 4355a46b19d348dc
source_files 16 bfd1a18ed861fd5d
chunks 20 e272a66bfad46107
records 44 1e7c5ac8df57a8c3
redactions 7 30ce9b3a2029934c
sessions 8 4e3b1d0f0e4db30a
messages 18 a10ef9c29931d089
parts 23 0c361fae39decb75
search 7 c5ec5d3b5a3884cd
)";
constexpr std::string_view kBadError = "null is not an object (evaluating 'c.text')";

/** Returns: the flow events as "adapter records error" lines (the host is checked separately). */
std::vector<std::string> events(const IngestTotals& t, const std::string& host) {
  std::vector<std::string> out;
  for (const BatchEvent& e : t.events) {
    CHECK(e.host == host);
    CHECK(e.at > 1.7e12);
    out.push_back(std::format("{} {} {}", e.adapter, e.records, e.error.value_or("-")));
  }
  return out;
}

/** Runs one ingest pass of every adapter. Returns: the totals. */
IngestTotals pass(Env& env, db::Db& d, const std::string& home) {
  FifoMutex mu;
  auto t = ingest(d, adapters::kAdapters, home, env.red, env.log, mu);
  REQUIRE_MESSAGE(t, (t ? "" : t.error().message));
  return t.value_or(IngestTotals{});
}

/** Checks a dump against kArchive; on a mismatch prints the dump, for a diff against Bun's. */
void check_archive(db::Db& d, const std::string& home) {
  const auto tables = dump(d, home);
  CHECK(hashes(tables) == kArchive);
  if (hashes(tables) != kArchive) {
    for (const auto& [table, text] : tables) MESSAGE(table << ":\n" << text);
  }
}

}  // namespace

TEST_CASE("ingest: two passes and a rebuild store what the TS ingest stores") {
  Env env;
  const std::string home = env.dir.path + "/home";
  make_home(home);
  db::Db d = archive(env.log);
  const std::string host = fsx::hostname();
  static_cast<void>(env.logs());  // drops the setup lines: only the pass's lines are checked

  const IngestTotals t1 = pass(env, d, home);
  CHECK(js(to_json(t1)) == kPass1);
  // bad.jsonl fails to normalize: rolled back, logged, counted, and noted for the flow view (with e.message). Like TS,
  // its rolled-back record still counts as added (the counts are taken before normalizing).
  const std::string bad_event = "claude 0 " + std::string(kBadError);
  CHECK(events(t1, host) == std::vector<std::string>{"cursor-cli 6 -", "cursor-transcripts 2 -", "cursor-sdk 2 -", bad_event,
                                                     "claude 8 -", "claude-files 2 -", "codex 4 -", "opencode 7 -",
                                                     "opencode-files 1 -", "gemini 4 -", "history 4 -"});
  const auto done = [](std::string_view fields) { return R"(info [ingest] adapter done {"adapter":)" + std::string(fields) + "}"; };
  CHECK(scope_logs(env, "ingest") ==
        std::vector<std::string>{
            done(R"("cursor-cli","sources":1,"changed":1,"added":6,"skipped":0,"sessions":1,"messages":4,"parts":5,"failed":0)"),
            done(R"("cursor-transcripts","sources":1,"changed":1,"added":2,"skipped":0,"sessions":1,"messages":2,"parts":3,"failed":0)"),
            done(R"("cursor-sdk","sources":1,"changed":1,"added":2,"skipped":0,"sessions":0,"messages":0,"parts":0,"failed":0)"),
            std::format(R"(error [ingest] source failed; will retry next run {{"adapter":"claude","path":{},"error":"TypeError: {}"}})",
                        json::quote(slashes(home) + "/.claude/projects/p/bad.jsonl"), kBadError),
            done(R"("claude","sources":4,"changed":4,"added":8,"skipped":0,"sessions":2,"messages":4,"parts":6,"failed":1)"),
            done(R"("claude-files","sources":2,"changed":2,"added":2,"skipped":0,"sessions":0,"messages":0,"parts":0,"failed":0)"),
            done(R"("codex","sources":1,"changed":1,"added":4,"skipped":0,"sessions":1,"messages":2,"parts":2,"failed":0)"),
            done(R"("opencode","sources":1,"changed":1,"added":7,"skipped":0,"sessions":1,"messages":2,"parts":2,"failed":0)"),
            done(R"("opencode-files","sources":1,"changed":1,"added":1,"skipped":0,"sessions":0,"messages":0,"parts":0,"failed":0)"),
            done(R"("gemini","sources":2,"changed":2,"added":4,"skipped":0,"sessions":2,"messages":3,"parts":3,"failed":0)"),
            done(R"("history","sources":3,"changed":3,"added":4,"skipped":0,"sessions":0,"messages":0,"parts":0,"failed":0)")});
  CHECK(rows(d, "select hostname, os from machines") ==
        std::vector<std::string>{std::format("{} | {}", json::quote(host), json::quote(fsx::platform()))});

  change_home(home);
  const IngestTotals t2 = pass(env, d, home);
  CHECK(js(to_json(t2)) == kPass2);
  CHECK(events(t2, host) == std::vector<std::string>{bad_event, "claude 2 -", "claude-files 1 -", "opencode 2 -", "history 1 -"});
  static_cast<void>(env.logs());  // pass 2's lines are not checked

  const auto rb = rebuild(d, std::vector<std::string>{"claude", "opencode"}, env.log);
  REQUIRE(rb);
  CHECK(std::format("{} {} {} {} {}", rb->files, rb->sessions, rb->messages, rb->parts, rb->failed) == kRebuild);
  check_archive(d, home);

  // A third pass finds nothing new: cursors and last_seen_at stay. Only bad.jsonl counts again (as in TS).
  const auto before = rows(d, "select id, cursor, last_seen_at from source_files order by id");
  const IngestTotals t3 = pass(env, d, home);
  CHECK(js(to_json(t3)) == R"({"sources":16,"changed":1,"added":1,"skipped":0,"sessions":0,"messages":0,"parts":0,"failed":1})");
  CHECK(rows(d, "select id, cursor, last_seen_at from source_files order by id") == before);
}

// ---- apply_batch (the server side of an upload; from test/flow.test.ts) ----

namespace {

/** Returns: a history batch for /h.jsonl with one record per (key, data) pair. */
json::Value history_batch(const std::vector<std::pair<std::string, std::string>>& recs, bool final) {
  json::Array records;
  for (const auto& [key, data] : recs) {
    records.push_back(json::object({{"key", key}, {"seq", 0}, {"data", text::base64_encode(data)}, {"hits", json::Array{}}}));
  }
  return json::object({{"os", "darwin"},
                       {"source", json::object({{"adapter", "history"}, {"kind", "jsonl"}, {"path", "/h.jsonl"}})},
                       {"records", std::move(records)},
                       {"cursor", json::object({{"off", 8}})},
                       {"final", final}});
}

/** Applies a batch. Returns: the result as JSON text, or the error text. */
std::string apply(Env& env, db::Db& d, std::string_view host, const json::Value& batch) {
  const auto r = apply_batch(d, host, batch, env.log);
  return r ? js(to_json(*r)) : r.error().message;
}

}  // namespace

TEST_CASE("apply_batch is idempotent and moves last_seen_at only when records are added") {
  Env env;
  db::Db d = archive(env.log);
  const auto batch = history_batch({{"0", R"({"a":1})"}}, true);
  CHECK(apply(env, d, "mac", batch) == R"({"added":1,"skipped":0,"sessions":0,"messages":0,"parts":0})");
  const auto first = rows(d, "select last_seen_at from source_files");
  CHECK(rows(d, "select m.hostname, m.os, f.adapter, f.kind, f.path, f.cursor, f.last_seen_at > 0, f.normalized_upto from "
                "source_files f join machines m on m.id = f.machine_id") ==
        std::vector<std::string>{R"("mac" | "darwin" | "history" | "jsonl" | "/h.jsonl" | "{\"off\":8}" | 1 | 0)"});
  std::this_thread::sleep_for(5ms);
  CHECK(apply(env, d, "mac", batch) == R"({"added":0,"skipped":1,"sessions":0,"messages":0,"parts":0})");
  CHECK(rows(d, "select last_seen_at from source_files") == first);  // same record again: nothing new stored

  // A batch that is not final stores records but leaves the cursor and last_seen_at; a final one without a cursor
  // stores null.
  CHECK(apply(env, d, "mac", history_batch({{"1", "x"}}, false)) == R"({"added":1,"skipped":0,"sessions":0,"messages":0,"parts":0})");
  CHECK(rows(d, "select cursor from source_files") == std::vector<std::string>{R"("{\"off\":8}")"});
  CHECK(rows(d, "select last_seen_at from source_files") == first);
  auto no_cursor = history_batch({}, true);
  json::remove(*no_cursor.mutable_obj(), "cursor");
  CHECK(apply(env, d, "mac", no_cursor) == R"({"added":0,"skipped":0,"sessions":0,"messages":0,"parts":0})");
  CHECK(rows(d, "select cursor from source_files") == std::vector<std::string>{R"("null")"});
  CHECK(rows(d, "select count(*) from records") == std::vector<std::string>{"2"});
}

TEST_CASE("apply_batch normalizes on the final batch and rolls back a batch that fails") {
  Env env;
  db::Db d = archive(env.log);
  const auto claude = [](std::string_view path, std::string_view line, bool final) {
    return json::object({{"os", "linux"},
                         {"source", json::object({{"path", path}, {"kind", "jsonl"}, {"adapter", "claude"}})},
                         {"records", json::Array{json::object({{"key", "0"}, {"seq", 0}, {"data", text::base64_encode(line)}, {"hits", json::Array{}}})}},
                         {"cursor", json::object({{"ino", 1}, {"off", line.size() + 1}})},
                         {"final", final}});
  };
  const std::string user = R"({"type":"user","sessionId":"s9","uuid":"u1","message":{"role":"user","content":"hi"}})";
  CHECK(apply(env, d, "pc", claude("/p/s9.jsonl", user, false)) == R"({"added":1,"skipped":0,"sessions":0,"messages":0,"parts":0})");
  CHECK(apply(env, d, "pc", claude("/p/s9.jsonl", user, true)) == R"({"added":0,"skipped":1,"sessions":1,"messages":1,"parts":1})");
  CHECK(rows(d, "select external_id, agent from sessions") == std::vector<std::string>{R"("s9" | "claude")"});

  // A record that makes normalize throw: the whole batch rolls back (no source row, no record, no chunk).
  const std::string bad = R"({"type":"user","message":{"content":[{"type":"tool_result","content":[null]}]}})";
  CHECK(apply(env, d, "pc", claude("/p/bad.jsonl", bad, true)) == "TypeError: null is not an object (evaluating 'c.text')");
  CHECK(rows(d, "select count(*) from source_files where path = '/p/bad.jsonl'") == std::vector<std::string>{"0"});
  CHECK(rows(d, "select count(*), (select count(*) from chunks) from records") == std::vector<std::string>{"1 | 1"});

  // Broken batches.
  CHECK(apply(env, d, "pc", parse(R"({"source":{"adapter":"nope"},"records":[]})")) == "unknown adapter nope");
  CHECK(apply(env, d, "pc", parse(R"({"source":{"adapter":5},"records":[]})")) == "unknown adapter 5");
  CHECK(apply(env, d, "pc", parse(R"({"source":{},"records":[]})")) == "unknown adapter undefined");
  CHECK(apply(env, d, "pc", parse("{}")) == "TypeError: undefined is not an object (evaluating 'b.source.adapter')");
  CHECK(apply(env, d, "pc", parse(R"({"source":null})")) == "TypeError: null is not an object (evaluating 'b.source.adapter')");
  CHECK(apply(env, d, "pc", parse(R"({"os":"linux","source":{"adapter":"claude","kind":"jsonl","path":"/p/y.jsonl"}})")) ==
        "TypeError: undefined is not an object (evaluating 'r of b.records')");
  CHECK(apply(env, d, "pc", parse(R"({"os":"linux","source":{"adapter":"claude","kind":"jsonl","path":"/p/y.jsonl"},"records":null})")) ==
        "TypeError: null is not an object (evaluating 'r of b.records')");
  CHECK(apply(env, d, "pc", parse(R"({"os":"linux","source":{"adapter":"claude","kind":"jsonl","path":"/p/y.jsonl"},"records":5})")) ==
        "TypeError: batch records are not an array");
  CHECK(apply(env, d, "pc", parse(R"({"os":"linux","source":{"adapter":"claude","kind":"jsonl","path":"/p/y.jsonl"},"records":[{"key":0,"seq":0,"data":"","hits":[]}]})")) ==
        "TypeError: a batch record needs a string key, a number seq, string data and a hits array");
  CHECK(apply(env, d, "pc", parse(R"({"os":"linux","source":{"adapter":"claude","kind":"jsonl","path":"/p/y.jsonl"},"records":[{"key":"0","seq":1e400,"data":"","hits":[]}]})")) ==
        "TypeError: batch record seq Infinity is out of range");
  CHECK(apply(env, d, "pc", parse(R"({"os":"linux","source":{"adapter":"claude","kind":"jsonl","path":"/p/y.jsonl"},"records":[{"key":"0","seq":0,"data":"","hits":[{"rule":"r"}]}]})")) ==
        "TypeError: a batch hit needs a string rule and tag");
  CHECK(apply(env, d, "pc", parse(R"({"source":{"adapter":"claude","kind":"jsonl","path":"/p/y.jsonl"},"records":[]})"))
            .starts_with("SQLiteError: NOT NULL constraint failed: machines.os"));
  CHECK(rows(d, "select count(*) from source_files") == std::vector<std::string>{"1"});
}

// ---- collect_once (through a local server that runs apply_batch) ----

namespace {

/** A local server like `serve`'s /v1/ingest and /v1/heartbeat: stores batches with apply_batch, keeps heartbeats. */
class BatchServer {
 public:
  /** Starts the server on a free port. Args: log: Logger for apply_batch. */
  explicit BatchServer(Log& log) : log_(log), db_(archive(log)) {
    srv_.Post("/v1/ingest", [this](const httplib::Request& req, httplib::Response& res) {
      const auto body = zstd::decompress(req.body, size_t{1} << 30);
      const auto batch = json::parse(text::decode_utf8(body.value_or(""), false));
      const std::lock_guard lock(mu_);
      const auto out = batch ? apply_batch(db_, host_, *batch, log_) : Result<BatchResult>(std::unexpected(batch.error()));
      if (!out) res.status = 500;
      res.set_content(js(out ? to_json(*out) : json::object({{"error", js_message(out.error().message)}})), "application/json");
    });
    srv_.Post("/v1/heartbeat", [this](const httplib::Request& req, httplib::Response& res) {
      const std::lock_guard lock(mu_);
      beats_.push_back(req.body);
      res.status = beats_status_;
      res.set_content(R"({"ok":true})", "application/json");
    });
    port_ = srv_.bind_to_any_port("127.0.0.1");
    thread_ = std::jthread([this] { static_cast<void>(srv_.listen_after_bind()); });  // ends when stop() is called
    srv_.wait_until_ready();
  }
  BatchServer(const BatchServer&) = delete;
  BatchServer& operator=(const BatchServer&) = delete;
  ~BatchServer() { srv_.stop(); }
  /** Returns: a collector config for this server. */
  [[nodiscard]] CollectorConfig cfg() const { return {std::format("http://127.0.0.1:{}", port_), "tok"}; }
  /** Returns: the archive the batches went to (use it only between passes). */
  db::Db& db() { return db_; }
  /** Returns: the heartbeat bodies so far, and forgets them. */
  std::vector<std::string> beats() {
    const std::lock_guard lock(mu_);
    return std::exchange(beats_, {});
  }
  /** Sets the status later heartbeats get. Args: status: HTTP status. */
  void beat_status(int status) {
    const std::lock_guard lock(mu_);
    beats_status_ = status;
  }

 private:
  Log& log_;
  db::Db db_;
  std::string host_ = fsx::hostname();
  httplib::Server srv_;
  int port_ = 0;
  std::jthread thread_;
  std::mutex mu_;
  std::vector<std::string> beats_;
  int beats_status_ = 200;
};

/** Whether curl can run here (wine has no curl.exe). */
bool have_curl() {
  const auto r = proc::run({"curl", "--version"}, {}, 30s);
  return r && r->code == 0;
}

/** Returns: file locations in a temp folder (the key file is Env's). */
Paths temp_paths(const Env& env, const std::string& home) {
  return Paths{.home = home,
               .config_dir = env.dir.path + "/config",
               .state_dir = env.dir.path + "/state",
               .dist_dir = env.dir.path + "/dist",
               .db = env.dir.path + "/db",
               .key_path = env.dir.path + "/key"};
}

/** Runs one collector pass of every adapter. Returns: the totals. */
CollectTotals collect(Env& env, BatchServer& srv, const Paths& paths, double every) {
  auto t = collect_once(srv.cfg(), adapters::kAdapters, paths.home, every, paths, env.red, env.log);
  REQUIRE_MESSAGE(t, (t ? "" : t.error().message));
  return t.value_or(CollectTotals{});
}

}  // namespace

TEST_CASE("collect_once through a server that runs apply_batch stores what a direct ingest stores") {
  if (!have_curl()) {
    MESSAGE("skipped: no curl here (wine has none)");
    return;
  }
  Env env;
  const Paths paths = temp_paths(env, env.dir.path + "/home");
  make_home(paths.home);
  BatchServer srv(env.log);
  db::Db local = archive(env.log);
  const std::string bad = json::quote(slashes(paths.home) + "/.claude/projects/p/bad.jsonl");

  const CollectTotals c1 = collect(env, srv, paths, 300);
  CHECK(std::format("{} {} {} {}", c1.sources, c1.uploaded, c1.records, c1.failed) == "17 16 39 1");
  CHECK(srv.beats() ==
        std::vector<std::string>{std::format(
            R"({{"sources":17,"uploaded":16,"records":39,"failed":1,"errors":[{{"path":{},"error":{}}}],"every":300}})", bad,
            json::quote(R"(server 500: {"error":")" + std::string(kBadError) + R"("})"))});
  static_cast<void>(pass(env, local, paths.home));  // the totals are not needed: the dumps are compared
  CHECK(dump(srv.db(), paths.home) == dump(local, paths.home));

  change_home(paths.home);
  const CollectTotals c2 = collect(env, srv, paths, 0);
  CHECK(std::format("{} {} {} {}", c2.sources, c2.uploaded, c2.records, c2.failed) == "16 5 13 1");
  static_cast<void>(pass(env, local, paths.home));  // the totals are not needed: the dumps are compared
  CHECK(dump(srv.db(), paths.home) == dump(local, paths.home));
  static_cast<void>(srv.beats());  // this pass's heartbeat is not checked

  // The state file holds every cursor but the failed source's, written like JSON.stringify(state, null, 2).
  auto state = config::load(paths.state_dir, "collector-state.json", nullptr);
  REQUIRE(state);
  CHECK((*state)["cursors"].obj().size() == 16);  // the deleted subagent file's cursor stays, as in TS
  CHECK(!(*state)["cursors"].has(slashes(paths.home) + "/.claude/projects/p/bad.jsonl"));

  // Nothing new: nothing is sent; a refused heartbeat only logs a warning.
  srv.beat_status(404);
  static_cast<void>(env.logs());  // drops the earlier lines: only this pass's warning is checked
  const CollectTotals c3 = collect(env, srv, paths, 60);
  CHECK(c3.uploaded == 0);
  CHECK(c3.failed == 1);
  const auto logs = env.logs();
  CHECK(std::ranges::count(logs, std::string(R"(warn [collect] heartbeat not accepted {"status":404})")) == 1);
}

TEST_CASE("collect_once needs the key, a readable state file and a server URL that parses") {
  Env env;
  Paths paths = temp_paths(env, env.dir.path + "/home");
  const CollectorConfig cfg{"http://127.0.0.1:1", "tok"};
  paths.key_path = env.dir.path + "/missing.key";
  auto t = collect_once(cfg, adapters::kAdapters, paths.home, 0, paths, env.red, env.log);
  REQUIRE(!t);
  CHECK(t.error().message == std::format("no redaction key at {}; run \"transcriptdb setup\" with the server's key first", paths.key_path));
  paths.key_path = env.dir.path + "/key";

  const auto bad_state = fsx::mkdirs(paths.state_dir);
  REQUIRE(bad_state);
  const auto written = fsx::write_file(paths.state_dir + "/collector-state.json", "{");
  REQUIRE(written);
  t = collect_once(cfg, adapters::kAdapters, paths.home, 0, paths, env.red, env.log);
  REQUIRE(!t);
  CHECK(t.error().message.contains("collector-state.json"));

  // An empty home has no sources; the heartbeat URL does not parse, which fails the pass after its log line.
  const auto fixed = fsx::write_file(paths.state_dir + "/collector-state.json", "{\"cursors\":{}}");
  REQUIRE(fixed);
  static_cast<void>(env.logs());  // drops the earlier lines: only this pass's lines are checked
  t = collect_once({"nope", "tok"}, adapters::kAdapters, paths.home, 0, paths, env.red, env.log);
  REQUIRE(!t);
  CHECK(t.error().message.starts_with("url_join: "));
  CHECK(scope_logs(env, "collect") == std::vector<std::string>{R"(info [collect] pass done {"sources":0,"uploaded":0,"records":0,"failed":0,"errors":0})"});
}

TEST_CASE("collect_once fails each source when the state file has no cursors object") {
  Env env;
  const Paths paths = temp_paths(env, env.dir.path + "/home");
  put(paths.home, ".claude/history.jsonl", "{\"a\":1}\n", kT0);
  const auto dir = fsx::mkdirs(paths.state_dir);
  REQUIRE(dir);
  const auto written = fsx::write_file(paths.state_dir + "/collector-state.json", "{\"cursors\":5}");
  REQUIRE(written);
  const auto t = collect_once({"http://127.0.0.1:1", "tok"}, adapters::kAdapters, paths.home, 0, paths, env.red, env.log);
  REQUIRE(t);
  CHECK(t->sources == 1);
  CHECK(t->failed == 1);
  REQUIRE(t->errors.size() == 1);
  CHECK(t->errors[0].error == "collector-state.json has no \"cursors\" object");
}

TEST_CASE("js_message strips the JS error name like e.message") {
  CHECK(js_message("TypeError: null is not an object") == "null is not an object");
  CHECK(js_message("Error: truncated varint") == "truncated varint");
  CHECK(js_message("SQLiteError: UNIQUE constraint failed: x (insert ...)") == "UNIQUE constraint failed: x (insert ...)");
  CHECK(js_message("SyntaxError: JSON Parse error: x") == "JSON Parse error: x");
  CHECK(js_message("TypeError [ERR_INVALID_ARG_TYPE]: The first argument") == "The first argument");
  CHECK(js_message("ENOENT: no such file or directory, stat '/x'") == "ENOENT: no such file or directory, stat '/x'");
  CHECK(js_message("Errors: none") == "Errors: none");
  CHECK(js_message("server 500: {}") == "server 500: {}");
}

TEST_CASE("FifoMutex serves lock() calls in arrival order, so a waiter goes in between two sources") {
  FifoMutex mu;
  std::vector<int> order;  // changed only with mu held
  std::vector<std::jthread> waiters;
  std::unique_lock held(mu);  // declared after waiters: a failed REQUIRE unlocks before the waiters are joined
  for (int i = 0; i < 4; ++i) {
    waiters.emplace_back([&mu, &order, i] {
      const std::scoped_lock hold(mu);
      order.push_back(i);
    });
    const auto queued = static_cast<uint64_t>(i) + 2;  // this thread holds the lock, the waiters so far wait
    for (int n = 0; n < 10000 && mu.queue_length() < queued; ++n) std::this_thread::sleep_for(1ms);  // at most 10 s
    REQUIRE(mu.queue_length() == queued);
  }
  // Like ingest() between two sources: unlock and lock again at once. With std::mutex this thread usually wins.
  held.unlock();
  held.lock();
  CHECK(order == std::vector<int>{0, 1, 2, 3});
  CHECK(mu.queue_length() == 1);
  held.unlock();
  CHECK(mu.queue_length() == 0);
}
