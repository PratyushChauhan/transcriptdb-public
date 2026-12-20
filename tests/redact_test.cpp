// Tests for secret redaction: the cases of test/redact.test.ts, then golden values from Bun 1.4.4 running
// src/core/redact.ts with the key in kKey (docs/cpp-port.md), then key handling and thread safety.
// Fake secrets are generated at runtime so no secret-shaped literal lives in the repo.
#include "core/redact.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "core/fsx.hpp"
#include "core/json.hpp"
#include "core/log.hpp"

#ifndef _WIN32  // the key file's mode bits exist only on POSIX
#include <sys/stat.h>
#endif

namespace fsx = tdb::fsx;
namespace json = tdb::json;
using tdb::Hit;
using tdb::Log;
using tdb::Redactor;

namespace {

constexpr std::string_view kAlnum = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
constexpr std::string_view kHex = "0123456789abcdef";
constexpr std::string_view kKey = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";

/** rand() from test/redact.test.ts in JS double arithmetic (the product passes 2^53 and rounds, as in JS). */
class Rand {
 public:
  explicit Rand(double seed) : seed_(seed) {}

  std::string operator()(size_t n, std::string_view abc = kAlnum) {
    std::string out;
    for (size_t i = 0; i < n; ++i) {
      const double product = seed_ * 1103515245.0;
      const double sum = product + 12345.0;  // separate statements: no fused multiply-add
      seed_ = std::fmod(sum, 2147483648.0);
      out += abc[static_cast<size_t>(std::fmod(seed_, static_cast<double>(abc.size())))];
    }
    return out;
  }

