#pragma once
// Sentry for the server (port of src/core/sentry.ts without the SDK). A background thread drains the Log queue:
// every line goes to Sentry Logs and every error line also becomes an issue. Cron check-ins and sampled request
// transactions are queued by the caller. Envelopes go out with tdb::http (curl) to the DSN's envelope endpoint.
// Privacy: every payload passes JSON.parse(redactJson(JSON.stringify(x)).text) before it leaves the machine, and no
// request bodies, headers or query strings are sent. Callers never block on the network.

#include <memory>
#include <string>
#include <string_view>

#include "core/common.hpp"
#include "core/log.hpp"
#include "core/paths.hpp"
#include "core/redact.hpp"

namespace tdb {

namespace sentry {

/** Where and as whom envelopes are sent, from a DSN. */
struct Dsn {
  std::string endpoint;    // <scheme>://<host>[:<port>][/<path>]/api/<project id>/envelope/
  std::string public_key;  // sentry_key in the X-Sentry-Auth header
};

/**
 * Parses a DSN like the SDK (`<scheme>://<public key>[:<secret>]@<host>[:<port>]/[<path>/]<project id>`): `\w`
 * key and scheme, an http or https scheme, a numeric project id (digits after it are cut off, as the SDK does).
 *
 * Args:
 *   dsn: The DSN text.
 *
 * Returns:
 *   The endpoint and public key, or an error that says which part is invalid (the DSN is not repeated).
 */
[[nodiscard]] Result<Dsn> parse_dsn(std::string_view dsn);

/**
 * Applies the tracesSampler filter of sentry.ts: the flow view's polling, health checks and the flow page are
 * never traced.
 *
 * Args:
 *   name: Transaction name, "<METHOD> <path>".
 *
 * Returns:
 *   False when the name contains "/v1/flow" or "/v1/health" or is "GET /"; else true.
 */
[[nodiscard]] bool traced(std::string_view name);

}  // namespace sentry

/** The Sentry client. Off (every method a no-op) when no DSN is set. Movable; destroying it flushes and stops. */
class Sentry {
 public:
  /**
   * Starts Sentry like `initSentry`: the DSN is $SENTRY_DSN, else `sentryDsn` in server.json; release
   * `transcriptdb@<version>`, environment $SENTRY_ENVIRONMENT or "production", server name the host name, request
   * sample rate $SENTRY_TRACES_SAMPLE_RATE (0.1). Logs `on` or `off: …` (scope `sentry`). When on, it turns on the
   * Log queue and starts the sender thread.
   *
   * Args:
   *   log: Logger whose lines are forwarded; must outlive the Sentry.
   *   redactor: Scrubs every payload; must outlive the Sentry.
   *   paths: File locations (server.json is in config_dir).
   *   version: The program version, e.g. "0.2.0".
   *
   * Returns:
   *   The client (off when no DSN is set or the DSN is invalid), or an error when server.json cannot be read or the
   *   OS random source fails.
   */
  [[nodiscard]] static Result<Sentry> start(Log& log, const Redactor& redactor, const Paths& paths,
                                            std::string_view version);

  Sentry(Sentry&& other) noexcept;
  Sentry& operator=(Sentry&& other) noexcept;
  Sentry(const Sentry&) = delete;
  Sentry& operator=(const Sentry&) = delete;
  /** Stops the sender after a last pass that sends what is queued (until the first failed send). */
  ~Sentry();

  /**
   * Tells whether Sentry is on.
   *
   * Returns:
   *   True when a valid DSN was found (the flow view shows it).
   */
  [[nodiscard]] bool on() const;

  /**
   * Queues a cron check-in for one recurring job, like `checkIn`. Sentry creates the monitor on first use and opens
   * an issue after two missed or failed passes. Does nothing when off or when every_min is not a positive number.
   *
   * Args:
   *   slug: Monitor name, e.g. `collect-windows-desktop`.
   *   ok: Whether the pass had no failures.
   *   every_min: Expected minutes between passes (rounded, at least 1).
   */
  void check_in(std::string_view slug, bool ok, double every_min);

  /**
   * Queues one finished server request as a transaction named "<method> <path>", if traced() allows it and the
   * sample rate picks it. Nothing about the request but method, path and status is sent.
   *
   * Args:
   *   method: HTTP method, e.g. "POST".
   *   path: URL path without the query string, e.g. "/v1/ingest".
   *   status: Response status code.
   *   start_ms: When the request arrived (ms since the epoch).
   *   end_ms: When the response was ready (ms since the epoch).
   */
  void request(std::string_view method, std::string_view path, int status, double start_ms, double end_ms);

 private:
  struct Impl;
  /** Args: impl: The running parts, from start() (null when off). */
  explicit Sentry(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;  // null when off
};

}  // namespace tdb
