// Port of src/server.ts (and the shared parts of src/cli.ts). See server.hpp.
#include "server.hpp"

#include <httplib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "adapters/adapters.hpp"
#include "core/fifo_mutex.hpp"
#include "core/fsx.hpp"
#include "core/normalize.hpp"
#include "core/sentry.hpp"
#include "core/store.hpp"
#include "core/text.hpp"
#include "flow.hpp"
#include "ingest.hpp"

#if defined(__GLIBC__)  // malloc_trim and mallopt exist only in glibc; the release server runs on glibc Linux
#include <malloc.h>
#endif

namespace tdb {
namespace {

constexpr std::string_view kVersion = TDB_VERSION;
constexpr std::string_view kJson = "application/json;charset=utf-8";  // Response.json()
constexpr size_t kLoggedCollectorErrors = 10;                         // `p.errors.slice(0, 10)`
constexpr double kMaxEverySeconds = 1e9;                              // keeps the loop's wait in chrono's range
constexpr std::chrono::seconds kIdleTimeout{10};                      // Bun.serve's default idleTimeout
constexpr size_t kKeepAliveRequests = 1000000;  // Bun.serve has no per-connection cap; httplib closes after 100
constexpr size_t kMinWorkers = 8;                                     // httplib's default pool size
constexpr size_t kMaxWorkers = 32;
constexpr size_t kMaxQueuedConnections = 256;

/** Returns freed heap memory to the OS. glibc keeps memory freed by each worker thread in that thread's arena, so
 *  big batches held 3.7 GB after a full-home upload without this. */
void release_heap() {
#if defined(__GLIBC__)  // glibc-only API; other C libraries return free memory on their own
  static_cast<void>(malloc_trim(0));  // best effort: the result only says whether any memory was released
#endif
}

/** Returns: ms since the epoch, like `Date.now()`. */
double now_ms() {
  using std::chrono::duration_cast, std::chrono::milliseconds, std::chrono::system_clock;
  return static_cast<double>(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

/** Returns: the header value without a leading `Bearer` and white space (`replace(/^Bearer\s+/i, '')`). */
std::string_view bearer_token(std::string_view h) {
  constexpr std::string_view kBearer = "bearer";
  const bool named = h.size() > kBearer.size() &&
                     std::ranges::equal(h.substr(0, kBearer.size()), kBearer,
                                        [](char a, char b) { return (a | 0x20) == b; });  // ASCII case folding
  size_t i = named ? kBearer.size() : h.size();
  while (i < h.size()) {  // each pass moves past one code point
    const text::CodePoint c = text::next_wtf8(h, i);
    if (!text::js_space(c.cp)) break;
    i += c.len;
  }
  return named && i > kBearer.size() ? h.substr(i) : h;
}

/** Returns: whether a dist file name is safe to serve (`/^[\w.-]+$/`). */
bool dist_name_ok(std::string_view name) {
  return !name.empty() && std::ranges::all_of(name, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
  });
}

/** Returns: whether a path segment is `.` (dots 1) or `..` (dots 2) for the URL parser, also as `%2e`. */
bool dot_segment(std::string_view seg, size_t dots) {
  size_t n = 0;
  while (!seg.empty() && n <= dots) {  // each pass removes one '.' or "%2e", or returns
    const bool escaped = seg.size() >= 3 && seg[0] == '%' && seg[1] == '2' && (seg[2] | 0x20) == 'e';
    if (!escaped && seg[0] != '.') return false;
    seg.remove_prefix(escaped ? 3 : 1);
    ++n;
  }
  return seg.empty() && n == dots;
}

/** Sets a JSON answer like `Response.json(v, {status})`. */
void set_json(httplib::Response& res, int status, const json::Value& v) {
  res.status = status;
  res.set_content(json::stringify(v).value_or("null"), std::string(kJson));
}

/** Calls set_json(). Returns: nothing, so that a route can return it. */
[[nodiscard]] Result<void> reply(httplib::Response& res, int status, const json::Value& v) {
  set_json(res, status, v);
  return {};
}

/**
 * Builds `{host, ...e}` in O(n) (json::set per member would be O(n^2)). JS lists the integer-like keys first, in
 * ascending order, then `host` (e.host replaces its value, not its place), then e's other keys in order. An array
 * spreads its items and a string its UTF-16 code units, by index.
 *
 * Args:
 *   host: The token's machine.
 *   e: One item of the heartbeat's `errors`, as parsed (so an object is already in JS key order).
 *
 * Returns:
 *   The members of the new object.
 */
json::Object with_host(const std::string& host, const json::Value& e) {
  const text::U16 units = e.is_string() ? text::to_u16(e.str()) : text::U16{};
  json::Object o;
  o.reserve(e.obj().size() + e.arr().size() + units.size() + 1);
  for (size_t i = 0; i < e.arr().size(); ++i) o.emplace_back(std::to_string(i), e.arr()[i]);
  for (size_t i = 0; i < units.size(); ++i) o.emplace_back(std::to_string(i), text::from_u16(std::span(units).subspan(i, 1)));
  for (const auto& [k, x] : e.obj()) {
    if (json::array_index(k)) o.emplace_back(k, x);
  }
  o.emplace_back("host", e.has("host") ? e["host"] : json::Value(host));
  for (const auto& [k, x] : e.obj()) {
    if (!json::array_index(k) && k != "host") o.emplace_back(k, x);
  }
  return o;
}

/** Returns: the TS error text for `p.errors.slice(0, 10)` on a heartbeat whose `errors` is not an array. */
std::string errors_type_error(const json::Value& errors) {
  if (errors.is_nullish()) {
    return std::format("TypeError: {} is not an object (evaluating 'p.errors.slice')", errors.is_null() ? "null" : "undefined");
  }
  return "TypeError: p.errors.slice is not a function. (In 'p.errors.slice(0, 10)', 'p.errors.slice' is undefined)";
}

}  // namespace

namespace detail {

std::string url_pathname(std::string_view target) {
  target = target.substr(0, target.find_first_of("?#"));
  if (!target.starts_with('/') && target.contains("://")) {  // absolute form: drop scheme and authority
    const size_t p = target.find_first_of("/\\", target.find("://") + 3);
    target = p == std::string_view::npos ? "/" : target.substr(p);
  }
  std::vector<std::string> segs;
  size_t start = target.starts_with('/') ? 1 : 0;
  for (size_t n = 0; n <= target.size(); ++n) {  // one segment per pass; start only grows
    const size_t end = std::min(target.find_first_of("/\\", start), target.size());
    const std::string_view seg = target.substr(start, end - start);
    const bool last = end == target.size();
    if (dot_segment(seg, 2)) {
      if (!segs.empty()) segs.pop_back();
      if (last) segs.emplace_back();
    } else if (dot_segment(seg, 1)) {
      if (last) segs.emplace_back();
    } else {
      segs.emplace_back(seg);
    }
    if (last) break;
    start = end + 1;
  }
  std::string out;
  for (const std::string& s : segs) out.append("/").append(s);
  return out.empty() ? "/" : out;
}

}  // namespace detail

/** The running parts of a Server. Threads are the last members, so they stop before anything they use goes away. */
struct Server::Impl {
  /** Args: as in Server::start(), plus the started Sentry. */
  Impl(db::Db& d, const ServeOptions& o, const Paths& p, const Redactor& r, Log& l, Sentry s)
      : db(d), opts(o), paths(p), red(r), log(l), sentry(std::move(s)), flow(l) {}
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  ~Impl() { stop(); }