 private:
  double seed_;
};

/** The values test/redact.test.ts generates, in its order (one seed for the whole file). */
struct TsValues {
  std::string anthropic, openai, github, generic, token, pw, bearer, pem, blob, tok, key, eleven, render, uuid;
};

TsValues ts_values() {
  Rand rand(7);
  TsValues v;
  v.anthropic = "sk-ant-" + std::string("api03-") + rand(90);
  v.openai = "sk-" + std::string("proj-") + rand(48);
  v.github = "gh" + std::string("p_") + rand(36);
  v.generic = rand(32);
  v.token = rand(43);
  v.pw = "Pw" + rand(14);
  v.bearer = rand(40);
  v.pem = "-----BEGIN RSA PRIVATE KEY-----\n" + rand(64) + "\n-----END RSA PRIVATE KEY-----";
  v.blob = rand(64, kHex);
  v.tok = "tdb" + std::string("_") + rand(32, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-");
  v.key = rand(64, kHex);
  v.eleven = "sk" + std::string("_") + rand(48, kHex);
  v.render = rand(40);
  for (const size_t n : {size_t{8}, size_t{4}, size_t{4}, size_t{4}, size_t{12}})
    v.uuid += (v.uuid.empty() ? "" : "-") + rand(n, kHex);
  return v;
}

/** Builds a Redactor for a test; a failure stops the test case. */
Redactor make_redactor(Log& log, const std::string& key_path) {
  auto r = Redactor::create(log, key_path);
  REQUIRE_MESSAGE(r, (r ? "" : r.error().message));
  return std::move(*r);
}

/** A temp folder with a logger (to a file there) and a Redactor whose key is <dir>/<key_name>. */
class Env {
 public:
  explicit Env(std::optional<std::string_view> key, std::string_view key_name = "key")
      : dir_(fsx::make_temp_dir("tdb-redact-").value_or("")),
        key_path_(dir_ + "/" + std::string(key_name)),
        r_(make_redactor(log_, key_path_)) {
    REQUIRE(!dir_.empty());
    REQUIRE(log_.to_file(dir_ + "/log"));
    log_.enable_queue(1000);
    if (key) REQUIRE(fsx::write_file(key_path_, *key));
  }
  Env(const Env&) = delete;
  Env& operator=(const Env&) = delete;
  ~Env() {
    if (const auto r = fsx::remove_all(dir_); !r) MESSAGE("leaving a temp folder behind: ", r.error().message);
  }

  const Redactor& r() const { return r_; }
  Log& log() { return log_; }
  const std::string& key_path() const { return key_path_; }

  tdb::Redacted text(std::string_view s) const { return must(r_.redact_text(s)); }
  tdb::Redacted json(std::string_view s) const { return must(r_.redact_json(s)); }
  tdb::RedactedBytes bytes(std::string_view s) const { return must(r_.redact_bytes(s)); }

 private:
  template <class T>
  static T must(tdb::Result<T> r) {
    REQUIRE_MESSAGE(r, (r ? "" : r.error().message));
    return std::move(*r);
  }

  Log log_{Log::Level::debug};
  std::string dir_;
  std::string key_path_;
  Redactor r_;
};

/** JSON.stringify of a value that is not undefined. */
std::string js(const json::Value& v) { return json::stringify(v).value_or("UNDEFINED"); }

std::vector<std::string> rules(const std::vector<Hit>& hits) {
  std::vector<std::string> out;
  for (const Hit& h : hits) out.push_back(h.rule);
  return out;
}

std::vector<std::string> sorted(std::vector<std::string> v) {
  std::ranges::sort(v);
  return v;
}

bool contains(std::string_view s, std::string_view part) { return s.find(part) != std::string_view::npos; }

/** Expected hits written as rule:hex pairs; each tag is <REDACTED:rule:hex>. */
std::vector<Hit> tags(std::initializer_list<std::pair<std::string_view, std::string_view>> hits) {
  std::vector<Hit> out;
  for (const auto& [rule, hex] : hits)
    out.push_back({std::string(rule), "<REDACTED:" + std::string(rule) + ":" + std::string(hex) + ">"});
  return out;
}

bool same(const std::vector<Hit>& a, const std::vector<Hit>& b) {
  return std::ranges::equal(a, b, [](const Hit& x, const Hit& y) { return x.rule == y.rule && x.tag == y.tag; });
}

}  // namespace

TEST_CASE("known key formats are replaced with stable tags") {
  const Env env(std::nullopt);
  const TsValues v = ts_values();
  const auto r = env.text("a=" + v.anthropic + " b=" + v.openai + " c=" + v.github + " again " + v.anthropic);
  CHECK_FALSE(contains(r.text, v.anthropic));
  CHECK_FALSE(contains(r.text, v.openai));
  CHECK_FALSE(contains(r.text, v.github));
  CHECK(rules(r.hits) ==
        std::vector<std::string>{"anthropic_api_key", "anthropic_api_key", "sk_api_key", "github_token"});
  REQUIRE(r.hits.size() == 4);
  CHECK(r.hits[0].tag.starts_with("<REDACTED:anthropic_api_key:"));
  CHECK(r.hits[0].tag.size() == std::string_view("<REDACTED:anthropic_api_key:01234567>").size());
  CHECK(r.hits[0].tag == r.hits[1].tag);
}

TEST_CASE("secrets right after a JSON escape are caught and JSON stays valid") {
  const Env env(std::nullopt);
  const TsValues v = ts_values();
  const auto r =
      env.json(js(json::object({{"text", "line1\n" + v.openai + "\nOPENAI_API_KEY=\"" + v.generic + "\"\tnext"}})));
  const auto parsed = json::parse(r.text);
  REQUIRE(parsed);
  CHECK_FALSE(contains((*parsed)["text"].str(), v.openai));
  CHECK_FALSE(contains((*parsed)["text"].str(), v.generic));
  CHECK(sorted(rules(r.hits)) == std::vector<std::string>{"generic_secret", "sk_api_key"});
}

TEST_CASE("JSON nested in JSON strings (double-escaped) is still redacted") {
  const Env env(std::nullopt);
  const TsValues v = ts_values();
  const std::string inner = js(json::object({{"provider", "x"}, {"access_token", v.token}}));
  const auto r = env.json(js(json::object({{"output", js(json::object({{"file", inner}}))}})));
  CHECK_FALSE(contains(r.text, v.token));
  CHECK(rules(r.hits) == std::vector<std::string>{"json_secret_field"});
  const auto l1 = json::parse(r.text);
  REQUIRE(l1);
  const auto l2 = json::parse((*l1)["output"].str());
  REQUIRE(l2);
  const auto l3 = json::parse((*l2)["file"].str());
  REQUIRE(l3);
  CHECK((*l3)["access_token"].str().starts_with("<REDACTED:json_secret_field:"));
}

TEST_CASE("code and identifiers are left alone") {
  const Env env(std::nullopt);
  const std::vector<std::string> code{
      "const tokenCount = estimateTokens(text)",
      "password: string",
      "max_tokens: 4096",
      "API_KEY=${API_KEY}",
      "token = process.env.GITHUB_TOKEN",
      "commit 3f9a2c1b7e4d5a6f8b9c0d1e2f3a4b5c6d7e8f90",
      "id: 1c00da1c-6b4a-4523-80c5-d73343fdf76c",
      R"({"service_token": {"token_id": "6e4f0c1a-2b3c-4d5e-8f90-a1b2c3d4e5f6"}})",
      "secretManagerClient = createSecretManagerClient2()",
      "Authorization: Bearer $TOKEN",
      "postgres://user:password@localhost/db",
      "APIFY_TOKEN=\n PROXY_SETTINGS_URL_2024_VALUE_X9=1",
      json::quote("MCP_API_KEY_PEPPER=\nMCP_SERVER_URL_2024_A1B2C3D4E5F6=x"),
      R"({"access_token": "[REDACTED_BY_AGENT_42]"})",
  };
  std::string joined;
  for (const std::string& line : code) joined += (joined.empty() ? "" : "\n") + line;
  const auto r = env.text(joined);
  CHECK(r.hits.empty());
  CHECK(r.text == joined);
}

TEST_CASE("url passwords, bearer tokens, private keys and JSON secret fields") {
  const Env env(std::nullopt);
  const TsValues v = ts_values();
  const auto r = env.text("postgres://admin:" + v.pw + "@db:5432/x Authorization: Bearer " + v.bearer + " " + v.pem +
                          " {\"blobEncryptionKey\":\"" + v.blob + "\"}");
  CHECK(contains(r.text, "postgres://admin:<REDACTED:url_password:"));
  CHECK(contains(r.text, "Bearer <REDACTED:bearer_token:"));
  CHECK_FALSE(contains(r.text, "PRIVATE KEY-----\n"));
  CHECK(contains(r.text, R"("blobEncryptionKey":"<REDACTED:json_secret_field:)"));
  CHECK(r.hits.size() == 4);
}

TEST_CASE("binary redaction preserves length so protobuf framing survives") {
  const Env env(std::nullopt);
  const TsValues v = ts_values();
  const std::string payload = "key " + v.openai + " end";
  const std::string buf =
      std::string{'\x0a', static_cast<char>(payload.size())} + payload + std::string{'\x10', '\x01'};
  const auto r = env.bytes(buf);
  CHECK(r.bytes.size() == buf.size());
  CHECK_FALSE(contains(r.bytes, v.openai));
  CHECK(static_cast<size_t>(r.bytes[1]) == payload.size());
  REQUIRE_FALSE(r.hits.empty());
  CHECK(r.hits[0].rule == "sk_api_key");
}

TEST_CASE("transcriptdb tokens and --key arguments are redacted") {
  const Env env(std::nullopt);
  const TsValues v = ts_values();
  const auto r = env.text(R"(transcriptdb setup --server https://x --token ")" + v.tok + R"(" --key ")" + v.key + "\"");
  CHECK_FALSE(contains(r.text, v.tok));
  CHECK_FALSE(contains(r.text, v.key));
  CHECK(rules(r.hits) == std::vector<std::string>{"transcriptdb_token", "transcriptdb_key_arg"});
}

TEST_CASE("v3: ElevenLabs keys, env var JSON values and UUID API keys") {
  const Env env(std::nullopt);
  const TsValues v = ts_values();
  const json::Array vars{json::object({{"key", "ELEVENLABS_API_KEY"}, {"value", v.eleven}}),
                         json::object({{"key", "RENDER_TOKEN"}, {"value", v.render}}),
                         json::object({{"key", "PORT"}, {"value", "8080"}})};
  const auto r = env.json(js(json::object({{"envVars", vars}})));
  CHECK_FALSE(contains(r.text, v.eleven));
  CHECK_FALSE(contains(r.text, v.render));
  CHECK(contains(r.text, R"("value":"8080")"));
  CHECK(rules(r.hits) == std::vector<std::string>{"elevenlabs_api_key", "env_var_field"});
  const auto e = env.text("EXA_API_KEY=" + v.uuid + "\nbuild_id=" + v.uuid);
  REQUIRE_FALSE(e.hits.empty());
  CHECK(e.text == "EXA_API_KEY=" + e.hits[0].tag + "\nbuild_id=" + v.uuid);
  CHECK(env.text(js(json::object({{"key", "GEMINI_API_KEY"}, {"value", "your-gemini-key"}}))).hits.empty());
}

TEST_CASE("golden: the TS test inputs give Bun's exact output") {
  const Env env(kKey);
  const TsValues v = ts_values();
  auto r = env.text("a=" + v.anthropic + " b=" + v.openai + " c=" + v.github + " again " + v.anthropic);
  CHECK(r.text ==
        "a=<REDACTED:anthropic_api_key:74d54d1d> b=<REDACTED:sk_api_key:4d058cc5> c=<REDACTED:github_token:c5d59bc8> "
        "again <REDACTED:anthropic_api_key:74d54d1d>");
  CHECK(same(r.hits, tags({{"anthropic_api_key", "74d54d1d"},
                           {"anthropic_api_key", "74d54d1d"},
                           {"sk_api_key", "4d058cc5"},
                           {"github_token", "c5d59bc8"}})));
  r = env.json(js(json::object({{"text", "line1\n" + v.openai + "\nOPENAI_API_KEY=\"" + v.generic + "\"\tnext"}})));
  CHECK(r.text == R"({"text":"line1\n<REDACTED:sk_api_key:4d058cc5>\nOPENAI_API_KEY=)"
                  R"(\"<REDACTED:generic_secret:411b4711>\"\tnext"})");
  CHECK(same(r.hits, tags({{"sk_api_key", "4d058cc5"}, {"generic_secret", "411b4711"}})));
  const std::string inner = js(json::object({{"provider", "x"}, {"access_token", v.token}}));
  r = env.json(js(json::object({{"output", js(json::object({{"file", inner}}))}})));
  CHECK(r.text == R"g({"output":"{\"file\":\"{\\\"provider\\\":\\\"x\\\",\\\"access_token\\\":)g"
                  R"g(\\\"<REDACTED:json_secret_field:90fc6778>\\\"}\"}"})g");
  r = env.text("postgres://admin:" + v.pw + "@db:5432/x Authorization: Bearer " + v.bearer + " " + v.pem +
               " {\"blobEncryptionKey\":\"" + v.blob + "\"}");
  CHECK(r.text ==
        "postgres://admin:<REDACTED:url_password:e93997d6>@db:5432/x Authorization: Bearer "
        "<REDACTED:bearer_token:964ad0b7> "
        "<REDACTED:private_key:f612a5dd> {\"blobEncryptionKey\":\"<REDACTED:json_secret_field:7736d868>\"}");
  CHECK(same(r.hits, tags({{"private_key", "f612a5dd"},
                           {"bearer_token", "964ad0b7"},
                           {"url_password", "e93997d6"},
                           {"json_secret_field", "7736d868"}})));
  const std::string payload = "key " + v.openai + " end";
  const auto b =
      env.bytes(std::string{'\x0a', static_cast<char>(payload.size())} + payload + std::string{'\x10', '\x01'});
  const std::string fitted = "<REDACTED:sk_api_key:4d058cc5**************************>";
  CHECK(b.bytes == "\n@key " + fitted + " end\x10\x01");
  CHECK(same(b.hits, {{"sk_api_key", fitted}}));
  r = env.text(R"(transcriptdb setup --server https://x --token ")" + v.tok + R"(" --key ")" + v.key + "\"");
  CHECK(r.text == R"(transcriptdb setup --server https://x --token "<REDACTED:transcriptdb_token:189551b9>" )"
                  R"(--key "<REDACTED:transcriptdb_key_arg:b784c4eb>")");
  const json::Array vars{json::object({{"key", "ELEVENLABS_API_KEY"}, {"value", v.eleven}}),
                         json::object({{"key", "RENDER_TOKEN"}, {"value", v.render}}),
                         json::object({{"key", "PORT"}, {"value", "8080"}})};
  r = env.json(js(json::object({{"envVars", vars}})));
  CHECK(r.text ==
        R"({"envVars":[{"key":"ELEVENLABS_API_KEY","value":"<REDACTED:elevenlabs_api_key:1c3226c3>"},)"
        R"({"key":"RENDER_TOKEN","value":"<REDACTED:env_var_field:83577aa6>"},{"key":"PORT","value":"8080"}]})");
  r = env.text("EXA_API_KEY=" + v.uuid + "\nbuild_id=" + v.uuid);
  CHECK(v.uuid == "00000000-0000-0000-0000-000000000000");  // JS double rounding zeroes the low bits of the LCG
  CHECK(r.text == "EXA_API_KEY=<REDACTED:generic_secret:1d9bc08f>\nbuild_id=" + v.uuid);
}

