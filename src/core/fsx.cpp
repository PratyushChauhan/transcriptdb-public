#include "core/fsx.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <initializer_list>
#include <memory>
#include <system_error>
#include <utility>

#include "core/crypto.hpp"
#include "core/paths.hpp"

#ifdef _WIN32  // Win32 file APIs on Windows, POSIX elsewhere
#define WIN32_LEAN_AND_MEAN  // keep windows.h small
#define NOMINMAX             // windows.h must not define min/max macros (they break std::min)
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <climits>
#endif
#ifdef __APPLE__  // _NSGetExecutablePath for exe_path()
#include <mach-o/dyld.h>
#endif

namespace tdb::fsx {
namespace {

/** errno values with the code and text libuv (and so Node and Bun) uses in error messages. */
struct ErrName {
  int err;
  std::string_view code;
  std::string_view text;
};
constexpr std::array<ErrName, 17> kErrNames = {{
    {ENOENT, "ENOENT", "no such file or directory"},
    {EACCES, "EACCES", "permission denied"},
    {EPERM, "EPERM", "operation not permitted"},
    {ENOTDIR, "ENOTDIR", "not a directory"},
    {EISDIR, "EISDIR", "illegal operation on a directory"},
    {EEXIST, "EEXIST", "file already exists"},
    {ENOTEMPTY, "ENOTEMPTY", "directory not empty"},
    {ENOSPC, "ENOSPC", "no space left on device"},
    {EMFILE, "EMFILE", "too many open files"},
    {ENAMETOOLONG, "ENAMETOOLONG", "name too long"},
    {ELOOP, "ELOOP", "too many symbolic links encountered"},
    {EBUSY, "EBUSY", "resource busy or locked"},
    {EROFS, "EROFS", "read-only file system"},
    {EIO, "EIO", "i/o error"},
    {EINVAL, "EINVAL", "invalid argument"},
    {EPIPE, "EPIPE", "broken pipe"},
    {EAGAIN, "EAGAIN", "resource temporarily unavailable"},
}};

/** Bun's Stats time in ms: (sec as f64) * 1000.0 + (nsec as f64) / 1e6, rounded twice. A fused multiply-add would
 *  differ, so CMakeLists.txt builds this file with -ffp-contract=off. */
double to_ms(int64_t sec, int64_t nsec) { return static_cast<double>(sec) * 1000.0 + static_cast<double>(nsec) / 1e6; }

/** A std::filesystem error as a Node-style message. */
Error fs_error(const std::error_code& ec, std::string_view syscall, std::string_view path) {
  return Error{os_error(ec.default_error_condition().value(), syscall, path)};
}

/** First set, non-empty variable of `names`. */
std::optional<std::string> first_env(std::initializer_list<std::string_view> names) {
  for (const std::string_view n : names) {
    if (auto v = env_var(n); v && !v->empty()) return v;
  }
  return std::nullopt;
}

#ifdef _WIN32  // handles and file I/O differ per OS
struct HandleCloser {
  void operator()(HANDLE h) const {
    if (h != INVALID_HANDLE_VALUE) static_cast<void>(CloseHandle(h));  // a close failure leaves nothing to undo
  }
};
using Handle = std::unique_ptr<void, HandleCloser>;

/** The last Windows error as a Node-style message, with the raw code for debugging. */
std::string win_error(std::string_view syscall, std::string_view path) {
  const DWORD e = GetLastError();
  return std::format("{} (win32 error {})", os_error(errno_from_win32(e), syscall, path), e);
}

std::filesystem::path fs_path(const std::string& p) { return {win_path(p)}; }

/** UTF-8 of a path, without the `\\?\` form that fs_path() gives a long path. */
std::string from_fs_path(const std::filesystem::path& p) {
  const std::string s = narrow(p.wstring());
  if (s.starts_with("\\\\?\\UNC\\")) return "\\" + s.substr(7);
  return s.starts_with("\\\\?\\") ? s.substr(4) : s;
}

/** Opens a file shared for read, write and delete, as libuv does. */
Handle open_file(const std::string& path, DWORD access, DWORD disposition) {
  return Handle(CreateFileW(win_path(path).c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            disposition, FILE_ATTRIBUTE_NORMAL, nullptr));
}

Result<void> write_impl(const std::string& path, std::string_view data, bool append, [[maybe_unused]] bool private_file) {
  // private_file: files under the user's profile are already private by ACL; Windows has no mode bits.
  const Handle h = open_file(path, append ? FILE_APPEND_DATA : GENERIC_WRITE, append ? OPEN_ALWAYS : CREATE_ALWAYS);
  if (h.get() == INVALID_HANDLE_VALUE) return fail(win_error("open", path));
  while (!data.empty()) {  // each pass writes at least one byte or fails
    DWORD n = 0;
    const auto chunk = static_cast<DWORD>(std::min<size_t>(data.size(), size_t{1} << 30));
    if (!WriteFile(h.get(), data.data(), chunk, &n, nullptr) || n == 0) return fail(win_error("write", path));
    data.remove_prefix(n);
  }
  return {};
}
#else
/** Closes a file descriptor when it goes out of scope. */
struct FdGuard {
  int fd;
  explicit FdGuard(int f) : fd(f) {}
  FdGuard(const FdGuard&) = delete;
  FdGuard& operator=(const FdGuard&) = delete;
  ~FdGuard() {
    if (fd >= 0) static_cast<void>(::close(fd));  // close errors after a finished read or write are not actionable here
  }
};

std::filesystem::path fs_path(const std::string& p) { return {p}; }
std::string from_fs_path(const std::filesystem::path& p) { return p.string(); }

Result<void> write_impl(const std::string& path, std::string_view data, bool append, bool private_file) {
  const int flags = O_WRONLY | O_CREAT | O_CLOEXEC | (append ? O_APPEND : O_TRUNC);
  const FdGuard f{::open(path.c_str(), flags, private_file ? 0600 : 0666)};
  if (f.fd < 0) return fail(os_error(errno, "open", path));
  if (private_file && ::fchmod(f.fd, 0600) != 0) return fail(os_error(errno, "chmod", path));
  while (!data.empty()) {  // each pass writes at least one byte or fails
    const ssize_t n = ::write(f.fd, data.data(), data.size());
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return fail(os_error(n < 0 ? errno : EIO, "write", path));
    data.remove_prefix(static_cast<size_t>(n));
  }
  return {};
}
#endif

// ---- glob: a port of Bun's GlobWalker (src/glob/GlobWalker.rs) for `*`, `**` and literal names ----

constexpr size_t kMaxGlobEntries = 2'000'000;

enum class Kind : uint8_t { file, dir, link, other };

/** One directory entry, with its type as readdir reports it (symlinks are not followed). */
struct Entry {
  std::string name;
  Kind kind;
};

std::string join(std::string_view dir, std::string_view name) {
  return std::format("{}{}{}", dir, dir.ends_with('/') ? "" : "/", name);
}

#ifdef _WIN32  // directory listing: FindFirstFileExW on Windows, readdir elsewhere
struct FindCloser {
  void operator()(HANDLE h) const {
    if (h != INVALID_HANDLE_VALUE) static_cast<void>(FindClose(h));  // nothing to undo on failure
  }
};

Result<std::vector<Entry>> list_dir(const std::string& dir) {
  WIN32_FIND_DATAW fd{};
  const std::unique_ptr<void, FindCloser> h(FindFirstFileExW(win_path(join(dir, "*")).c_str(), FindExInfoBasic, &fd,
                                                             FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH));
  if (h.get() == INVALID_HANDLE_VALUE) return fail(win_error("open", dir));
  std::vector<Entry> out;
  for (size_t i = 0; i <= kMaxGlobEntries; ++i) {
    const std::string name = narrow(fd.cFileName);
    const DWORD a = fd.dwFileAttributes;
    // Like Bun's Windows dir iterator: any reparse point (symlink, junction) is a link, even a directory one.
    const Kind k = (a & FILE_ATTRIBUTE_REPARSE_POINT) ? Kind::link : (a & FILE_ATTRIBUTE_DIRECTORY) ? Kind::dir : Kind::file;
    if (name != "." && name != "..") out.push_back({name, k});
    if (FindNextFileW(h.get(), &fd)) continue;
    if (GetLastError() != ERROR_NO_MORE_FILES) return fail(win_error("readdir", dir));
    return out;
  }
  return fail(std::format("glob: more than {} entries in '{}'", kMaxGlobEntries, dir));
}
#else
struct DirCloser {
  void operator()(DIR* d) const { static_cast<void>(::closedir(d)); }  // nothing to undo on failure
};

Kind kind_of(const std::string& path, unsigned char type) {
  switch (type) {
    case DT_REG: return Kind::file;
    case DT_DIR: return Kind::dir;
    case DT_LNK: return Kind::link;
    case DT_UNKNOWN: break;
    default: return Kind::other;
  }
  struct ::stat st{};  // some filesystems leave d_type unknown: ask lstat, like Bun
  if (::lstat(path.c_str(), &st) != 0) return Kind::other;
  return S_ISREG(st.st_mode) ? Kind::file : S_ISDIR(st.st_mode) ? Kind::dir : S_ISLNK(st.st_mode) ? Kind::link : Kind::other;
}

Result<std::vector<Entry>> list_dir(const std::string& dir) {
  const std::unique_ptr<DIR, DirCloser> d(::opendir(dir.c_str()));
  if (!d) return fail(os_error(errno, "open", dir));
  std::vector<Entry> out;
  for (size_t i = 0; i <= kMaxGlobEntries; ++i) {
    errno = 0;
    const dirent* e = ::readdir(d.get());
    if (e == nullptr && errno != 0) return fail(os_error(errno, "readdir", dir));
    if (e == nullptr) return out;
    const std::string_view name = e->d_name;
    if (name != "." && name != "..") out.push_back({std::string(name), kind_of(join(dir, name), e->d_type)});
  }
  return fail(std::format("glob: more than {} entries in '{}'", kMaxGlobEntries, dir));
}
#endif

enum class Seg : uint8_t { literal, star, globstar, wild };

/** One '/'-separated pattern component. */
struct Comp {
  std::string text;
  Seg type;
};

using Mask = uint64_t;  // set of active component indexes (Bun's ComponentSet)
constexpr Mask bit(size_t i) { return Mask{1} << i; }

/** `*` wildcard match within one name (iterative backtracking, O(|p| * |s|)). */
bool wild_match(std::string_view p, std::string_view s) {
  size_t pi = 0;
  size_t si = 0;
  size_t star = std::string_view::npos;  // last '*' seen in p
  size_t mark = 0;                       // where in s that '*' started matching
  while (si < s.size()) {  // each pass moves si forward, or mark (which bounds si) forward
    if (pi < p.size() && p[pi] == '*') {
      star = pi++;
      mark = si;
    } else if (pi < p.size() && p[pi] == s[si]) {
      ++pi;
      ++si;
    } else if (star != std::string_view::npos) {
      pi = star + 1;
      si = ++mark;
    } else {
      return false;
    }
  }
  while (pi < p.size() && p[pi] == '*') ++pi;
  return pi == p.size();
}

Result<std::vector<Comp>> parse_pattern(std::string_view pattern) {
  if (pattern.starts_with('/') || pattern.ends_with('/') || pattern.find_first_of("?[]{}!()\\") != std::string_view::npos)
    return fail(std::format("glob: unsupported pattern syntax in '{}'", pattern));
  std::vector<Comp> out;
  for (size_t start = 0; start < pattern.size();) {  // each pass moves start past one '/'
    const size_t end = std::min(pattern.find('/', start), pattern.size());
    const std::string_view s = pattern.substr(start, end - start);
    start = end + 1;
    if (s == "." || s == "..") return fail(std::format("glob: '.' and '..' are not supported in '{}'", pattern));
    if (s.empty()) continue;
    out.push_back({std::string(s), s == "**" ? Seg::globstar : s == "*" ? Seg::star : s.contains('*') ? Seg::wild : Seg::literal});
  }
  if (out.size() > 64) return fail(std::format("glob: more than 64 components in '{}'", pattern));
  return out;
}

/** A folder to list and the pattern components active in it. */
struct Item {
  std::string dir;
  Mask active;
  bool root;  // the scan's own folder: missing means "no matches"
  bool link;  // reached through a symlink: Bun skips it when it cannot be opened
  std::vector<std::pair<double, double>> links;  // (dev, ino) of the symlinks followed to get here
};

/** The scan state: Bun's eval_dir / eval_file / eval_literal_subset with dot: true and onlyFiles: true. */
struct Walk {
  const std::vector<Comp>& comps;
  std::vector<std::string> out;
  size_t seen = 0;

