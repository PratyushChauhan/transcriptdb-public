// Tests for the server module: test/flow.test.ts ported, the routes of server.ts, the local ingest loop, a collector
// -> server round trip, and the cli helpers that main.cpp uses. The golden values of the cli helpers come from Bun
// 1.4.4: node:util parseArgs with cli.ts's options, `new URL(target, base).pathname`, cli.ts `fmt`,
// String.prototype.trim and `.replace(/\s+/g, ' ')`, and console.table (also with FORCE_COLOR=1).
#include <doctest/doctest.h>
#include <httplib.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <format>
#include <limits>
#include <list>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "adapters/adapters.hpp"
#include "collect.hpp"
#include "core/config.hpp"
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
#include "flow.hpp"
#include "ingest.hpp"
#include "server.hpp"

using namespace tdb;
using namespace std::chrono_literals;

namespace {

constexpr std::string_view kKeyHex = "132783c1eef81ea7fce2a1eabcaa1222138cad687e5dab610b93ce5644a0e102";
constexpr std::string_view kJson = "application/json;charset=utf-8";
const std::string kGhp = "ghp_" + std::string("a1B2a1B2a1B2a1B2a1B2a1B2a1B2a1B2a1B2");  // a GitHub token shape

/** Sets an environment variable for this process; nullopt removes it. */
void set_env(const std::string& name, const std::optional<std::string>& value) {
#ifdef _WIN32  // _putenv_s updates the CRT and the Win32 environment; an empty value removes the variable
  REQUIRE(_putenv_s(name.c_str(), value.value_or("").c_str()) == 0);
#else
  REQUIRE((value ? ::setenv(name.c_str(), value->c_str(), 1) : ::unsetenv(name.c_str())) == 0);
#endif
}

/** Changes an environment variable and restores it at scope exit. */
class EnvGuard {
 public:
  EnvGuard(std::string name, const std::optional<std::string>& value) : name_(std::move(name)), old_(fsx::env_var(name_)) {
    set_env(name_, value);
  }
  EnvGuard(const EnvGuard&) = delete;
  EnvGuard& operator=(const EnvGuard&) = delete;
  ~EnvGuard() { set_env(name_, old_); }