TEST_CASE("golden: JSON fallback walk, fit mode, surrogates, latin1 and JS whitespace") {
  const Env env(kKey);
  Rand rand(11);
  const std::string npm = "np" + std::string("m_") + rand(36);
  const std::string sk = "sk-" + std::string("proj-") + rand(40) + "7";
  // "\npm_…" in raw JSON: npm_token matches at the escape's 'n', so the raw replacement breaks the JSON.
  const std::string raw = js(json::object({{"a", "\n" + npm.substr(1)}, {"b", sk}}));
  const auto broken = env.text(raw);
  CHECK(broken.text == R"({"a":"\<REDACTED:npm_token:37b09a6e>","b":"<REDACTED:sk_api_key:b657084c>"})");
  CHECK(same(broken.hits, tags({{"sk_api_key", "b657084c"}, {"npm_token", "37b09a6e"}})));
  const auto walked = env.json(raw);
  CHECK(walked.text == R"({"a":"\n)" + npm.substr(1) + R"(","b":"<REDACTED:sk_api_key:b657084c>"})");
  CHECK(same(walked.hits, tags({{"sk_api_key", "b657084c"}})));
  const std::string gl = "glpat" + std::string("-") + rand(20);
  const auto short_fit = env.bytes("x " + gl + " y");
  CHECK(short_fit.bytes == "x " + std::string(26, '*') + " y");
  CHECK(same(short_fit.hits, {{"gitlab_token", std::string(26, '*')}}));
  auto r = env.text("\"password\": \"\xED\xA0\x80" + rand(9) + "\"");  // a lone surrogate is hashed as U+FFFD
  CHECK(r.text == R"("password": "<REDACTED:json_secret_field:1a5dfb15>")");
  const auto latin1 = env.bytes("{\"password\":\"\xE9\xFF" + rand(10) + "\"}");  // bytes 0x80-0xFF hash as 2-byte UTF-8
  CHECK(latin1.bytes == R"({"password":"************"})");
  CHECK(same(latin1.hits, {{"json_secret_field", "************"}}));
  r = env.text("Authorization: Bearer\xC2\xA0" + rand(29) + "7");  // U+00A0 is JS whitespace
  CHECK(r.text == "Authorization: Bearer\xC2\xA0<REDACTED:bearer_token:cafd1d16>");
  const std::string mongolian = "Authorization: Bearer\xE1\xA0\x8E" + rand(29) + "7";  // U+180E is not (any more)
  CHECK(env.text(mongolian).text == mongolian);
  const std::string long_s = std::string("\xC5\xBF") + "ecret=" + rand(20) + "12";  // U+017F does not fold to 's'
  CHECK(env.text(long_s).hits.empty());
  const std::string kelvin = std::string("api_\xE2\x84\xAA") + "ey=" + rand(20) + "12";  // U+212A does not fold to 'k'
  CHECK(env.text(kelvin).hits.empty());
}

