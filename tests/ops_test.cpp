// Tests for the ops module: config files and onboarding, Sentry envelopes and the service renderers. Golden values
// come from Bun 1.4.4 running config.ts, sentry.ts with @sentry/bun 11.12.0 (against a local fake endpoint, with the
// redaction key kKey) and a side-effect-free copy of service.ts (docs/cpp-port.md). Nothing is sent to the real Sentry
// and no service is installed. Fake secrets are built at runtime so no secret-shaped literal lives in the repo.
#include <doctest/doctest.h>
#include <httplib.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "core/config.hpp"
#include "core/crypto.hpp"
#include "core/fsx.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "core/proc.hpp"
#include "core/redact.hpp"
#include "core/sentry.hpp"
#include "core/text.hpp"
#include "service.hpp"

#ifndef _WIN32  // file mode bits exist only on POSIX
#include <sys/stat.h>
#endif

namespace config = tdb::config;
namespace fsx = tdb::fsx;
namespace json = tdb::json;
namespace text = tdb::text;
using tdb::Log;
using tdb::Paths;
using tdb::Redactor;
using tdb::Sentry;
using namespace std::chrono_literals;

namespace {

constexpr std::string_view kKey = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";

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

/** A fresh folder in the OS temp folder, removed at scope exit. */
struct TempDir {
  std::string path = fsx::make_temp_dir("tdb-ops-").value_or("");
  TempDir() { REQUIRE(!path.empty()); }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  ~TempDir() {
    if (const auto r = fsx::remove_all(path); !r) MESSAGE("leaving a temp folder behind: ", r.error().message);
  }
  [[nodiscard]] std::string operator/(std::string_view rel) const { return path + "/" + std::string(rel); }
};

/** Paths with every folder inside `t` (config in cfg/, the redaction key in key). */
Paths temp_paths(const TempDir& t) {
  Paths p;
  p.home = t.path;
  p.config_dir = t / "cfg";
  p.state_dir = t / "state";
  p.key_path = t / "key";
  return p;
}

std::string read(const std::string& path) { return fsx::read_file(path).value_or("<unreadable>"); }

/** JSON text of a value, for comparisons; golden JSON goes through parse first so escapes do not matter. */
std::string js(const json::Value& v) { return json::stringify(v).value_or("UNDEFINED"); }
std::string canon(std::string_view golden) { return js(json::parse(golden).value_or("PARSE ERROR")); }

size_t count(std::string_view s, std::string_view part) {
  size_t n = 0;
  for (size_t at = s.find(part); at != std::string_view::npos; at = s.find(part, at + 1)) ++n;
  return n;
}

#ifndef _WIN32  // file mode bits exist only on POSIX
unsigned mode_of(const std::string& path) {
  struct stat st {};
  REQUIRE(::stat(path.c_str(), &st) == 0);
  return st.st_mode & 0777U;
}
#endif

}  // namespace

// ---- config ----

TEST_CASE("config: save writes JSON.stringify(v, null, 2) + newline (mode 0600) and load reads it back") {
  const TempDir t;
  json::Value v = json::parse(R"({"b":1,"a":[],"o":{},"n":[1,{"x":null}],"s":"\u00e9\u2028\"","5":true})").value_or(nullptr);
  REQUIRE(v.mutable_obj() != nullptr);
  json::set(*v.mutable_obj(), "u", json::Undefined{});
  REQUIRE(config::save(t / "new/dir", "t.json", v));
  // Bun: save('t.json', {b: 1, a: [], o: {}, n: [1, {x: null}], s: 'é\u2028"', '5': true, u: undefined}, dir)
  CHECK(read(t / "new/dir/t.json") ==
        "{\n  \"5\": true,\n  \"b\": 1,\n  \"a\": [],\n  \"o\": {},\n  \"n\": [\n    1,\n    {\n      \"x\": null\n    }\n  ],\n"
        "  \"s\": \"\xc3\xa9\xe2\x80\xa8\\\"\"\n}\n");
#ifndef _WIN32  // file mode bits exist only on POSIX
  CHECK(mode_of(t / "new/dir/t.json") == 0600U);
#endif
  const auto back = config::load(t / "new/dir", "t.json", nullptr);
  REQUIRE(back);
  CHECK(js(*back) == js(v));
  CHECK(config::load(t.path, "missing.json", "fallback").value_or(nullptr).str() == "fallback");
  REQUIRE(config::save(t.path, "u.json", json::Undefined{}));
  CHECK(read(t / "u.json") == "undefined\n");  // JSON.stringify(undefined) + '\n'
  REQUIRE(fsx::write_file(t / "bom.json", "\xef\xbb\xbf{}"));
  const auto bom = config::load(t.path, "bom.json", nullptr);  // readFileSync 'utf8' keeps the BOM; JSON.parse fails
  REQUIRE_FALSE(bom);
  CHECK(bom.error().message.contains("bom.json"));
  REQUIRE(fsx::write_file(t / "bad.json", "{\"tokens\":"));
  CHECK_FALSE(config::load(t.path, "bad.json", nullptr));
}

