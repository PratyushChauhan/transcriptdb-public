#pragma once
// fetch() subset for outbound HTTP (collector uploads, heartbeats, setup's health check, Sentry). It runs the
// system curl, so the binary needs no TLS library. Secrets stay off the command line: headers go in a mode-0600
// temp file (`-H @file`) and the body on stdin (`--data-binary @-`).

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/common.hpp"

namespace tdb::http {

/** An HTTP answer. Any status (also 4xx and 5xx) is a Response; only transport failures are errors. */
struct Response {
  int status = 0;
  std::string body;
};

/** Request headers as (name, value) pairs, sent in order. */
using Headers = std::vector<std::pair<std::string, std::string>>;

/**
 * Sends one HTTP request with curl (`curl -q -sS -g --max-time T -X METHOD -H @file --data-binary @- -w %{http_code}`).
 * curl's `Expect: 100-continue` is turned off so large bodies go out at once, and its default form Content-Type is
 * left out (fetch() sends none for a byte body). Redirects are not followed. On Windows curl also gets
 * `--ssl-no-revoke`, because Bun made no certificate revocation check.
 *
 * Args:
 *   method: "GET", "POST", ... (uppercase letters only; not HEAD).
 *   url: An http:// or https:// URL.
 *   headers: Request headers; names and values must not contain CR or LF.
 *   body: Request body (binary safe); sent when not empty or when the method is not GET.
 *   timeout_s: Whole-request limit in seconds (curl --max-time); must be positive.
 *   idle_s: When positive (at most timeout_s), also ends the request after this many seconds in which no byte is
 *     sent or received (curl --speed-limit 1 --speed-time; curl measures over its last 5 s), and limits the connect
 *     (with TLS) to it. 0: only timeout_s applies.
 *
 * Returns:
 *   Status and body, or an error: bad arguments, curl missing ("ENOENT: ..., posix_spawn 'curl'"), or a network
 *   failure with curl's exit code and stderr ("curl exited 7: curl: (7) Failed to connect ...").
 */
[[nodiscard]] Result<Response> request(std::string_view method, const std::string& url, const Headers& headers,
                                       std::string_view body, double timeout_s, int idle_s = 0);

/**
 * Resolves an absolute path against a base URL, like `new URL(path, base).href`: the base keeps its scheme and
 * authority and loses its path, query and fragment; leading and trailing spaces and C0 controls are ignored. Unlike
 * the URL parser, scheme and host are not lowercased and default ports are kept (curl treats both forms the same).
 *
 * Args:
 *   base: "scheme://authority[/path][?query][#fragment]", e.g. "https://host:7745" or "https://host:7745/x/".
 *   absolute_path: A path starting with '/', e.g. "/v1/ingest".
 *
 * Returns:
 *   The joined URL, e.g. "https://host:7745/v1/ingest", or an error for a base without scheme and host or a path
 *   that does not start with '/'.
 */
[[nodiscard]] Result<std::string> url_join(std::string_view base, std::string_view absolute_path);

}  // namespace tdb::http
