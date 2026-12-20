#include "core/config.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <string>

#include "core/crypto.hpp"
#include "core/fsx.hpp"
#include "core/text.hpp"

namespace tdb::config {
namespace {

constexpr uint64_t kMaxConfigBytes = uint64_t{64} << 20;  // collector-state.json grows with the number of sources
constexpr uint64_t kMaxScriptBytes = uint64_t{1} << 20;   // a setup script is about 1.5 KB
constexpr double kOnboardTtlMs = 24.0 * 3600 * 1000;

#ifdef _WIN32  // path.win32 also splits on '\'
constexpr std::string_view kSeps = "/\\";
#else
constexpr std::string_view kSeps = "/";
#endif

/** Returns: path.dirname(p) for a normalized path. */
std::string parent(const std::string& p) {
  const size_t cut = p.find_last_of(kSeps);
  if (cut == std::string::npos) return ".";
  return cut == 0 ? p.substr(0, 1) : p.substr(0, cut);
}

/** Returns: Date.now(). */
double now_ms() {
  using std::chrono::duration_cast, std::chrono::milliseconds, std::chrono::system_clock;
  return static_cast<double>(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

/** Returns: randomBytes(n).toString('base64url'), or an error from the OS random source. */
Result<std::string> random_base64url(size_t n) {
  auto bytes = crypto::random_bytes(n);
  if (!bytes) return std::unexpected(bytes.error());
  return text::base64url_encode(*bytes);
}

/** Returns: whether `file` matches /^[\w-]{16}\.(sh|ps1)$/ (JS `\w` is ASCII only; `$` is the end of input). */
bool is_onboard_file(std::string_view file) {
  if (file.size() < 16 || (file.substr(16) != ".sh" && file.substr(16) != ".ps1")) return false;
  for (const char c : file.substr(0, 16)) {
    const bool word = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    if (!word && c != '-') return false;
  }
  return true;
}

/** Returns: the POSIX sh setup script (the `sh` template literal in createOnboarding). */
std::string onboard_sh(std::string_view host, std::string_view server, std::string_view token, std::string_view key) {
  std::string s = "#!/bin/sh\n# transcriptdb collector setup for ";
  s.append(host).append(" (one-time; contains a secret token)\nset -e\nS=").append(server);
  s.append(R"x(
case "$(uname -s)-$(uname -m)" in
  Darwin-arm64) B=transcriptdb-darwin-arm64 ;; Darwin-x86_64) B=transcriptdb-darwin-x64 ;;
  Linux-x86_64) B=transcriptdb-linux-x64 ;; *) echo "unsupported platform $(uname -sm)"; exit 1 ;;
esac
mkdir -p "$HOME/.local/bin"
echo "[onboard] downloading $B"
curl -fsSL "$S/v1/dist/$B" -o "$HOME/.local/bin/transcriptdb"
chmod +x "$HOME/.local/bin/transcriptdb"
[ "$(uname -s)" = Darwin ] && codesign --force -s - "$HOME/.local/bin/transcriptdb" 2>/dev/null || true
"$HOME/.local/bin/transcriptdb" setup --server "$S" --token ")x");
  s.append(token).append("\" --key \"").append(key);
  s.append(R"x("
echo "[onboard] first upload (can take a while)"
"$HOME/.local/bin/transcriptdb" collect || echo "[onboard] some sources failed; the service will retry"
"$HOME/.local/bin/transcriptdb" install-service collect
echo "[onboard] done: collector runs every 5 minutes"
)x");
  return s;
}

/** Returns: the PowerShell setup script (the `ps1` template literal in createOnboarding). */
std::string onboard_ps1(std::string_view host, std::string_view server, std::string_view token, std::string_view key) {
  std::string s = "# transcriptdb collector setup for ";
  s.append(host).append(R"x( (one-time; contains a secret token)
$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"  # the progress bar makes Invoke-WebRequest very slow
$S = ")x");
  s.append(server);
  s.append(R"x("
$D = Join-Path $env:USERPROFILE ".local\bin"
New-Item -ItemType Directory -Force $D | Out-Null
Get-Process transcriptdb -ErrorAction SilentlyContinue | Stop-Process -Force  # a running exe cannot be replaced
Write-Host "[onboard] downloading transcriptdb-windows-x64.exe"
Invoke-WebRequest "$S/v1/dist/transcriptdb-windows-x64.exe" -OutFile "$D\transcriptdb.exe"
& "$D\transcriptdb.exe" setup --server $S --token ")x");
  s.append(token).append("\" --key \"").append(key);
  s.append(R"x("
if ($LASTEXITCODE) { throw "[onboard] setup failed" }
Write-Host "[onboard] first upload (can take a while)"
& "$D\transcriptdb.exe" collect
& "$D\transcriptdb.exe" install-service collect
Write-Host "[onboard] done: collector runs at logon, every 5 minutes"
)x");
  return s;
}

}  // namespace

