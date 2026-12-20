// Golden values come from Bun 1.4.4 (the TS oracle); see "JSON" in docs/cpp-port.md. Also tests core/log.
#include <doctest/doctest.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#include "core/json.hpp"
#include "core/log.hpp"

using tdb::Log;
using namespace tdb::json;

namespace {

/** JSON.stringify(JSON.parse(text)), or "ERR" when parse fails. */
std::string round_trip(std::string_view text) {
  const auto v = parse(text);
  if (!v) return "ERR";
  return stringify(*v).value_or("UNDEF");
}

/** A fresh, empty temp folder for one test. */
std::filesystem::path temp_dir() {
  const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
  std::filesystem::path p = std::filesystem::temp_directory_path() / ("tdb-json-test-" + std::to_string(tick));
  std::error_code ec;
  std::filesystem::create_directories(p, ec);
  REQUIRE_FALSE(ec);
  return p;
}

/** Reads a whole file. */
std::string slurp(const std::filesystem::path& p) {
  std::ifstream f(p, std::ios::binary);
  std::stringstream s;
  s << f.rdbuf();
  return s.str();
}

/** Sets an environment variable for this process. */
void set_env(const char* name, const char* value) {
#ifdef _WIN32  // Windows has _putenv_s instead of POSIX setenv
  REQUIRE(_putenv_s(name, value) == 0);
#else
  REQUIRE(setenv(name, value, 1) == 0);
#endif
}

}  // namespace

TEST_CASE("parse and stringify match JSON.parse and JSON.stringify") {
  const std::pair<std::string_view, std::string_view> cases[] = {
      {R"({"b":1,"2":2,"a":3,"1":4,"b":5,"4294967294":6,"4294967295":7,"01":8,"-1":9,"1.0":10,"0":0})",
       R"({"0":0,"1":4,"2":2,"4294967294":6,"b":5,"a":3,"4294967295":7,"01":8,"-1":9,"1.0":10})"},
      {"[1e400,-1e400,1e-400,-1e-400,-0,0.1,123456789012345678901234567890,4.9e-324,2.4703282292062327e-324,"
       "2.4703282292062328e-324,1e0000000000000000000000001,0e99999999999999999999,-0.000e-99999999999999999999,"
       "9007199254740993,1.7976931348623159e308,1E+2,1e-7,123.456e-2]",
       "[null,null,0,0,0,0.1,1.2345678901234568e+29,5e-324,0,5e-324,10,0,0,9007199254740992,null,100,1e-7,1.23456]"},
      {R"("\ud800\udc00\ud800x\udc00\uDBFF")", "\"\xF0\x90\x80\x80\\ud800x\\udc00\\udbff\""},
      {R"("\u0000\u001f\u007f\u2028\u2029\/\\\"\b\f\n\r\t\u00e9\uFEFF")",
       "\"\\u0000\\u001f\x7F\xE2\x80\xA8\xE2\x80\xA9/\\\\\\\"\\b\\f\\n\\r\\t\xC3\xA9\xEF\xBB\xBF\""},
      {R"({"a":1,"a":{"x":1},"a":[2]})", R"({"a":[2]})"},
      {R"({"__proto__":1,"a":2,"constructor":3})", R"({"__proto__":1,"a":2,"constructor":3})"},
      {" \t\n\r[1, 2 ,{ } ,[ ]]\r\n", "[1,2,{},[]]"},
      {"true", "true"},
      {"null", "null"},
      {R"("x")", R"("x")"},
      {"-0", "0"},
      {"[]", "[]"},
      // More than 16 members takes the hash-map path for repeated keys.
      {R"({"k17":1,"k1":2,"k2":3,"k3":4,"k4":5,"k5":6,"k6":7,"k7":8,"k8":9,"k9":10,"k10":11,"k11":12,"k12":13,)"
       R"("k13":14,"k14":15,"k15":16,"k16":17,"k1":18,"7":19,"k17":20})",
       R"({"7":19,"k17":20,"k1":18,"k2":3,"k3":4,"k4":5,"k5":6,"k6":7,"k7":8,"k8":9,"k9":10,"k10":11,"k11":12,)"
       R"("k12":13,"k13":14,"k14":15,"k15":16,"k16":17})"},
      // Raw bytes inside strings: a lone surrogate (WTF-8) is escaped; invalid UTF-8 becomes U+FFFD.
      {"\"\xED\xA0\x80\"", R"("\ud800")"},
      {"\"\xFF" "a\xC0\"", "\"\xEF\xBF\xBD" "a\xEF\xBF\xBD\""},
  };
  for (const auto& [in, want] : cases) {
    CAPTURE(in);
    CHECK(round_trip(in) == want);
  }
}

