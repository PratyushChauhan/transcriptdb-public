#pragma once
// The HTTP server collectors upload to (port of src/server.ts), and the parts of src/cli.ts that main.cpp and the
// tests share: argument parsing, the usage text, sizes and console.table output.
//
// Routes (same paths, status codes, bodies and content types as TS):
//   GET  /v1/health                  `{ok: true, version}` (no auth)
//   GET  /                           the flow view page (tdb::kFlowHtml)
//   GET  /v1/flow                    data for the flow view (Flow::snapshot; no auth: tailnet only)
//   GET  /v1/dist/<file>             collector binaries from Paths::dist_dir (also HEAD; no auth)
//   GET  /v1/onboard/<code>.sh|.ps1  one-time setup script (deleted on first fetch, 24 h expiry)
//   POST /v1/ingest                  one batch, zstd-compressed when `x-tdb-encoding: zstd`; Bearer token required
//   POST /v1/heartbeat               a collector's pass result; Bearer token required
// Anything else is 404 (401 for a POST without a known token). A failed request is 500 `{error}` and logs
// `[serve] request failed`.

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/common.hpp"
#include "core/config.hpp"
#include "core/db.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "core/paths.hpp"
#include "core/redact.hpp"

namespace tdb {

/** The flow view page, compiled in from src/ui/flow.html (generated flow_html.cpp). */
extern const std::string_view kFlowHtml;

/** Largest request body accepted (Bun's `maxRequestBodySize: 1 << 30`); larger ones get 413. */
inline constexpr size_t kMaxBodyBytes = size_t{1} << 30;
/** Largest decompressed batch accepted (AGENTS.md rule 3); real batches hold about 8 MB of records. */
inline constexpr size_t kMaxBatchBytes = size_t{2} << 30;

/** Where `serve` listens and how often it ingests this machine (TS `serve` opts). */
struct ServeOptions {
  int port = config::kDefaultPort;  // 0: any free port (tests)
  std::string host = "127.0.0.1";
  double every = 300;  // seconds between local ingest passes; anything not above 0 (also NaN) turns them off
};

/** A running server: HTTP listener, local ingest loop and Sentry. Destroying it stops everything. */
class Server {
 public:
  /**
   * Starts Sentry, listens, logs `[serve] listening {url, every}` and starts the local ingest loop, like `serve`. The
   * loop ingests Paths::home every `every` seconds (first pass at once), records the pass in the flow view and sends
   * a Sentry check-in `ingest-<hostname>`. Database writes (batches, local passes per source) take turns on one FIFO
   * lock, like TS `withDb`; an upload is also decoded under it, so at most one decoded batch is in memory. GET /v1/flow
   * reads through its own read-only connection, so it answers during a long ingest transaction. Idle keep-alive
   * connections wait in httplib's event loop, not on a worker.
   *
   * Args:
   *   db: The open archive; must outlive the Server.
   *   opts: Listen address and loop interval.
   *   paths: File locations (server.json, onboarding scripts, dist folder, home); must outlive the Server.
   *   red: Redactor for local passes and Sentry; must outlive the Server.
   *   log: Logger; must outlive the Server.
   *
   * Returns:
   *   The running server, or an error (server.json unreadable, port in use: "Failed to start server. Is port N in
   *   use?").
   */
  [[nodiscard]] static Result<Server> start(db::Db& db, const ServeOptions& opts, const Paths& paths, const Redactor& red,
                                            Log& log);

  Server(Server&& other) noexcept;
  Server& operator=(Server&& other) noexcept;
  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;
  /** Stops listening, waits for running requests and for the current local pass, then stops Sentry. */
  ~Server();

  /**
   * Tells the bound port.
   *
   * Returns:
   *   The port (the chosen one when ServeOptions::port was 0).
   */
  [[nodiscard]] int port() const;

  /**
   * Blocks until stop() is called (from another thread) or the listener fails.
   *
   * Returns:
   *   Nothing after stop(), or an error when the listener ended by itself.
   */
  [[nodiscard]] Result<void> wait();

  /** Stops listening and wakes the local ingest loop; safe to call more than once and from any thread. */
  void stop();

 private:
  struct Impl;
  /** Args: impl: The running parts. */
  explicit Server(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

namespace detail {

/**
 * Computes `new URL(req.url).pathname` from a request target: the query is cut off, `\` reads as `/`, and `.` and `..`
 * segments (also as `%2e`) are resolved as the WHATWG URL parser does. Other percent escapes stay as they are.
 *
 * Args:
 *   target: The request target, e.g. "/v1/dist/a/../x?y" (or an absolute URL).
 *
 * Returns:
 *   The path, e.g. "/v1/dist/x".
 */
[[nodiscard]] std::string url_pathname(std::string_view target);

}  // namespace detail

namespace cli {

/** The command line, parsed like `parseArgs` in cli.ts. String options are nullopt when not given. */
struct Args {
  std::optional<std::string> db;
  std::optional<std::string> adapter;
  std::optional<std::string> home;
  std::optional<std::string> limit;
  std::optional<std::string> port;
  std::optional<std::string> host;
  std::optional<std::string> every;
  std::optional<std::string> server;
  std::optional<std::string> token;
  std::optional<std::string> key;
  std::optional<std::string> log;
  bool help = false;  // -h, --help
  bool force = false;
  bool dry_run = false;  // --dry-run
  std::vector<std::string> positionals;
};

/**
 * Parses arguments like node's `parseArgs({allowPositionals: true, strict: true, options})` with cli.ts's options:
 * `--opt value`, `--opt=value`, `-h` (also in groups like `-hh`), `--` ends the options, a repeated option keeps its
 * last value.
 *
 * Args:
 *   args: The arguments after the program name.
 *
 * Returns:
 *   The parsed values, or the node error text, e.g. "Unknown option '--foo'. To specify a positional argument starting
 *   with a '-', place it at the end of the command after '--', as in '-- \"--foo\"" or "Option '--db <value>' argument
 *   missing".
 */
[[nodiscard]] Result<Args> parse_args(std::span<const std::string> args);

/**
 * Renders the help text (cli.ts USAGE).
 *
 * Args:
 *   paths: File locations (the default database path is shown).
 *
 * Returns:
 *   The text, without a trailing newline.
 */
[[nodiscard]] std::string usage(const Paths& paths);

/**
 * Formats a byte count like cli.ts `fmt`: `(n / 2^30).toFixed(2) GB` from 1 GiB up, else `(n / 2^20).toFixed(1) MB`.
 *
 * Args:
 *   bytes: A byte count (0 or more).
 *
 * Returns:
 *   For example "0.0 MB", "1.3 MB" (1.25 rounds up, as toFixed does) or "2.00 GB".
 */
[[nodiscard]] std::string size_text(double bytes);

/**
 * Renders rows like Bun's `console.table`: box drawing lines, a right-aligned index column, then one left-aligned
 * column per key in order of first appearance; strings as they are, numbers in JS format, a missing key empty.
 *
 * Args:
 *   rows: Objects (from all_rows).
 *   color: Use Bun's terminal colors (bold headers; numbers, booleans and null in yellow).
 *
 * Returns:
 *   The table, one line per row plus 4 frame lines, each ending in "\n". Widths count code points (Bun counts wide
 *   characters twice).
 */
[[nodiscard]] std::string table(const json::Array& rows, bool color);

/**
 * Turns each run of white space into one space, like `.replace(/\s+/g, ' ')`.
 *
 * Args:
 *   s: WTF-8 text.
 *
 * Returns:
 *   The text.
 */
[[nodiscard]] std::string squash_space(std::string_view s);

}  // namespace cli
}  // namespace tdb