  [[nodiscard]] bool match(size_t i, std::string_view name) const {
    const Comp& c = comps[i];
    return c.type == Seg::literal ? c.text == name : c.type == Seg::wild ? wild_match(c.text, name) : true;
  }

  /** A run of `**` acts as its last one. */
  [[nodiscard]] size_t norm(size_t i) const {
    while (i + 1 < comps.size() && comps[i].type == Seg::globstar && comps[i + 1].type == Seg::globstar) ++i;
    return i;
  }

  /** Components active inside a matching subfolder `name`. */
  [[nodiscard]] Mask eval_dir(Mask active, std::string_view name) const {
    Mask child = 0;
    const size_t last = comps.size() - 1;
    for (size_t i = 0; i <= last; ++i) {
      if ((active & bit(i)) == 0) continue;
      if (comps[i].type != Seg::globstar) {
        if (i != last && match(i, name)) child |= bit(norm(i + 1));
      } else if (i == last || i + 1 == last || !match(i + 1, name)) {
        child |= bit(i);  // `**` keeps descending (a folder named like the last component is not a file)
      } else {
        child |= bit(norm(i + 2));  // `**/X/...` with X matched: go on after X, and keep the `**` alive
        if (comps[i + 2].type != Seg::globstar) child |= bit(i);
      }
    }
    return child;
  }