TEST_CASE("golden: entropy boundary, check regexes and other rule edges") {
  const Env env(kKey);
  Rand rand(11);
  static_cast<void>(rand(36));  // the npm token of extra.ts
  const std::string sk = "sk-" + std::string("proj-") + rand(40) + "7";
  static_cast<void>(rand(20 + 9 + 10 + 29 + 29 + 20 + 20));  // the draws of the previous test case
  // 8 characters once and 4 twice in 16: entropy is exactly 3.5, which passes (>= 3.5).
  CHECK(env.text("token=abcdef12gh34gh34").text == "token=<REDACTED:generic_secret:8df05cc1>");
  CHECK(env.text("token=abcdef12gh34gh33").hits.empty());
  const std::string aws = "AK" + std::string("IA") + rand(16, "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789");
  auto r = env.text("x\r\n" + aws + "\xF0\x9F\x98\x80 " + aws + "x");
  CHECK(r.text == "x\r\n<REDACTED:aws_access_key_id:c3d951ad>\xF0\x9F\x98\x80 " + aws + "x");
  const std::string pgp =
      "-----BEGIN PGP PRIVATE KEY BLOCK-----\n" + rand(40) + "\n-----END PGP PRIVATE KEY BLOCK-----";
  CHECK(env.text(js(json::object({{"k", pgp}}))).text == R"({"k":"<REDACTED:private_key:635e543e>"})");
  const std::string plain = std::string("plain \xFF") + '\0' + " bytes";
  const auto none = env.bytes(plain);
  CHECK(none.bytes == plain);
  CHECK(none.hits.empty());
  r = env.json("{\"a\": \"" + sk + "\"");  // not JSON: the raw-text result stands
  CHECK(r.text == R"({"a": "<REDACTED:sk_api_key:b657084c>")");
  CHECK(env.text("mysql://root:password@h https://u:user@h ftp://a:${PW}@h").hits.empty());
}

