#include "service.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <utility>

#include "core/fsx.hpp"
#include "core/json.hpp"
#include "core/proc.hpp"
#include "core/text.hpp"

#ifdef _WIN32  // the process id comes from a different header on each OS
#include <process.h>
#else
#include <unistd.h>
#endif

namespace tdb::service {
namespace {

constexpr auto kCommandTimeout = std::chrono::minutes(2);
constexpr size_t kMaxShown = 300;  // `out.trim().slice(0, 300)`

#ifdef _WIN32  // path.win32 also splits on '\'
constexpr std::string_view kSeps = "/\\";
#else
constexpr std::string_view kSeps = "/";
#endif

/** Returns: whether `s` has a character matching /[\s<extra>]/. */
bool has_space_or(std::string_view s, std::string_view extra) {
  for (size_t i = 0; i < s.size();) {  // each pass consumes at least one byte
    const text::CodePoint c = text::next_wtf8(s, i);
    if (text::js_space(c.cp) || (c.cp < 0x80 && extra.contains(static_cast<char>(c.cp)))) return true;
    i += c.len;
  }
  return false;
}

/** Returns: s with every `from` character replaced by `to`. */
std::string replace_all(std::string_view s, char from, std::string_view to) {
  std::string out;
  for (const char c : s) {
    if (c == from) {
      out += to;
    } else {
      out += c;
    }
  }
  return out;
}

/** Returns: items.join(' '). */
std::string join_words(const std::vector<std::string>& items) {
  std::string out;
  for (size_t i = 0; i < items.size(); ++i) out += (i > 0 ? " " : "") + items[i];
  return out;
}

/** Returns: the systemd user unit. */
std::string systemd_unit(std::string_view mode, const std::vector<std::string>& cmd) {
  std::vector<std::string> quoted;
  for (const std::string& c : cmd) quoted.push_back(has_space_or(c, "\"'\\") ? json::quote(c) : c);  // q() in service.ts
  const std::string exec = join_words(quoted);
  return std::format("[Unit]\nDescription=transcriptdb {}\nAfter=network-online.target\n\n[Service]\nExecStart={}\n"
                     "Restart=always\nRestartSec=30\nEnvironment=LOG_LEVEL=info\n\n[Install]\nWantedBy=default.target\n",
                     mode, exec);
}

/** Returns: the launchd agent plist. */
std::string launchd_plist(std::string_view label, const std::vector<std::string>& cmd, std::string_view log_file) {
  const auto esc = [](std::string_view s) { return replace_all(replace_all(s, '&', "&amp;"), '<', "&lt;"); };
  std::string args;
  for (const std::string& c : cmd) args += std::format("<string>{}</string>", esc(c));
  return std::format(
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
      "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\"><dict>\n  <key>Label</key><string>{}"
      "</string>\n  <key>ProgramArguments</key><array>{}</array>\n  <key>RunAtLoad</key><true/>\n  <key>KeepAlive</key>"
      "<true/>\n  <key>StandardOutPath</key><string>{}</string>\n  <key>StandardErrorPath</key><string>{}</string>\n"
      "</dict></plist>\n",
      label, args, esc(log_file), esc(log_file));
}

/** Returns: the Windows command line after `conhost.exe` (arguments with white space in double quotes). */
std::string windows_line(const std::vector<std::string>& cmd, std::string_view log_file) {
  std::vector<std::string> all = {"--headless"};
  all.insert(all.end(), cmd.begin(), cmd.end());
  all.insert(all.end(), {"--log", std::string(log_file)});
  for (std::string& c : all) {
    if (has_space_or(c, "")) c = std::format("\"{}\"", c);
  }
  return join_words(all);
}

/** Returns: the Windows plan: a Run value that starts the service at logon, then a restart through PowerShell. */
Plan windows_plan(std::string_view name, const std::vector<std::string>& cmd, std::string_view home, int64_t pid) {
  const std::string log_file = path_join(home, std::format("AppData/Local/transcriptdb/{}.log", name));
  const std::string line = windows_line(cmd, log_file);
  // Stops a running copy (other than this process), then starts the new one detached.
  const std::string ps = std::format(
      "Get-Process transcriptdb -ErrorAction SilentlyContinue | Where-Object Id -ne {} | Stop-Process -Force; "
      "Start-Process conhost.exe -WindowStyle Hidden -ArgumentList '{}'",
      pid, replace_all(line, '\'', "''"));
  return Plan{.file = {},
              .text = {},
              .steps = {{.argv = {"reg", "add", R"(HKCU\Software\Microsoft\Windows\CurrentVersion\Run)", "/v",
                                  std::string(name), "/t", "REG_SZ", "/d", "conhost.exe " + line, "/f"}},
                        {.argv = {"powershell", "-NoProfile", "-Command", ps}}},
              .hint = std::format("logs: Get-Content -Wait \"{}\"", log_file)};
}

/** Returns: `text.trim().slice(0, 300)` of a program's output decoded like `new Response(stream).text()`. */
std::string shown(std::string_view bytes) {
  const text::U16 u = text::to_u16(text::js_trim(text::decode_utf8(bytes, true)));
  return text::from_u16(std::span(u).first(std::min(u.size(), kMaxShown)));
}

/** Runs a command like sh() in service.ts: logs it and fails on a non-zero exit code. */
Result<void> sh(Log& log, const std::vector<std::string>& argv) {
  if (argv.empty()) return fail("service: empty command");
  const auto r = proc::run(argv, {}, kCommandTimeout);
  if (!r) return std::unexpected(r.error());
  log.info("service", "ran", json::object({{"cmd", join_words(argv)}, {"code", r->code}, {"out", shown(r->out)}, {"err", shown(r->err)}}));
  if (r->code != 0) return fail(std::format("{} exited {}", argv.front(), r->code));
  return {};
}

/** Returns: this process's id (process.pid). */
int64_t current_pid() {
#ifdef _WIN32  // _getpid is the CRT's name for it
  return _getpid();
#else
  return getpid();
#endif
}

}  // namespace

Result<Plan> plan(std::string_view os, std::string_view mode, const std::vector<std::string>& cmd, std::string_view home,
                  int64_t pid) {
  const std::string name = std::format("transcriptdb-{}", mode);
  if (os == "linux") {
    return Plan{.file = path_join(home, std::format(".config/systemd/user/{}.service", name)),
                .text = systemd_unit(mode, cmd),
                .steps = {{.argv = {"systemctl", "--user", "daemon-reload"}},
                          {.argv = {"systemctl", "--user", "enable", "--now", name}},
                          {.argv = {"systemctl", "--user", "restart", name}}},
                .hint = std::format("logs: journalctl --user -u {} -f", name)};
  }
  if (os == "darwin") {
    const std::string label = std::format("dev.transcriptdb.{}", mode);
    const std::string file = path_join(home, std::format("Library/LaunchAgents/{}.plist", label));
    const std::string log_file = path_join(home, std::format("Library/Logs/{}.log", name));
    return Plan{.file = file,
                .text = launchd_plist(label, cmd, log_file),
                .steps = {{.argv = {"launchctl", "unload", file}, .may_fail = true}, {.argv = {"launchctl", "load", "-w", file}}},
                .hint = std::format("logs: tail -f {}", log_file)};
  }
  if (os == "win32") return windows_plan(name, cmd, home, pid);
  return fail(std::format("unsupported platform {}", os));
}

Result<void> install(Log& log, const Paths& paths, std::string_view mode, const std::vector<std::string>& args) {
  const auto exe = fsx::exe_path();  // self(): the binary itself (never `bun <cli.ts>` here)
  if (!exe) return std::unexpected(exe.error());
  std::vector<std::string> cmd = {*exe};
  cmd.insert(cmd.end(), args.begin(), args.end());
  const auto p = plan(fsx::platform(), mode, cmd, paths.home, current_pid());
  if (!p) return std::unexpected(p.error());
  if (!p->file.empty()) {
    const size_t cut = p->file.find_last_of(kSeps);
    if (auto ok = fsx::mkdirs(cut == std::string::npos ? "." : p->file.substr(0, std::max<size_t>(cut, 1))); !ok) return ok;
    if (auto ok = fsx::write_file(p->file, p->text); !ok) return ok;
    log.info("service", "wrote", json::object({{"path", p->file}}));
  }
  for (const Step& step : p->steps) {
    if (auto ok = sh(log, step.argv); !ok) {
      if (!step.may_fail) return ok;
      log.info("service", "ignored failure", json::object({{"cmd", step.argv.front()}, {"error", ok.error().message}}));
    }
  }
  log.info("service", p->hint);
  return {};
}

}  // namespace tdb::service