TEST_CASE("parse rejects what JSON.parse rejects") {
  const std::string_view bad[] = {
      "\xEF\xBB\xBF{}", "[1,]", R"({"a":1,})", "01", "-", "1.", "1e", ".5", "+1", "NaN", "Infinity", "\"\t\"",
      " \xC2\xA0 1", "{a:1}", "'a'", R"("\x")", R"("\u12")", R"("\u12G4")", "[1 2]", "true false", "", " ", "\v1",
      "\"abc", "[", R"({"a")", R"({"a" 1})", "nul", "tru", "-01", "1.e5", "[,1]", R"({"a":1 "b":2})", R"("\U0041")",
      std::string_view("\0", 1), "[1]x", R"({"a":1}})"};
  for (const std::string_view s : bad) {
    CAPTURE(s);
    CHECK_FALSE(parse(s).has_value());
  }
}

TEST_CASE("parse limits nesting depth without recursion") {
  const std::string ok = std::string(kMaxDepth, '[') + std::string(kMaxDepth, ']');
  CHECK(round_trip(ok) == ok);
  const auto deep = parse(std::string(kMaxDepth + 1, '[') + std::string(kMaxDepth + 1, ']'));
  REQUIRE_FALSE(deep.has_value());
  CHECK(deep.error().message.find("nesting deeper than 10000") != std::string::npos);
  // Values built in code may nest deeper: copy, stringify and destroy use explicit stacks.
  Value v = Array{};
  for (int i = 0; i < 200000; ++i) {
    Array a;
    a.push_back(std::move(v));
    v = Value(std::move(a));
  }
  const Value copy = v;
  CHECK(stringify(copy).value_or("").size() == 400002);
}

TEST_CASE("stringify drops undefined members and prints like JSON.stringify(v, null, 2)") {
  const Value v = object({{"a", Array{}},
                          {"b", Object{}},
                          {"c", Array{1, object({{"d", 2}})}},
                          {"e", Undefined{}},
                          {"f", Array{Undefined{}}},
                          {"g", "x"},
                          {"h", nullptr},
                          {"i", true},
                          {"j", -0.0},
                          {"k", std::numeric_limits<double>::quiet_NaN()}});
  CHECK(stringify(v) == R"({"a":[],"b":{},"c":[1,{"d":2}],"f":[null],"g":"x","h":null,"i":true,"j":0,"k":null})");
  CHECK(stringify_pretty(v) ==
        "{\n  \"a\": [],\n  \"b\": {},\n  \"c\": [\n    1,\n    {\n      \"d\": 2\n    }\n  ],\n  \"f\": [\n    null\n"
        "  ],\n  \"g\": \"x\",\n  \"h\": null,\n  \"i\": true,\n  \"j\": 0,\n  \"k\": null\n}");
  CHECK(stringify(object({{"a", Undefined{}}})) == "{}");
  CHECK(stringify_pretty(object({{"a", Undefined{}}})) == "{}");
  CHECK(stringify_pretty(Array{}) == "[]");
  CHECK(stringify_pretty("x") == R"("x")");
  CHECK(stringify_pretty(5) == "5");
  CHECK_FALSE(stringify(Value()).has_value());
  CHECK_FALSE(stringify_pretty(Undefined{}).has_value());
}

TEST_CASE("set, remove and object() follow JS property order") {
  // const o = {b: 1, a: 2}; o['1'] = 3; o.b = 4; o['0'] = 5; o.x = 6; delete o.a; o['4294967295'] = 7; o['10'] = 8
  Value v = object({{"b", 1}, {"a", 2}});
  Object* o = v.mutable_obj();
  REQUIRE(o != nullptr);
  set(*o, "1", 3);
  set(*o, "b", 4);
  set(*o, "0", 5);
  set(*o, "x", 6);
  remove(*o, "a");
  set(*o, "4294967295", 7);
  set(*o, "10", 8);
  remove(*o, "zz");
  CHECK(stringify(v) == R"({"0":5,"1":3,"10":8,"b":4,"x":6,"4294967295":7})");
  CHECK(stringify(object({{"b", 1}, {"2", 2}, {"a", 3}, {"b", 4}})) == R"({"2":2,"b":4,"a":3})");
}

TEST_CASE("accessors read like JS") {
  const auto v = parse(R"({"s":"","n":0,"z":-0,"t":"0","a":[],"o":{},"f":false,"x":null,"m":1.5,"list":[1,"two"]})");
  REQUIRE(v.has_value());
  for (const std::string_view k : {"s", "n", "z", "f", "x", "missing"}) CHECK_FALSE((*v)[k].truthy());
  for (const std::string_view k : {"t", "a", "o", "m"}) CHECK((*v)[k].truthy());
  CHECK_FALSE(Value(std::numeric_limits<double>::quiet_NaN()).truthy());
  CHECK((*v)["missing"].is_undefined());
  CHECK((*v)["x"].is_null());
  CHECK((*v)["x"].is_nullish());
  CHECK((*v)["missing"].is_nullish());
  CHECK((*v)["m"].num() == 1.5);
  CHECK(std::isnan((*v)["s"].num()));
  CHECK((*v)["t"].str() == "0");
  CHECK((*v)["m"].str().empty());
  CHECK((*v)["list"][1].str() == "two");
  CHECK((*v)["list"][2].is_undefined());
  CHECK((*v)["list"].arr().size() == 2);
  CHECK((*v)["m"]["x"].is_undefined());
  CHECK(v->has("x"));
  CHECK_FALSE(v->has("missing"));
  CHECK(v->obj().front().first == "s");
  CHECK(Value(int64_t{9007199254740993}).num() == 9007199254740992.0);
  CHECK(Value("a").is_string());
  CHECK(Value(std::string_view("a")).kind() == Value::Kind::string);
}