  [[nodiscard]] Result<void> listen();
  void set_limits();
  void stop();
  void loop();
  void handle(const httplib::Request& req, httplib::Response& res);
  [[nodiscard]] Result<void> route(const httplib::Request& req, httplib::Response& res, const std::string& path);
  [[nodiscard]] Result<std::optional<std::string>> auth(const httplib::Request& req) const;
  [[nodiscard]] Result<void> flow_view(httplib::Response& res);
  [[nodiscard]] Result<void> dist(httplib::Response& res, std::string_view name) const;
  [[nodiscard]] Result<void> onboard(const httplib::Request& req, httplib::Response& res, std::string_view file);
  [[nodiscard]] Result<void> heartbeat(const httplib::Request& req, httplib::Response& res, const std::string& host);
  [[nodiscard]] Result<void> upload(const httplib::Request& req, httplib::Response& res, const std::string& host);
  /** What store_batch did. upload() notes and logs it after it releases db_lock, as TS does after withDb. */
  struct Stored {
    Result<json::Value> answer;                       // BatchResult as JSON, or the error
    std::optional<BatchEvent> event = std::nullopt;   // nullopt: TS notes no event (no source, unknown adapter)
    std::optional<json::Value> logged = std::nullopt;  // the data of `[serve] batch stored`, when TS logs it
  };
  [[nodiscard]] Stored store_batch(const httplib::Request& req, const std::string& host);

