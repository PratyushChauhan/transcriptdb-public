#pragma once
// Bun.spawn subset: runs a program without a shell, feeds it stdin and captures stdout and stderr.

#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include "core/common.hpp"

namespace tdb::proc {

/** Captured output of a finished program. */
struct Output {
  int code = 0;  // exit code; 128 + signal number when a signal ended it (POSIX)
  std::string out;
  std::string err;
};

/** Each of stdout and stderr is cut off with an error past this many bytes (AGENTS.md rule 3). */
inline constexpr size_t kMaxOutput = size_t{64} << 20;

/**
 * Runs a program and waits for it. POSIX: posix_spawnp (PATH lookup) with pipes read by poll(); Windows:
 * CreateProcessW (its own search order: exe folder, current folder, system folders, PATH) with MSVCRT argument
 * quoting and one thread per pipe. Neither side can deadlock on large output.
 *
 * Args:
 *   argv: Program and arguments; argv[0] is looked up like a shell would.
 *   input: Bytes written to the program's stdin, which is then closed.
 *   timeout: The program is killed (and an error returned) when it runs longer.
 *   cwd: Windows only: the program's working folder (empty: this process's). POSIX refuses a non-empty one, because
 *     posix_spawn has no chdir action on the oldest glibc we support (2.28).
 *
 * Returns:
 *   Exit code and output, or an error: spawn failure ("ENOENT: no such file or directory, posix_spawn 'curl'"),
 *   timeout, or output over kMaxOutput.
 */
[[nodiscard]] Result<Output> run(const std::vector<std::string>& argv, std::string_view input = {},
                                 std::chrono::milliseconds timeout = std::chrono::seconds(60), const std::string& cwd = {});

/**
 * Quotes one argument for a Windows command line so that CommandLineToArgvW and the MSVCRT give it back unchanged.
 * Exposed for tests; run() uses it.
 *
 * Args:
 *   arg: The argument.
 *
 * Returns:
 *   The argument, quoted and escaped where needed.
 */
[[nodiscard]] std::string quote_windows_arg(std::string_view arg);

}  // namespace tdb::proc