 private:
  std::string name_;
  std::optional<std::string> old_;
};

/** A temp folder, removed at the end of the test. */
struct TempDir {
  std::string path;
  TempDir() {
    auto d = fsx::make_temp_dir("tdb-server-test-");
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

/** No Sentry DSN, file locations in a temp folder, a debug logger whose lines are kept, and a redactor with kKeyHex. */
struct Env {
  EnvGuard no_dsn{"SENTRY_DSN", std::nullopt};  // like `delete process.env.SENTRY_DSN`
  TempDir dir;
  Paths paths{.home = dir.path + "/home",
              .config_dir = dir.path + "/config",
              .state_dir = dir.path + "/state",
              .dist_dir = dir.path + "/dist",
              .db = dir.path + "/db.sqlite",
              .key_path = dir.path + "/key"};
  Log log{Log::Level::debug};
  bool log_ready = init_log(log, dir.path);
  Redactor red = make_redactor(log, paths.key_path);

  /** Sends log lines to a file (keeps test output clean) and queues them for checks. Returns: true. */
  static bool init_log(Log& log, const std::string& dir) {
    const auto ok = log.to_file(dir + "/log");
    REQUIRE(ok);
    log.enable_queue(100000);
    return true;
  }
  /** Writes the key file and makes the redactor. Returns: the redactor. */
  static Redactor make_redactor(Log& log, const std::string& key_path) {
    const auto ok = fsx::write_file(key_path, kKeyHex);
    REQUIRE(ok);
    auto r = Redactor::create(log, key_path);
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
  /** Returns: the log lines of one scope since the last call. */
  std::vector<std::string> scope_logs(std::string_view scope) {
    std::vector<std::string> out;
    for (std::string& line : logs()) {
      if (line.contains(std::format(" [{}] ", scope))) out.push_back(std::move(line));
    }
    return out;
  }
  /** Waits up to 60 s for a log line that contains `text`. Returns: whether one came. */
  bool wait_for(std::string_view text) {
    for (int i = 0; i < 6000; ++i) {
      for (const std::string& line : logs()) {
        if (line.contains(text)) return true;
      }
      std::this_thread::sleep_for(10ms);
    }
    return false;
  }
};

/** Writes a file, creating its folders. */
void put(const std::string& path, std::string_view data) {
  const auto dir = fsx::mkdirs(path.substr(0, path.rfind('/')));
  REQUIRE(dir);
  const auto ok = fsx::write_file(path, data);
  REQUIRE(ok);
}

/** Opens an archive. Args: path: A file or ":memory:". Returns: the archive. */
db::Db archive(Log& log, const std::string& path) {
  auto d = db::open_archive(path, log);
  REQUIRE(d);
  return std::move(*d);
}

/** Starts a server on a free port of 127.0.0.1. Args: every: Seconds between local passes. Returns: the server. */
Server start(Env& env, db::Db& d, double every) {
  auto s = Server::start(d, ServeOptions{.port = 0, .host = "127.0.0.1", .every = every}, env.paths, env.red, env.log);
  REQUIRE_MESSAGE(s, (s ? "" : s.error().message));
  static_cast<void>(env.logs());  // `[serve] listening` and Sentry's `off`
  return std::move(*s);
}

/** Parses JSON the test knows is valid. Returns: the value. */
json::Value parse(std::string_view s) {
  auto v = json::parse(s);
  REQUIRE_MESSAGE(v, s);
  return v.value_or(json::Value());
}

/** Returns: the value as JSON text. */
std::string js(const json::Value& v) { return json::stringify(v).value_or("undefined"); }

/** Runs a query. Returns: each row as JSON text. */
std::vector<std::string> rows(db::Db& d, std::string_view sql) {
  auto st = d.prepare(sql);
  REQUIRE_MESSAGE(st, sql);
  const auto all = all_rows(*st);
  REQUIRE(all);
  std::vector<std::string> out;
  for (const json::Value& r : all.value_or(json::Array{})) out.push_back(js(r));
  return out;
}

/** One HTTP response (status -1 when the request failed). */
struct Reply {
  int status = -1;
  std::string type;
  std::string body;
  std::string disposition;
};

/** Sends a request with the target as it is (no client-side encoding). Returns: the response. */
Reply send(int port, std::string_view method, const std::string& target, const std::string& body = "",
           const httplib::Headers& headers = {}) {
  httplib::Client cli("127.0.0.1", port);
  cli.set_path_encode(false);
  cli.set_read_timeout(60s);
  const httplib::Result r = method == "GET"    ? cli.Get(target, headers)
                            : method == "HEAD" ? cli.Head(target, headers)
                                               : cli.Post(target, headers, body, "application/json");
  if (!r) return {};
  return {r->status, r->get_header_value("Content-Type"), r->body, r->get_header_value("Content-Disposition")};
}

/** Returns: the response to a GET. */
Reply get(int port, const std::string& target) { return send(port, "GET", target); }

/** Posts a body with `Authorization: Bearer <token>` (no header when the token is empty). Returns: the response. */
Reply post(int port, const std::string& target, const std::string& body, const std::string& token) {
  httplib::Headers h;
  if (!token.empty()) h.emplace("Authorization", "Bearer " + token);
  return send(port, "POST", target, body, h);
}

/** Returns: the one machine of a flow snapshot with this host (an undefined value when there is none). */
json::Value machine(const json::Value& flow, std::string_view host) {
  for (const json::Value& m : flow["machines"].arr()) {
    if (m["host"].str() == host) return m;
  }
  return {};
}

/** Returns: a history batch with one record `{"a":1}` (test/flow.test.ts). */
std::string history_batch() {
  return std::format(R"({{"os":"darwin","source":{{"adapter":"history","kind":"jsonl","path":"/h.jsonl"}},)"
                     R"("records":[{{"key":"0","seq":0,"data":"{}","hits":[]}}],"cursor":{{"off":8}},"final":true}})",
                     text::base64_encode(R"({"a":1})"));
}

}  // namespace

// ---- test/flow.test.ts ----

TEST_CASE("heartbeats and uploads show up in the flow view data") {
  Env env;
  const auto token = config::add_token(env.paths, "mac");
  REQUIRE(token);
  db::Db d = archive(env.log, ":memory:");
  Server server = start(env, d, 0);
  const int port = server.port();
  CHECK(post(port, "/v1/heartbeat", "{}", "").status == 401);
  CHECK(post(port, "/v1/ingest", history_batch(), *token).status == 200);
  const auto first = rows(d, "select last_seen_at t from source_files");
  std::this_thread::sleep_for(5ms);
  CHECK(post(port, "/v1/ingest", history_batch(), *token).status == 200);  // same record again: nothing new stored
  CHECK(rows(d, "select last_seen_at t from source_files") == first);
  const std::string pass = R"({"every":300,"sources":3,"uploaded":1,"records":1,"failed":1,"errors":[{"path":"/x.db","error":"locked"}]})";
  CHECK(post(port, "/v1/heartbeat", pass, *token).status == 200);

  const json::Value flow = parse(get(port, "/v1/flow").body);
  const json::Value mac = machine(flow, "mac");
  CHECK(mac["os"].str() == "darwin");
  CHECK(mac["pass"]["every"].num() == 300);
  CHECK(mac["pass"]["failed"].num() == 1);
  CHECK(js(mac["pass"]["errors"]) == R"([{"path":"/x.db","error":"locked"}])");
  REQUIRE(mac["adapters"].arr().size() == 1);
  CHECK(mac["adapters"][0]["name"].str() == "history");
  CHECK(mac["adapters"][0]["files"].num() == 1);
  CHECK(mac["adapters"][0]["records1h"].num() == 1);
  CHECK(flow["archive"]["records"].num() == 1);
  CHECK(flow["archive"]["chunks"].num() == 1);
  CHECK(js(flow["server"]["sentry"]) == "false");
  CHECK(flow["uploads"]["records1h"].num() == 1);
  CHECK(js(flow["uploads"]["errors"]) == "[]");
  CHECK(get(port, "/").body.contains("transcriptdb <span>flow</span>"));
}

// ---- routes ----

TEST_CASE("health, the flow page, dist files and 404 answer like server.ts") {
  Env env;
  put(env.paths.dist_dir + "/transcriptdb-linux-x64", "BIN");
  put(env.paths.dist_dir + "/transcriptdb-windows-x64.exe", "EXE");
  put(env.paths.dist_dir + "/sub/x", "X");
  db::Db d = archive(env.log, env.paths.db);
  Server server = start(env, d, 0);
  const int port = server.port();

  const Reply health = get(port, "/v1/health?x=1");
  CHECK(health.status == 200);
  CHECK(health.type == kJson);
  CHECK(health.body == std::format(R"({{"ok":true,"version":"{}"}})", TDB_VERSION));
  CHECK(get(port, "/v1/./health").status == 200);  // dot segments resolve as in `new URL(req.url)`
  CHECK(get(port, "/v1/x/..\\health").status == 200);
  const Reply page = get(port, "/");
  CHECK(page.status == 200);
  CHECK(page.type == "text/html; charset=utf-8");
  CHECK(page.body == kFlowHtml);
  const Reply missing = get(port, "/nope");
  CHECK(missing.status == 404);
  CHECK(missing.type == kJson);
  CHECK(missing.body == R"({"error":"not found"})");
  CHECK(send(port, "HEAD", "/v1/health").status == 404);  // TS routes GET only

  const Reply bin = get(port, "/v1/dist/transcriptdb-linux-x64");
  CHECK(bin.status == 200);
  CHECK(bin.body == "BIN");
  CHECK(bin.type == "application/octet-stream");
  CHECK(bin.disposition == R"(filename="transcriptdb-linux-x64")");
  const Reply exe = get(port, "/v1/dist/transcriptdb-windows-x64.exe");
  CHECK(exe.body == "EXE");
  CHECK(exe.type == "application/x-msdownload");
  const Reply head = send(port, "HEAD", "/v1/dist/transcriptdb-linux-x64");
  CHECK(head.status == 200);
  CHECK(head.body.empty());
  for (const std::string target : {"/v1/dist/missing", "/v1/dist/sub", "/v1/dist/", "/v1/dist/sub%2Fx", "/v1/dist/..%2Fdb.sqlite",
                                   "/v1/dist/sub/x", "/v1/dist/../../db.sqlite"}) {
    CAPTURE(target);
    const Reply r = get(port, target);
    CHECK(r.status == 404);
    CHECK(r.body == R"({"error":"not found"})");
  }
}

TEST_CASE("an onboarding script is served once, then refused; both log the client IP") {
  Env env;
  db::Db d = archive(env.log, ":memory:");
  Server server = start(env, d, 0);
  const auto code = config::create_onboarding(env.paths, "pc", "http://srv:7745", kKeyHex);
  REQUIRE(code);
  static_cast<void>(env.logs());  // drops the start-up lines: only the onboarding lines are checked
  const Reply sh = get(server.port(), "/v1/onboard/" + *code + ".sh");
  CHECK(sh.status == 200);
  CHECK(sh.type == "text/plain");
  CHECK(sh.body.contains("http://srv:7745"));
  const Reply ps1 = get(server.port(), "/v1/onboard/" + *code + ".ps1");  // fetching one variant deletes both
  CHECK(ps1.status == 404);
  CHECK(ps1.type == kJson);
  CHECK(ps1.body == R"({"error":"not found or expired"})");
  CHECK(get(server.port(), "/v1/onboard/nope.sh").status == 404);
  CHECK(env.scope_logs("serve") == std::vector<std::string>{
                                        R"(info [serve] onboarding script served (now deleted) {"ip":"127.0.0.1"})",
                                        R"(info [serve] onboarding request refused {"ip":"127.0.0.1"})",
                                        R"(info [serve] onboarding request refused {"ip":"127.0.0.1"})"});
}

TEST_CASE("uploads need a known Bearer token; a bad one gets 401 and a warning") {
  Env env;
  const auto token = config::add_token(env.paths, "mac");
  REQUIRE(token);
  db::Db d = archive(env.log, ":memory:");
  Server server = start(env, d, 0);
  const int port = server.port();
  const Reply bad = post(port, "/v1/ingest", history_batch(), "nope");
  CHECK(bad.status == 401);
  CHECK(bad.type == kJson);
  CHECK(bad.body == R"({"error":"unauthorized"})");
  CHECK(post(port, "/v1/heartbeat", "{}", "").status == 401);
  CHECK(post(port, "/nope", "{}", "").status == 401);  // any POST needs the token, as in TS
  CHECK(post(port, "/nope", "{}", *token).status == 404);
  CHECK(send(port, "GET", "/v1/ingest").status == 404);
  // /^Bearer\s+/i: any case, any JS white space; Bun reads the header as Latin-1: byte A0 is a NBSP, UTF-8 C2 A0 is "Â" + NBSP.
  for (const std::string scheme : {"bEaReR \t", "Bearer\xa0"}) {
    CHECK(send(port, "POST", "/v1/heartbeat", R"({"errors":[]})", {{"Authorization", scheme + *token}}).status == 200);
  }
  CHECK(send(port, "POST", "/v1/heartbeat", R"({"errors":[]})", {{"Authorization", "Bearer\xc2\xa0" + *token}}).status == 401);
  CHECK(env.scope_logs("serve") ==
        std::vector<std::string>{R"(warn [serve] rejected request: unknown token {"path":"/v1/ingest","ip":"127.0.0.1"})",
                                 R"(warn [serve] rejected request: unknown token {"path":"/v1/heartbeat","ip":"127.0.0.1"})",
                                 R"(warn [serve] rejected request: unknown token {"path":"/nope","ip":"127.0.0.1"})",
                                 R"(warn [serve] rejected request: unknown token {"path":"/v1/heartbeat","ip":"127.0.0.1"})"});
  // server.json is read on each request: a token added now works at once.
  const auto later = config::add_token(env.paths, "pc");
  REQUIRE(later);
  CHECK(post(port, "/v1/heartbeat", R"({"errors":[]})", *later).status == 200);
}

TEST_CASE("heartbeats: the pass is kept, 10 collector errors are logged, a bad body is 500 like TS") {
  Env env;
  const auto token = config::add_token(env.paths, "mac");
  REQUIRE(token);
  db::Db d = archive(env.log, ":memory:");
  Server server = start(env, d, 0);
  const int port = server.port();
  json::Array errors;
  for (int i = 0; i < 12; ++i) errors.push_back(json::object({{"path", std::format("/p{}", i)}, {"error", "e"}}));
  const Reply ok = post(port, "/v1/heartbeat", js(json::object({{"every", 60.0}, {"failed", 12.0}, {"errors", errors}})), *token);
  CHECK(ok.status == 200);
  CHECK(ok.type == kJson);
  CHECK(ok.body == R"({"ok":true})");
  const auto logs = env.scope_logs("collect");
  REQUIRE(logs.size() == 10);
  CHECK(logs[0] == R"(error [collect] source failed on collector {"host":"mac","path":"/p0","error":"e"})");
  // `{host, ...e}` spreads arrays and strings by index; JSON puts integer keys first, as JS objects order them.
  CHECK(post(port, "/v1/heartbeat", R"({"errors":[["a"],"xy",null,5]})", *token).status == 200);
  CHECK(env.scope_logs("collect") == std::vector<std::string>{
                                         R"(error [collect] source failed on collector {"0":"a","host":"mac"})",
                                         R"(error [collect] source failed on collector {"0":"x","1":"y","host":"mac"})",
                                         R"(error [collect] source failed on collector {"host":"mac"})",
                                         R"(error [collect] source failed on collector {"host":"mac"})"});
  // More `{host, ...e}` cases, golden from Bun 1.4.4 (`JSON.stringify({host, ...e})`): a string spreads UTF-16 code
  // units; integer-like keys come first in ascending order, then host (e.host sets its value, not its place).
  CHECK(post(port, "/v1/heartbeat",
             R"({"errors":["xy","","a\ud83d\ude00b","\u00e9\n\"",[],["a"],[1,[2],{"k":3},null,true],)"
             R"(["a","b","c","d","e","f","g","h","i","j","k","l"],)"
             R"({"b":1,"2":2,"1":1,"a":0,"10":3,"01":4,"4294967295":5,"4294967294":6,"-1":7,"1.5":8,"0":9},)"
             R"({"path":"/p","host":"evil","error":"e"}]})",
             *token).status == 200);
  CHECK(post(port, "/v1/heartbeat",
             R"({"errors":[{"3":"x","error":"e","host":null},{"host":{"n":1}},{"__proto__":{"a":1},"x":1},)"
             R"({"a":1,"a":2,"b":3,"host":"h1","host":"h2"},null,5,true,false]})",
             *token).status == 200);
  CHECK(env.scope_logs("collect") == std::vector<std::string>{
      R"(error [collect] source failed on collector {"0":"x","1":"y","host":"mac"})",
      R"(error [collect] source failed on collector {"host":"mac"})",
      R"(error [collect] source failed on collector {"0":"a","1":"\ud83d","2":"\ude00","3":"b","host":"mac"})",
      R"(error [collect] source failed on collector {"0":"é","1":"\n","2":"\"","host":"mac"})",
      R"(error [collect] source failed on collector {"host":"mac"})",
      R"(error [collect] source failed on collector {"0":"a","host":"mac"})",
      R"(error [collect] source failed on collector {"0":1,"1":[2],"2":{"k":3},"3":null,"4":true,"host":"mac"})",
      R"(error [collect] source failed on collector {"0":"a","1":"b","2":"c","3":"d","4":"e","5":"f","6":"g","7":"h","8":"i","9":"j","10":"k","11":"l","host":"mac"})",
      R"(error [collect] source failed on collector {"0":9,"1":1,"2":2,"10":3,"4294967294":6,"host":"mac","b":1,"a":0,"01":4,"4294967295":5,"-1":7,"1.5":8})",
      R"(error [collect] source failed on collector {"host":"evil","path":"/p","error":"e"})",
      R"(error [collect] source failed on collector {"3":"x","host":null,"error":"e"})",
      R"(error [collect] source failed on collector {"host":{"n":1}})",
      R"(error [collect] source failed on collector {"host":"mac","__proto__":{"a":1},"x":1})",
      R"(error [collect] source failed on collector {"host":"h2","a":2,"b":3})",
      R"(error [collect] source failed on collector {"host":"mac"})",
      R"(error [collect] source failed on collector {"host":"mac"})",
      R"(error [collect] source failed on collector {"host":"mac"})",
      R"(error [collect] source failed on collector {"host":"mac"})",
  });