  db::Db& db;
  ServeOptions opts;
  const Paths& paths;
  const Redactor& red;
  Log& log;
  Sentry sentry;
  Flow flow;
  std::optional<db::Db> flow_db;  // read-only connection for /v1/flow; nullopt: use `db` under `db_lock`
  FifoMutex db_lock;              // one writer at a time, in arrival order (TS withDb)
  std::mutex flow_lock;           // one user of flow_db at a time
  std::mutex onboard_lock;        // two fetches of one code must not both get the script
  std::mutex stop_mu;
  std::condition_variable stop_cv;
  bool stopping = false;
  bool listen_failed = false;  // the listener ended without stop()
  std::atomic<uint64_t> refused_connections{0};  // by the descriptor cap in set_limits()
  httplib::Server http;
  int port = 0;
  std::jthread listener;
  std::jthread ingest_loop;
};

/** Sets the body, time, connection and worker limits of the HTTP server (Bun.serve's defaults where Bun has them). */
void Server::Impl::set_limits() {
  http.set_payload_max_length(kMaxBodyBytes);
  http.set_read_timeout(kIdleTimeout);  // Bun.serve closes a connection after 10 s without data
  http.set_write_timeout(kIdleTimeout);
  http.set_keep_alive_timeout(kIdleTimeout);  // idle keep-alive too (httplib's default is 5 s)
  http.set_keep_alive_max_count(kKeepAliveRequests);
  // An idle keep-alive connection waits in httplib's event loop, not on a worker, so idle clients cannot take every
  // worker (Bun serves them from its event loop too).
  http.set_keep_alive_parking(true);
#ifndef _WIN32  // POSIX gives a new socket the lowest free descriptor, so its number counts the open descriptors
  // Parked connections have no count limit. Refuse a connection at descriptor kMaxSocketFd or above, so that files and
  // SQLite keep 256 of the usual 1024 descriptors (else the local ingest fails with EMFILE).
  http.set_accept_handler([this](socket_t sock) {
    constexpr socket_t kMaxSocketFd = 768;
    if (sock < kMaxSocketFd) return true;
    // Logged at the 1st, 2nd, 4th, 8th... refusal: a client that reconnects at once must not fill the disk.
    const uint64_t n = ++refused_connections;
    if (std::has_single_bit(n)) log.warn("serve", "too many open connections: refused one", json::object({{"fd", sock}, {"refused", n}}));
    return false;
  });
#endif
  // Bounded workers and queue (AGENTS.md rule 3); a connection that finds the queue full is closed. httplib owns the
  // pool it gets.
  http.new_task_queue = [] { return std::make_unique<httplib::ThreadPool>(kMinWorkers, kMaxWorkers, kMaxQueuedConnections).release(); };
}

Result<void> Server::Impl::listen() {
  set_limits();
  // httplib's default SO_REUSEPORT lets a second server bind the same port; Bun refuses with EADDRINUSE, and so do we.
  http.set_socket_options([this](socket_t sock) {
#ifdef _WIN32  // there SO_REUSEADDR would let another socket take the port; SO_EXCLUSIVEADDRUSE refuses that
    const bool ok = httplib::set_socket_opt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1);
#else
    const bool ok = httplib::set_socket_opt(sock, SOL_SOCKET, SO_REUSEADDR, 1);  // a restart can bind at once
#endif
    if (!ok) log.warn("serve", "could not set a listen socket option", json::object({{"port", opts.port}}));
  });
  // Uploads with a known token go on to their routes, which read the body. Anything else (an upload with a bad token
  // too) is answered here before its body is read.
  http.set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) {
    const bool upload = req.method == "POST" && (req.path == "/v1/ingest" || req.path == "/v1/heartbeat") &&
                        detail::url_pathname(req.target) == req.path;
    const auto host = upload ? auth(req) : std::optional<std::string>();
    if (host && *host) return httplib::Server::HandlerResponse::Unhandled;
    handle(req, res);
    return httplib::Server::HandlerResponse::Handled;
  });
  for (const char* p : {"/v1/ingest", "/v1/heartbeat"}) {
    http.Post(p, [this](const httplib::Request& req, httplib::Response& res) { handle(req, res); });
  }
  http.set_exception_handler([this](const httplib::Request& req, httplib::Response& res, const std::exception_ptr& ep) {
    std::string what = "unknown exception";
    try {  // only the standard library throws (bad_alloc and the like); our code returns errors
      std::rethrow_exception(ep);
    } catch (const std::exception& e) {
      what = e.what();
    } catch (...) {
      what = "unknown exception";
    }
    log.error("serve", "request failed", json::object({{"path", req.path}, {"error", what}}));
    set_json(res, 500, json::object({{"error", what}}));
  });
  port = opts.port == 0 ? http.bind_to_any_port(opts.host) : (http.bind_to_port(opts.host, opts.port) ? opts.port : -1);
  if (port <= 0) return fail(std::format("Failed to start server. Is port {} in use?", opts.port));
  listener = std::jthread([this] {
    const bool ok = http.listen_after_bind();
    const std::scoped_lock lock(stop_mu);
    listen_failed = !ok && !stopping;
    if (listen_failed) log.error("serve", "listener stopped", json::object({{"port", port}}));
  });
  return {};
}

