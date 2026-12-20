// The transcriptdb command line (port of src/cli.ts): parses the arguments, opens what the command needs and runs it.
// A failed command logs `[cli] command failed {command, error}` and exits 1, as an uncaught Bun exception did.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "adapters/adapters.hpp"
#include "collect.hpp"
#include "core/config.hpp"
#include "core/crypto.hpp"
#include "core/db.hpp"
#include "core/fifo_mutex.hpp"
#include "core/fsx.hpp"
#include "core/http.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "core/normalize.hpp"
#include "core/paths.hpp"
#include "core/proc.hpp"
#include "core/redact.hpp"
#include "core/store.hpp"
#include "core/text.hpp"
#include "flow.hpp"
#include "ingest.hpp"
#include "server.hpp"
#include "service.hpp"
#include "uploader.hpp"

#ifdef _WIN32  // the C runtime's argv is in the ANSI code page: read the UTF-16 command line instead
#define WIN32_LEAN_AND_MEAN  // keep windows.h small
#define NOMINMAX             // windows.h must not define min/max macros (they break std::min)
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <shellapi.h>
#else
#include <unistd.h>
#endif

namespace tdb {
namespace {

/** The commands, so dispatch is a switch and not a string comparison chain. */
enum class Cmd : uint8_t { ingest, rebuild, stats, search, verify, rescrub, serve, token, key, onboard, setup, collect, install_service, unknown };

constexpr std::array<std::pair<std::string_view, Cmd>, 13> kCommands{{
    {"ingest", Cmd::ingest}, {"rebuild", Cmd::rebuild}, {"stats", Cmd::stats}, {"search", Cmd::search},
    {"verify", Cmd::verify}, {"rescrub", Cmd::rescrub}, {"serve", Cmd::serve}, {"token", Cmd::token},
    {"key", Cmd::key}, {"onboard", Cmd::onboard}, {"setup", Cmd::setup}, {"collect", Cmd::collect},
    {"install-service", Cmd::install_service},
}};
constexpr size_t kMaxLeakWarnings = 3;  // per rule (`leaks[h.rule] <= 3`)
constexpr int64_t kDriftSample = 25;    // `limit 25` in verify's spot check

/** Everything a command needs. `db` is open for every command but the collector-side ones (cli.ts). */
struct Ctx {
  const cli::Args& opt;
  std::span<const std::string> rest;  // positionals after the command
  const Paths& paths;
  Log& log;
  const Redactor& red;
  std::optional<db::Db>& db;
  std::optional<std::vector<std::string>> only;  // --adapter a,b
  std::vector<adapters::Adapter> adapters;       // ADAPTERS.filter(a => !only || only.includes(a.name))
};

/** Writes text and a newline to stdout, like console.log. */
void print(std::string_view s) {
  // console.log ignores a closed stdout too; there is nowhere to report it.
  static_cast<void>(std::fwrite(s.data(), 1, s.size(), stdout));
  static_cast<void>(std::fputc('\n', stdout));  // as above
}

/** Returns: the parts joined with `sep`, like `Array.prototype.join`. */
std::string join(std::span<const std::string> parts, std::string_view sep) {
  std::string out;
  for (size_t i = 0; i < parts.size(); ++i) out.append(i > 0 ? sep : "").append(parts[i]);
  return out;
}

/** Returns: whether Bun would color console.table output (FORCE_COLOR, NO_COLOR, else stdout is a terminal). */
bool color_stdout() {
  if (const auto force = fsx::env_var("FORCE_COLOR"); force && *force != "0") return true;
  if (fsx::env_var("NO_COLOR")) return false;
#ifdef _WIN32  // isatty has a leading underscore in the Windows C runtime
  return _isatty(_fileno(stdout)) != 0;
#else
  return isatty(STDOUT_FILENO) != 0;
#endif
}

/** Returns: the rows of a query (bun's `db.query(sql).all(...args)`), or a SQLite error. */
template <class... A>
Result<json::Array> query(db::Db& db, std::string_view sql, const A&... args) {
  auto st = db.prepare(sql);
  if (!st) return std::unexpected(st.error());
  if (auto ok = st->bind_all(args...); !ok) return std::unexpected(ok.error());
  return all_rows(*st);
}

/** Returns: `Number(s)` of an option, or `fallback` when the option was not given (`Number(opt.x ?? fallback)`). */
double number_opt(const std::optional<std::string>& s, double fallback) { return s ? norm::to_number(*s) : fallback; }

/** Returns: the trimmed redaction key file, like `readFileSync(KEY_PATH, 'utf8').trim()`. */
Result<std::string> read_key(const Paths& paths) {
  const auto bytes = fsx::read_file(paths.key_path, 0, size_t{1} << 20);
  if (!bytes) return std::unexpected(bytes.error());
  return std::string(text::js_trim(text::decode_utf8(*bytes)));  // copied before the decoded temporary dies
}

/** Returns: ms elapsed since `start`, rounded to tenths of seconds like `+(ms / 1000).toFixed(1)`. */
double seconds_since(std::chrono::steady_clock::time_point start) {
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  return std::round(ms / 100) / 10;
}

Result<int> ingest_cmd(Ctx& c, db::Db& db) {
  std::vector<std::string> unknown;
  for (const std::string& n : c.only.value_or(std::vector<std::string>{})) {
    if (!adapters::by_name(n)) unknown.push_back(n);
  }
  if (!unknown.empty()) return fail("unknown adapter(s): " + join(unknown, ", "));
  const auto started = std::chrono::steady_clock::now();
  FifoMutex db_lock;  // nothing else uses the Db here
  const auto t = tdb::ingest(db, c.adapters, c.opt.home.value_or(c.paths.home), c.red, c.log, db_lock);
  if (!t) return std::unexpected(t.error());
  json::Value data = to_json(*t);
  json::set(*data.mutable_obj(), "s", seconds_since(started));
  c.log.info("ingest", "finished", data);
  return t->failed > 0 ? 1 : 0;
}

Result<int> serve_cmd(Ctx& c, db::Db& db) {
  const double port = number_opt(c.opt.port, config::kDefaultPort);
  constexpr std::string_view kRange = R"(RangeError: The value of "options.port" is out of range. It must be)";  // Bun.serve
  if (!(std::isfinite(port) && std::floor(port) == port)) return fail(std::format("{} an integer. Received {}", kRange, text::js_number(port)));
  if (port < 0 || port > 65535) return fail(std::format("{} >= 0 and <= 65535. Received {}", kRange, text::js_number(port)));
  const ServeOptions o{static_cast<int>(port), c.opt.host.value_or("127.0.0.1"), number_opt(c.opt.every, 300)};
  auto srv = Server::start(db, o, c.paths, c.red, c.log);
  if (!srv) return std::unexpected(srv.error());
  if (auto ok = srv->wait(); !ok) return std::unexpected(ok.error());
  return 0;
}

Result<int> token_cmd(Ctx& c) {
  if (!c.rest.empty() && c.rest[0] == "add" && c.rest.size() > 1 && !c.rest[1].empty()) {
    const auto token = config::add_token(c.paths, c.rest[1]);
    if (!token) return std::unexpected(token.error());
    print(*token);
    c.log.info("token", "created; it is shown only once", json::object({{"host", c.rest[1]}}));
    return 0;
  }
  if (c.rest.empty() || c.rest[0] != "list") return fail("usage: token add <hostname> | token list");
  const auto cfg = config::load(c.paths.config_dir, "server.json", json::object({{"tokens", json::Object{}}}));
  if (!cfg) return std::unexpected(cfg.error());
  if ((*cfg)["tokens"].is_nullish()) return fail("TypeError: Object.values requires that input parameter not be null or undefined");
  std::vector<std::string> hosts;  // Object.values(tokens).join('\n'): null and undefined join as ""
  for (const auto& [hash, host] : (*cfg)["tokens"].obj()) hosts.push_back(host.is_nullish() ? "" : norm::to_string(host));
  print(join(hosts, "\n"));
  return 0;
}

Result<int> key_cmd(Ctx& c) {
  if (!fsx::exists(c.paths.key_path)) return fail(std::format("no redaction key at {}; run ingest once to create it", c.paths.key_path));
  const auto key = read_key(c.paths);
  if (!key) return std::unexpected(key.error());
  print(*key);
  return 0;
}

/** Returns: this machine's server URL from `tailscale status --json` (`https://<DNSName without the last dot>:7745`). */
Result<std::string> tailscale_server() {
  const auto out = proc::run({"tailscale", "status", "--json"});
  if (!out) return std::unexpected(out.error());
  const auto st = json::parse(text::decode_utf8(out->out, true));
  if (!st) return std::unexpected(st.error());
  if ((*st)["Self"].is_nullish()) return fail("TypeError: undefined is not an object (evaluating 'st.Self.DNSName')");
  std::string dns = norm::to_string((*st)["Self"]["DNSName"]);
  if (dns.ends_with('.')) dns.pop_back();
  return std::format("https://{}:{}", dns, config::kDefaultPort);
}

Result<int> onboard_cmd(Ctx& c) {
  if (c.rest.empty() || c.rest[0].empty()) return fail("usage: onboard <hostname> [--server URL]");
  if (!fsx::exists(c.paths.key_path)) return fail("no redaction key at " + c.paths.key_path);
  auto server = c.opt.server && !c.opt.server->empty() ? Result<std::string>(*c.opt.server) : tailscale_server();
  if (!server) return std::unexpected(server.error());
  const auto key = read_key(c.paths);
  if (!key) return std::unexpected(key.error());
  const auto code = config::create_onboarding(c.paths, c.rest[0], *server, *key);
  if (!code) return std::unexpected(code.error());
  print(std::format("macOS/Linux:  curl -fsSL {}/v1/onboard/{}.sh | sh", *server, *code));
  print(std::format("Windows:      irm {}/v1/onboard/{}.ps1 | iex", *server, *code));
  print("One-time and valid for 24 hours; fetching either variant deletes both.");
  return 0;
}

/** Returns: whether a key is 64 lowercase hex characters (`/^[0-9a-f]{64}$/`). */
bool hex_key(std::string_view k) {
  return k.size() == 64 && std::ranges::all_of(k, [](char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'); });
}

/** Returns: `{...}` of GET <server>/v1/health, or `{error}` when it fails; an error for a URL that does not parse. */
Result<json::Value> health(const std::string& server) {
  const auto url = http::url_join(server, "/v1/health");
  if (!url) return std::unexpected(url.error());
  const auto res = http::request("GET", *url, {}, "", kUploadIdleS);  // nothing to send: one silence is the whole limit
  if (!res) return json::object({{"error", res.error().message}});
  const auto v = json::parse(text::decode_utf8(res->body, true));  // r.json()
  return v ? *v : json::object({{"error", "SyntaxError: " + v.error().message}});
}

Result<int> setup_cmd(Ctx& c) {
  const auto& o = c.opt;
  if (!o.server || o.server->empty() || !o.token || o.token->empty() || !o.key || !hex_key(*o.key)) {
    return fail("usage: setup --server URL --token T --key <64 hex chars>");
  }
  if (fsx::exists(c.paths.key_path) && !o.force) {
    const auto old = read_key(c.paths);
    if (!old) return std::unexpected(old.error());
    if (*old != *o.key) return fail(std::format("a different redaction key already exists at {}; pass --force to replace it", c.paths.key_path));
  }
  if (auto ok = config::save(c.paths.config_dir, "collector.json", json::object({{"server", *o.server}, {"token", *o.token}})); !ok) return std::unexpected(ok.error());
  // KEY_PATH.replace(/[\\/][^\\/]+$/, ''): the folder, or the whole path when it ends in a separator.
  const std::string& k = c.paths.key_path;
  const size_t sep = k.find_last_of("/\\");
  const std::string dir = sep != std::string::npos && sep + 1 < k.size() ? k.substr(0, sep) : k;
  if (auto ok = fsx::mkdirs(dir); !ok) return std::unexpected(ok.error());
  if (auto ok = fsx::write_file(k, *o.key, true); !ok) return std::unexpected(ok.error());
  const auto h = health(*o.server);
  if (!h) return std::unexpected(h.error());
  c.log.info("setup", "collector configured", json::object({{"server", *o.server}, {"health", *h}}));
  return 0;
}

Result<int> collect_cmd(Ctx& c) {
  const auto cfg = config::load(c.paths.config_dir, "collector.json", nullptr);
  if (!cfg) return std::unexpected(cfg.error());
  if (!cfg->truthy()) return fail("not configured; run \"transcriptdb setup\" first");
  const bool override_server = c.opt.server && !c.opt.server->empty();
  const CollectorConfig cc{override_server ? *c.opt.server : norm::to_string((*cfg)["server"]), norm::to_string((*cfg)["token"])};
  const double every = number_opt(c.opt.every, 0);
  const std::string home = c.opt.home.value_or(c.paths.home);
  for (;;) {  // a one-off pass, or a pass every `every` seconds until the process is stopped
    const auto t = collect_once(cc, c.adapters, home, every, c.paths, c.red, c.log);
    if (!t) c.log.error("collect", "pass failed", json::object({{"error", t.error().message}}));
    if (every == 0 || std::isnan(every)) return !t || t->failed > 0 ? 1 : 0;  // `!every`
    std::this_thread::sleep_for(std::chrono::duration<double>(std::clamp(every, 0.0, 1e9)));
  }
}

Result<int> install_cmd(Ctx& c) {
  const std::string mode = c.rest.empty() ? "" : c.rest[0];
  if (mode != "serve" && mode != "collect") return fail("usage: install-service serve|collect");
  if (auto ok = service::install(c.log, c.paths, mode, {mode, "--every", c.opt.every.value_or("300")}); !ok) return std::unexpected(ok.error());
  return 0;
}

Result<int> stats_cmd(db::Db& db) {
  auto rows = query(db, R"(select f.adapter, count(distinct f.id) files,
             (select count(*) from records r join source_files x on x.id = r.source_file_id where x.adapter = f.adapter) records,
             (select sum(len) from records r join source_files x on x.id = r.source_file_id where x.adapter = f.adapter) raw_bytes,
             (select count(*) from sessions s join source_files x on x.id = s.source_file_id where x.adapter = f.adapter) sessions,
             (select count(*) from messages m join sessions s on s.id = m.session_id join source_files x on x.id = s.source_file_id where x.adapter = f.adapter) messages
           from source_files f group by f.adapter order by raw_bytes desc)");
  const auto chunks = query(db, "select sum(raw_size) raw, sum(length(data)) stored, count(*) chunks from chunks");
  const auto page = query(db, "select page_count * page_size b from pragma_page_count(), pragma_page_size()");
  const auto rules = query(db, "select rule, count(*) n, count(distinct tag) distinct_secrets from redactions group by rule order by n desc");
  if (!rows || !chunks || !page || !rules) return std::unexpected((!rows ? rows : !chunks ? chunks : !page ? page : rules).error());
  const auto size = [](const json::Value& v) { return cli::size_text(v.is_nullish() ? 0 : norm::to_number(v)); };  // fmt(v ?? 0)
  for (json::Value& r : *rows) json::set(*r.mutable_obj(), "raw_bytes", size(r["raw_bytes"]));
  const bool color = color_stdout();
  const std::string table = cli::table(*rows, color);
  static_cast<void>(std::fwrite(table.data(), 1, table.size(), stdout));  // console.table; nowhere to report a failure
  const json::Value s = json::Value(*chunks)[size_t{0}];  // aggregates: always one row (undefined otherwise)
  print(std::format("archive: {} raw -> {} in {} zstd chunks; db file {}", size(s["raw"]), size(s["stored"]),
                    norm::to_string(s["chunks"]), size(json::Value(*page)[size_t{0}]["b"])));
  const std::string hits = cli::table(*rules, color);
  static_cast<void>(std::fwrite(hits.data(), 1, hits.size(), stdout));  // as above
  return 0;
}

/** Returns: `new Date(v).toISOString().slice(0, 16)` for a truthy time, "" otherwise, or a RangeError. */
Result<std::string> iso_minute(const json::Value& v) {
  if (!v.truthy()) return "";
  const double ms = v.is_string() ? text::js_date_parse(v.str()).value_or(std::nan("")) : norm::to_number(v);
  const auto iso = text::iso_string(ms);
  if (!iso) return fail("RangeError: Invalid Date");
  return iso->substr(0, 16);
}

Result<int> search_cmd(Ctx& c, db::Db& db) {
  const std::string q = join(c.rest, " ");
  if (q.empty()) return fail("search needs a query");
  const auto rows = query(db, R"(select s.agent, s.external_id, s.title, s.cwd, m.role, m.created_at, p.kind,
           snippet(parts_fts, 0, char(27) || '[1;33m', char(27) || '[0m', ' ... ', 24) snip
         from parts_fts join parts p on p.id = parts_fts.rowid join messages m on m.id = p.message_id
         join sessions s on s.id = m.session_id where parts_fts match ? order by rank limit ?)",
                          q, json::Value(number_opt(c.opt.limit, 20)));
  if (!rows) return std::unexpected(rows.error());
  for (const json::Value& r : *rows) {
    const auto when = iso_minute(r["created_at"]);
    if (!when) return std::unexpected(when.error());
    const json::Value& title = !r["title"].is_nullish() ? r["title"] : !r["cwd"].is_nullish() ? r["cwd"] : json::Value("");
    print(std::format("\x1b[36m{}\x1b[0m {} {} {}/{}  {}\n  {}\n", norm::to_string(r["agent"]), norm::to_string(r["external_id"]),
                      *when, norm::to_string(r["role"]), norm::to_string(r["kind"]), norm::to_string(title),
                      cli::squash_space(norm::to_string(r["snip"]))));
  }
  print(std::format("{} result(s)", rows->size()));
  return 0;
}

/** verify, part 1 for one chunk: re-hashes its records. Returns: how many records it has, or an error. */
Result<int64_t> verify_records(db::Stmt& recs, const json::Value& chunk, std::string_view buf, Log& log, int64_t& bad) {
  if (auto ok = recs.bind_all(chunk); !ok) return std::unexpected(ok.error());
  for (int64_t n = 0; std::cmp_less(n, db::kMaxSteps); ++n) {
    const auto more = recs.step();
    if (!more) return std::unexpected(more.error());
    if (!*more) return n;
    // buf.subarray(off, off + len) clamps to the buffer.
    const size_t off = std::min(buf.size(), static_cast<size_t>(std::max<int64_t>(0, recs.col_int(1))));
    const size_t end = std::min(buf.size(), off + static_cast<size_t>(std::max<int64_t>(0, recs.col_int(2))));
    if (crypto::sha256(buf.substr(off, end - off)) == recs.col_blob(0)) continue;
    ++bad;
    log.error("verify", "record hash mismatch", json::object({{"chunk", chunk}, {"off", recs.col_int(1)}}));
  }
  return fail("verify: too many records in one chunk");
}

/** verify, part 1: re-hashes every record of every chunk. Returns: the failures, or an error. */
Result<int64_t> verify_chunks(db::Db& db, Log& log) {
  const auto chunks = query(db, "select id, raw_size from chunks");
  auto data = db.prepare("select data from chunks where id = ?");
  auto recs = db.prepare("select sha256, off, len from records where chunk_id = ?");
  if (!chunks) return std::unexpected(chunks.error());
  if (!data || !recs) return std::unexpected((!data ? data : recs).error());
  int64_t bad = 0;
  int64_t records = 0;
  for (const json::Value& c : *chunks) {
    const auto row = data->bind_all(c["id"]).and_then([&] { return data->step(); });
    if (!row) return std::unexpected(row.error());
    if (!*row) return fail("TypeError: undefined is not an object (evaluating 'data.get(c.id).data')");
    const auto buf = zstd::decompress(data->col_blob(0), store::kMaxChunkBytes);
    if (!buf) return std::unexpected(buf.error());
    if (static_cast<double>(buf->size()) != c["raw_size"].num()) {
      ++bad;
      log.error("verify", "chunk size mismatch", json::object({{"chunk", c["id"]}}));
    }
    const auto n = verify_records(*recs, c["id"], *buf, log, bad);
    if (!n) return std::unexpected(n.error());
    records += *n;
  }
  log.info("verify", "archive integrity", json::object({{"chunks", chunks->size()}, {"records", records}, {"failures", bad}}));
  return bad;
}

/** verify, part 2: scans normalized text for secret patterns. Returns: the hits per rule, or an error. */
Result<json::Object> verify_leaks(db::Db& db, const Redactor& red, Log& log) {
  auto st = db.prepare("select id, text from parts where text is not null and text != ''");
  if (!st) return std::unexpected(st.error());
  json::Object leaks;
  std::map<std::string, size_t> seen;
  for (uint64_t i = 0; i < db::kMaxSteps; ++i) {
    const auto more = st->step();
    if (!more) return std::unexpected(more.error());
    if (!*more) break;
    const auto r = red.redact_text(st->col_text(1));
    if (!r) return std::unexpected(r.error());
    for (const Hit& h : r->hits) {
      const size_t n = ++seen[h.rule];
      json::set(leaks, h.rule, n);
      if (n <= kMaxLeakWarnings) log.warn("verify", "unredacted secret pattern in normalized text", json::object({{"part", st->col_int(0)}, {"rule", h.rule}}));
    }
  }
  log.info("verify", "secret scan of normalized text", json::object({{"leaks", leaks}}));
  return leaks;
}

/** verify, part 3: re-normalizes 25 random sources and compares session counts. Returns: the drifts, or an error. */
Result<int64_t> verify_drift(db::Db& db, Log& log) {
  const auto files = query(db, std::format("select f.id, f.adapter, f.path, count(s.id) n from source_files f left join sessions s on s.source_file_id = f.id group by f.id order by random() limit {}", kDriftSample));
  if (!files) return std::unexpected(files.error());
  int64_t drift = 0;
  for (const json::Value& f : *files) {
    const auto a = f["adapter"].is_string() ? adapters::by_name(f["adapter"].str()) : std::nullopt;
    if (!a || !a->has_normalize) continue;
    auto records = store::read_records(db, static_cast<int64_t>(f["id"].num()));
    if (!records) return std::unexpected(records.error());
    const auto sessions = adapters::normalize(a->id, std::move(*records), norm::to_string(f["path"]), log);
    if (!sessions) return std::unexpected(sessions.error());
    if (static_cast<double>(sessions->size()) == f["n"].num()) continue;
    ++drift;
    log.error("verify", "normalize drift (stored sessions != fresh normalize)", json::object({{"path", f["path"]}, {"stored", f["n"]}, {"fresh", sessions->size()}}));
  }
  log.info("verify", "normalization spot-check", json::object({{"sampled", kDriftSample}, {"drift", drift}}));
  return drift;
}

Result<int> verify_cmd(Ctx& c, db::Db& db) {
  const auto bad = verify_chunks(db, c.log);
  if (!bad) return std::unexpected(bad.error());
  const auto leaks = verify_leaks(db, c.red, c.log);
  if (!leaks) return std::unexpected(leaks.error());
  const auto drift = verify_drift(db, c.log);
  if (!drift) return std::unexpected(drift.error());
  return *bad > 0 || *drift > 0 || !leaks->empty() ? 1 : 0;
}

/** Runs one command. Returns: the exit code, or the error that TS threw. */
Result<int> dispatch(Ctx& c, Cmd cmd) {
  switch (cmd) {
    case Cmd::token: return token_cmd(c);
    case Cmd::key: return key_cmd(c);
    case Cmd::onboard: return onboard_cmd(c);
    case Cmd::setup: return setup_cmd(c);
    case Cmd::collect: return collect_cmd(c);
    case Cmd::install_service: return install_cmd(c);
    default: break;
  }
  if (!c.db) return fail("the archive is not open");  // open_archive ran for every other command
  db::Db& db = *c.db;
  switch (cmd) {
    case Cmd::ingest: return ingest_cmd(c, db);
    case Cmd::rebuild: {
      const auto t = rebuild(db, c.only, c.log);
      if (!t) return std::unexpected(t.error());
      return t->failed > 0 ? 1 : 0;
    }
    case Cmd::rescrub: {
      const auto t = rescrub(db, c.opt.dry_run, c.red, c.log);
      if (!t) return std::unexpected(t.error());
      return 0;
    }
    case Cmd::serve: return serve_cmd(c, db);
    case Cmd::stats: return stats_cmd(db);
    case Cmd::search: return search_cmd(c, db);
    case Cmd::verify: return verify_cmd(c, db);
    default:
      print(cli::usage(c.paths));
      return 1;
  }
}

/** Returns: the exit code after logging a failed command (`[cli] command failed`). */
int failed(Log& log, std::string_view cmd, const Error& e) {
  log.error("cli", "command failed", json::object({{"command", cmd.empty() ? json::Value() : json::Value(cmd)}, {"error", e.message}}));
  return 1;
}

/** Runs the command line. Returns: the process exit code. */
int run(Log& log, std::span<const std::string> argv) {
  const auto opt = cli::parse_args(argv);
  if (!opt) return failed(log, "", opt.error());
  if (opt->log && !opt->log->empty()) {
    if (auto ok = log.to_file(*opt->log); !ok) return failed(log, "", ok.error());
  }
  const Paths paths = Paths::from_env();
  const bool no_cmd = opt->positionals.empty() || opt->positionals.front().empty();  // `!cmd`
  if (no_cmd || opt->help) {
    print(cli::usage(paths));
    return no_cmd ? 1 : 0;
  }
  const std::string& name = opt->positionals.front();
  const auto* it = std::ranges::find(kCommands, name, &std::pair<std::string_view, Cmd>::first);
  const Cmd cmd = it == kCommands.end() ? Cmd::unknown : it->second;
  std::optional<std::vector<std::string>> only;
  if (opt->adapter) {  // opt.adapter?.split(',')
    only.emplace();
    for (size_t start = 0; start <= opt->adapter->size();) {  // one name per pass
      const size_t end = std::min(opt->adapter->find(',', start), opt->adapter->size());
      only->push_back(opt->adapter->substr(start, end - start));
      start = end + 1;
    }
  }
  std::vector<adapters::Adapter> list;
  for (const adapters::Adapter& a : adapters::kAdapters) {
    if (!only || std::ranges::find(*only, a.name) != only->end()) list.push_back(a);
  }
  std::optional<db::Db> db;  // collector-side commands never open the archive
  if (cmd != Cmd::setup && cmd != Cmd::collect && cmd != Cmd::token && cmd != Cmd::key && cmd != Cmd::install_service && cmd != Cmd::onboard) {
    auto d = db::open_archive(opt->db.value_or(paths.db), log);
    if (!d) return failed(log, name, d.error());
    db = std::move(*d);
  }
  auto red = Redactor::create(log, paths.key_path);
  if (!red) return failed(log, name, red.error());
  Ctx c{*opt, std::span(opt->positionals).subspan(1), paths, log, *red, db, std::move(only), std::move(list)};
  const auto code = dispatch(c, cmd);
  if (!code) return failed(log, name, code.error());
  static_cast<void>(std::fflush(stdout));  // exit flushes it anyway; nothing to do when it fails
  return *code;
}

#ifdef _WIN32  // the deleter for CommandLineToArgvW's array
/** Frees the argument array of CommandLineToArgvW. */
struct LocalFreer {
  /** Args: p: The array (may be null). */
  void operator()(LPWSTR* p) const noexcept { static_cast<void>(LocalFree(p)); }  // nothing to do when it fails
};
#endif

/** Returns: the arguments after the program name, as UTF-8. */
std::vector<std::string> utf8_args([[maybe_unused]] int argc, [[maybe_unused]] char** argv) {
#ifdef _WIN32  // argv is in the ANSI code page; CommandLineToArgvW gives the real (UTF-16) arguments
  int n = 0;
  const std::unique_ptr<LPWSTR, LocalFreer> w(CommandLineToArgvW(GetCommandLineW(), &n));
  std::vector<std::string> out;
  if (!w) return out;
  const std::span<LPWSTR> all(w.get(), static_cast<size_t>(std::max(n, 0)));
  for (const wchar_t* a : all.subspan(std::min<size_t>(all.size(), 1))) out.push_back(fsx::narrow(a));
  return out;
#else
  const std::span<char*> all(argv, static_cast<size_t>(std::max(argc, 0)));
  std::vector<std::string> out;
  for (const char* a : all.subspan(std::min<size_t>(all.size(), 1))) out.emplace_back(a);
  return out;
#endif
}

}  // namespace
}  // namespace tdb

int main(int argc, char** argv) {
  tdb::Log log;
#ifdef _WIN32  // console.log writes "\n"; the C runtime's text mode would write "\r\n"
  if (_setmode(_fileno(stdout), _O_BINARY) == -1 || _setmode(_fileno(stderr), _O_BINARY) == -1) {
    log.warn("cli", "stdout or stderr stays in text mode");
  }
  // Like Bun: a console shows the UTF-8 output right only in code page 65001; the old one comes back at exit.
  const auto console = [](DWORD id) { return GetFileType(GetStdHandle(id)) == FILE_TYPE_CHAR; };
  const UINT old_cp = console(STD_OUTPUT_HANDLE) || console(STD_ERROR_HANDLE) ? GetConsoleOutputCP() : 0;  // 0: none
  if (old_cp != 0 && !SetConsoleOutputCP(CP_UTF8)) {
    log.warn("cli", "console output stays in its code page", tdb::json::object({{"codePage", old_cp}, {"error", GetLastError()}}));
  }
#endif
  int code = 1;
  try {  // only the standard library throws (bad_alloc and the like); our code returns errors
    code = tdb::run(log, tdb::utf8_args(argc, argv));
  } catch (const std::exception& e) {
    log.error("cli", "uncaught exception", tdb::json::object({{"error", e.what()}}));
  } catch (...) {
    log.error("cli", "uncaught exception", tdb::json::object({{"error", "unknown"}}));
  }
#ifdef _WIN32  // see above
  if (old_cp != 0 && !SetConsoleOutputCP(old_cp)) {  // the process ends next: log it, nothing else to do
    log.warn("cli", "could not restore the console code page", tdb::json::object({{"codePage", old_cp}, {"error", GetLastError()}}));
  }
#endif
  return code;
}