  const std::vector<std::pair<std::string, std::string>> bad{
      {"{}", R"j({"error":"undefined is not an object (evaluating 'p.errors.slice')"})j"},
      {"null", R"j({"error":"undefined is not an object (evaluating 'p.errors.slice')"})j"},
      {R"({"errors":null})", R"j({"error":"null is not an object (evaluating 'p.errors.slice')"})j"},
      {R"({"errors":5})", R"j({"error":"p.errors.slice is not a function. (In 'p.errors.slice(0, 10)', 'p.errors.slice' is undefined)"})j"},
  };
  for (const auto& [body, want] : bad) {
    CAPTURE(body);
    const Reply r = post(port, "/v1/heartbeat", body, *token);
    CHECK(r.status == 500);
    CHECK(r.type == kJson);
    CHECK(r.body == want);
  }
  const auto failed = env.scope_logs("serve");
  REQUIRE(failed.size() == 4);
  CHECK(failed[0] == R"j(error [serve] request failed {"path":"/v1/heartbeat","error":"TypeError: undefined is not an object (evaluating 'p.errors.slice')"})j");
  // The pass is kept even when the checks fail (TS sets it first).
  CHECK(post(port, "/v1/ingest", history_batch(), *token).status == 200);
  const json::Value flow = parse(get(port, "/v1/flow").body);
  CHECK(machine(flow, "mac")["pass"]["errors"].num() == 5);
  CHECK(machine(flow, "mac")["pass"]["at"].is_number());
}