void Server::Impl::stop() {
  {
    const std::scoped_lock lock(stop_mu);
    stopping = true;
  }
  stop_cv.notify_all();
  http.stop();
}

void Server::Impl::loop() {
  const std::string host = fsx::hostname();
  const auto every = std::chrono::duration<double>(std::min(opts.every, kMaxEverySeconds));
  for (;;) {  // until stop(): the server's local ingest pass
    const double at = now_ms();
    auto t = tdb::ingest(db, adapters::kAdapters, paths.home, red, log, db_lock);
    if (!t) log.error("serve", "local ingest pass failed", json::object({{"error", t.error().message}}));
    IngestTotals totals;  // TS: {sources: 0, added: 0, failed: 1} when the pass throws
    if (t) totals = std::move(*t);
    if (!t) totals.failed = 1;
    for (BatchEvent& e : totals.events) flow.note(std::move(e));
    flow.set_pass(host, json::object({{"at", at},
                                      {"every", opts.every},
                                      {"sources", totals.sources},
                                      {"records", totals.added},
                                      {"failed", totals.failed},
                                      {"errors", json::Array{}}}));
    sentry.check_in("ingest-" + host, totals.failed == 0, opts.every / 60);
    log.debug("serve", "local ingest pass recorded",
              json::object({{"sources", totals.sources}, {"records", totals.added}, {"failed", totals.failed}}));
    release_heap();
    std::unique_lock lock(stop_mu);
    if (stop_cv.wait_for(lock, every, [this] { return stopping; })) return;
  }
}

void Server::Impl::handle(const httplib::Request& req, httplib::Response& res) {
  const double start = now_ms();
  const std::string path = detail::url_pathname(req.target);
  if (auto ok = route(req, res, path); !ok) {
    log.error("serve", "request failed", json::object({{"path", path}, {"error", ok.error().message}}));
    set_json(res, 500, json::object({{"error", js_message(ok.error().message)}}));
  }
  sentry.request(req.method, path, res.status, start, now_ms());
}

Result<void> Server::Impl::route(const httplib::Request& req, httplib::Response& res, const std::string& path) {
  const std::string& m = req.method;
  if (m == "GET" && path == "/v1/health") return reply(res, 200, json::object({{"ok", true}, {"version", kVersion}}));
  if (m == "GET" && path == "/") {
    res.status = 200;
    res.set_content(kFlowHtml.data(), kFlowHtml.size(), "text/html; charset=utf-8");
    return {};
  }
  if (m == "GET" && path == "/v1/flow") return flow_view(res);
  if ((m == "GET" || m == "HEAD") && path.starts_with("/v1/dist/")) return dist(res, std::string_view(path).substr(9));
  if (m == "GET" && path.starts_with("/v1/onboard/")) return onboard(req, res, std::string_view(path).substr(12));
  const auto host = m == "POST" ? auth(req) : std::optional<std::string>();
  if (!host) return std::unexpected(host.error());
  if (m == "POST" && !*host) {
    log.warn("serve", "rejected request: unknown token", json::object({{"path", path}, {"ip", req.remote_addr}}));
    return reply(res, 401, json::object({{"error", "unauthorized"}}));
  }
  if (*host && path == "/v1/heartbeat") return heartbeat(req, res, **host);
  if (*host && path == "/v1/ingest") return upload(req, res, **host);
  return reply(res, 404, json::object({{"error", "not found"}}));
}

Result<std::optional<std::string>> Server::Impl::auth(const httplib::Request& req) const {
  const auto cfg = config::load(paths.config_dir, "server.json", json::object({{"tokens", json::Object{}}}));
  if (!cfg) return std::unexpected(cfg.error());
  const json::Value& tokens = (*cfg)["tokens"];
  if (tokens.is_nullish()) return fail("TypeError: server.json has no \"tokens\" object");
  const std::string header = text::from_u16(text::latin1_to_u16(req.get_header_value("Authorization")));  // a ByteString
  const json::Value& host = tokens[config::hash_token(bearer_token(header))];
  if (!host.truthy()) return std::nullopt;
  return norm::to_string(host);
}