Result<json::Value> load(std::string_view dir, std::string_view name, json::Value fallback) {
  const std::string p = path_join(dir, name);
  if (!fsx::exists(p)) return fallback;
  const auto bytes = fsx::read_file(p, 0, kMaxConfigBytes);
  if (!bytes) return std::unexpected(bytes.error());
  auto value = json::parse(text::decode_utf8(*bytes));  // readFileSync(p, 'utf8') keeps a BOM, so JSON.parse fails
  if (!value) return fail(std::format("{}: {}", p, value.error().message));
  return value;
}

Result<void> save(std::string_view dir, std::string_view name, const json::Value& value) {
  const std::string p = path_join(dir, name);
  if (auto ok = fsx::mkdirs(parent(p)); !ok) return ok;
  return fsx::write_file(p, json::stringify_pretty(value).value_or("undefined") + "\n", true);
}

std::string hash_token(std::string_view token) { return text::hex_encode(crypto::sha256(text::to_utf8(token))); }

Result<std::string> add_token(const Paths& paths, std::string_view host) {
  auto token = random_base64url(24);
  if (!token) return token;
  *token = "tdb_" + *token;
  auto cfg = load(paths.config_dir, "server.json", json::object({{"tokens", json::Object{}}}));
  if (!cfg) return std::unexpected(cfg.error());
  json::Object* tokens = nullptr;
  if (json::Object* members = cfg->mutable_obj(); members != nullptr) {
    for (json::Member& m : *members) {
      if (m.first == "tokens") tokens = m.second.mutable_obj();
    }
  }
  if (tokens == nullptr) return fail(std::format("cannot add a token: {} has no \"tokens\" object", path_join(paths.config_dir, "server.json")));
  json::set(*tokens, hash_token(*token), json::Value(host));
  if (auto ok = save(paths.config_dir, "server.json", *cfg); !ok) return std::unexpected(ok.error());
  return token;
}

OnboardScripts onboarding_scripts(std::string_view host, std::string_view server, std::string_view token,
                                  std::string_view key) {
  return {.sh = onboard_sh(host, server, token, key), .ps1 = onboard_ps1(host, server, token, key)};
}

Result<std::string> create_onboarding(const Paths& paths, std::string_view host, std::string_view server,
                                      std::string_view key) {
  const auto token = add_token(paths, host);
  if (!token) return token;
  auto code = random_base64url(12);
  if (!code) return code;
  const OnboardScripts scripts = onboarding_scripts(host, server, *token, key);
  const std::string dir = path_join(paths.config_dir, "onboard");
  if (auto ok = fsx::mkdirs(dir); !ok) return std::unexpected(ok.error());
  // writeFileSync(path, string) writes UTF-8 with lone surrogates as U+FFFD.
  if (auto ok = fsx::write_file(path_join(dir, *code + ".sh"), text::to_utf8(scripts.sh), true); !ok) return std::unexpected(ok.error());
  if (auto ok = fsx::write_file(path_join(dir, *code + ".ps1"), text::to_utf8(scripts.ps1), true); !ok) return std::unexpected(ok.error());
  return code;
}

Result<std::optional<std::string>> take_onboarding(Log& log, const Paths& paths, std::string_view file) {
  if (!is_onboard_file(file)) return std::nullopt;
  const std::string dir = path_join(paths.config_dir, "onboard");
  const std::string p = path_join(dir, file);
  if (!fsx::exists(p)) return std::nullopt;
  const auto st = fsx::stat(p);
  if (!st) return std::unexpected(st.error());
  const double age_ms = now_ms() - st->mtime_ms;
  const auto bytes = fsx::read_file(p, 0, kMaxScriptBytes);
  if (!bytes) return std::unexpected(bytes.error());
  for (const std::string_view ext : {".sh", ".ps1"}) {  // fetching either variant deletes both
    if (auto ok = fsx::remove_all(path_join(dir, std::format("{}{}", file.substr(0, 16), ext))); !ok) {
      return std::unexpected(ok.error());
    }
  }
  if (age_ms < kOnboardTtlMs) return text::decode_utf8(*bytes);
  log.info("serve", "onboarding script expired (now deleted)", json::object({{"ageHours", std::round(age_ms / 360000) / 10}}));
  return std::nullopt;
}

}  // namespace tdb::config