  /** Whether a file `name` matches: the last component, or `**` followed by the last one. */
  [[nodiscard]] bool eval_file(Mask active, std::string_view name) const {
    const size_t last = comps.size() - 1;
    for (size_t i = 0; i <= last; ++i) {
      if ((active & bit(i)) == 0) continue;
      if (i == last ? match(i, name)
                    : comps[i].type == Seg::globstar && i + 1 == last && comps[last].type != Seg::globstar && match(last, name))
        return true;
    }
    return false;
  }

  /** Active literal components naming `name`: only these follow a symlink (followSymlinks: false). */
  [[nodiscard]] Mask literal_subset(Mask active, std::string_view name) const {
    Mask sub = 0;
    for (size_t i = 0; i < comps.size(); ++i) {
      if ((active & bit(i)) != 0 && comps[i].type == Seg::literal && comps[i].text == name) sub |= bit(i);
    }
    return sub;
  }

  /** Follows a symlink that a literal component names: a folder is scanned, anything else is matched as a file. */
  void follow(const std::string& path, std::string_view name, Mask sub, const Item& parent, std::vector<Item>& stack) {
    if (sub == 0) return;
    const auto st = stat(path);
    if (!st) return;  // broken or unreadable link: Bun skips it when onlyFiles is set
    if (!st->is_dir) {
      if (eval_file(sub, name)) out.push_back(path);
      return;
    }
    const Mask c = eval_dir(sub, name);
    const std::pair id{st->dev, st->ino};
    if (c == 0 || std::ranges::contains(parent.links, id)) return;  // Bun: re-entering a followed link's target is a cycle
    Item child{.dir = path, .active = c, .root = false, .link = true, .links = parent.links};
    child.links.push_back(id);
    stack.push_back(std::move(child));
  }