Result<void> Server::Impl::flow_view(httplib::Response& res) {
  // A read-only connection sees the last commit while an ingest transaction runs; ":memory:" has no second connection.
  const std::scoped_lock lock(flow_lock);
  if (!flow_db && db.path() != ":memory:" && !db.path().empty()) {
    auto ro = db::Db::open(db.path(), db::Db::Mode::read_only);
    if (ro && ro->exec("pragma busy_timeout = 10000")) flow_db = std::move(*ro);
    if (!flow_db) log.warn("serve", "no read-only connection for the flow view; using the main one", json::object({{"path", db.path()}}));
  }
  auto v = [&] {
    if (flow_db) return flow.snapshot(*flow_db, db.path(), kVersion, sentry.on());
    const std::scoped_lock hold(db_lock);
    return flow.snapshot(db, db.path(), kVersion, sentry.on());
  }();
  if (!v) return std::unexpected(v.error());
  return reply(res, 200, *v);
}

Result<void> Server::Impl::dist(httplib::Response& res, std::string_view name) const {
  const std::string file = std::format("{}/{}", paths.dist_dir, name);
  const auto st = dist_name_ok(name) ? fsx::stat(file) : Result<fsx::Stat>(fail("bad name"));
  if (!st || !st->is_file) return reply(res, 404, json::object({{"error", "not found"}}));
  res.status = 200;
  res.set_file_content(file, name.ends_with(".exe") ? "application/x-msdownload" : "application/octet-stream");
  res.set_header("Content-Disposition", std::format("filename=\"{}\"", name));  // as Bun.file sends it
  return {};
}

Result<void> Server::Impl::onboard(const httplib::Request& req, httplib::Response& res, std::string_view file) {
  const auto script = [&] {
    const std::scoped_lock hold(onboard_lock);
    return config::take_onboarding(log, paths, file);
  }();
  if (!script) return std::unexpected(script.error());
  const bool served = script->has_value() && !(*script)->empty();  // `script ?` (an empty script is falsy)
  log.info("serve", served ? "onboarding script served (now deleted)" : "onboarding request refused",
           json::object({{"ip", req.remote_addr}}));
  if (!served) return reply(res, 404, json::object({{"error", "not found or expired"}}));
  res.status = 200;
  res.set_content(**script, "text/plain");
  return {};
}

Result<void> Server::Impl::heartbeat(const httplib::Request& req, httplib::Response& res, const std::string& host) {
  const auto body = json::parse(text::decode_utf8(req.body, true));  // req.json(): UTF-8 decoding drops a BOM
  if (!body) return std::unexpected(body.error());
  json::Object pass = body->is_object() ? body->obj() : json::Object{};  // {...body, at: Date.now()}
  json::set(pass, "at", now_ms());
  const json::Value p(std::move(pass));
  flow.set_pass(host, p);  // kept even when the checks below fail, as in TS
  const json::Value& errors = p["errors"];
  if (!errors.is_array()) return fail(errors_type_error(errors));
  for (size_t i = 0; i < errors.arr().size() && i < kLoggedCollectorErrors; ++i) {
    log.error("collect", "source failed on collector", json::Value(with_host(host, errors.arr()[i])));
  }
  sentry.check_in("collect-" + host, !p["failed"].truthy(), norm::to_number(p["every"]) / 60);
  return reply(res, 200, json::object({{"ok", true}}));
}

Result<void> Server::Impl::upload(const httplib::Request& req, httplib::Response& res, const std::string& host) {
  Stored out = [&] {
    // Decoding runs under the lock too, so at most one decoded batch is in memory, however many uploads wait.
    const std::scoped_lock hold(db_lock);
    return store_batch(req, host);
  }();
  release_heap();  // after the batch is freed
  if (out.event) flow.note(std::move(*out.event));
  if (out.logged) log.info("serve", "batch stored", *out.logged);
  if (!out.answer) return std::unexpected(out.answer.error());
  return reply(res, 200, *out.answer);
}

/**
 * Decodes one upload and applies it. Call with db_lock held.
 *
 * Returns:
 *   The answer body (BatchResult as JSON) or the error of the decoding or of apply_batch, with the flow event and the
 *   log data that upload() records after it releases the lock.
 */