TEST_CASE("batches: zstd bodies, errors as 500 JSON, failed known adapters in the flow view") {
  Env env;
  const auto token = config::add_token(env.paths, "mac");
  REQUIRE(token);
  db::Db d = archive(env.log, ":memory:");
  Server server = start(env, d, 0);
  const int port = server.port();
  const auto z = zstd::compress(history_batch(), 3);
  REQUIRE(z);
  const httplib::Headers zh{{"Authorization", "Bearer " + *token}, {"x-tdb-encoding", "zstd"}};
  const Reply stored = send(port, "POST", "/v1/ingest", z.value_or(""), zh);
  CHECK(stored.status == 200);
  CHECK(stored.type == kJson);
  CHECK(parse(stored.body)["added"].num() == 1);
  CHECK(env.scope_logs("serve") ==
        std::vector<std::string>{std::format(R"(info [serve] batch stored {{"host":"mac","adapter":"history","path":"/h.jsonl","final":true,{}}})",
                                             stored.body.substr(1, stored.body.size() - 2))});
  CHECK(send(port, "POST", "/v1/ingest", "not zstd", zh).status == 500);

  const std::string src = R"("source":{"adapter":"history","kind":"jsonl","path":"/h.jsonl"})";
  const std::vector<std::pair<std::string, std::string>> bad{
      {"null", R"j({"error":"null is not an object (evaluating 'b.source')"})j"},
      {"{}", R"j({"error":"undefined is not an object (evaluating 'b.source.adapter')"})j"},
      {R"({"source":{"adapter":"nope"}})", R"({"error":"unknown adapter nope"})"},
      {"{\"os\":\"linux\"," + src + ",\"records\":null}", R"j({"error":"null is not an object (evaluating 'r of b.records')"})j"},
  };
  for (const auto& [body, want] : bad) {
    CAPTURE(body);
    const Reply r = post(port, "/v1/ingest", body, *token);
    CHECK(r.status == 500);
    CHECK(r.type == kJson);
    CHECK(r.body == want);
  }
  CHECK(post(port, "/v1/ingest", "\xef\xbb\xbf{}", *token).body.starts_with(R"({"error":"JSON Parse error: )"));  // BOM kept
  // Only the failure of a known adapter is an upload error in the flow view (the others throw before `.catch`).
  const json::Value flow = parse(get(port, "/v1/flow").body);
  REQUIRE(flow["uploads"]["errors"].arr().size() == 1);
  CHECK(flow["uploads"]["errors"][0]["adapter"].str() == "history");
  CHECK(flow["uploads"]["errors"][0]["error"].str() == "null is not an object (evaluating 'r of b.records')");
  CHECK(flow["uploads"]["batches1h"].num() == 1);
}

// ---- lifecycle ----

TEST_CASE("idle keep-alive connections wait in httplib's event loop, not on the workers") {
  Env env;
  db::Db d = archive(env.log, ":memory:");
  Server server = start(env, d, 0);
  const auto t0 = std::chrono::steady_clock::now();
  std::list<httplib::Client> idle;  // more than the 32 workers; each keeps its connection after one request
  for (int i = 0; i < 40; ++i) {
    httplib::Client& c = idle.emplace_back("127.0.0.1", server.port());
    c.set_keep_alive(true);
    const httplib::Result r = c.Get("/v1/health");
    REQUIRE(r);
    CHECK(r->status == 200);
  }
  CHECK(get(server.port(), "/v1/health").status == 200);
  CHECK(std::chrono::steady_clock::now() - t0 < 5s);  // a pinned worker is free only after its 10 s idle timeout
}

TEST_CASE("a second server on the same port fails like Bun; wait returns after stop") {
  Env env;
  db::Db d = archive(env.log, ":memory:");
  Server first = start(env, d, 0);
  const auto second = Server::start(d, ServeOptions{.port = first.port(), .host = "127.0.0.1", .every = 0}, env.paths, env.red, env.log);
  REQUIRE(!second);
  CHECK(second.error().message == std::format("Failed to start server. Is port {} in use?", first.port()));
  std::jthread stopper([&first] {
    std::this_thread::sleep_for(50ms);
    first.stop();
  });
  CHECK(first.wait());
  first.stop();  // a second stop is fine
  CHECK(get(first.port(), "/v1/health").status == -1);
}

TEST_CASE("the local ingest loop stores this machine's records, shows its pass and stops at once") {
  Env env;
  put(env.paths.home + "/.claude/history.jsonl", "{\"display\":\"hi\"}\n");
  db::Db d = archive(env.log, env.paths.db);  // a file: /v1/flow reads through its own read-only connection
  const auto t0 = std::chrono::steady_clock::now();
  {
    Server server = start(env, d, 3600);
    REQUIRE(env.wait_for("local ingest pass recorded"));
    const json::Value flow = parse(get(server.port(), "/v1/flow").body);
    REQUIRE(flow["machines"].arr().size() == 1);
    const json::Value& m = flow["machines"][0];
    CHECK(m["host"].str() == fsx::hostname());
    CHECK(m["pass"]["every"].num() == 3600);
    CHECK(m["pass"]["sources"].num() == 1);
    CHECK(m["pass"]["records"].num() == 1);
    CHECK(m["pass"]["failed"].num() == 0);
    CHECK(js(m["pass"]["errors"]) == "[]");
    CHECK(m["adapters"][0]["name"].str() == "history");
    CHECK(m["adapters"][0]["records1h"].num() == 1);
    CHECK(flow["archive"]["records"].num() == 1);
    CHECK(flow["archive"]["bytes"].num() > 0);
  }
  CHECK(std::chrono::steady_clock::now() - t0 < 50s);  // the loop does not sleep out its hour
}

// ---- collector -> server ----

namespace {

/** Whether curl can run here (wine has no curl.exe). */
bool have_curl() {
  const auto r = proc::run({"curl", "--version"}, {}, 30s);
  return r && r->code == 0;
}

/** Returns: what an archive holds, without times: records, redactions, sessions, messages and parts. */
std::vector<std::string> content(db::Db& d) {
  std::vector<std::string> out;
  for (const std::string_view sql : {
           "select f.adapter, f.kind, f.path, f.cursor, r.key, r.seq, hex(r.sha256) h, r.len, r.redaction_version v "
           "from records r join source_files f on f.id = r.source_file_id order by f.path, r.seq, r.key",
           "select r.key, x.rule, x.tag from redactions x join records r on r.id = x.record_id order by 1, 2, 3",
           "select agent, external_id, title, model, cwd, started_at from sessions order by agent, external_id",
           "select role, model, created_at, usage from messages order by created_at, role",
           "select kind, tool_name, text, data from parts order by kind, text, data"}) {
    for (std::string& r : rows(d, sql)) out.push_back(std::move(r));
  }
  return out;
}

}  // namespace

TEST_CASE("a collector uploads through the server and the archive holds what a direct ingest stores") {
  if (!have_curl()) {
    MESSAGE("skipped: no curl here (wine has none)");
    return;
  }
  Env env;
  const std::string& h = env.paths.home;
  put(h + "/.claude/projects/p/s1.jsonl",
      R"({"type":"summary","summary":"first summary","sessionId":"s1","cwd":"/w","gitBranch":"main","version":"2.0"}
{"type":"user","uuid":"u1","parentUuid":null,"timestamp":"2025-01-02T03:04:05.678Z","message":{"role":"user","content":"hello, my token is )" +
          kGhp + R"("}}
{"type":"assistant","uuid":"u2","parentUuid":"u1","timestamp":"2025-01-02T03:04:06Z","message":{"role":"assistant","model":"claude-x","content":[{"type":"text","text":"hi there"},{"type":"tool_use","id":"t1","name":"Bash","input":{"command":"ls"}}]}}
)");
  put(h + "/.codex/sessions/2025/01/02/rollout-a.jsonl",
      R"({"timestamp":"2025-01-02T03:04:05Z","type":"session_meta","payload":{"id":"cx1","cwd":"/w","cli_version":"0.5","originator":"cli"}}
{"timestamp":"2025-01-02T03:04:07Z","type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"hi"}]}}
)");
  put(h + "/.claude/history.jsonl", "{\"display\":\"hi\"}\n{\"display\":\"again\"}\n");
  const auto token = config::add_token(env.paths, "pc");
  REQUIRE(token);
  db::Db served = archive(env.log, env.paths.db);
  Server server = start(env, served, 0);
  const CollectorConfig cfg{std::format("http://127.0.0.1:{}", server.port()), *token};

  const auto t = collect_once(cfg, adapters::kAdapters, h, 300, env.paths, env.red, env.log);
  REQUIRE_MESSAGE(t, (t ? "" : t.error().message));
  CHECK(std::format("{} {} {} {}", t->sources, t->uploaded, t->records, t->failed) == "3 3 7 0");
  db::Db local = archive(env.log, ":memory:");
  FifoMutex mu;
  const auto direct = ingest(local, adapters::kAdapters, h, env.red, env.log, mu);
  REQUIRE(direct);
  CHECK(direct->added == t->records);
  CHECK(content(served) == content(local));
  CHECK(rows(served, "select count(*) n from redactions") == std::vector<std::string>{R"({"n":1})"});

  // The heartbeat is the pass of the token's host.
  const json::Value flow = parse(get(server.port(), "/v1/flow").body);
  const json::Value pc = machine(flow, "pc");
  CHECK(rows(served, "select os from machines") == rows(local, "select os from machines"));  // the collector's platform
  CHECK(js(pc["pass"]).starts_with(R"({"sources":3,"uploaded":3,"records":7,"failed":0,"errors":[],"every":300,"at":)"));
  CHECK(pc["adapters"].arr().size() == 3);
  CHECK(flow["uploads"]["records1h"].num() == 7);

  // Nothing new: nothing is sent.
  const auto again = collect_once(cfg, adapters::kAdapters, h, 0, env.paths, env.red, env.log);
  REQUIRE(again);
  CHECK(again->uploaded == 0);
  CHECK(content(served) == content(local));
}

// ---- cli helpers (golden values from Bun) ----

namespace {

/** Returns: parse_args's result as the golden script printed it: "k=v ... | positionals", or "ERR <message>". */
std::string render(const std::vector<std::string>& args) {
  const auto a = cli::parse_args(args);
  if (!a) return "ERR " + a.error().message;
  const std::vector<std::pair<std::string_view, std::optional<std::string>>> texts{
      {"db", a->db},     {"adapter", a->adapter}, {"home", a->home},     {"limit", a->limit},
      {"port", a->port}, {"host", a->host},       {"every", a->every},   {"server", a->server},
      {"token", a->token}, {"key", a->key},       {"log", a->log}};
  std::string out;
  for (const auto& [k, v] : texts) {
    if (v) out += std::format("{}={} ", k, *v);
  }
  if (a->help) out += "help=true ";
  if (a->force) out += "force=true ";
  if (a->dry_run) out += "dry-run=true ";
  out += "|";
  for (const std::string& p : a->positionals) out += " " + p;
  return out;
}

struct ArgCase {
  std::vector<std::string> args;
  std::string_view want;
};

}  // namespace

TEST_CASE("parse_args matches node:util parseArgs with cli.ts's options") {
  const std::vector<ArgCase> cases{
    {{"ingest", "--db", "x"}, "db=x | ingest"},
    {{"--db"}, "ERR Option '--db <value>' argument missing"},
    {{"--db", "-x"}, "ERR Option '--db' argument is ambiguous.\nDid you forget to specify the option argument for '--db'?\nTo specify an option argument starting with a dash use '--db=-XYZ'."},
    {{"--db=-x"}, "db=-x |"},
    {{"-h"}, "help=true |"},
    {{"-hh"}, "help=true |"},
    {{"-x"}, "ERR Unknown option '-x'. To specify a positional argument starting with a '-', place it at the end of the command after '--', as in '-- \"-x\""},
    {{"--foo"}, "ERR Unknown option '--foo'. To specify a positional argument starting with a '-', place it at the end of the command after '--', as in '-- \"--foo\""},
    {{"--force=1"}, "ERR Option '--force' does not take an argument"},
    {{"--", "--db", "x"}, "| --db x"},
    {{"-"}, "| -"},
    {{"--db", "--force"}, "ERR Option '--db' argument is ambiguous.\nDid you forget to specify the option argument for '--db'?\nTo specify an option argument starting with a dash use '--db=-XYZ'."},
    {{"a", "-5"}, "ERR Unknown option '-5'. To specify a positional argument starting with a '-', place it at the end of the command after '--', as in '-- \"-5\""},
    {{"--help=false"}, "ERR Option '-h, --help' does not take an argument"},
    {{"-h", "x"}, "help=true | x"},
    {{"-dh"}, "ERR Unknown option 'd'. To specify a positional argument starting with a '-', place it at the end of the command after '--', as in '-- \"d\""},
    {{"--db", "x", "--db", "y"}, "db=y |"},
    {{"--dry-run", "--force"}, "force=true dry-run=true |"},
    {{"--db="}, "db= |"},
    {{"---x"}, "ERR Unknown option '---x'. To specify a positional argument starting with a '-', place it at the end of the command after '--', as in '-- \"---x\""},
    {{"--=x"}, "ERR Unknown option '--=x'. To specify a positional argument starting with a '-', place it at the end of the command after '--', as in '-- \"--=x\""},
    {{"--DB", "x"}, "ERR Unknown option '--DB'. To specify a positional argument starting with a '-', place it at the end of the command after '--', as in '-- \"--DB\""},
    {{"search", "a", "b", "--limit", "5"}, "limit=5 | search a b"},
    {{"--db", "-"}, "db=- |"},
    {{"--db", "--"}, "ERR Option '--db' argument is ambiguous.\nDid you forget to specify the option argument for '--db'?\nTo specify an option argument starting with a dash use '--db=-XYZ'."},
    {{"-h=1"}, "ERR Unknown option '='. To specify a positional argument starting with a '-', place it at the end of the command after '--', as in '-- \"=\""},
    {{"--foo=1"}, "ERR Unknown option '--foo'. To specify a positional argument starting with a '-', place it at the end of the command after '--', as in '-- \"--foo\""},
    {{"-xyz"}, "ERR Unknown option 'x'. To specify a positional argument starting with a '-', place it at the end of the command after '--', as in '-- \"x\""},
    {{"--a=b=c"}, "ERR Unknown option '--a'. To specify a positional argument starting with a '-', place it at the end of the command after '--', as in '-- \"--a\""},
    {{"--h"}, "ERR Unknown option '--h'. To specify a positional argument starting with a '-', place it at the end of the command after '--', as in '-- \"--h\""},
    {{"-é"}, "ERR Unknown option '-é'. To specify a positional argument starting with a '-', place it at the end of the command after '--', as in '-- \"-é\""},
    {{"--force=", "x"}, "ERR Option '--force' does not take an argument"},
    {{"--=a=b"}, "ERR Unknown option '--=a=b'. To specify a positional argument starting with a '-', place it at the end of the command after '--', as in '-- \"--=a=b\""},
    {{"serve", "--port=0", "--every", "0", "--host", "::1"}, "port=0 host=::1 every=0 | serve"},
    {{"setup", "--server", "https://h:7745", "--token", "tdb_x", "--key", "ab", "--force"}, "server=https://h:7745 token=tdb_x key=ab force=true | setup"},
    {{"", "x"}, "|  x"},
    {{"--log", "-"}, "log=- |"},
    {{"-hx"}, "ERR Unknown option 'x'. To specify a positional argument starting with a '-', place it at the end of the command after '--', as in '-- \"x\""},
  };
  for (const ArgCase& c : cases) {
    CAPTURE(c.want);
    CHECK(render(c.args) == c.want);
  }
}

TEST_CASE("url_pathname matches new URL(target, base).pathname") {
  const std::vector<std::pair<std::string_view, std::string_view>> cases{
      {"/", "/"},
      {"/v1/health", "/v1/health"},
      {"/v1/health?x=1", "/v1/health"},
      {"/v1/dist/a/../x", "/v1/dist/x"},
      {"/v1/dist/..", "/v1/"},
      {"/v1/dist/%2e%2e", "/v1/"},
      {"/v1/dist/%2E.", "/v1/"},
      {"/v1/dist/.", "/v1/dist/"},
      {"/v1/./ingest", "/v1/ingest"},
      {"/v1//x", "/v1//x"},
      {"/a\\b", "/a/b"},
      {"/v1/dist/..%2Fx", "/v1/dist/..%2Fx"},
      {"/../../x", "/x"},
      {"/a/b/../../..", "/"},
      {"/x/%2e/y", "/x/y"},
      {"/x/.hidden", "/x/.hidden"},
      {"/x/...", "/x/..."},
      {"/v1/onboard/abc.sh#frag", "/v1/onboard/abc.sh"},
      {"/%7e", "/%7e"},
      {"http://h:1/a/../b?x", "/b"},
  };
  for (const auto& [target, want] : cases) {
    CAPTURE(target);
    CHECK(detail::url_pathname(target) == want);
  }
}

TEST_CASE("size_text matches cli.ts fmt (toFixed rounding)") {
  const std::vector<std::pair<double, std::string_view>> cases{
      {0, "0.0 MB"},
      {1, "0.0 MB"},
      {52428, "0.0 MB"},
      {52429, "0.1 MB"},
      {1310720, "1.3 MB"},
      {1048575, "1.0 MB"},
      {1048576 * 1023.95, "1024.0 MB"},
      {1073741823, "1024.0 MB"},
      {1073741824, "1.00 GB"},
      {1.005 * 1073741824, "1.00 GB"},
      {1.125 * 1073741824, "1.13 GB"},
      {0x1p40 + 5368709, "1024.00 GB"},
      {123456789012, "114.98 GB"},
      {std::numeric_limits<double>::quiet_NaN(), "NaN MB"},
  };
  for (const auto& [bytes, want] : cases) {
    CAPTURE(bytes);
    CHECK(cli::size_text(bytes) == want);
  }
}

TEST_CASE("js_trim and squash_space use the JS white space set") {
  struct Case {
    std::string_view in;
    std::string_view trimmed;
    std::string_view squashed;
  };
  const std::vector<Case> cases{
      {"  a  ", "a", " a "},
      {"\u00a0\ufeffx\u2028", "x", " x "},
      {"\t\n", "", " "},
      {"a  b\t\n c\u3000d", "a  b\t\n c\u3000d", "a b c d"},
      {"", "", ""},
      {"x", "x", "x"},
      {" \u00e9 ", "\u00e9", " \u00e9 "},
      {"\u200b a \u200b", "\u200b a \u200b", "\u200b a \u200b"},  // U+200B is not white space
  };
  for (const Case& c : cases) {
    CAPTURE(c.in);
    CHECK(text::js_trim(c.in) == c.trimmed);
    CHECK(cli::squash_space(c.in) == c.squashed);
  }
}

TEST_CASE("table matches Bun's console.table, plain and colored") {
  const json::Value stats = parse(
      R"([{"adapter":"claude","files":12,"records":1234,"raw_bytes":"1.5 MB","sessions":3,"messages":null},)"
      R"({"adapter":"cursor-cli","files":1,"records":5,"raw_bytes":"0.0 MB","sessions":0,"messages":1.5}])");
  CHECK(cli::table(stats.arr(), false) == R"(┌───┬────────────┬───────┬─────────┬───────────┬──────────┬──────────┐
│   │ adapter    │ files │ records │ raw_bytes │ sessions │ messages │
├───┼────────────┼───────┼─────────┼───────────┼──────────┼──────────┤
│ 0 │ claude     │ 12    │ 1234    │ 1.5 MB    │ 3        │ null     │
│ 1 │ cursor-cli │ 1     │ 5       │ 0.0 MB    │ 0        │ 1.5      │
└───┴────────────┴───────┴─────────┴───────────┴──────────┴──────────┘
)");
  CHECK(cli::table(stats.arr(), true) ==
        "┌───┬────────────┬───────┬─────────┬───────────┬──────────┬──────────┐\n"
        "│ \x1b[0m\x1b[1m \x1b[0m │ \x1b[0m\x1b[1madapter\x1b[0m    │ \x1b[0m\x1b[1mfiles\x1b[0m │ \x1b[0m\x1b[1mrecords\x1b[0m │ \x1b[0m\x1b[1mraw_bytes\x1b[0m │ \x1b[0m\x1b[1msessions\x1b[0m │ \x1b[0m\x1b[1mmessages\x1b[0m │\n"
        "├───┼────────────┼───────┼─────────┼───────────┼──────────┼──────────┤\n"
        "│ 0 │ claude     │ \x1b[0m\x1b[33m12\x1b[0m    │ \x1b[0m\x1b[33m1234\x1b[0m    │ 1.5 MB    │ \x1b[0m\x1b[33m3\x1b[0m        │ \x1b[0m\x1b[33mnull\x1b[0m     │\n"
        "│ 1 │ cursor-cli │ \x1b[0m\x1b[33m1\x1b[0m     │ \x1b[0m\x1b[33m5\x1b[0m       │ 0.0 MB    │ \x1b[0m\x1b[33m0\x1b[0m        │ \x1b[0m\x1b[33m1.5\x1b[0m      │\n"
        "└───┴────────────┴───────┴─────────┴───────────┴──────────┴──────────┘\n");
  CHECK(cli::table({}, false) == "┌───┐\n│   │\n├───┤\n└───┘\n");
  json::Array many;
  for (int i = 0; i < 11; ++i) {
    many.push_back(i == 3 ? json::object({{"rule", "aws"}, {"n", -0.0}}) : json::object({{"n", static_cast<double>(i * 1000)}}));
  }
  CHECK(cli::table(many, false) == R"(┌────┬───────┬──────┐
│    │ n     │ rule │
├────┼───────┼──────┤
│  0 │ 0     │      │
│  1 │ 1000  │      │
│  2 │ 2000  │      │
│  3 │ -0    │ aws  │
│  4 │ 4000  │      │
│  5 │ 5000  │      │
│  6 │ 6000  │      │
│  7 │ 7000  │      │
│  8 │ 8000  │      │
│  9 │ 9000  │      │
│ 10 │ 10000 │      │
└────┴───────┴──────┘
)");
}

TEST_CASE("usage is cli.ts USAGE with the default port and database") {
  Paths paths;
  paths.db = "/data/t.db";
  const std::string u = cli::usage(paths);
  CHECK(u.starts_with("transcriptdb <command> [options]\n\n  ingest   [--adapter a,b] [--home DIR]"));
  CHECK(u.contains("  serve    [--port 7745] [--host 127.0.0.1] [--every 300]   accept collector uploads + ingest this machine\n"));
  CHECK(u.ends_with("  --db PATH   database (default /data/t.db)\n  --log FILE  append logs to FILE instead of stderr"));
}