TEST_CASE("golden: 7 escaping backslashes are redacted, 15 are not") {
  const Env env(kKey);
  Rand rand(13);
  const std::string tok = rand(24) + "9";
  std::string v = js(json::object({{"apiKey", tok}}));
  for (int i = 0; i < 3; ++i) v = js(json::object({{"o", v}}));
  auto r = env.json(v);
  CHECK(r.text == R"g({"o":"{\"o\":\"{\\\"o\\\":\\\"{\\\\\\\"apiKey\\\\\\\":)g"
                  R"g(\\\\\\\"<REDACTED:json_secret_field:bb9dbcae>\\\\\\\"}\\\"}\"}"})g");
  v = js(json::object({{"o", v}}));
  r = env.json(v);
  CHECK(r.hits.empty());
  CHECK(r.text == v);
}

TEST_CASE("the key file is created once, with mode 0600, and read like readFileSync().trim()") {
  Env env(std::nullopt, "sub/dir/key");
  CHECK_FALSE(fsx::exists(env.key_path()));
  CHECK(env.text("nothing secret here").hits.empty());
  CHECK_FALSE(fsx::exists(env.key_path()));  // the key is only needed for a tag
  Rand rand(13);
  static_cast<void>(rand(24));  // only advances the sequence, as the apiKey test above draws its token first
  const std::string sk = "sk-" + std::string("proj-") + rand(40) + "7";
  // Several threads hit their first secret at once: one key, one warning, the same tag everywhere.
  std::vector<std::string> seen(8);
  {
    std::vector<std::jthread> threads;
    for (size_t t = 0; t < seen.size(); ++t) {
      threads.emplace_back([&env, &seen, &sk, t] {
        for (int i = 0; i < 20; ++i) {
          auto r = env.r().redact_text(" " + sk + " ");
          seen[t] = r && r->hits.size() == 1 ? r->hits[0].tag : "error";
        }
      });
    }
  }
  CHECK(std::ranges::all_of(
      seen, [&](const std::string& t) { return t == seen[0] && t.starts_with("<REDACTED:sk_api_key:"); }));
  const auto key = fsx::read_file(env.key_path());
  REQUIRE(key);
  CHECK(key->size() == 64);
  CHECK(key->find_first_not_of("0123456789abcdef") == std::string::npos);
#ifndef _WIN32  // mode bits are POSIX only
  struct stat st{};
  REQUIRE(::stat(env.key_path().c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) == 0600);
#endif
  const auto entries = env.log().drain();
  const auto created = std::ranges::count_if(entries, [](const Log::Entry& e) {
    return e.level == Log::Level::warn && e.scope == "redact" &&
           e.msg == "created new redaction key; copy it to every collector machine so tags match";
  });
  CHECK(created == 1);
  // A BOM, spaces and a trailing U+3000 around the hex are trimmed, as String.prototype.trim does.
  const Env padded("\xEF\xBB\xBF \t" + std::string(kKey) + "\r\n\xE3\x80\x80");
  CHECK(padded.text(sk).text == "<REDACTED:sk_api_key:461e3767>");
}

TEST_CASE("an unreadable key fails only when a secret needs a tag") {
  const Env env(std::nullopt, "");  // the key path is the temp folder itself
  CHECK(env.text("no secrets").hits.empty());
  Rand rand(13);
  static_cast<void>(rand(24));  // only advances the sequence, as the apiKey test above draws its token first
  const auto r = env.r().redact_text("sk-" + std::string("proj-") + rand(40) + "7");
  REQUIRE_FALSE(r);
  CHECK(contains(r.error().message, "redaction key"));
}