Server::Impl::Stored Server::Impl::store_batch(const httplib::Request& req, const std::string& host) {
  std::string unzipped;
  std::string_view bytes = req.body;
  if (req.get_header_value("x-tdb-encoding") == "zstd") {
    auto out = zstd::decompress(req.body, kMaxBatchBytes);
    if (!out) return {.answer = std::unexpected(out.error())};
    unzipped = std::move(*out);
    bytes = unzipped;
  }
  const auto batch = json::parse(text::decode_utf8(bytes));  // Buffer.toString('utf8') keeps a BOM: a parse error
  if (!batch) return {.answer = std::unexpected(batch.error())};
  if (batch->is_null()) return {.answer = fail("TypeError: null is not an object (evaluating 'b.source')")};
  const json::Value& source = (*batch)["source"];
  const json::Value& adapter = source["adapter"];
  // A missing source or an unknown adapter throws before TS attaches its `.catch`, so it notes no event.
  const bool known = adapter.is_string() && adapters::by_name(adapter.str());
  const auto out = apply_batch(db, host, *batch, log);
  if (!out) {
    std::optional<BatchEvent> event;
    if (known) event = BatchEvent{now_ms(), host, std::string(adapter.str()), 0, js_message(out.error().message)};
    return {.answer = std::unexpected(out.error()), .event = std::move(event)};
  }
  json::Value answer = to_json(*out);
  std::optional<json::Value> logged;
  if (out->added > 0 || (*batch)["final"].truthy()) {
    json::Value data = json::object({{"host", host}, {"adapter", adapter}, {"path", source["path"]}, {"final", (*batch)["final"]}});
    for (const auto& [k, v] : answer.obj()) json::set(*data.mutable_obj(), k, v);
    logged = std::move(data);
  }
  const BatchEvent event{now_ms(), host, std::string(adapter.str()), out->added, std::nullopt};
  return {.answer = std::move(answer), .event = event, .logged = std::move(logged)};
}

