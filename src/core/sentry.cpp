#include "core/sentry.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

#include "core/config.hpp"
#include "core/crypto.hpp"
#include "core/fsx.hpp"
#include "core/http.hpp"
#include "core/json.hpp"
#include "core/text.hpp"

namespace tdb {
namespace {

constexpr std::string_view kScope = "sentry";
constexpr std::string_view kSdkName = "transcriptdb.cpp";
constexpr size_t kMaxQueuedLogs = 1000;     // Sentry's limit for buffered log lines
constexpr size_t kMaxQueuedItems = 100;     // check-ins and transactions waiting for the sender
constexpr size_t kMaxLogsPerEnvelope = 100;
constexpr size_t kMaxEventsPerPass = 64;    // like the SDK transport, which keeps at most 64 requests in flight
constexpr double kLogFlushMs = 5000;        // logs go out when 100 are buffered or the oldest is 5 s old
constexpr double kPauseMs = 60000;          // after a 429, a 5xx or a network error: drop, do not retry (Sentry asks so)
constexpr double kReportMs = 60000;         // at most one "dropped telemetry" warning per minute
constexpr double kSendTimeoutS = 10;
constexpr auto kPoll = std::chrono::seconds(1);
constexpr std::array<int, 4> kSeverity = {5, 9, 13, 17};  // severity_number of debug, info, warn, error

/** Returns: Date.now(). */
double now_ms() {
  using std::chrono::duration_cast, std::chrono::milliseconds, std::chrono::system_clock;
  return static_cast<double>(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

/** Returns: whether c is in JS `\w` ([A-Za-z0-9_]). */
bool is_word(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

/** Returns: the index after the run of `\w` characters that starts at i. */
size_t word_end(std::string_view s, size_t i) {
  while (i < s.size() && is_word(s[i])) ++i;
  return i;
}

/** Returns: `Number(s)` for decimal text ("" and blanks give 0), NaN for anything else (JS also reads 0x1). */
double to_number(std::string_view s) {
  constexpr std::string_view kBlank = " \t\n\v\f\r";
  const size_t first = s.find_first_not_of(kBlank);
  if (first == std::string_view::npos) return 0;
  s = s.substr(first, s.find_last_not_of(kBlank) + 1 - first);
  if (s.size() > 1 && s[0] == '+' && s[1] != '-') s.remove_prefix(1);  // from_chars takes no '+'
  // from_chars also reads "inf" and "nan", which Number() does not.
  const bool numeric = std::isdigit(static_cast<unsigned char>(s[0])) != 0 || s[0] == '.' || s[0] == '-';
  double v = 0;
  const auto [end, ec] = std::from_chars(s.data(), std::to_address(s.end()), v);
  const bool whole = numeric && ec == std::errc() && end == std::to_address(s.end());
  return whole ? v : std::numeric_limits<double>::quiet_NaN();
}

/** Returns: String(v) for a value that is not an array (an array item that is an array prints as JSON). */
std::string scalar_string(const json::Value& v) {
  if (v.is_string()) return std::string(v.str());
  if (v.is_number()) return text::js_number(v.num());
  if (v.is_bool()) return v.boolean() ? "true" : "false";
  if (v.is_nullish()) return v.is_null() ? "null" : "undefined";
  return v.is_object() ? "[object Object]" : json::stringify(v).value_or("");
}

/** Returns: String(v): arrays join their items with ',' (null and undefined items print nothing). */
std::string js_string(const json::Value& v) {
  if (!v.is_array()) return scalar_string(v);
  std::string out;
  for (size_t i = 0; i < v.arr().size(); ++i) {
    if (i > 0) out += ',';
    if (!v.arr()[i].is_nullish()) out += scalar_string(v.arr()[i]);
  }
  return out;
}

/** Returns: a log attribute as the SDK types it (after the JSON round trip of the scrub, numbers are finite). */
json::Value typed_attr(const json::Value& v) {
  const auto typed = [](json::Value value, std::string_view type) {
    return json::object({{"value", std::move(value)}, {"type", type}});
  };
  if (v.is_string()) return typed(text::to_utf8(v.str()), "string");  // lone surrogates become U+FFFD
  if (v.is_bool()) return typed(v, "boolean");
  if (v.is_number()) return typed(v, std::trunc(v.num()) == v.num() ? "integer" : "double");
  return typed(json::stringify(v).value_or(""), "string");  // null and objects: the SDK's JSON text fallback
}

/** Returns: the span status for an HTTP status (getSpanStatusFromHttpCode in the SDK). */
std::string_view span_status(int code) {
  if (code >= 100 && code < 400) return "ok";
  constexpr std::array<std::pair<int, std::string_view>, 10> kNamed = {{
      {401, "unauthenticated"}, {403, "permission_denied"}, {404, "not_found"}, {409, "already_exists"},
      {413, "failed_precondition"}, {429, "resource_exhausted"}, {499, "cancelled"}, {501, "unimplemented"},
      {503, "unavailable"}, {504, "deadline_exceeded"},
  }};
  for (const auto& [n, name] : kNamed) {
    if (n == code) return name;
  }
  if (code >= 400 && code < 500) return "invalid_argument";
  return code >= 500 && code < 600 ? "internal_error" : "unknown_error";
}

}  // namespace

namespace sentry {

Result<Dsn> parse_dsn(std::string_view dsn) {
  const std::string_view s = dsn.substr(0, dsn.find_first_of("\r\n"));  // the SDK's `(.+)` stops at a line break
  const size_t scheme_end = word_end(s, 0);
  const std::string_view scheme = s.substr(0, scheme_end);
  if (scheme_end == 0 || s.substr(scheme_end, 3) != "://") return fail("invalid Sentry DSN: no <scheme>://");
  if (scheme != "http" && scheme != "https") return fail(std::format("invalid Sentry DSN: scheme {} is not http(s)", scheme));
  const size_t key_end = word_end(s, scheme_end + 3);
  const std::string_view key = s.substr(scheme_end + 3, key_end - scheme_end - 3);
  size_t i = key_end < s.size() && s[key_end] == ':' ? word_end(s, key_end + 1) : key_end;  // skips the old secret
  if (key.empty() || i >= s.size() || s[i] != '@') return fail("invalid Sentry DSN: no <public key>@");
  const size_t host_start = ++i;
  const bool v6 = i < s.size() && s[i] == '[';  // [IPv6] takes [:.%\w]; a name takes [\w.-]
  for (i += v6 ? 1 : 0; i < s.size() && (is_word(s[i]) || s[i] == '.' || (v6 ? s[i] == ':' || s[i] == '%' : s[i] == '-'));) ++i;
  if (v6 && (i == host_start + 1 || i >= s.size() || s[i] != ']')) return fail("invalid Sentry DSN: bad [host]");
  i += v6 ? 1 : 0;
  const std::string_view host = s.substr(host_start, i - host_start);
  size_t port_end = i;
  if (i < s.size() && s[i] == ':') {
    for (port_end = i + 1; port_end < s.size() && std::isdigit(static_cast<unsigned char>(s[port_end])) != 0;) ++port_end;
  }
  const std::string_view port = s.substr(i, port_end - i);  // ":<digits>" or empty
  if (host.empty() || port == ":" || port_end + 1 >= s.size() || s[port_end] != '/') {
    return fail("invalid Sentry DSN: no <host>[:<port>]/<project id>");
  }
  const std::string_view rest = s.substr(port_end + 1);
  const size_t cut = rest.rfind('/');
  const std::string_view path = cut == std::string_view::npos ? std::string_view() : rest.substr(0, cut);
  std::string_view project = cut == std::string_view::npos ? rest : rest.substr(cut + 1);
  const size_t digits = std::min(project.find_first_not_of("0123456789"), project.size());
  if (digits == 0) return fail("invalid Sentry DSN: the project id is not a number");
  project = project.substr(0, digits);  // "42abc" is project 42, as in the SDK
  return Dsn{.endpoint = std::format("{}://{}{}{}{}/api/{}/envelope/", scheme, host, port, path.empty() ? "" : "/", path, project),
             .public_key = std::string(key)};
}

bool traced(std::string_view name) {
  return !name.contains("/v1/flow") && !name.contains("/v1/health") && name != "GET /";
}

}  // namespace sentry

/** A queued check-in or transaction: envelope item type, payload and the envelope's trace header. */
struct Item {
  std::string type;
  json::Value payload;
  json::Value trace;
};

/** The client state shared by callers and the sender thread. */
struct Sentry::Impl {
  Impl(Log& l, const Redactor& r, sentry::Dsn d, std::string_view ver, double sample_rate, uint64_t seed)
      : log(l),
        redactor(r),
        dsn(std::move(d)),
        version(ver),
        release(std::format("transcriptdb@{}", ver)),
        environment(fsx::env_var("SENTRY_ENVIRONMENT").value_or("production")),
        server_name(fsx::hostname()),
        rate(sample_rate),
        rng(seed),
        trace_id(id(16)) {}

  [[nodiscard]] std::string id(size_t bytes);
  [[nodiscard]] bool sample();
  void enqueue(Item item);
  [[nodiscard]] json::Value sdk() const;
  [[nodiscard]] json::Value dsc(std::string_view trace) const;
  [[nodiscard]] json::Value trace_context(std::string_view trace) { return json::object({{"trace_id", trace}, {"span_id", id(8)}}); }
  [[nodiscard]] std::optional<json::Value> scrub(std::string_view type, const json::Value& v);
  [[nodiscard]] std::optional<json::Value> log_item(const Log::Entry& e);
  [[nodiscard]] json::Value event(const Log::Entry& e);
  [[nodiscard]] std::string envelope(json::Object item, const json::Value& payload, const json::Value& trace) const;
  void post(std::string_view type, const std::string& body);
  void send(std::string_view type, const json::Value& payload, const json::Value& trace);
  void flush_logs();
  void report_drops(double now, bool last);
  void pass(bool last);
  void run(const std::stop_token& stop);

  Log& log;
  const Redactor& redactor;
  const sentry::Dsn dsn;
  const std::string version;
  const std::string release;
  const std::string environment;
  const std::string server_name;
  const double rate;

  std::mutex mu;  // guards rng, queue and queue_drops (callers and the sender use them)
  std::mt19937_64 rng;
  std::deque<Item> queue;
  uint64_t queue_drops = 0;

  const std::string trace_id;  // one trace for the process, like the SDK's propagation context outside requests

  // Used by the sender thread only.
  std::vector<json::Value> logs;  // serialized logs waiting for the next log envelope
  double first_log_ms = 0;
  double last_log_ms = -1;  // sentry.timestamp.sequence counts lines within one millisecond
  uint64_t sequence = 0;
  std::string last_event;  // message and fingerprint of the last event sent (Dedupe)
  double paused_until = 0;
  uint64_t send_drops = 0;
  uint64_t reported_drops = 0;
  double last_report = 0;

  std::condition_variable_any cv;
  std::jthread sender;  // last member: destroyed first, so the final pass still sees everything above
};

std::string Sentry::Impl::id(size_t bytes) {
  const std::scoped_lock lock(mu);
  std::string out;
  for (size_t i = 0; i < bytes; i += 8) out += std::format("{:016x}", rng());
  return out.substr(0, bytes * 2);
}

bool Sentry::Impl::sample() {
  if (!(rate > 0 && rate <= 1)) return false;  // the SDK ignores rates outside [0, 1], and NaN
  const std::scoped_lock lock(mu);
  return std::uniform_real_distribution<double>(0.0, 1.0)(rng) < rate;
}

void Sentry::Impl::enqueue(Item item) {
  const std::scoped_lock lock(mu);
  if (queue.size() >= kMaxQueuedItems) {
    ++queue_drops;  // reported by the sender
    return;
  }
  queue.push_back(std::move(item));
}

json::Value Sentry::Impl::sdk() const { return json::object({{"name", kSdkName}, {"version", version}}); }

json::Value Sentry::Impl::dsc(std::string_view trace) const {
  return json::object({{"environment", environment}, {"release", release}, {"public_key", dsn.public_key}, {"trace_id", trace}});
}

std::optional<json::Value> Sentry::Impl::scrub(std::string_view type, const json::Value& v) {
  const auto clean = redactor.redact_json(json::stringify(v).value_or("null"));
  auto out = clean ? json::parse(clean->text) : Result<json::Value>(std::unexpected(clean.error()));
  if (out) return std::move(*out);
  ++send_drops;
  log.warn(kScope, "scrub failed; dropped", json::object({{"type", type}, {"error", out.error().message}}));
  return std::nullopt;
}

std::optional<json::Value> Sentry::Impl::log_item(const Log::Entry& e) {
  json::Object attrs;  // { scope, ...data } with objects (and null) as JSON text, then the SDK's attributes
  json::set(attrs, "scope", e.scope);
  for (const json::Member& m : e.data.obj()) {
    const bool as_json = m.second.is_object() || m.second.is_array() || m.second.is_null();  // typeof v === 'object'
    json::set(attrs, m.first, as_json ? json::Value(json::stringify(m.second).value_or("")) : m.second);
  }
  json::set(attrs, "sentry.release", release);
  json::set(attrs, "sentry.environment", environment);
  json::set(attrs, "sentry.sdk.name", kSdkName);
  json::set(attrs, "sentry.sdk.version", version);
  json::set(attrs, "server.address", server_name);
  const std::string_view level = Log::name(e.level);
  const auto raw = scrub("log", json::object({{"level", level}, {"message", std::format("[{}] {}", e.scope, e.msg)},
                                              {"attributes", std::move(attrs)}}));
  if (!raw) return std::nullopt;
  json::Object typed;
  for (const json::Member& m : (*raw)["attributes"].obj()) json::set(typed, text::to_utf8(m.first), typed_attr(m.second));
  sequence = e.time_ms == last_log_ms ? sequence + 1 : 0;
  last_log_ms = e.time_ms;
  json::set(typed, "sentry.timestamp.sequence", json::object({{"value", sequence}, {"type", "integer"}}));
  return json::object({{"timestamp", e.time_ms / 1000}, {"level", (*raw)["level"]},
                       {"body", text::to_utf8((*raw)["message"].str())}, {"trace_id", trace_id},
                       {"severity_number", kSeverity.at(static_cast<size_t>(e.level))}, {"attributes", std::move(typed)}});
}

json::Value Sentry::Impl::event(const Log::Entry& e) {
  const json::Value& d = e.data;
  const std::string host = d["host"].is_nullish() ? server_name : js_string(d["host"]);
  const std::string adapter = d["adapter"].is_nullish() ? std::string() : js_string(d["adapter"]);
  return json::object({
      {"event_id", id(16)},
      {"level", "error"},
      {"message", std::format("[{}] {}", e.scope, e.msg)},
      {"platform", "native"},
      {"contexts", json::object({{"trace", trace_context(trace_id)}})},
      {"server_name", server_name},
      {"timestamp", e.time_ms / 1000},
      {"environment", environment},
      {"release", release},
      {"sdk", sdk()},
      {"extra", d.obj().empty() ? json::Value() : d},  // the SDK sets extra only when data has keys
      {"tags", json::object({{"scope", e.scope}, {"host", host}, {"adapter", adapter}})},
      {"fingerprint", json::Array{e.scope, e.msg, host, adapter}},
  });
}

std::string Sentry::Impl::envelope(json::Object item, const json::Value& payload, const json::Value& trace) const {
  const std::string body = json::stringify(payload).value_or("null");
  json::set(item, "length", body.size());
  // Undefined fields (no event_id, no trace) are left out by stringify.
  const json::Value head = json::object({{"event_id", payload["event_id"]},
                                         {"sent_at", text::iso_string(now_ms()).value_or("")},
                                         {"sdk", sdk()},
                                         {"trace", trace}});
  return std::format("{}\n{}\n{}\n", json::stringify(head).value_or("{}"), json::stringify(json::Value(std::move(item))).value_or("{}"), body);
}

void Sentry::Impl::post(std::string_view type, const std::string& body) {
  if (now_ms() < paused_until) {
    ++send_drops;
    return;
  }
  const http::Headers headers = {
      {"X-Sentry-Auth", std::format("Sentry sentry_version=7, sentry_key={}, sentry_client={}/{}", dsn.public_key, kSdkName, version)},
      {"Content-Type", "application/x-sentry-envelope"}};
  const auto r = http::request("POST", dsn.endpoint, headers, body, kSendTimeoutS);
  if (r && r->status >= 200 && r->status < 300) {
    log.debug(kScope, "sent", json::object({{"type", type}, {"bytes", body.size()}}));
    return;
  }
  const bool pause = !r || r->status == 429 || r->status >= 500;
  if (pause) paused_until = now_ms() + kPauseMs;
  ++send_drops;
  // Logged at warn with scope "sentry": pass() never forwards these, so a failing Sentry cannot feed itself.
  log.warn(kScope, "send failed", json::object({{"type", type},
                                                 {"status", r ? json::Value(r->status) : json::Value()},
                                                 {"error", r ? text::decode_utf8(r->body.substr(0, 300)) : r.error().message},
                                                 {"pausedS", pause ? kPauseMs / 1000 : 0}}));
}

void Sentry::Impl::send(std::string_view type, const json::Value& payload, const json::Value& trace) {
  if (const auto clean = scrub(type, payload)) post(type, envelope(json::object({{"type", type}}).obj(), *clean, trace));
}

void Sentry::Impl::flush_logs() {
  for (size_t at = 0; at < logs.size(); at += kMaxLogsPerEnvelope) {
    json::Array items;
    for (size_t i = at; i < std::min(logs.size(), at + kMaxLogsPerEnvelope); ++i) items.push_back(std::move(logs[i]));
    const json::Object head = json::object({{"type", "log"}, {"item_count", items.size()},
                                            {"content_type", "application/vnd.sentry.items.log+json"}}).obj();
    post("log", envelope(head, json::object({{"version", 2}, {"items", std::move(items)}}), {}));
  }
  logs.clear();
}

void Sentry::Impl::report_drops(double now, bool last) {
  uint64_t queued = 0;
  {
    const std::scoped_lock lock(mu);
    queued = queue_drops;
  }
  const uint64_t total = log.dropped() + send_drops + queued;
  if (total == reported_drops || (!last && now - last_report < kReportMs)) return;
  reported_drops = total;
  last_report = now;
  log.warn(kScope, "dropped telemetry",
           json::object({{"logLines", log.dropped()}, {"envelopes", send_drops}, {"queueFull", queued}}));
}

void Sentry::Impl::pass(bool last) {
  const double now = now_ms();
  size_t events = 0;
  for (const Log::Entry& e : log.drain()) {
    if (e.scope == kScope && e.level != Log::Level::info) continue;  // the sender's own lines are never fed back
    if (logs.empty()) first_log_ms = now;
    if (auto item = log_item(e)) logs.push_back(std::move(*item));
    if (e.level != Log::Level::error) continue;
    const json::Value ev = event(e);
    // The SDK's Dedupe drops an event with the same message and fingerprint as the one before it.
    std::string key = json::stringify(json::Array{ev["message"], ev["fingerprint"]}).value_or("");
    if (key == last_event) {
      log.debug(kScope, "duplicate event dropped", json::object({{"message", ev["message"]}}));
      continue;
    }
    last_event = std::move(key);
    if (events++ < kMaxEventsPerPass) {
      send("event", ev, dsc(trace_id));
    } else {
      ++send_drops;
    }
  }
  if (!logs.empty() && (last || logs.size() >= kMaxLogsPerEnvelope || now - first_log_ms >= kLogFlushMs)) flush_logs();
  std::deque<Item> items;
  {
    const std::scoped_lock lock(mu);
    items.swap(queue);
  }
  for (const Item& item : items) send(item.type, item.payload, item.trace);
  report_drops(now, last);
}

void Sentry::Impl::run(const std::stop_token& stop) {
  while (!stop.stop_requested()) {  // runs until the Sentry is destroyed
    {
      std::unique_lock lock(mu);
      // Wakes after kPoll or at once when stop is requested; the result (always false) is not needed.
      static_cast<void>(cv.wait_for(lock, stop, kPoll, [] { return false; }));
    }
    pass(false);
  }
  pass(true);
}

Sentry::Sentry(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Sentry::Sentry(Sentry&& other) noexcept = default;
Sentry& Sentry::operator=(Sentry&& other) noexcept = default;
Sentry::~Sentry() = default;

bool Sentry::on() const { return impl_ != nullptr; }

Result<Sentry> Sentry::start(Log& log, const Redactor& redactor, const Paths& paths, std::string_view version) {
  json::Value dsn;  // process.env.SENTRY_DSN ?? load('server.json').sentryDsn
  if (auto env = fsx::env_var("SENTRY_DSN")) {
    dsn = std::move(*env);
  } else {
    const auto cfg = config::load(paths.config_dir, "server.json", json::object({{"tokens", json::Object{}}}));
    if (!cfg) return std::unexpected(cfg.error());
    dsn = (*cfg)["sentryDsn"];
  }
  if (!dsn.truthy()) {
    log.info(kScope, "off: no SENTRY_DSN or sentryDsn in server.json");
    return Sentry(nullptr);
  }
  auto parsed = dsn.is_string() ? sentry::parse_dsn(dsn.str()) : Result<sentry::Dsn>(fail("invalid Sentry DSN: not a string"));
  if (!parsed) {  // the SDK printed "Invalid Sentry Dsn" and sent nothing
    log.warn(kScope, "off: invalid DSN", json::object({{"error", parsed.error().message}}));
    return Sentry(nullptr);
  }
  const auto seed = crypto::random_bytes(8);
  if (!seed) return std::unexpected(seed.error());
  uint64_t seed_value = 0;
  for (const char c : *seed) seed_value = (seed_value << 8) | static_cast<unsigned char>(c);
  const double rate = to_number(fsx::env_var("SENTRY_TRACES_SAMPLE_RATE").value_or("0.1"));
  auto impl = std::make_unique<Impl>(log, redactor, std::move(*parsed), version, rate, seed_value);
  log.enable_queue(kMaxQueuedLogs);
  impl->sender = std::jthread([p = impl.get()](const std::stop_token& stop) { p->run(stop); });
  log.info(kScope, "on", json::object({{"release", version}, {"tracesSampleRate", rate}}));
  return Sentry(std::move(impl));
}

void Sentry::check_in(std::string_view slug, bool ok, double every_min) {
  if (!impl_ || !std::isfinite(every_min) || every_min <= 0) return;
  Impl& s = *impl_;
  const double m = std::max(1.0, std::floor(every_min + 0.5));  // Math.max(1, Math.round(everyMin))
  const json::Value config = json::object({
      {"schedule", json::object({{"type", "interval"}, {"value", m}, {"unit", "minute"}})},
      {"checkin_margin", m},
      {"max_runtime", 60},
      {"failure_issue_threshold", 2},
      {"recovery_threshold", 1},
  });
  s.enqueue({.type = "check_in",
             .payload = json::object({{"check_in_id", s.id(16)}, {"monitor_slug", slug}, {"status", ok ? "ok" : "error"},
                                      {"release", s.release}, {"environment", s.environment}, {"monitor_config", config},
                                      {"contexts", json::object({{"trace", s.trace_context(s.trace_id)}})}}),
             .trace = s.dsc(s.trace_id)});
}

void Sentry::request(std::string_view method, std::string_view path, int status, double start_ms, double end_ms) {
  if (!impl_) return;
  Impl& s = *impl_;
  const std::string name = std::format("{} {}", method, path);
  if (!sentry::traced(name) || !s.sample()) return;
  const std::string trace = s.id(16);
  const json::Value data = json::object({{"http.request.method", method}, {"url.path", path}, {"http.response.status_code", status}});
  const json::Value context = json::object({{"trace_id", trace}, {"span_id", s.id(8)}, {"op", "http.server"},
                                            {"origin", "auto.http.server"}, {"status", span_status(status)}, {"data", data}});
  json::Value payload = json::object({
      {"event_id", s.id(16)},
      {"type", "transaction"},
      {"transaction", name},
      {"transaction_info", json::object({{"source", "url"}})},
      {"start_timestamp", start_ms / 1000},
      {"timestamp", end_ms / 1000},
      {"platform", "native"},
      {"server_name", s.server_name},
      {"release", s.release},
      {"environment", s.environment},
      {"contexts", json::object({{"trace", context}})},
      {"spans", json::Array{}},
      {"sdk", s.sdk()},
  });
  json::Value trace_header = json::object({{"environment", s.environment}, {"release", s.release}, {"public_key", s.dsn.public_key},
                                           {"trace_id", trace}, {"transaction", name}, {"sample_rate", text::js_number(s.rate)},
                                           {"sampled", "true"}});
  s.enqueue({.type = "transaction", .payload = std::move(payload), .trace = std::move(trace_header)});
}

}  // namespace tdb
