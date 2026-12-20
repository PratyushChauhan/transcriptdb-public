#pragma once
// node:fs, node:os and Bun.Glob subset. Paths are UTF-8 (converted to UTF-16 on Windows). Errors read like Node's
// ("ENOENT: no such file or directory, open '/x'"), so callers can test for a missing path with is_missing().

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/common.hpp"

namespace tdb::fsx {

/** fs.statSync fields the archive compares with `===` against stored cursors. */
struct Stat {
  double mtime_ms = 0;  // sec * 1000 + nsec / 1e6, exactly as Bun computes it
  double dev = 0;       // device (Windows: volume serial number)
  double ino = 0;       // inode (Windows: 64-bit file index)
  double size = 0;
  bool is_file = false;  // regular file (S_ISREG)
  bool is_dir = false;
};

/**
 * Stats a path, following symlinks, like `fs.statSync`.
 *
 * Args:
 *   path: The path.
 *
 * Returns:
 *   The stat fields, or an error ("ENOENT: ..., stat '<path>'").
 */
[[nodiscard]] Result<Stat> stat(const std::string& path);

/**
 * Checks whether an error means "no such file" (ENOENT), like `statSync(p, {throwIfNoEntry: false})` in Bun (which
 * still throws for ENOTDIR).
 *
 * Args:
 *   e: An error from this module.
 *
 * Returns:
 *   True for a missing path.
 */
[[nodiscard]] bool is_missing(const Error& e);

/**
 * Checks whether a path exists, following symlinks, like `fs.existsSync`.
 *
 * Args:
 *   path: The path.
 *
 * Returns:
 *   True if stat succeeds.
 */
[[nodiscard]] bool exists(const std::string& path);

/**
 * Reads a file from a byte offset to EOF (offset 0 reads it whole), like `Bun.file(p).slice(off).arrayBuffer()`.
 * On Windows the file stays shared for read, write and delete (as libuv opens it).
 *
 * Args:
 *   path: The file.
 *   offset: First byte to read; past EOF gives an empty string.
 *   max_bytes: Fails instead of reading more than this (AGENTS.md rule 3).
 *
 * Returns:
 *   The bytes, or an error.
 */
[[nodiscard]] Result<std::string> read_file(const std::string& path, uint64_t offset = 0, uint64_t max_bytes = uint64_t{4} << 30);

/**
 * Writes a whole file, replacing it, like `fs.writeFileSync`.
 *
 * Args:
 *   path: The file.
 *   data: The bytes.
 *   private_file: Creates the file with mode 0600 and also sets 0600 on an existing file (POSIX only; Node only
 *     applies `{mode: 0o600}` on creation, the TS callers chmod afterwards).
 *
 * Returns:
 *   Nothing, or an error.
 */
[[nodiscard]] Result<void> write_file(const std::string& path, std::string_view data, bool private_file = false);

/**
 * Appends to a file, creating it, like `fs.appendFileSync`.
 *
 * Args:
 *   path: The file.
 *   data: The bytes.
 *
 * Returns:
 *   Nothing, or an error.
 */
[[nodiscard]] Result<void> append_file(const std::string& path, std::string_view data);

/**
 * Creates a folder and its parents, like `fs.mkdirSync(p, {recursive: true})`. An existing folder is fine.
 *
 * Args:
 *   path: The folder.
 *
 * Returns:
 *   Nothing, or an error.
 */
[[nodiscard]] Result<void> mkdirs(const std::string& path);

/**
 * Removes a file or a folder tree, like `fs.rmSync(p, {recursive: true, force: true})`. A missing path is fine.
 *
 * Args:
 *   path: The file or folder.
 *
 * Returns:
 *   Nothing, or an error.
 */
[[nodiscard]] Result<void> remove_all(const std::string& path);

/**
 * Copies a file, replacing the target, like `fs.copyFileSync`.
 *
 * Args:
 *   from: Source file.
 *   to: Target file.
 *
 * Returns:
 *   Nothing, or an error.
 */
[[nodiscard]] Result<void> copy_file(const std::string& from, const std::string& to);

/**
 * Creates a new private folder in the OS temp folder, like `fs.mkdtempSync(join(os.tmpdir(), prefix))`.
 *
 * Args:
 *   prefix: Start of the folder name; six random characters follow.
 *
 * Returns:
 *   The folder's path, or an error.
 */
[[nodiscard]] Result<std::string> make_temp_dir(std::string_view prefix);

/**
 * Lists files that match a home-relative pattern, like `new Bun.Glob(pattern).scanSync({cwd: home, absolute: true,
 * dot: true, onlyFiles: true})`: `**` matches any number of folders (also none), `*` any run of characters in one
 * name (also a leading dot), other names match exactly. Like Bun (followSymlinks off), a symlink is followed only
 * where the pattern names it literally, and a literal last name is stat'ed (so it may be a symlink to a file).
 *
 * Args:
 *   home: The folder to scan (made absolute and normalized like path.resolve).
 *   pattern: The pattern. `?`, `[`, `{`, `!`, `(`, `\`, `.`/`..` names, absolute patterns and a trailing `/` are
 *     not supported and give an error.
 *
 * Returns:
 *   Matching regular files as absolute paths with '/' separators (Windows backslashes replaced, like util.ts),
 *   sorted bytewise without duplicates. A missing home gives an empty list. A folder that cannot be read fails the
 *   whole scan, as Bun's scanSync throws; so does a scan of more than 2,000,000 entries (AGENTS.md rule 2).
 */
[[nodiscard]] Result<std::vector<std::string>> glob(const std::string& home, std::string_view pattern);

/**
 * Returns the home folder, like `os.homedir()`: HOME (POSIX) or USERPROFILE (Windows) when set and not empty, else
 * the passwd entry (POSIX), else an empty string.
 *
 * Returns:
 *   The home folder as given (not normalized).
 */
[[nodiscard]] std::string home_dir();

/**
 * Returns the machine name, like `os.hostname()` (gethostname; the DNS host name on Windows).
 *
 * Returns:
 *   The host name, or an empty string if the OS call fails.
 */
[[nodiscard]] std::string hostname();

/**
 * Returns the OS name, like `os.platform()`.
 *
 * Returns:
 *   "linux", "darwin" or "win32".
 */
[[nodiscard]] std::string_view platform();

/**
 * Returns the running binary's absolute path, like `process.execPath`.
 *
 * Returns:
 *   The path, or an error.
 */
[[nodiscard]] Result<std::string> exe_path();

/**
 * Returns the OS temp folder, like `os.tmpdir()`: TMPDIR, TMP, TEMP or /tmp on POSIX; TEMP, TMP or
 * %SystemRoot%\temp on Windows; without a trailing separator.
 *
 * Returns:
 *   The folder.
 */
[[nodiscard]] std::string tmp_dir();

/**
 * Reads an environment variable as UTF-8 (on Windows from the UTF-16 environment).
 *
 * Args:
 *   name: The variable name.
 *
 * Returns:
 *   Its value (possibly empty), or nullopt when it is not set.
 */
[[nodiscard]] std::optional<std::string> env_var(std::string_view name);

/**
 * Formats an OS error like Node: "ENOENT: no such file or directory, open '/x'".
 *
 * Args:
 *   err: An errno value (Windows: a GetLastError() value is mapped to errno first by the callers in this module).
 *   syscall: The failed call, e.g. "open".
 *   path: The path or program it was called on.
 *
 * Returns:
 *   The message.
 */
[[nodiscard]] std::string os_error(int err, std::string_view syscall, std::string_view path);

#ifdef _WIN32  // UTF-16, path and Win32 error helpers, shared with proc.cpp and the tests
/**
 * Converts a UTF-8 path to UTF-16 for a Win32 file call. Win32 refuses paths of MAX_PATH (260) characters or more
 * (248 for a new folder) unless they have the `\\?\` form, which the exe needs no manifest or registry setting
 * for. So an absolute path of 248 or more characters gets that form (`\\?\UNC\` for a share), with '/' turned into
 * '\' and "." and ".." resolved, because Win32 does neither for it. Other paths are only converted.
 *
 * Args:
 *   path: A UTF-8 path.
 *
 * Returns:
 *   The UTF-16 path for the Win32 call.
 */
[[nodiscard]] std::wstring win_path(const std::string& path);

/**
 * Converts UTF-8 to UTF-16 for Windows API calls (invalid bytes become U+FFFD).
 *
 * Args:
 *   s: UTF-8 text.
 *
 * Returns:
 *   The UTF-16 text.
 */
[[nodiscard]] std::wstring widen(std::string_view s);

/**
 * Converts UTF-16 from Windows API calls to UTF-8 (lone surrogates become U+FFFD).
 *
 * Args:
 *   s: UTF-16 text.
 *
 * Returns:
 *   The UTF-8 text.
 */
[[nodiscard]] std::string narrow(std::wstring_view s);

/**
 * Maps a Windows error code (GetLastError) to the errno value libuv reports for it.
 *
 * Args:
 *   err: The Windows error code.
 *
 * Returns:
 *   An errno value (EIO for codes without a mapping).
 */
[[nodiscard]] int errno_from_win32(unsigned long err);
#endif

}  // namespace tdb::fsx