TEST_CASE("config: hash_token is sha256 hex of the UTF-8 token, like node:crypto") {
  // Bun: ['tdb_abc', 'x\ud800y', 'é', ''].map(hashToken)
  CHECK(config::hash_token("tdb_abc") == "a9efbe14b78459a14db1c65fe81eb6c744768109b3dc9ac6f0ca76277f4c10bb");
  CHECK(config::hash_token("x\xed\xa0\x80y") == "0b37743370331e33808c0dd0167563798a3c324504cf0055d2b0ac81578d2c58");
  CHECK(config::hash_token("\xc3\xa9") == "4a99557e4033c3539de2eb65472017cad5f9557f7a0625a09f1c3f6e2ba69c4c");
  CHECK(config::hash_token("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

TEST_CASE("config: add_token stores the hash and keeps the rest of server.json") {
  const TempDir t;
  const Paths p = temp_paths(t);
  const auto first = config::add_token(p, "desk");  // no server.json yet: {tokens: {}} is the fallback
  REQUIRE(first);
  CHECK(first->size() == 36);
  CHECK(first->starts_with("tdb_"));
  CHECK(text::base64url_encode(text::base64_decode(first->substr(4))) == first->substr(4));
  CHECK(read(p.config_dir + "/server.json") ==
        std::format("{{\n  \"tokens\": {{\n    \"{}\": \"desk\"\n  }}\n}}\n", config::hash_token(*first)));

  REQUIRE(fsx::write_file(p.config_dir + "/server.json", R"({"sentryDsn":"x","tokens":{"aa":"old"},"z":1})"));
  const auto second = config::add_token(p, "mac");
  REQUIRE(second);
  CHECK(*second != *first);
  const auto cfg = config::load(p.config_dir, "server.json", nullptr);
  REQUIRE(cfg);
  CHECK(js(*cfg) == std::format(R"({{"sentryDsn":"x","tokens":{{"aa":"old","{}":"mac"}},"z":1}})", config::hash_token(*second)));

  REQUIRE(fsx::write_file(p.config_dir + "/server.json", R"({"x":1})"));
  const auto bad = config::add_token(p, "h");  // TS: TypeError (cannot set a property of undefined)
  REQUIRE_FALSE(bad);
  CHECK(bad.error().message.contains("no \"tokens\" object"));
}

TEST_CASE("config: onboarding scripts are byte-identical to the TS templates") {
  // Bun: createOnboarding(host, server, key) with the random token replaced by "tdb_TOKEN"; sha256 of each file.
  const auto a = config::onboarding_scripts("windows-desktop", "https://archlinux.tail1234.ts.net:7745", "tdb_TOKEN", kKey);
  CHECK(text::hex_encode(tdb::crypto::sha256(a.sh)) == "01574316e1b5f6d7850ee6de0c838612e21ce8155e43fd167d4dcce581e784c0");
  CHECK(text::hex_encode(tdb::crypto::sha256(a.ps1)) == "9c972c89deacca78ad723c5abf119a85ba39fda93d67d25aa108155ff5200085");
  CHECK(a.sh.starts_with("#!/bin/sh\n# transcriptdb collector setup for windows-desktop (one-time; contains a secret token)\n"));
  CHECK(a.sh.contains(std::format("setup --server \"$S\" --token \"tdb_TOKEN\" --key \"{}\"\n", kKey)));
  CHECK(a.ps1.contains("$D = Join-Path $env:USERPROFILE \".local\\bin\"\n"));
  CHECK(a.ps1.ends_with("Write-Host \"[onboard] done: collector runs at logon, every 5 minutes\"\n"));
  const auto b = config::onboarding_scripts("mac book \"x\" $(y) \\ \xc3\xa9", "http://h:1/p?q=$x&y`z`", "tdb_TOKEN", "k'ey");
  CHECK(text::hex_encode(tdb::crypto::sha256(b.sh)) == "c73da331f2d5688fe24feb7cbc6fc7da74bf907164fbf7d7bf1d27870318bd4e");
  CHECK(text::hex_encode(tdb::crypto::sha256(b.ps1)) == "f45e2bcedf2f9a8f75be3c0c81e9cbb1bf10eed5be642ec5d768abf09d999ee5");
}

TEST_CASE("config: an onboarding script is served once, within 24 hours, and both variants are deleted") {
  const TempDir t;
  const Paths p = temp_paths(t);
  Log log(Log::Level::debug);
  REQUIRE(log.to_file(t / "log.txt"));
  const auto code = config::create_onboarding(p, "desk", "https://s:7745", kKey);
  REQUIRE(code);
  CHECK(code->size() == 16);
  CHECK(text::base64url_encode(text::base64_decode(*code)) == *code);
  const std::string dir = p.config_dir + "/onboard/";
  const std::string sh = read(dir + *code + ".sh");
  CHECK(sh.contains("--token \"tdb_"));
  CHECK(read(p.config_dir + "/server.json").contains("\": \"desk\""));
#ifndef _WIN32  // file mode bits exist only on POSIX
  CHECK(mode_of(dir + *code + ".sh") == 0600U);
  CHECK(mode_of(dir + *code + ".ps1") == 0600U);
#endif
  const std::string ps1 = read(dir + *code + ".ps1");
  const auto served = config::take_onboarding(log, p, *code + ".ps1");
  REQUIRE(served);
  CHECK(served->value_or("") == ps1);
  CHECK_FALSE(fsx::exists(dir + *code + ".sh"));  // fetching either variant deletes both
  CHECK_FALSE(fsx::exists(dir + *code + ".ps1"));
  CHECK_FALSE(config::take_onboarding(log, p, *code + ".sh").value_or("x"));

  // /^([\w-]{16})\.(sh|ps1)$/ (Bun's results): only the first four names are well formed.
  for (const std::string_view name : {"AAAAAAAAAAAAAAAA.sh", "AAAAAAAAAAAAAAAA.ps1", "AAAAAAAAAAAAAAA-.ps1", "AAAAAAAAAAAAAAA_.sh",
                                      "AAAAAAAAAAAAAAA.sh", "AAAAAAAAAAAAAAAA.sh\n", "AAAAAAAAAAAAAAAA.bat", "AAAAAAAA/AAAAAAA.sh",
                                      "../cfg/server.json", ""}) {
    CHECK_FALSE(config::take_onboarding(log, p, name).value_or("x"));
  }
  REQUIRE(fsx::write_file(dir + "AAAAAAAAAAAAAAAA.sh", "valid name"));
  CHECK(config::take_onboarding(log, p, "AAAAAAAAAAAAAAAA.sh").value_or(std::nullopt) == "valid name");
  CHECK_FALSE(config::take_onboarding(log, p, "AAAAAAAAAAAAAAA/.sh").value_or("x"));  // not \w: never touches the disk

  const auto old = config::create_onboarding(p, "desk2", "https://s:7745", kKey);
  REQUIRE(old);
  std::error_code ec;
  std::filesystem::last_write_time(std::filesystem::path(dir + *old + ".sh"), std::filesystem::file_time_type::clock::now() - 25h, ec);
  REQUIRE_FALSE(ec);
  CHECK_FALSE(config::take_onboarding(log, p, *old + ".sh").value_or("x"));
  CHECK_FALSE(fsx::exists(dir + *old + ".sh"));
  CHECK_FALSE(fsx::exists(dir + *old + ".ps1"));
  CHECK(read(t / "log.txt").contains("[serve] onboarding script expired (now deleted) {\"ageHours\":25}"));
}

// ---- sentry ----

TEST_CASE("sentry: DSNs parse like the SDK's makeDsn") {
  // Bun: makeDsn(s) and getEnvelopeEndpointWithUrlEncodedAuth(dsn) without the query string (null: invalid).
  const std::vector<std::pair<std::string_view, std::string_view>> valid = {
      {"https://abc123@o4507.ingest.us.sentry.io/4508123", "https://o4507.ingest.us.sentry.io/api/4508123/envelope/"},
      {"http://pub@127.0.0.1:9000/42", "http://127.0.0.1:9000/api/42/envelope/"},
      {"http://pub:secret@h/7", "http://h/api/7/envelope/"},
      {"https://k@h:443/sub/path/99", "https://h:443/sub/path/api/99/envelope/"},
      {"https://k@[fe80::1%25eth0]/5", "https://[fe80::1%25eth0]/api/5/envelope/"},
      {"https://k@h/42abc", "https://h/api/42/envelope/"},
      {"https://k@h/a//4", "https://h/a//api/4/envelope/"},
      {"https://k@h/4\n5", "https://h/api/4/envelope/"},
      {"https://k@h/1?x=2", "https://h/api/1/envelope/"},
      {"https://k@h_y.z-w/3", "https://h_y.z-w/api/3/envelope/"},
  };
  for (const auto& [dsn, endpoint] : valid) {
    const auto d = tdb::sentry::parse_dsn(dsn);
    REQUIRE_MESSAGE(d, dsn);
    CHECK(d->endpoint == endpoint);
  }
  CHECK(tdb::sentry::parse_dsn("http://pub:secret@h/7").value_or(tdb::sentry::Dsn{}).public_key == "pub");
  for (const std::string_view dsn : {"https://k@h/abc", "https://k@h/", "https://k@h", "ftp://k@h/1", "https://@h/1", "https://h/1",
                                     "https://k@h:x/1", "https://k@h:/1", "https://k-x@h/1", " https://k@h/1", "HTTPS://k@h/1",
                                     "https://k@h/1/", "https://k@[]/1", "https://k@[a]x/1", ""}) {
    CHECK_MESSAGE(!tdb::sentry::parse_dsn(dsn), dsn);
  }
}

TEST_CASE("sentry: the flow view, health checks and GET / are never traced") {
  CHECK(tdb::sentry::traced("POST /v1/ingest"));
  CHECK(tdb::sentry::traced("GET /v1/dist/transcriptdb-linux-x64"));
  CHECK(tdb::sentry::traced("POST /"));
  CHECK(tdb::sentry::traced("GET /x"));
  CHECK_FALSE(tdb::sentry::traced("GET /v1/flow"));
  CHECK_FALSE(tdb::sentry::traced("GET /v1/health"));
  CHECK_FALSE(tdb::sentry::traced("GET /v1/healthz"));  // the TS regex has no end anchor here
  CHECK_FALSE(tdb::sentry::traced("GET /"));
}

TEST_CASE("sentry: off without a DSN or with an invalid one") {
  const TempDir t;
  const Paths p = temp_paths(t);
  REQUIRE(fsx::write_file(p.key_path, kKey));
  Log log(Log::Level::debug);
  REQUIRE(log.to_file(t / "log.txt"));
  auto red = Redactor::create(log, p.key_path);
  REQUIRE(red);
  const EnvGuard dsn("SENTRY_DSN", std::nullopt);
  {
    auto s = Sentry::start(log, *red, p, "0.1.0");  // no server.json
    REQUIRE(s);
    CHECK_FALSE(s->on());
    s->check_in("x", true, 5);  // no-ops when off
    s->request("POST", "/v1/ingest", 200, 0, 1);
  }
  CHECK(read(t / "log.txt").contains("[sentry] off: no SENTRY_DSN or sentryDsn in server.json\n"));
  REQUIRE(fsx::mkdirs(p.config_dir));
  const auto on = [&] {
    const auto s = Sentry::start(log, *red, p, "0.1.0");
    REQUIRE(s);
    return s->on();
  };
  REQUIRE(fsx::write_file(p.config_dir + "/server.json", R"({"tokens":{},"sentryDsn":"ftp://k@h/1"})"));
  CHECK_FALSE(on());
  CHECK(read(t / "log.txt").contains("[sentry] off: invalid DSN {\"error\":\"invalid Sentry DSN: scheme ftp is not http(s)\"}"));
  REQUIRE(fsx::write_file(p.config_dir + "/server.json", R"({"tokens":{},"sentryDsn":42})"));
  CHECK_FALSE(on());  // the SDK rejected a DSN that is not a string
  REQUIRE(fsx::write_file(p.config_dir + "/server.json", "{"));
  CHECK_FALSE(Sentry::start(log, *red, p, "0.1.0"));  // TS threw from JSON.parse
}

namespace {

/** A local stand-in for Sentry's ingest: records every request and answers with `status`. */
class FakeSentry {
 public:
  struct Request {
    std::string path;
    std::string auth;
    std::string type;
    std::string body;
  };

  explicit FakeSentry(int status) {
    srv_.Post(R"(/.*)", [this, status](const httplib::Request& req, httplib::Response& res) {
      const std::scoped_lock lock(mu_);
      requests_.push_back({req.path, req.get_header_value("X-Sentry-Auth"), req.get_header_value("Content-Type"), req.body});
      res.status = status;
      res.set_content("{}", "application/json");
    });
    port_ = srv_.bind_to_any_port("127.0.0.1");
    thread_ = std::jthread([this] { static_cast<void>(srv_.listen_after_bind()); });  // ends when stop() is called
    srv_.wait_until_ready();
  }
  FakeSentry(const FakeSentry&) = delete;
  FakeSentry& operator=(const FakeSentry&) = delete;
  ~FakeSentry() { srv_.stop(); }

  [[nodiscard]] std::string dsn() const { return std::format("http://pub@127.0.0.1:{}/42", port_); }
  [[nodiscard]] std::vector<Request> requests() {
    const std::scoped_lock lock(mu_);
    return requests_;
  }

 private:
  httplib::Server srv_;
  std::mutex mu_;
  std::vector<Request> requests_;
  int port_ = 0;
  std::jthread thread_;
};

/** One envelope item: its header and parsed payload. */
struct Item {
  json::Value header;
  json::Value payload;
};

/** Splits an envelope (header line, then item header + `length` bytes + "\n" per item), checking its framing. */
std::pair<json::Value, std::vector<Item>> parse_envelope(std::string_view body) {
  size_t eol = body.find('\n');
  REQUIRE(eol != std::string_view::npos);
  const json::Value head = json::parse(body.substr(0, eol)).value_or(nullptr);
  std::vector<Item> items;
  for (size_t at = eol + 1; at < body.size();) {
    eol = body.find('\n', at);
    REQUIRE(eol != std::string_view::npos);
    json::Value header = json::parse(body.substr(at, eol - at)).value_or(nullptr);
    const auto length = static_cast<size_t>(header["length"].num());
    REQUIRE(eol + 1 + length < body.size());
    CHECK(body[eol + 1 + length] == '\n');
    json::Value payload = json::parse(body.substr(eol + 1, length)).value_or(nullptr);
    items.push_back({std::move(header), std::move(payload)});
    at = eol + 2 + length;
  }
  return {head, std::move(items)};
}

/** Whether curl can run here (wine has none). */
bool have_curl() {
  const auto r = tdb::proc::run({"curl", "--version"}, {}, 30s);
  return r && r->code == 0;
}

/** A log item reduced like the oracle comparison: SDK identity, sequence and host name replaced. */
std::string log_line(const json::Value& it, std::string_view host) {
  json::Object attrs = it["attributes"].obj();
  for (json::Member& m : attrs) {
    if (m.first == "sentry.sdk.name" || m.first == "sentry.sdk.version") m.second = json::object({{"value", "SDK"}, {"type", "string"}});
    if (m.first == "sentry.timestamp.sequence") m.second = json::object({{"value", "N"}, {"type", "integer"}});
    if (m.first == "server.address") CHECK(m.second["value"].str() == host);
  }
  return js(json::Array{it["level"], it["body"], it["severity_number"], std::move(attrs)});
}

/** Bun's output, with its host name ("HOST") replaced by this one's, in canonical form. */
std::string golden(std::string_view g, std::string_view host) {
  std::string s(g);
  for (size_t at = s.find("HOST"); at != std::string::npos; at = s.find("HOST", at)) s.replace(at, 4, host);
  return canon(s);
}

/**
 * Sends one log line of each shape, check-ins and requests through a client, then destroys it.
 *
 * Args:
 *   log: the log that the client drains.
 *   red: the redactor that scrubs every payload.
 *   p: paths with a server.json that has no sentryDsn (SENTRY_DSN is set).
 *   token: a token that must never reach the endpoint unredacted.
 */
void run_scenario(Log& log, const Redactor& red, const Paths& p, const std::string& token) {
  auto s = Sentry::start(log, red, p, "0.1.0");
  REQUIRE(s);
  REQUIRE(s->on());
  log.info("serve", "listening", json::object({{"url", "http://127.0.0.1:1/"}, {"every", 300}, {"n", 1.5}, {"b", true}, {"nul", nullptr},
                                               {"arr", json::Array{1, "a"}}, {"obj", json::object({{"a", json::object({{"b", 1}})}})},
                                               {"u", json::Undefined{}}, {"nan", std::nan("")}, {"big", 1e21}, {"neg", -3}}));
  log.warn("x", "secret here", json::object({{"token", token}, {"s", "lone \xed\xa0\x80 x"}, {"10", "ten"}, {"scope", "mine"}}));
  log.error("serve", "request failed", json::object({{"path", "/v1/ingest"}, {"error", "boom"}, {"host", "h1"}, {"adapter", "claude"}, {"n", 2}}));
  log.error("collect", "pass failed", json::object({{"error", "x"}}));
  log.error("collect", "pass failed", json::object({{"error", "y"}}));  // the SDK's Dedupe drops this event
  log.error("noext", "no data");
  s->check_in("collect-h1", true, 5);
  s->check_in("ingest-h2", false, 0.2);
  s->check_in("never", true, 0);
  s->request("POST", "/v1/ingest", 200, 1797586966000, 1797586966012.5);
  s->request("GET", "/v1/health", 200, 0, 1);
  s->request("GET", "/v1/flow", 200, 0, 1);
  s->request("GET", "/", 200, 0, 1);
}  // destroying the client sends what is queued

/** What the fake endpoint got, sorted by item type and reduced for comparison. */
struct Captured {
  std::vector<std::string> logs;
  std::vector<std::string> events;
  std::vector<std::string> checks;
  std::vector<Item> transactions;
};

/** Checks the framing and headers of every request to `fake`, and sorts its items into a Captured. */
Captured capture(FakeSentry& fake, const std::string& token, std::string_view host) {
  Captured c;
  for (const FakeSentry::Request& r : fake.requests()) {
    CHECK(r.path == "/api/42/envelope/");
    CHECK(r.auth == "Sentry sentry_version=7, sentry_key=pub, sentry_client=transcriptdb.cpp/0.1.0");
    CHECK(r.type == "application/x-sentry-envelope");
    CHECK_FALSE(r.body.contains(token));  // every payload is scrubbed
    const auto [head, items] = parse_envelope(r.body);
    CHECK(text::js_date_parse(head["sent_at"].str()).has_value());
    CHECK(js(head["sdk"]) == R"({"name":"transcriptdb.cpp","version":"0.1.0"})");
    REQUIRE(items.size() == 1);
    const std::string_view type = items[0].header["type"].str();
    const json::Value& pl = items[0].payload;
    if (type == "log") {
      CHECK(items[0].header["content_type"].str() == "application/vnd.sentry.items.log+json");
      CHECK(items[0].header["item_count"].num() == static_cast<double>(pl["items"].arr().size()));
      for (const json::Value& it : pl["items"].arr()) c.logs.push_back(log_line(it, host));
    } else if (type == "event") {
      CHECK(head["event_id"].str() == pl["event_id"].str());
      CHECK(pl["platform"].str() == "native");
      CHECK(pl["contexts"]["trace"]["trace_id"].str().size() == 32);
      c.events.push_back(js(json::Array{pl["level"], pl["message"], pl["tags"], pl["fingerprint"], pl["extra"].is_undefined() ? nullptr : pl["extra"],
                                        pl["release"], pl["environment"], pl["server_name"]}));
    } else if (type == "check_in") {
      CHECK(pl["check_in_id"].str().size() == 32);
      c.checks.push_back(js(json::Array{pl["monitor_slug"], pl["status"], pl["release"], pl["environment"], pl["monitor_config"]}));
    } else {
      CHECK(type == "transaction");
      c.transactions.push_back({head, pl});
    }
  }
  return c;
}

/** Checks the one traced request (POST /v1/ingest) and its dynamic sampling context. */
void check_transaction(const std::vector<Item>& transactions) {
  REQUIRE(transactions.size() == 1);  // health, flow and GET / are not traced
  const json::Value& tx = transactions[0].payload;
  CHECK(tx["transaction"].str() == "POST /v1/ingest");
  CHECK(js(tx["transaction_info"]) == R"({"source":"url"})");
  CHECK(tx["start_timestamp"].num() == 1797586966.0);
  CHECK(tx["timestamp"].num() == 1797586966.0125);
  CHECK(js(tx["contexts"]["trace"]["data"]) == R"({"http.request.method":"POST","url.path":"/v1/ingest","http.response.status_code":200})");
  CHECK(tx["contexts"]["trace"]["status"].str() == "ok");
  CHECK(tx["contexts"]["trace"]["op"].str() == "http.server");
  const json::Value& dsc = transactions[0].header["trace"];
  CHECK(dsc["trace_id"].str() == tx["contexts"]["trace"]["trace_id"].str());
  CHECK(dsc["sampled"].str() == "true");
  CHECK(dsc["sample_rate"].str() == "1");
  CHECK(dsc["public_key"].str() == "pub");
  CHECK(transactions[0].header["event_id"].str() == tx["event_id"].str());
}

}  // namespace

TEST_CASE("sentry: logs, events, check-ins and transactions reach a fake endpoint like the SDK sends them") {
  if (!have_curl()) {
    MESSAGE("skipped: no curl here (wine has none)");
    return;
  }
  const TempDir t;
  const Paths p = temp_paths(t);
  REQUIRE(fsx::write_file(p.key_path, kKey));
  FakeSentry fake(200);
  const EnvGuard dsn("SENTRY_DSN", fake.dsn());
  const EnvGuard rate("SENTRY_TRACES_SAMPLE_RATE", "1");
  const EnvGuard env("SENTRY_ENVIRONMENT", std::nullopt);
  Log log(Log::Level::info);
  REQUIRE(log.to_file(t / "log.txt"));
  auto red = Redactor::create(log, p.key_path);
  REQUIRE(red);
  const std::string token = "tdb" + std::string("_") + std::string(32, 'A');
  run_scenario(log, *red, p, token);
  const std::string host = fsx::hostname();
  Captured c = capture(fake, token, host);
  const std::string tail = R"("sentry.release":{"value":"transcriptdb@0.1.0","type":"string"},"sentry.environment":{"value":"production","type":"string"},"sentry.sdk.name":{"value":"SDK","type":"string"},"sentry.sdk.version":{"value":"SDK","type":"string"},"server.address":{"value":"HOST","type":"string"},"sentry.timestamp.sequence":{"value":"N","type":"integer"}})";
  CHECK(c.logs == std::vector<std::string>{
                      golden(R"(["info","[sentry] on",9,{"scope":{"value":"sentry","type":"string"},"release":{"value":"0.1.0","type":"string"},"tracesSampleRate":{"value":1,"type":"integer"},)" + tail + "]", host),
                      golden(R"(["info","[serve] listening",9,{"scope":{"value":"serve","type":"string"},"url":{"value":"http://127.0.0.1:1/","type":"string"},"every":{"value":300,"type":"integer"},"n":{"value":1.5,"type":"double"},"b":{"value":true,"type":"boolean"},"nul":{"value":"null","type":"string"},"arr":{"value":"[1,\"a\"]","type":"string"},"obj":{"value":"{\"a\":{\"b\":1}}","type":"string"},"nan":{"value":"null","type":"string"},"big":{"value":1e+21,"type":"integer"},"neg":{"value":-3,"type":"integer"},)" + tail + "]", host),
                      golden(R"(["warn","[x] secret here",13,{"10":{"value":"ten","type":"string"},"scope":{"value":"mine","type":"string"},"token":{"value":"<REDACTED:transcriptdb_token:189551b9>","type":"string"},"s":{"value":"lone \ufffd x","type":"string"},)" + tail + "]", host),
                      golden(R"(["error","[serve] request failed",17,{"scope":{"value":"serve","type":"string"},"path":{"value":"/v1/ingest","type":"string"},"error":{"value":"boom","type":"string"},"host":{"value":"h1","type":"string"},"adapter":{"value":"claude","type":"string"},"n":{"value":2,"type":"integer"},)" + tail + "]", host),
                      golden(R"(["error","[collect] pass failed",17,{"scope":{"value":"collect","type":"string"},"error":{"value":"x","type":"string"},)" + tail + "]", host),
                      golden(R"(["error","[collect] pass failed",17,{"scope":{"value":"collect","type":"string"},"error":{"value":"y","type":"string"},)" + tail + "]", host),
                      golden(R"(["error","[noext] no data",17,{"scope":{"value":"noext","type":"string"},)" + tail + "]", host),
                  });
  std::ranges::sort(c.events);  // the SDK sends events concurrently, so Bun's order varies
  CHECK(c.events == std::vector<std::string>{
                        golden(R"(["error","[collect] pass failed",{"scope":"collect","host":"HOST","adapter":""},["collect","pass failed","HOST",""],{"error":"x"},"transcriptdb@0.1.0","production","HOST"])", host),
                        golden(R"(["error","[noext] no data",{"scope":"noext","host":"HOST","adapter":""},["noext","no data","HOST",""],null,"transcriptdb@0.1.0","production","HOST"])", host),
                        golden(R"(["error","[serve] request failed",{"scope":"serve","host":"h1","adapter":"claude"},["serve","request failed","h1","claude"],{"path":"/v1/ingest","error":"boom","host":"h1","adapter":"claude","n":2},"transcriptdb@0.1.0","production","HOST"])", host),
                    });
  CHECK(c.checks == std::vector<std::string>{
                        golden(R"(["collect-h1","ok","transcriptdb@0.1.0","production",{"schedule":{"type":"interval","value":5,"unit":"minute"},"checkin_margin":5,"max_runtime":60,"failure_issue_threshold":2,"recovery_threshold":1}])", host),
                        golden(R"(["ingest-h2","error","transcriptdb@0.1.0","production",{"schedule":{"type":"interval","value":1,"unit":"minute"},"checkin_margin":1,"max_runtime":60,"failure_issue_threshold":2,"recovery_threshold":1}])", host),
                    });
  check_transaction(c.transactions);
}

TEST_CASE("sentry: send failures are logged and never fed back into Sentry") {
  const TempDir t;
  const Paths p = temp_paths(t);
  REQUIRE(fsx::write_file(p.key_path, kKey));
  const bool curl = have_curl();
  std::optional<FakeSentry> fake;
  if (curl) fake.emplace(400);  // a 400 does not pause sending, so the log batch still goes out
  const EnvGuard dsn("SENTRY_DSN", curl ? fake->dsn() : "http://pub@127.0.0.1:1/42");
  Log log(Log::Level::debug);
  REQUIRE(log.to_file(t / "log.txt"));
  auto red = Redactor::create(log, p.key_path);
  REQUIRE(red);
  {
    auto s = Sentry::start(log, *red, p, "0.1.0");
    REQUIRE(s);
    log.error("t", "boom");
    std::this_thread::sleep_for(1500ms);  // one pass: the event fails and the failure is logged
  }
  const std::string lines = read(t / "log.txt");
  if (!curl) {  // wine: curl is missing, so the first send fails and sending pauses
    CHECK(count(lines, "[sentry] send failed") == 1);
    CHECK(lines.contains("spawn 'curl'"));
    CHECK(lines.contains("[sentry] dropped telemetry"));
    return;
  }
  CHECK(count(lines, "[sentry] send failed {\"type\":\"event\",\"status\":400") == 1);
  CHECK(count(lines, "[sentry] send failed {\"type\":\"log\",\"status\":400") == 1);
  const auto reqs = fake->requests();
  REQUIRE(reqs.size() == 2);
  const auto [head, items] = parse_envelope(reqs[1].body);
  REQUIRE(items.size() == 1);
  std::vector<std::string> bodies;
  for (const json::Value& it : items[0].payload["items"].arr()) bodies.emplace_back(it["body"].str());
  CHECK(bodies == std::vector<std::string>{"[sentry] on", "[t] boom"});  // no "[sentry] send failed"
}

// ---- service ----

namespace {

/** A plan in the form the TS oracle printed: writes, runs and the final log line. */
std::string plan_json(const tdb::service::Plan& p) {
  json::Array out;
  if (!p.file.empty()) out.push_back(json::Array{"write", p.file, p.text});
  for (const tdb::service::Step& s : p.steps) {
    json::Array argv;
    for (const std::string& a : s.argv) argv.emplace_back(a);
    out.push_back(json::Array{"run", std::move(argv)});
  }
  out.push_back(json::Array{"log", "service", p.hint, nullptr});
  return js(out);
}

}  // namespace

#ifndef _WIN32  // paths are joined with this host's rules, so POSIX plans are checked on POSIX hosts
TEST_CASE("service: the systemd unit and launchd plist match service.ts") {
  const auto linux_plan = tdb::service::plan(
      "linux", "collect", {"/home/u/my bin/transcriptdb", "collect", "a\"b", "c\\d", "e'f", "g\xc2\xa0h", "i\xe2\x80\xa8j", "", "--every", "300"},
      "/home/u/", 1);
  REQUIRE(linux_plan);
  CHECK(plan_json(*linux_plan) == canon(R"([["write","/home/u/.config/systemd/user/transcriptdb-collect.service","[Unit]\nDescription=transcriptdb collect\nAfter=network-online.target\n\n[Service]\nExecStart=\"/home/u/my bin/transcriptdb\" collect \"a\\\"b\" \"c\\\\d\" \"e'f\" \"g\u00a0h\" \"i\u2028j\"  --every 300\nRestart=always\nRestartSec=30\nEnvironment=LOG_LEVEL=info\n\n[Install]\nWantedBy=default.target\n"],["run",["systemctl","--user","daemon-reload"]],["run",["systemctl","--user","enable","--now","transcriptdb-collect"]],["run",["systemctl","--user","restart","transcriptdb-collect"]],["log","service","logs: journalctl --user -u transcriptdb-collect -f",null]])"));
  const auto mac = tdb::service::plan("darwin", "serve", {"/Users/a b/bin/transcriptdb", "serve", "--every", "x&y<z>"}, "/Users/a b", 7);
  REQUIRE(mac);
  CHECK(plan_json(*mac) == canon(R"([["write","/Users/a b/Library/LaunchAgents/dev.transcriptdb.serve.plist","<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\"><dict>\n  <key>Label</key><string>dev.transcriptdb.serve</string>\n  <key>ProgramArguments</key><array><string>/Users/a b/bin/transcriptdb</string><string>serve</string><string>--every</string><string>x&amp;y&lt;z></string></array>\n  <key>RunAtLoad</key><true/>\n  <key>KeepAlive</key><true/>\n  <key>StandardOutPath</key><string>/Users/a b/Library/Logs/transcriptdb-serve.log</string>\n  <key>StandardErrorPath</key><string>/Users/a b/Library/Logs/transcriptdb-serve.log</string>\n</dict></plist>\n"],["run",["launchctl","unload","/Users/a b/Library/LaunchAgents/dev.transcriptdb.serve.plist"]],["run",["launchctl","load","-w","/Users/a b/Library/LaunchAgents/dev.transcriptdb.serve.plist"]],["log","service","logs: tail -f /Users/a b/Library/Logs/transcriptdb-serve.log",null]])"));
  CHECK(mac->steps.at(0).may_fail);  // TS: sh(['launchctl', 'unload', plist]).catch(() => {})
  CHECK_FALSE(mac->steps.at(1).may_fail);
}
#else
TEST_CASE("service: the Windows Run value and PowerShell restart match service.ts") {
  const auto win = tdb::service::plan("win32", "collect", {"C:\\Users\\J O'Brien\\.local\\bin\\transcriptdb.exe", "collect", "a\tb", "--every", "300"},
                                      "C:\\Users\\J O'Brien", 1234);
  REQUIRE(win);
  CHECK(plan_json(*win) == canon(R"([["run",["reg","add","HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Run","/v","transcriptdb-collect","/t","REG_SZ","/d","conhost.exe --headless \"C:\\Users\\J O'Brien\\.local\\bin\\transcriptdb.exe\" collect \"a\tb\" --every 300 --log \"C:\\Users\\J O'Brien\\AppData\\Local\\transcriptdb\\transcriptdb-collect.log\"","/f"]],["run",["powershell","-NoProfile","-Command","Get-Process transcriptdb -ErrorAction SilentlyContinue | Where-Object Id -ne 1234 | Stop-Process -Force; Start-Process conhost.exe -WindowStyle Hidden -ArgumentList '--headless \"C:\\Users\\J O''Brien\\.local\\bin\\transcriptdb.exe\" collect \"a\tb\" --every 300 --log \"C:\\Users\\J O''Brien\\AppData\\Local\\transcriptdb\\transcriptdb-collect.log\"'"]],["log","service","logs: Get-Content -Wait \"C:\\Users\\J O'Brien\\AppData\\Local\\transcriptdb\\transcriptdb-collect.log\"",null]])"));
}
#endif

TEST_CASE("service: other platforms are an error") {
  const auto p = tdb::service::plan("freebsd", "serve", {"/x"}, "/h", 1);
  REQUIRE_FALSE(p);
  CHECK(p.error().message == "unsupported platform freebsd");
}