TEST_CASE("quote matches JSON.stringify of a string") {
  CHECK(quote("a\"b\\c\x01\x7F\xED\xA0\x80\xF0\x9F\x98\x80\xC3\xA9") ==
        "\"a\\\"b\\\\c\\u0001\x7F\\ud800\xF0\x9F\x98\x80\xC3\xA9\"");
  CHECK(quote("") == "\"\"");
  CHECK(quote("0123456789abcdef\"0123456789") == "\"0123456789abcdef\\\"0123456789\"");
}

TEST_CASE("log lines match log.ts") {
  const Value data = object({{"added", 3}, {"skipped", 0}, {"u", Undefined{}}, {"s", "\xC3\xA9\xE2\x80\xA8\""}});
  CHECK(Log::format(1704164645678, Log::Level::info, "ingest", "batch stored", data) ==
        "2024-01-02T03:04:05.678Z INFO  [ingest] batch stored "
        "{\"added\":3,\"skipped\":0,\"s\":\"\xC3\xA9\xE2\x80\xA8\\\"\"}\n");
  CHECK(Log::format(0, Log::Level::warn, "collect", "no data", Value()) ==
        "1970-01-01T00:00:00.000Z WARN  [collect] no data\n");
  CHECK(Log::format(0, Log::Level::debug, "s", "m", Object{}) == "1970-01-01T00:00:00.000Z DEBUG [s] m {}\n");
  CHECK(Log::format(0, Log::Level::error, "server", "failed", object({{"n", -0.0}, {"arr", Array{Undefined{}, 1}}})) ==
        "1970-01-01T00:00:00.000Z ERROR [server] failed {\"n\":0,\"arr\":[null,1]}\n");
  CHECK(Log::name(Log::Level::warn) == "warn");
}

TEST_CASE("Log reads LOG_LEVEL, writes to a file and queues entries") {
  set_env("LOG_LEVEL", "warn");
  CHECK_FALSE(Log().enabled(Log::Level::info));
  CHECK(Log().enabled(Log::Level::warn));
  set_env("LOG_LEVEL", "bogus");
  CHECK(Log().enabled(Log::Level::info));
  CHECK_FALSE(Log().enabled(Log::Level::debug));

  const std::filesystem::path dir = temp_dir();
  Log log(Log::Level::info);
  REQUIRE(log.to_file((dir / "a" / "b" / "log.txt").string()).has_value());
  log.enable_queue(2);
  log.debug("flow", "hidden");
  log.info("flow", "one", object({{"k", "v"}}));
  log.warn("flow", "two");
  log.error("flow", "three");
  const std::string text = slurp(dir / "a" / "b" / "log.txt");
  CHECK(text.find("DEBUG") == std::string::npos);
  CHECK(text.find(" INFO  [flow] one {\"k\":\"v\"}\n") != std::string::npos);
  CHECK(text.ends_with(" ERROR [flow] three\n"));
  const std::string_view rest = "INFO  [flow] one {\"k\":\"v\"}\nWARN  [flow] two\nERROR [flow] three\n";
  CHECK(text.size() == 3 * 25 + rest.size());  // each line starts with a 24-character time and a space
  const auto entries = log.drain();
  REQUIRE(entries.size() == 2);  // the oldest was dropped
  CHECK(entries[0].msg == "two");
  CHECK(entries[1].level == Log::Level::error);
  CHECK(entries[1].scope == "flow");
  CHECK(entries[1].data.is_undefined());
  CHECK(log.dropped() == 1);
  CHECK(log.drain().empty());
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE("Log::to_file reads its path as UTF-8, also on Windows") {
  // No ANSI code page has all of "Zoë-日本": read through one, the path would name another folder (R2-03).
  const std::filesystem::path dir = temp_dir();
  const std::u8string base = dir.u8string();
  Log log(Log::Level::info);
  REQUIRE(log.to_file(std::string(base.begin(), base.end()) + "/Zo\u00eb-\u65e5\u672c/log.txt").has_value());
  log.info("flow", "one");
  CHECK(slurp(dir / std::filesystem::path(u8"Zo\u00eb-\u65e5\u672c") / "log.txt").ends_with(" INFO  [flow] one\n"));
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}
