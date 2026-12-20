#include "core/http.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <string>

#include "core/fsx.hpp"
#include "core/proc.hpp"

namespace tdb::http {
namespace {

Result<void> check_args(std::string_view method, const std::string& url, const Headers& headers, double timeout_s, int idle_s) {
  // HEAD is refused: with -X HEAD curl would wait for a body that never comes.
  if (method.empty() || method == "HEAD" || !std::ranges::all_of(method, [](char c) { return c >= 'A' && c <= 'Z'; }))
    return fail(std::format("http: bad method '{}'", method));
  if (!url.starts_with("http://") && !url.starts_with("https://")) return fail(std::format("http: not an http(s) URL: '{}'", url));
  if (!(timeout_s > 0 && timeout_s <= 86400)) return fail(std::format("http: timeout {} s is not in (0, 86400]", timeout_s));
  if (idle_s < 0 || idle_s > timeout_s) return fail(std::format("http: idle limit {} s is not in [0, {}]", idle_s, timeout_s));
  for (const auto& [name, value] : headers) {
    if (name.empty() || name.find_first_of(":\r\n") != std::string::npos || value.find_first_of("\r\n") != std::string::npos)
      return fail(std::format("http: header '{}' has an empty name or a ':', CR or LF in it", name));
  }
  return {};
}

/** Whether `headers` has `name` (lowercase), compared without case like HTTP does. */
bool has_header(const Headers& headers, std::string_view name) {
  return std::ranges::any_of(headers, [&](const auto& h) {
    return std::ranges::equal(h.first, name, [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == b; });
  });
}

/** Splits curl's stdout into the body and the 3-digit status that `-w %{http_code}` appends after it. */
Result<Response> parse(std::string out) {
  if (out.size() < 3) return fail("http: curl printed no status");
  int status = 0;
  for (const char c : std::string_view(out).substr(out.size() - 3)) {
    if (c < '0' || c > '9') return fail("http: curl printed no status");
    status = status * 10 + (c - '0');
  }
  if (status == 0) return fail("http: no HTTP response");
  out.resize(out.size() - 3);
  return Response{.status = status, .body = std::move(out)};
}

/**
 * Writes the headers to a private temp file for `-H @file`. On Windows curl.exe reads its arguments in the ANSI code
 * page, which may not hold the temp folder's name (v3 bug: every upload failed), so curl runs in that folder and gets
 * the file's relative name there.
 *
 * Returns:
 *   The temp folder, to remove afterwards (and curl's working folder on Windows).
 */
Result<std::string> write_headers(const Headers& headers, std::vector<std::string>& argv) {
  auto dir = fsx::make_temp_dir("tdb-curl-");
  if (!dir) return std::unexpected(dir.error());
  std::string text;
  for (const auto& [name, value] : headers) text += std::format("{}: {}\n", name, value);
  const std::string file = *dir + "/headers";
  if (auto w = fsx::write_file(file, text, true); !w) {
    if (auto rm = fsx::remove_all(*dir); !rm) return fail(w.error().message + "; " + rm.error().message);
    return std::unexpected(w.error());
  }
#ifdef _WIN32  // see above
  argv.insert(argv.end(), {"-H", "@headers"});
#else
  argv.insert(argv.end(), {"-H", "@" + file});
#endif
  return dir;
}

}  // namespace

Result<Response> request(std::string_view method, const std::string& url, const Headers& headers, std::string_view body,
                         double timeout_s, int idle_s) {
  if (auto ok = check_args(method, url, headers, timeout_s, idle_s); !ok) return std::unexpected(ok.error());
  // -q first: ignore ~/.curlrc. -g: "[" and "{" in the URL (IPv6 hosts) are not curl globs. "Expect:" stops curl
  // from waiting for "100 Continue" before large bodies.
  std::vector<std::string> argv = {"curl", "-q", "-sS", "-g", "--max-time", std::format("{}", timeout_s), "-X", std::string(method),
                                   "-H", "Expect:", "-w", "%{http_code}", "--url", url};
  // Like Bun's fetch, end the request only when nothing moves: under 1 byte/s (sent plus received) for idle_s.
  if (idle_s > 0) {
    const std::string idle = std::to_string(idle_s);
    argv.insert(argv.end(), {"--connect-timeout", idle, "--speed-limit", "1", "--speed-time", idle});
  }
#ifdef _WIN32  // Schannel fails when it cannot reach the CRL server; Bun (BoringSSL) made no revocation check (curl 7.44+)
  argv.emplace_back("--ssl-no-revoke");
#endif
  std::string dir;
  if (!headers.empty()) {
    auto d = write_headers(headers, argv);
    if (!d) return std::unexpected(d.error());
    dir = *d;
  }
  const bool send_body = !body.empty() || method != "GET";
  if (send_body) argv.insert(argv.end(), {"--data-binary", "@-"});
  // Like fetch() with a byte body, send no Content-Type unless asked (curl would add a form-urlencoded one).
  if (send_body && !has_header(headers, "content-type")) argv.insert(argv.end(), {"-H", "Content-Type:"});
  const auto grace = std::chrono::seconds(10);  // curl enforces --max-time itself; this only catches a hung curl
#ifdef _WIN32  // see write_headers
  const std::string& cwd = dir;
#else
  const std::string cwd;
#endif
  auto res = proc::run(argv, body, std::chrono::milliseconds(static_cast<int64_t>(std::ceil(timeout_s * 1000))) + grace, cwd);
  if (!dir.empty()) {
    // The file holds secrets (Authorization): failing to delete it must be visible, so it fails the request.
    if (auto rm = fsx::remove_all(dir); !rm) return fail("http: could not remove header file: " + rm.error().message);
  }
  if (!res) return std::unexpected(res.error());
  if (res->code != 0) {
    std::string err = res->err;
    while (!err.empty() && (err.back() == '\n' || err.back() == '\r' || err.back() == ' ')) err.pop_back();
    return fail(std::format("curl exited {}: {}", res->code, err));
  }
  return parse(std::move(res->out));
}

Result<std::string> url_join(std::string_view base, std::string_view absolute_path) {
  // Like the URL parser, ignore leading and trailing C0 controls and spaces.
  while (!base.empty() && static_cast<unsigned char>(base.front()) <= 0x20) base.remove_prefix(1);
  while (!base.empty() && static_cast<unsigned char>(base.back()) <= 0x20) base.remove_suffix(1);
  // "//host/x" would be a network-path reference that replaces the host, so it is refused.
  if (!absolute_path.starts_with('/') || absolute_path.starts_with("//"))
    return fail(std::format("url_join: '{}' is not an absolute path", absolute_path));
  const size_t scheme_end = base.find("://");
  const bool scheme_ok = scheme_end != std::string_view::npos && scheme_end > 0 && std::isalpha(static_cast<unsigned char>(base[0])) != 0 &&
                         std::ranges::all_of(base.substr(0, scheme_end), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '+' || c == '-' || c == '.'; });
  const size_t host = scheme_ok ? scheme_end + 3 : 0;
  const size_t host_end = std::min(base.find_first_of("/?#", host), base.size());
  if (!scheme_ok || host_end == host) return fail(std::format("url_join: invalid base URL '{}'", base));
  return std::string(base.substr(0, host_end)) + std::string(absolute_path);
}

}  // namespace tdb::http