Server::Server(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Server::Server(Server&& other) noexcept = default;
Server& Server::operator=(Server&& other) noexcept = default;
Server::~Server() = default;

Result<Server> Server::start(db::Db& db, const ServeOptions& opts, const Paths& paths, const Redactor& red, Log& log) {
#if defined(__GLIBC__)  // glibc-only API: 2 arenas instead of 8 per core, so workers reuse each other's freed memory
  if (mallopt(M_ARENA_MAX, 2) != 1) log.warn("serve", "could not limit malloc arenas");
#endif
  auto sentry = Sentry::start(log, red, paths, kVersion);
  if (!sentry) return std::unexpected(sentry.error());
  auto impl = std::make_unique<Impl>(db, opts, paths, red, log, std::move(*sentry));
  if (auto ok = impl->listen(); !ok) return std::unexpected(ok.error());
  const std::string host = opts.host.contains(':') ? std::format("[{}]", opts.host) : opts.host;  // IPv6 in brackets
  log.info("serve", "listening", json::object({{"url", std::format("http://{}:{}/", host, impl->port)}, {"every", opts.every}}));
  if (opts.every > 0) impl->ingest_loop = std::jthread([p = impl.get()] { p->loop(); });
  return Server(std::move(impl));
}

int Server::port() const { return impl_ ? impl_->port : 0; }

Result<void> Server::wait() {
  if (impl_ && impl_->listener.joinable()) impl_->listener.join();
  if (!impl_) return {};
  const std::scoped_lock lock(impl_->stop_mu);
  if (impl_->listen_failed) return fail(std::format("the HTTP listener on port {} stopped", impl_->port));
  return {};
}

void Server::stop() {
  if (impl_) impl_->stop();
}

namespace cli {
namespace {

/** One option of cli.ts's parseArgs config: a string option (`text`) or a boolean one (`flag`). */
struct Spec {
  std::string_view name;
  std::optional<std::string> Args::* text;
  bool Args::* flag;
};

constexpr std::array<Spec, 14> kSpecs{{
    {"db", &Args::db, nullptr},
    {"adapter", &Args::adapter, nullptr},
    {"home", &Args::home, nullptr},
    {"limit", &Args::limit, nullptr},
    {"help", nullptr, &Args::help},
    {"port", &Args::port, nullptr},
    {"host", &Args::host, nullptr},
    {"every", &Args::every, nullptr},
    {"server", &Args::server, nullptr},
    {"token", &Args::token, nullptr},
    {"key", &Args::key, nullptr},
    {"force", nullptr, &Args::force},
    {"dry-run", nullptr, &Args::dry_run},
    {"log", &Args::log, nullptr},
}};

/** Returns: the Spec named `name`, or nullptr. */
const Spec* find_spec(std::string_view name) {
  const auto* it = std::ranges::find(kSpecs, name, &Spec::name);
  return it == kSpecs.end() ? nullptr : &*it;
}

/**
 * Checks and stores one option like node's checkOptionUsage, checkOptionLikeValue and storeOption.
 *
 * Returns:
 *   Nothing, or node's error text.
 */
Result<void> store(Args& a, std::string_view name, std::string_view raw, const std::optional<std::string>& value,
                   bool inline_value) {
  const Spec* spec = find_spec(name);
  if (spec == nullptr) {
    return fail(std::format("Unknown option '{}'. To specify a positional argument starting with a '-', place it at the "
                            "end of the command after '--', as in '-- {}",
                            raw, json::quote(raw)));
  }
  const std::string both = name == "help" ? "-h, --help" : std::format("--{}", name);
  if (spec->text == nullptr) {
    if (value) return fail(std::format("Option '{}' does not take an argument", both));
    a.*(spec->flag) = true;
    return {};
  }
  if (!value) return fail(std::format("Option '{} <value>' argument missing", both));
  if (!inline_value && value->size() > 1 && value->front() == '-') {
    return fail(std::format("Option '{0}' argument is ambiguous.\nDid you forget to specify the option argument for "
                            "'{0}'?\nTo specify an option argument starting with a dash use '{0}=-XYZ'.",
                            raw));
  }
  a.*(spec->text) = value;
  return {};
}

/** Returns: the code point length of a WTF-8 string (the column width console.table uses for ASCII). */
size_t width(std::string_view s) {
  size_t n = 0;
  for (size_t i = 0; i < s.size(); i += text::next_wtf8(s, i).len) ++n;
  return n;
}

/** Returns: a table cell's text and whether Bun colors it (numbers, booleans, null: 33; undefined: 2; else none). */
std::pair<std::string, std::string_view> cell(const json::Value& v) {
  if (v.is_string()) return {std::string(v.str()), ""};
  if (v.is_number()) return {v.num() == 0 && std::signbit(v.num()) ? "-0" : text::js_number(v.num()), "33"};
  if (v.is_undefined()) return {"undefined", "2"};
  if (v.is_nullish() || v.is_bool()) return {v.is_null() ? "null" : (v.boolean() ? "true" : "false"), "33"};
  return {json::stringify(v).value_or(""), ""};
}

/** Returns: one frame line of the table, e.g. "┌───┬───┐". */
std::string frame(const std::vector<size_t>& widths, std::string_view left, std::string_view mid, std::string_view right) {
  std::string out(left);
  for (size_t c = 0; c < widths.size(); ++c) {
    for (size_t i = 0; i < widths[c] + 2; ++i) out += "─";
    out += c + 1 < widths.size() ? mid : right;
  }
  return out + "\n";
}

/** Returns: one padded cell, colored with `code` when not empty. */
std::string pad_cell(std::string_view s, size_t w, std::string_view code, bool right) {
  const std::string fill(w - std::min(w, width(s)), ' ');
  const std::string body = code.empty() ? std::string(s) : std::format("\x1b[0m\x1b[{}m{}\x1b[0m", code, s);
  return right ? std::format(" {}{} │", fill, body) : std::format(" {}{} │", body, fill);
}

}  // namespace

Result<Args> parse_args(std::span<const std::string> args) {
  Args a;
  size_t i = 0;
  while (i < args.size()) {  // each pass consumes one or two arguments
    const std::string& arg = args[i++];
    const size_t units = text::to_u16(arg).size();  // JS `arg.length`
    Result<void> ok;
    if (arg == "--") {
      a.positionals.insert(a.positionals.end(), args.begin() + static_cast<ptrdiff_t>(i), args.end());
      break;
    }
    if (units == 2 && arg[0] == '-' && arg[1] != '-') {  // -h: a lone short option
      ok = store(a, arg[1] == 'h' ? "help" : std::string_view(arg).substr(1), arg, std::nullopt, false);
    } else if (units > 2 && arg[0] == '-' && arg[1] != '-') {  // -hh: a group of short options, named by letter
      for (size_t j = 1; j < arg.size() && ok; j += text::next_wtf8(arg, j).len) {
        const std::string_view c = std::string_view(arg).substr(j, text::next_wtf8(arg, j).len);
        ok = store(a, c == "h" ? "help" : c, c, std::nullopt, false);
      }
    } else if (units > 2 && arg.starts_with("--") && arg.find('=') != std::string::npos && arg.find('=') >= 3) {
      const size_t eq = arg.find('=');  // --name=value (Bun: a name before the first '=' is needed)
      const std::string name = arg.substr(2, eq - 2);
      ok = store(a, name, "--" + name, arg.substr(eq + 1), true);
    } else if (units > 2 && arg.starts_with("--")) {  // --name [value]
      const std::string_view name = std::string_view(arg).substr(2);
      const Spec* spec = find_spec(name);
      const bool takes = spec != nullptr && spec->text != nullptr && i < args.size();
      ok = store(a, name, arg, takes ? std::optional(args[i++]) : std::nullopt, false);
    } else {
      a.positionals.push_back(arg);
    }
    if (!ok) return std::unexpected(ok.error());
  }
  return a;
}

std::string usage(const Paths& paths) {
  return std::format(R"(transcriptdb <command> [options]

  ingest   [--adapter a,b] [--home DIR]   capture new records from this machine and normalize them
  rebuild  [--adapter a,b]                re-derive sessions/messages/parts from the raw archive
  stats                                   per-adapter counts, storage and redactions
  search   <fts query> [--limit N]        full-text search over message parts
  verify                                  check chunk/record integrity and scan for unredacted secrets
  rescrub  [--dry-run]                    re-redact records stored under older rules (stop serve first; VACUUM after)

server (archlinux):
  serve    [--port {0}] [--host 127.0.0.1] [--every 300]   accept collector uploads + ingest this machine
  token    add <hostname> | list          per-machine upload tokens
  key                                     print the redaction key (collectors need the same one)
  onboard  <hostname> [--server URL]     token + one-time setup script URL for a new machine

collector (other machines):
  setup    --server URL --token T --key HEX   write collector config and redaction key
  collect  [--every SECONDS]              upload new records once, or forever every N seconds

  install-service serve|collect           run as a systemd user unit / launchd agent / Windows logon entry

  --db PATH   database (default {1})
  --log FILE  append logs to FILE instead of stderr)",
                     config::kDefaultPort, paths.db);
}

std::string size_text(double bytes) {
  constexpr double kGiB = 1 << 30;
  constexpr double kMiB = 1 << 20;
  const bool gb = bytes >= kGiB;
  const uint64_t scale = gb ? 100 : 10;
  // toFixed rounds the exact value half up. bytes / 2^k times 10 or 100 is exact below 2^52, so floor(x + 0.5) is too.
  const double x = std::floor(bytes / (gb ? kGiB : kMiB) * static_cast<double>(scale) + 0.5);
  if (!(x >= 0 && x < 0x1p52)) return std::format("{} {}", text::js_number(bytes / (gb ? kGiB : kMiB)), gb ? "GB" : "MB");
  const auto n = static_cast<uint64_t>(x);
  return gb ? std::format("{}.{:02} GB", n / scale, n % scale) : std::format("{}.{} MB", n / scale, n % scale);
}

std::string table(const json::Array& rows, bool color) {
  std::vector<std::string> keys;
  for (const json::Value& r : rows) {
    for (const auto& [k, v] : r.obj()) {
      if (std::ranges::find(keys, k) == keys.end()) keys.push_back(k);
    }
  }
  std::vector<size_t> widths{std::max<size_t>(1, width(std::to_string(rows.empty() ? 0 : rows.size() - 1)))};
  for (const std::string& k : keys) {
    size_t w = width(k);
    for (const json::Value& r : rows) w = std::max(w, r.has(k) ? width(cell(r[k]).first) : 0);
    widths.push_back(w);
  }
  const std::string_view bold = color ? "1" : "";
  std::string out = frame(widths, "┌", "┬", "┐") + "│" + pad_cell(" ", widths[0], bold, false);  // the index header is " "
  for (size_t c = 0; c < keys.size(); ++c) out += pad_cell(keys[c], widths[c + 1], bold, false);
  out += "\n" + frame(widths, "├", "┼", "┤");
  for (size_t i = 0; i < rows.size(); ++i) {
    out += "│" + pad_cell(std::to_string(i), widths[0], "", true);
    for (size_t c = 0; c < keys.size(); ++c) {
      const auto [str, code] = rows[i].has(keys[c]) ? cell(rows[i][keys[c]]) : std::pair<std::string, std::string_view>{};
      out += pad_cell(str, widths[c + 1], color ? code : "", false);
    }
    out += "\n";
  }
  return out + frame(widths, "└", "┴", "┘");
}

std::string squash_space(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  bool in_space = false;
  for (size_t i = 0; i < s.size(); i += text::next_wtf8(s, i).len) {
    const text::CodePoint c = text::next_wtf8(s, i);
    if (text::js_space(c.cp)) {
      if (!in_space) out += ' ';
      in_space = true;
      continue;
    }
    in_space = false;
    out.append(s.substr(i, c.len));
  }
  return out;
}

}  // namespace cli
}  // namespace tdb