  Result<void> visit(const Item& it, std::vector<Item>& stack) {
    const size_t last = comps.size() - 1;
    if (it.active == bit(last) && comps[last].type == Seg::literal) {  // Bun's literal tail: stat, do not list
      const std::string p = join(it.dir, comps[last].text);
      const auto st = stat(p);
      if (st && st->is_file) out.push_back(p);
      if (!st && !st.error().message.starts_with("ENOENT:")) return std::unexpected(st.error());
      return {};
    }
    const auto entries = list_dir(it.dir);
    if (!entries) {
      if (it.link || (it.root && entries.error().message.starts_with("ENOENT:"))) return {};
      return std::unexpected(entries.error());
    }
    for (const Entry& e : *entries) {
      if (++seen > kMaxGlobEntries) return fail(std::format("glob: scan passed {} entries", kMaxGlobEntries));
      const std::string p = join(it.dir, e.name);
      if (e.kind == Kind::file && eval_file(it.active, e.name)) out.push_back(p);
      if (const Mask c = e.kind == Kind::dir ? eval_dir(it.active, e.name) : 0; c != 0) stack.push_back({p, c, false, false, it.links});
      if (e.kind == Kind::link) follow(p, e.name, literal_subset(it.active, e.name), it, stack);
    }
    return {};
  }
};

/** The scan root like Bun's cwd handling: absolute, normalized, '/' separators. */
std::string resolve_home(const std::string& home) {
  std::error_code ec;
  const std::filesystem::path abs = std::filesystem::absolute(fs_path(home), ec);
  std::string p = normalize_path(ec ? home : from_fs_path(abs));
#ifdef _WIN32  // Bun's result paths use '\\' on Windows; util.ts turns them into '/'
  std::ranges::replace(p, '\\', '/');
#endif
  return p;
}

}  // namespace

std::string os_error(int err, std::string_view syscall, std::string_view path) {
  const auto* it = std::ranges::find(kErrNames, err, &ErrName::err);
  if (it == kErrNames.end()) return std::format("UNKNOWN: {}, {} '{}'", std::generic_category().message(err), syscall, path);
  return std::format("{}: {}, {} '{}'", it->code, it->text, syscall, path);
}

bool is_missing(const Error& e) { return e.message.starts_with("ENOENT:"); }

bool exists(const std::string& path) { return stat(path).has_value(); }

Result<void> write_file(const std::string& path, std::string_view data, bool private_file) {
  return write_impl(path, data, false, private_file);
}

Result<void> append_file(const std::string& path, std::string_view data) { return write_impl(path, data, true, false); }

Result<void> mkdirs(const std::string& path) {
  std::error_code ec;
  std::filesystem::create_directories(fs_path(path), ec);
  if (ec) return std::unexpected(fs_error(ec, "mkdir", path));
  return {};
}

Result<void> remove_all(const std::string& path) {
  std::error_code ec;
  std::filesystem::remove_all(fs_path(path), ec);
  if (ec) return std::unexpected(fs_error(ec, "rm", path));
  return {};
}

Result<void> copy_file(const std::string& from, const std::string& to) {
  std::error_code ec;
  std::filesystem::copy_file(fs_path(from), fs_path(to), std::filesystem::copy_options::overwrite_existing, ec);
  if (ec) return std::unexpected(fs_error(ec, "copyfile", std::format("{}' -> '{}", from, to)));
  return {};
}

Result<std::string> make_temp_dir(std::string_view prefix) {
  constexpr std::string_view kChars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
  const std::string base = join(tmp_dir(), prefix);
  for (int tries = 0; tries < 100; ++tries) {  // a clash needs the same 6 random characters; 100 tries is plenty
    auto rnd = crypto::random_bytes(6);
    if (!rnd) return std::unexpected(rnd.error());
    std::string p = base;
    for (const char c : *rnd) p += kChars[static_cast<uint8_t>(c) % kChars.size()];
#ifdef _WIN32  // Windows has no mode bits; the user's temp folder is private by ACL
    const bool ok = CreateDirectoryW(win_path(p).c_str(), nullptr) != 0;
    const int err = ok ? 0 : errno_from_win32(GetLastError());
#else
    const bool ok = ::mkdir(p.c_str(), 0700) == 0;
    const int err = errno;
#endif
    if (ok) return p;
    if (err != EEXIST) return fail(os_error(err, "mkdtemp", p));
  }
  return fail(std::format("mkdtemp: no free name for '{}XXXXXX' after 100 tries", base));
}

Result<std::vector<std::string>> glob(const std::string& home, std::string_view pattern) {
  auto comps = parse_pattern(pattern);
  if (!comps) return std::unexpected(comps.error());
  if (comps->empty()) return std::vector<std::string>{};
  Walk w{.comps = *comps, .out = {}, .seen = 0};
  std::vector<Item> stack{{resolve_home(home), bit(w.norm(0)), true, false, {}}};
  while (!stack.empty()) {  // bounded: every pushed folder is a counted entry (kMaxGlobEntries)
    const Item it = std::move(stack.back());
    stack.pop_back();
    if (auto r = w.visit(it, stack); !r) return std::unexpected(r.error());
  }
  std::ranges::sort(w.out);
  const auto dup = std::ranges::unique(w.out);
  w.out.erase(dup.begin(), dup.end());
  return std::move(w.out);
}

std::string_view platform() {
#if defined(_WIN32)  // os.platform() names
  return "win32";
#elif defined(__APPLE__)
  return "darwin";
#else
  return "linux";
#endif
}

std::string tmp_dir() {
#ifdef _WIN32  // Node's os.tmpdir() reads different variables per OS
  std::string p = first_env({"TEMP", "TMP"}).value_or(first_env({"SystemRoot", "windir"}).value_or("") + "\\temp");
  if (p.size() > 1 && p.ends_with('\\') && !p.ends_with(":\\")) p.pop_back();
#else
  std::string p = first_env({"TMPDIR", "TMP", "TEMP"}).value_or("/tmp");
  if (p.size() > 1 && p.ends_with('/')) p.pop_back();
#endif
  return p;
}

#ifdef _WIN32  // the public functions below have one Windows and one POSIX version

std::wstring widen(std::string_view s) {
  if (s.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0) return {};
  std::wstring out(static_cast<size_t>(n), L'\0');
  if (MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n) != n) return {};
  return out;
}

