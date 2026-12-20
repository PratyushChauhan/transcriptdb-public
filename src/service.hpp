#pragma once
// Per-user background service (port of src/service.ts): a systemd user unit (Linux), a launchd agent (macOS) or an
// HKCU Run entry started through `conhost.exe --headless` (Windows). plan() renders everything without side effects;
// install() writes the file and runs systemctl / launchctl / reg / powershell.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "core/common.hpp"
#include "core/log.hpp"
#include "core/paths.hpp"

namespace tdb::service {

/** One command install() runs. */
struct Step {
  std::vector<std::string> argv;
  bool may_fail = false;  // `launchctl unload` of an agent that is not loaded fails; TS ignored that
};

/** What install() does on one platform, in order: write `file`, run `steps`, log `hint`. */
struct Plan {
  std::string file;  // unit or plist path; empty on Windows (the Run entry is written by `reg add`)
  std::string text;  // its contents
  std::vector<Step> steps;
  std::string hint;  // the last log line: where the service's logs are
};

/**
 * Renders the service for one platform exactly like installService: the systemd unit (arguments with JS white
 * space, quotes or backslashes are JSON-quoted), the launchd plist (`&` and `<` escaped), or the Windows Run value
 * `conhost.exe --headless <cmd> --log <file>` (arguments with white space in double quotes) and the PowerShell command
 * that stops other transcriptdb processes and starts the new one hidden. Paths are joined with this host's rules.
 *
 * Args:
 *   os: "linux", "darwin" or "win32" (fsx::platform()).
 *   mode: "serve" or "collect"; names the unit, agent or Run value (`transcriptdb-<mode>`).
 *   cmd: The program and its arguments, e.g. {exe, "collect", "--every", "300"}.
 *   home: The home folder (os.homedir()).
 *   pid: This process's id; the PowerShell command does not stop it.
 *
 * Returns:
 *   The plan, or an error for another os ("unsupported platform <os>").
 */
[[nodiscard]] Result<Plan> plan(std::string_view os, std::string_view mode, const std::vector<std::string>& cmd,
                                std::string_view home, int64_t pid);

/**
 * Installs and starts `<this binary> <args>` as a per-user service that restarts on failure, like installService:
 * renders plan() for this platform, writes its file, runs its steps (each logged as `service` `ran` with cmd, code,
 * out and err) and logs the hint.
 *
 * Args:
 *   log: Logger.
 *   paths: File locations (home).
 *   mode: "serve" or "collect".
 *   args: Arguments after the binary, e.g. {"collect", "--every", "300"}.
 *
 * Returns:
 *   Nothing, or an error: a file that cannot be written, a command that cannot start, or "<cmd> exited <code>".
 */
[[nodiscard]] Result<void> install(Log& log, const Paths& paths, std::string_view mode,
                                   const std::vector<std::string>& args);

}  // namespace tdb::service