std::wstring win_path(const std::string& path) {
  constexpr size_t kLong = 248;  // MAX_PATH (260) less the 12 that CreateDirectoryW keeps for an 8.3 name
  std::wstring w = widen(path);
  const auto sep = [&w](size_t i) { return i < w.size() && (w[i] == L'\\' || w[i] == L'/'); };
  const bool drive = w.size() > 2 && w[1] == L':' && sep(2);
  const bool unc = sep(0) && sep(1) && w.size() > 2 && !sep(2) && w[2] != L'?' && w[2] != L'.';  // not \\?\ or \\.\ already
  if (w.size() < kLong || (!drive && !unc)) return w;
  const std::wstring n = std::filesystem::path(w).lexically_normal().make_preferred().native();
  return unc ? L"\\\\?\\UNC" + n.substr(1) : L"\\\\?\\" + n;
}

std::string narrow(std::wstring_view s) {
  if (s.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
  if (n <= 0) return {};
  std::string out(static_cast<size_t>(n), '\0');
  if (WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr) != n) return {};
  return out;
}

int errno_from_win32(unsigned long err) {
  switch (err) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: case ERROR_INVALID_NAME: case ERROR_INVALID_DRIVE:
    case ERROR_BAD_NETPATH: case ERROR_BAD_PATHNAME: case ERROR_ENVVAR_NOT_FOUND: case ERROR_MOD_NOT_FOUND:
      return ENOENT;
    case ERROR_DIRECTORY: return ENOTDIR;
    case ERROR_ACCESS_DENIED: return EPERM;
    case ERROR_NOACCESS: return EACCES;
    case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION: return EBUSY;
    case ERROR_FILE_EXISTS: case ERROR_ALREADY_EXISTS: return EEXIST;
    case ERROR_DIR_NOT_EMPTY: return ENOTEMPTY;
    case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: return ENOSPC;
    case ERROR_TOO_MANY_OPEN_FILES: return EMFILE;
    case ERROR_FILENAME_EXCED_RANGE: case ERROR_BUFFER_OVERFLOW: return ENAMETOOLONG;
    case ERROR_CANT_RESOLVE_FILENAME: return ELOOP;
    case ERROR_WRITE_PROTECT: return EROFS;
    case ERROR_INVALID_PARAMETER: return EINVAL;
    case ERROR_BROKEN_PIPE: case ERROR_NO_DATA: return EPIPE;
    default: return EIO;
  }
}

std::optional<std::string> env_var(std::string_view name) {
  const std::wstring w = widen(name);
  SetLastError(ERROR_SUCCESS);  // an empty value also returns 0, without setting an error
  const DWORD n = GetEnvironmentVariableW(w.c_str(), nullptr, 0);
  if (n == 0) return GetLastError() == ERROR_ENVVAR_NOT_FOUND ? std::nullopt : std::optional<std::string>("");
  std::wstring v(n, L'\0');
  const DWORD got = GetEnvironmentVariableW(w.c_str(), v.data(), n);
  if (got >= n) return std::nullopt;  // changed between the two calls
  v.resize(got);
  return narrow(v);
}

Result<Stat> stat(const std::string& path) {
  const Handle h(CreateFileW(win_path(path).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
  BY_HANDLE_FILE_INFORMATION info{};
  if (h.get() == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(h.get(), &info)) return fail(win_error("stat", path));
  // libuv (fs__filetime_to_timespec): 100 ns ticks since 1601 -> tv_sec / tv_nsec since 1970, floored. Bun's
  // Stats (timespec_parts) then wraps both through i32 -> u32 like Node on win32, and computes
  // mtimeMs = sec * 1000.0 + nsec / 1e6 (to_ms).
  const uint64_t ticks = uint64_t{info.ftLastWriteTime.dwHighDateTime} << 32 | info.ftLastWriteTime.dwLowDateTime;
  const int64_t t = static_cast<int64_t>(ticks) - 116444736000000000;
  int64_t sec = t / 10000000;
  int64_t nsec = t % 10000000 * 100;
  if (nsec < 0) {  // before 1970: floor, so nsec stays positive
    sec -= 1;
    nsec += 1000000000;
  }
  const bool dir = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  // libuv: ino is the 64-bit file index, dev the volume serial number, and a folder's size is 0.
  return Stat{.mtime_ms = to_ms(static_cast<uint32_t>(static_cast<int32_t>(sec)), static_cast<uint32_t>(static_cast<int32_t>(nsec))),
              .dev = static_cast<double>(info.dwVolumeSerialNumber),
              .ino = static_cast<double>(uint64_t{info.nFileIndexHigh} << 32 | info.nFileIndexLow),
              .size = dir ? 0.0 : static_cast<double>(uint64_t{info.nFileSizeHigh} << 32 | info.nFileSizeLow),
              .is_file = !dir,
              .is_dir = dir};
}

Result<std::string> read_file(const std::string& path, uint64_t offset, uint64_t max_bytes) {
  const Handle h = open_file(path, GENERIC_READ, OPEN_EXISTING);
  LARGE_INTEGER pos{};
  pos.QuadPart = static_cast<LONGLONG>(offset);
  if (h.get() == INVALID_HANDLE_VALUE || !SetFilePointerEx(h.get(), pos, nullptr, FILE_BEGIN)) return fail(win_error("open", path));
  std::string out;
  std::array<char, 1 << 16> buf{};
  for (;;) {  // each pass reads at least one byte (bounded by max_bytes) or ends
    DWORD n = 0;
    if (!ReadFile(h.get(), buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr)) return fail(win_error("read", path));
    if (n == 0) return out;
    if (out.size() + n > max_bytes) return fail(std::format("read '{}': more than {} bytes", path, max_bytes));
    out.append(buf.data(), n);
  }
}

std::string home_dir() { return first_env({"USERPROFILE"}).value_or(""); }

std::string hostname() {
  std::array<wchar_t, 256> buf{};
  auto n = static_cast<DWORD>(buf.size());
  if (!GetComputerNameExW(ComputerNameDnsHostname, buf.data(), &n)) return {};
  return narrow(std::wstring_view(buf.data(), n));
}

Result<std::string> exe_path() {
  std::wstring buf(32768, L'\0');
  const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
  if (n == 0 || n >= buf.size()) return fail(win_error("GetModuleFileNameW", ""));
  buf.resize(n);
  return narrow(buf);
}

#else  // POSIX

std::optional<std::string> env_var(std::string_view name) {
  const char* v = std::getenv(std::string(name).c_str());
  return v ? std::optional<std::string>(v) : std::nullopt;
}

Result<Stat> stat(const std::string& path) {
  struct ::stat st{};
  if (::stat(path.c_str(), &st) != 0) return fail(os_error(errno, "stat", path));
#ifdef __APPLE__  // the mtime field has another name on macOS
  const auto& m = st.st_mtimespec;
#else
  const auto& m = st.st_mtim;
#endif
  return Stat{.mtime_ms = to_ms(m.tv_sec, m.tv_nsec),
              .dev = static_cast<double>(st.st_dev),
              .ino = static_cast<double>(st.st_ino),
              .size = static_cast<double>(st.st_size),
              .is_file = S_ISREG(st.st_mode),
              .is_dir = S_ISDIR(st.st_mode)};
}

Result<std::string> read_file(const std::string& path, uint64_t offset, uint64_t max_bytes) {
  const FdGuard f{::open(path.c_str(), O_RDONLY | O_CLOEXEC)};
  if (f.fd < 0) return fail(os_error(errno, "open", path));
  struct ::stat st{};
  if (::fstat(f.fd, &st) != 0) return fail(os_error(errno, "fstat", path));
  if (S_ISDIR(st.st_mode)) return fail(os_error(EISDIR, "read", path));
  std::string out;
  const auto size = static_cast<uint64_t>(st.st_size);
  if (size > offset) out.reserve(static_cast<size_t>(std::min(size - offset, max_bytes)));
  std::array<char, 1 << 16> buf{};
  for (uint64_t pos = offset;;) {  // each pass reads at least one byte (bounded by max_bytes) or ends
    const ssize_t n = ::pread(f.fd, buf.data(), buf.size(), static_cast<off_t>(pos));
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) return fail(os_error(errno, "read", path));
    if (n == 0) return out;
    if (out.size() + static_cast<size_t>(n) > max_bytes) return fail(std::format("read '{}': more than {} bytes", path, max_bytes));
    out.append(buf.data(), static_cast<size_t>(n));
    pos += static_cast<uint64_t>(n);
  }
}

std::string home_dir() {
  if (auto h = first_env({"HOME"})) return *h;
  std::array<char, 16384> buf{};
  passwd pw{};
  passwd* res = nullptr;
  if (::getpwuid_r(::getuid(), &pw, buf.data(), buf.size(), &res) != 0 || res == nullptr || res->pw_dir == nullptr) return {};
  return res->pw_dir;
}

std::string hostname() {
  std::array<char, 256> buf{};
  if (::gethostname(buf.data(), buf.size() - 1) != 0) return {};
  return buf.data();
}

Result<std::string> exe_path() {
#ifdef __APPLE__  // macOS has no /proc
  std::array<char, PATH_MAX> raw{};
  auto size = static_cast<uint32_t>(raw.size());
  if (_NSGetExecutablePath(raw.data(), &size) != 0) return fail("exe_path: _NSGetExecutablePath buffer too small");
  std::array<char, PATH_MAX> real{};
  if (::realpath(raw.data(), real.data()) == nullptr) return fail(os_error(errno, "realpath", raw.data()));
  return std::string(real.data());
#else
  std::array<char, PATH_MAX> buf{};
  const ssize_t n = ::readlink("/proc/self/exe", buf.data(), buf.size());
  if (n <= 0 || static_cast<size_t>(n) >= buf.size()) return fail(os_error(n < 0 ? errno : ENAMETOOLONG, "readlink", "/proc/self/exe"));
  return std::string(buf.data(), static_cast<size_t>(n));
#endif
}

#endif

}  // namespace tdb::fsx
