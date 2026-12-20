// Tests for the platform layer: crypto, fsx, proc, http and paths. Golden values come from Bun 1.4.4 running the TS
// code (docs/cpp-port.md): node:crypto digests, fs.statSync(p).mtimeMs, Bun.Glob scanSync lists, path.join results.
#include <doctest/doctest.h>
#include <httplib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/crypto.hpp"
#include "core/fsx.hpp"
#include "core/http.hpp"
#include "core/paths.hpp"
#include "core/proc.hpp"

#ifdef _WIN32  // file times, binary stdio and the CRT's argv are Windows APIs (httplib.h already included windows.h)
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fsx = tdb::fsx;
namespace proc = tdb::proc;
namespace http = tdb::http;
namespace crypto = tdb::crypto;
using namespace std::chrono_literals;

namespace {

std::string hex(std::string_view bytes) {
  std::string out;
  for (const char c : bytes) out += std::format("{:02x}", static_cast<unsigned char>(c));
  return out;
}

/** Sets an environment variable for this process; nullopt removes it. */
void set_env(const std::string& name, const std::optional<std::string>& value) {
#ifdef _WIN32  // _wputenv_s updates the CRT and the Win32 environment (from UTF-8); an empty value removes the variable
  REQUIRE(_wputenv_s(fsx::widen(name).c_str(), fsx::widen(value.value_or("")).c_str()) == 0);
#else
  REQUIRE((value ? ::setenv(name.c_str(), value->c_str(), 1) : ::unsetenv(name.c_str())) == 0);
#endif
}

/** Changes an environment variable and restores it at scope exit. */
class EnvGuard {
 public:
  EnvGuard(std::string name, const std::optional<std::string>& value) : name_(std::move(name)), old_(fsx::env_var(name_)) {
    set_env(name_, value);
  }
  EnvGuard(const EnvGuard&) = delete;
  EnvGuard& operator=(const EnvGuard&) = delete;
  ~EnvGuard() { set_env(name_, old_); }

 private:
  std::string name_;
  std::optional<std::string> old_;
};

/** A fresh folder in the OS temp folder, removed at scope exit. */
struct TempDir {
  std::string path = fsx::make_temp_dir("tdb-test-").value_or("");
  TempDir() { REQUIRE(!path.empty()); }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  ~TempDir() {
    if (const auto r = fsx::remove_all(path); !r) MESSAGE("leaving a temp folder behind: ", r.error().message);
  }
  [[nodiscard]] std::string operator/(std::string_view rel) const { return path + "/" + std::string(rel); }
};

/** Bytes 0..255 repeated: every byte value, including NUL, CR, LF and 0x1a (Ctrl-Z, EOF for Windows text mode). */
std::string all_bytes(size_t n) {
  std::string s(n, '\0');
  for (size_t i = 0; i < n; ++i) s[i] = static_cast<char>(i * 7 % 256);
  return s;
}

}  // namespace

// ---- crypto ----

TEST_CASE("sha256 matches NIST FIPS 180-4 vectors and node:crypto at block boundaries") {
  CHECK(hex(crypto::sha256("")) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(hex(crypto::sha256("abc")) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK(hex(crypto::sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")) ==
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  CHECK(hex(crypto::sha256("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu")) ==
        "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
  CHECK(hex(crypto::sha256(std::string(1000000, 'a'))) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
  // Lengths around the 56-byte padding limit and the 64-byte block (Bun: createHash('sha256').update(Buffer.alloc(n, 0x78))).
  const std::array<std::pair<size_t, std::string_view>, 8> lens = {{
      {55, "d5e285683cd4efc02d021a5c62014694958901005d6f71e89e0989fac77e4072"},
      {56, "04c26261370ee7541549d16dee320c723e3fd14671e66a099afe0a377c16888e"},
      {63, "75220b47218278e656f2013bb8f0c455a25eaf01e86c64924e9d48d89776d6f2"},
      {64, "7ce100971f64e7001e8fe5a51973ecdfe1ced42befe7ee8d5fd6219506b5393c"},
      {65, "9537c5fdf120482f7d58d25e9ed583f52c02b4e304ea814db1633ad565aed7e9"},
      {119, "000b48d4edf0fa7bee3c6236ecd2785baa5db4eeb8bb54341b029e0d9fa5fb0c"},
      {120, "13f05a0b594787f5ecd315edc96141bd3243203d1b7d4f0836f37308b276ba98"},
      {128, "24da1b81d0b16df6428eee73c69fcb2a93c76bc6df706f0c6670fe6bfe800464"},
  }};
  for (const auto& [n, want] : lens) CHECK(hex(crypto::sha256(std::string(n, 'x'))) == want);
}

TEST_CASE("hmac_sha256 matches RFC 4231 test cases 1-7") {
  CHECK(hex(crypto::hmac_sha256(std::string(20, '\x0b'), "Hi There")) == "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
  CHECK(hex(crypto::hmac_sha256("Jefe", "what do ya want for nothing?")) ==
        "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
  CHECK(hex(crypto::hmac_sha256(std::string(20, '\xaa'), std::string(50, '\xdd'))) ==
        "773ea91e36800e46854db8ebd09181a72959098b3ef8c122d9635514ced565fe");
  std::string key4;
  for (char c = 1; c <= 25; ++c) key4 += c;
  CHECK(hex(crypto::hmac_sha256(key4, std::string(50, '\xcd'))) == "82558a389a443c0ea4cc819899f2083a85f0faa3e578f8077a2e3ff46729665b");
  CHECK(hex(crypto::hmac_sha256(std::string(20, '\x0c'), "Test With Truncation")).starts_with("a3b6167473100ee06e0c796c2955552b"));
  CHECK(hex(crypto::hmac_sha256(std::string(131, '\xaa'), "Test Using Larger Than Block-Size Key - Hash Key First")) ==
        "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
  CHECK(hex(crypto::hmac_sha256(std::string(131, '\xaa'),
                                "This is a test using a larger than block-size key and a larger than block-size data. The key needs to "
                                "be hashed before being used by the HMAC algorithm.")) ==
        "9b09ffa71b942fcb27635fbcd5b0e944bfdc63644f0713938a7f51535c3a35e2");
  // Keys of exactly one block, one byte more, and empty (Bun: createHmac('sha256', key).update(msg)).
  CHECK(hex(crypto::hmac_sha256(std::string(64, '\x01'), "x")) == "c668fc54e1a2a267c502413f4580c5bb5d9229fef5fb9b4ff5f4ce5e76299783");
  CHECK(hex(crypto::hmac_sha256(std::string(65, '\x01'), "x")) == "fa34864aa49f680b10d9dd4d77db4bf268cdc0fe6e204c10fb63c62738e69497");
  CHECK(hex(crypto::hmac_sha256("", "")) == "b613679a0814d9ec772f95d778c35fc5ff1697c493715653c6c712144292c5ad");
}

TEST_CASE("random_bytes reads the OS source and caps the size") {
  const auto a = crypto::random_bytes(32);
  const auto b = crypto::random_bytes(32);
  REQUIRE(a.has_value());
  REQUIRE(b.has_value());
  CHECK(a->size() == 32);
  CHECK(*a != *b);
  CHECK(crypto::random_bytes(0).value_or("x").empty());
  CHECK(crypto::random_bytes(65536).value_or("").size() == 65536);
  const auto big = crypto::random_bytes(65537);
  REQUIRE_FALSE(big.has_value());
  CHECK(big.error().message == "random_bytes: 65537 bytes requested, at most 65536");
}

// ---- fsx: files ----

TEST_CASE("write, append and read files, also from an offset") {
  const TempDir t;
  const std::string p = t / "f.bin";
  const std::string data = all_bytes(300000);
  REQUIRE(fsx::write_file(p, data).has_value());
  CHECK(fsx::read_file(p).value_or("") == data);
  CHECK(fsx::read_file(p, 299990).value_or("") == data.substr(299990));
  CHECK(fsx::read_file(p, 300000).value_or("x").empty());  // at EOF
  CHECK(fsx::read_file(p, 999999).value_or("x").empty());  // past EOF, like Bun.file(p).slice(off)
  REQUIRE(fsx::append_file(p, "tail").has_value());
  CHECK(fsx::read_file(p, 300000).value_or("") == "tail");
  REQUIRE(fsx::write_file(p, "short").has_value());  // replaces (truncates)
  CHECK(fsx::read_file(p).value_or("") == "short");
  const auto capped = fsx::read_file(p, 0, 4);
  REQUIRE_FALSE(capped.has_value());
  CHECK(capped.error().message == std::format("read '{}': more than 4 bytes", p));
  REQUIRE(fsx::append_file(t / "new.log", "a\n").has_value());  // append creates the file
  CHECK(fsx::read_file(t / "new.log").value_or("") == "a\n");
  const auto missing = fsx::read_file(t / "nope");
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().message.starts_with(std::format("ENOENT: no such file or directory, open '{}'", t / "nope")));  // Windows adds the code
  CHECK(fsx::is_missing(missing.error()));
  CHECK_FALSE(fsx::write_file(t / "no/such/dir/f", "x").has_value());
}

TEST_CASE("private files get mode 0600, also when they already exist") {
#ifdef _WIN32  // Windows has no mode bits
  MESSAGE("skipped on Windows: no mode bits");
#else
  const TempDir t;
  const std::string p = t / "secret";
  REQUIRE(fsx::write_file(p, "a").has_value());
  struct ::stat st{};
  REQUIRE(::stat(p.c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) != 0600);  // a normal file follows the umask (0644 or 0664)
  REQUIRE(fsx::write_file(p, "b", true).has_value());
  REQUIRE(::stat(p.c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) == 0600);
  REQUIRE(fsx::write_file(t / "new", "c", true).has_value());
  REQUIRE(::stat((t / "new").c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) == 0600);
  const auto dir = fsx::make_temp_dir("tdb-mode-");
  REQUIRE(dir.has_value());
  REQUIRE(::stat(dir->c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) == 0700);
  CHECK(fsx::remove_all(*dir).has_value());
#endif
}

TEST_CASE("mkdirs, exists, copy_file, remove_all and make_temp_dir") {
  const TempDir t;
  REQUIRE(fsx::mkdirs(t / "a/b/c").has_value());
  CHECK(fsx::mkdirs(t / "a/b/c").has_value());  // already there: fine
  CHECK(fsx::exists(t / "a/b/c"));
  CHECK_FALSE(fsx::exists(t / "a/x"));
  REQUIRE(fsx::write_file(t / "a/b/c/f", "one").has_value());
  CHECK_FALSE(fsx::mkdirs(t / "a/b/c/f").has_value());  // a file is in the way
  REQUIRE(fsx::write_file(t / "g", "two").has_value());
  REQUIRE(fsx::copy_file(t / "a/b/c/f", t / "g").has_value());  // replaces the target
  CHECK(fsx::read_file(t / "g").value_or("") == "one");
  CHECK_FALSE(fsx::copy_file(t / "missing", t / "h").has_value());
  REQUIRE(fsx::remove_all(t / "a").has_value());
  CHECK_FALSE(fsx::exists(t / "a"));
  CHECK(fsx::remove_all(t / "a").has_value());  // missing: fine
  CHECK(fsx::remove_all(t / "g").has_value());  // a plain file
  CHECK_FALSE(fsx::exists(t / "g"));
  const auto d1 = fsx::make_temp_dir("tdb-x-");
  const auto d2 = fsx::make_temp_dir("tdb-x-");
  REQUIRE(d1.has_value());
  REQUIRE(d2.has_value());
  CHECK(*d1 != *d2);
  CHECK(d1->starts_with(fsx::tmp_dir()));
  CHECK(d1->size() == fsx::tmp_dir().size() + 1 + 6 + 6);  // "<tmp>/tdb-x-XXXXXX"
  CHECK(fsx::stat(*d1).value_or(fsx::Stat{}).is_dir);
  CHECK(fsx::remove_all(*d1).has_value());
  CHECK(fsx::remove_all(*d2).has_value());
}

TEST_CASE("paths of more than 300 characters: mkdirs, write, glob, stat, read, copy, temp dirs and remove") {
  // Windows refuses such paths unless they get the \\?\ form (wine does not, so there this checks that form works).
  const TempDir t;
  const std::string a(100, 'a');
  const std::string c(100, 'c');
  const std::string deep = t / (a + "/" + std::string(100, 'b') + "/" + c);
  const std::string file = deep + "/s.jsonl";
  REQUIRE(file.size() > 300);
  REQUIRE(fsx::mkdirs(deep).has_value());
  REQUIRE(fsx::write_file(file, "{}\n").has_value());
  REQUIRE(fsx::append_file(file, "[]\n").has_value());
  const auto found = fsx::glob(t.path, "**/*.jsonl");
  REQUIRE(found.has_value());
  REQUIRE(found->size() == 1);
  CHECK(found->front().ends_with(c + "/s.jsonl"));
  const auto st = fsx::stat(found->front());
  REQUIRE(st.has_value());
  CHECK(st->is_file);
  CHECK(st->size == 6);
  CHECK(fsx::read_file(found->front()).value_or("") == "{}\n[]\n");
  CHECK(fsx::read_file(found->front(), 3).value_or("") == "[]\n");
  CHECK(fsx::read_file(deep + "/./../" + c + "/s.jsonl").value_or("") == "{}\n[]\n");  // "." and ".." still resolve
  REQUIRE(fsx::copy_file(file, deep + "/copy.jsonl").has_value());
  CHECK(fsx::read_file(deep + "/copy.jsonl").value_or("") == "{}\n[]\n");
  {
#ifdef _WIN32  // os.tmpdir() reads TEMP on Windows and TMPDIR elsewhere
    const EnvGuard tmp("TEMP", deep);
#else
    const EnvGuard tmp("TMPDIR", deep);
#endif
    const auto d = fsx::make_temp_dir("tdb-long-");
    REQUIRE(d.has_value());
    CHECK(fsx::stat(*d).value_or(fsx::Stat{}).is_dir);
  }
  REQUIRE(fsx::remove_all(t / a).has_value());
  CHECK_FALSE(fsx::exists(deep));
}

#ifdef _WIN32  // the \\?\ form exists only on Windows
TEST_CASE("win_path gives absolute paths of 248 or more characters the \\\\?\\ form") {
  const std::string x(100, 'x');
  const std::string want = "\\\\?\\C:\\" + x + "\\" + x + "\\" + x + "\\f";
  CHECK(fsx::win_path("C:/" + x + "/./" + x + "/../" + x + "/" + x + "/f") == fsx::widen(want));
  CHECK(fsx::win_path("C:\\" + x + "\\" + x + "\\" + x + "\\f") == fsx::widen(want));
  CHECK(fsx::win_path("//srv/share/" + x + "/" + x + "/" + x) == fsx::widen("\\\\?\\UNC\\srv\\share\\" + x + "\\" + x + "\\" + x));
  CHECK(fsx::win_path("C:/short/./x") == L"C:/short/./x");  // short paths stay as they are
  CHECK(fsx::win_path(x + "/" + x + "/" + x) == fsx::widen(x + "/" + x + "/" + x));  // relative: unchanged
  CHECK(fsx::win_path(want) == fsx::widen(want));  // already in the \\?\ form
}
#endif

// ---- fsx: stat ----

namespace {

/** Sets a file's mtime to sec.nsec. */
void set_mtime(const std::string& path, int64_t sec, int64_t nsec) {
#ifdef _WIN32  // FILETIME: 100 ns ticks since 1601
  const HANDLE h = CreateFileW(fsx::widen(path).c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  REQUIRE(h != INVALID_HANDLE_VALUE);
  const auto ticks = static_cast<uint64_t>(sec * 10000000 + nsec / 100 + 116444736000000000);
  const FILETIME ft{static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
  const bool ok = SetFileTime(h, nullptr, nullptr, &ft) != 0;
  static_cast<void>(CloseHandle(h));  // a test handle; nothing to undo
  REQUIRE(ok);
#else
  const std::array<timespec, 2> ts = {{{sec, nsec}, {sec, nsec}}};
  REQUIRE(::utimensat(AT_FDCWD, path.c_str(), ts.data(), 0) == 0);
#endif
}

}  // namespace

TEST_CASE("stat gives mtimeMs exactly like Bun's statSync") {
  // {sec, nsec, Bun's fs.statSync(p).mtimeMs}. The first four are values where one rounding ((sec*1e9+nsec)/1e6)
  // would give another double than Bun's sec*1000 + nsec/1e6. nsec are multiples of 100 so Windows can store them.
  struct Case {
    int64_t sec;
    int64_t nsec;
    double ms;
  };
  constexpr std::array<Case, 7> cases = {{
      {1700000000, 428565600, 1700000000428.5657},
      {1765432109, 712006500, 1765432109712.0066},
      {1234567890, 730844600, 1234567890730.8445},
      {2000000000, 799248200, 2000000000799.2483},
      {1700000000, 999999900, 1700000001000},
      {1600000000, 0, 1600000000000},
      {1700000000, 123456700, 1700000000123.4568},
  }};
  const TempDir t;
  const std::string p = t / "m";
  REQUIRE(fsx::write_file(p, "12345").has_value());
  for (const Case& c : cases) {
    set_mtime(p, c.sec, c.nsec);
    const auto st = fsx::stat(p);
    REQUIRE(st.has_value());
    CHECK(st->mtime_ms == c.ms);
  }
}

TEST_CASE("stat reports type, size and inode; errors read like Node's") {
  const TempDir t;
  REQUIRE(fsx::write_file(t / "f", "12345").has_value());
  const auto f = fsx::stat(t / "f");
  REQUIRE(f.has_value());
  CHECK(f->is_file);
  CHECK_FALSE(f->is_dir);
  CHECK(f->size == 5);
  CHECK(f->ino != 0);
  const auto d = fsx::stat(t.path);
  REQUIRE(d.has_value());
  CHECK(d->is_dir);
  CHECK_FALSE(d->is_file);
  const auto again = fsx::stat(t / "f");
  CHECK(again.value_or(fsx::Stat{}).ino == f->ino);
  const auto missing = fsx::stat(t / "nope");
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().message.starts_with(std::format("ENOENT: no such file or directory, stat '{}'", t / "nope")));  // Windows adds the code
  CHECK(fsx::is_missing(missing.error()));
#ifndef _WIN32  // ENOTDIR and symlinks are POSIX cases
  const auto notdir = fsx::stat(t / "f/x");
  REQUIRE_FALSE(notdir.has_value());
  CHECK(notdir.error().message == std::format("ENOTDIR: not a directory, stat '{}'", t / "f/x"));
  CHECK_FALSE(fsx::is_missing(notdir.error()));  // Bun's statSync(p, {throwIfNoEntry: false}) throws for ENOTDIR
  std::error_code ec;
  std::filesystem::create_symlink("f", t / "link", ec);
  REQUIRE_FALSE(ec);
  CHECK(fsx::stat(t / "link").value_or(fsx::Stat{}).ino == f->ino);  // follows the link
#endif
  CHECK(fsx::os_error(EACCES, "open", "/x") == "EACCES: permission denied, open '/x'");
}

// ---- fsx: glob ----

namespace {

/** The tree that work-platform/goldtree.py builds; with links, also the POSIX symlinks and a fifo. */
void make_glob_tree(const std::string& home, bool links) {
  for (const char* d : {".claude/projects/p1/s1/tool-results/subdir", ".claude/projects/.hid/deep/a/b/c",
                        "Library/Application Support/Cursor/User/globalStorage", ".gemini/history/x/y", "uni/\xc3\xbc\xe6\x97\xa5\xe6\x9c\xac",
                        "real/dir", ".claude/projects/dir.jsonl"})
    REQUIRE(fsx::mkdirs(home + "/" + d).has_value());
  for (const char* f : {".claude/projects/p1/s1.jsonl", ".claude/projects/.hid/deep/a/b/c/z.jsonl", ".claude/projects/p1/s1/tool-results/r1",
                        ".claude/projects/p1/s1/tool-results/.hidden", ".claude/projects/p1/s1/tool-results/subdir/k",
                        "Library/Application Support/Cursor/User/globalStorage/state.vscdb", ".gemini/history/x/y/f", ".gemini/history/top",
                        "uni/\xc3\xbc\xe6\x97\xa5\xe6\x9c\xac/\xc3\xb1.jsonl", "real/dir/linked.jsonl", "real/file.jsonl", ".claude/projects/x.jsonl",
                        ".claude/projects/p1/a.meta.json"})
    REQUIRE(fsx::write_file(home + "/" + f, "x").has_value());
  if (!links) return;
#ifndef _WIN32  // symlinks and fifos are only tested on POSIX
  const std::array<std::pair<const char*, const char*>, 7> symlinks = {{
      {".claude/projects/linkdir", "../../real/dir"},
      {".claude/projects/linkfile.jsonl", "../../real/file.jsonl"},
      {".claude/projects/broken.jsonl", "/nonexistent"},
      {".clinked", "real"},
      {"real/dir/back", "../.."},
      {".claude/projects/p1/s1/tool-results/linkdir", "../../../../../real/dir"},
      {".claude/projects/p1/s1/tool-results/linkfile", "../../../../../real/file.jsonl"},
  }};
  for (const auto& [at, target] : symlinks) {
    std::error_code ec;
    std::filesystem::create_symlink(target, home + "/" + at, ec);
    REQUIRE_FALSE(ec);
  }
  REQUIRE(::mkfifo((home + "/.claude/projects/p1/fifo.jsonl").c_str(), 0600) == 0);
#endif
}

struct GlobCase {
  const char* pattern;
  std::vector<std::string> want;
};

#ifndef _WIN32  // the golden lists differ with and without symlinks
// Bun.Glob(p).scanSync({cwd: home, absolute: true, dot: true, onlyFiles: true}), sorted, relative to home (goldtree.py 1).
const std::vector<GlobCase> kGlobGold = {
    {".claude/projects/**/*.jsonl", {".claude/projects/.hid/deep/a/b/c/z.jsonl", ".claude/projects/p1/s1.jsonl", ".claude/projects/x.jsonl"}},
    {".claude/projects/*/*/tool-results/*", {".claude/projects/p1/s1/tool-results/.hidden", ".claude/projects/p1/s1/tool-results/r1"}},
    {".claude/projects/**/*.meta.json", {".claude/projects/p1/a.meta.json"}},
    {"Library/Application Support/Cursor/User/globalStorage/state.vscdb", {"Library/Application Support/Cursor/User/globalStorage/state.vscdb"}},
    {".gemini/history/**/*", {".gemini/history/top", ".gemini/history/x/y/f"}},
    {"**/*.jsonl", {".claude/projects/.hid/deep/a/b/c/z.jsonl", ".claude/projects/p1/s1.jsonl", ".claude/projects/x.jsonl", "real/dir/linked.jsonl", "real/file.jsonl", "uni/ü日本/ñ.jsonl"}},
    {"*", {}},
    {"uni/*/*", {"uni/ü日本/ñ.jsonl"}},
    {".clinked/**/*", {".clinked/dir/linked.jsonl", ".clinked/file.jsonl"}},
    {".claude/projects/linkfile.jsonl", {".claude/projects/linkfile.jsonl"}},
    {".claude/projects/broken.jsonl", {}},
    {".claude/projects/dir.jsonl", {}},
    {".claude/projects/p1/fifo.jsonl", {}},
    {".claude/*/linkdir/*", {".claude/projects/linkdir/linked.jsonl"}},
    {"**/linkdir/*", {}},
    {".claude/projects/*/s1/tool-results/linkfile", {".claude/projects/p1/s1/tool-results/linkfile"}},
    {".claude/projects/**/tool-results/**/*", {".claude/projects/p1/s1/tool-results/.hidden", ".claude/projects/p1/s1/tool-results/r1", ".claude/projects/p1/s1/tool-results/subdir/k"}},
    {".clinked/dir/back/.clinked/file.jsonl", {}},
    {".clinked/dir/back/real/file.jsonl", {".clinked/dir/back/real/file.jsonl"}},
    {"real/dir/back/real/dir/back/*", {}},
    {"missing/**/*", {}},
    {"*e*/**/*l", {".claude/projects/.hid/deep/a/b/c/z.jsonl", ".claude/projects/p1/s1.jsonl", ".claude/projects/x.jsonl", "real/dir/linked.jsonl", "real/file.jsonl"}},
    {"**", {".claude/projects/.hid/deep/a/b/c/z.jsonl", ".claude/projects/p1/a.meta.json", ".claude/projects/p1/s1.jsonl", ".claude/projects/p1/s1/tool-results/.hidden", ".claude/projects/p1/s1/tool-results/r1", ".claude/projects/p1/s1/tool-results/subdir/k", ".claude/projects/x.jsonl", ".gemini/history/top", ".gemini/history/x/y/f", "Library/Application Support/Cursor/User/globalStorage/state.vscdb", "real/dir/linked.jsonl", "real/file.jsonl", "uni/ü日本/ñ.jsonl"}},
};
constexpr bool kGlobLinks = true;
#else
// The same without symlinks (goldtree.py 0).
const std::vector<GlobCase> kGlobGold = {
    {".claude/projects/**/*.jsonl", {".claude/projects/.hid/deep/a/b/c/z.jsonl", ".claude/projects/p1/s1.jsonl", ".claude/projects/x.jsonl"}},
    {".claude/projects/*/*/tool-results/*", {".claude/projects/p1/s1/tool-results/.hidden", ".claude/projects/p1/s1/tool-results/r1"}},
    {".claude/projects/**/*.meta.json", {".claude/projects/p1/a.meta.json"}},
    {"Library/Application Support/Cursor/User/globalStorage/state.vscdb", {"Library/Application Support/Cursor/User/globalStorage/state.vscdb"}},
    {".gemini/history/**/*", {".gemini/history/top", ".gemini/history/x/y/f"}},
    {"**/*.jsonl", {".claude/projects/.hid/deep/a/b/c/z.jsonl", ".claude/projects/p1/s1.jsonl", ".claude/projects/x.jsonl", "real/dir/linked.jsonl", "real/file.jsonl", "uni/ü日本/ñ.jsonl"}},
    {"*", {}},
    {"uni/*/*", {"uni/ü日本/ñ.jsonl"}},
    {".claude/projects/dir.jsonl", {}},
    {"missing/**/*", {}},
    {"*e*/**/*l", {".claude/projects/.hid/deep/a/b/c/z.jsonl", ".claude/projects/p1/s1.jsonl", ".claude/projects/x.jsonl", "real/dir/linked.jsonl", "real/file.jsonl"}},
    {"**", {".claude/projects/.hid/deep/a/b/c/z.jsonl", ".claude/projects/p1/a.meta.json", ".claude/projects/p1/s1.jsonl", ".claude/projects/p1/s1/tool-results/.hidden", ".claude/projects/p1/s1/tool-results/r1", ".claude/projects/p1/s1/tool-results/subdir/k", ".claude/projects/x.jsonl", ".gemini/history/top", ".gemini/history/x/y/f", "Library/Application Support/Cursor/User/globalStorage/state.vscdb", "real/dir/linked.jsonl", "real/file.jsonl", "uni/ü日本/ñ.jsonl"}},
};
constexpr bool kGlobLinks = false;
#endif

}  // namespace

TEST_CASE("glob matches Bun.Glob scanSync on a tree with hidden, deep, non-ASCII and symlinked entries") {
  const TempDir t;
  const std::string home = t / "home";
  make_glob_tree(home, kGlobLinks);
  // Results are absolute with '/' separators, so compare against the scan root as glob() reports it.
  const auto root = fsx::glob(home, "uni/*/*");
  REQUIRE(root.has_value());
  REQUIRE(root->size() == 1);
  const std::string prefix = root->front().substr(0, root->front().size() - std::string_view("uni/ü日本/ñ.jsonl").size());
  CHECK(prefix.ends_with("/home/"));
  for (const GlobCase& c : kGlobGold) {
    CAPTURE(c.pattern);
    const auto got = fsx::glob(home, c.pattern);
    REQUIRE(got.has_value());
    std::vector<std::string> want;
    for (const std::string& w : c.want) want.push_back(prefix + w);
    CHECK(*got == want);
  }
}

TEST_CASE("glob: missing home, unnormalized home, bad patterns") {
  const TempDir t;
  make_glob_tree(t / "home", false);
  CHECK(fsx::glob(t / "missing", "**/*.jsonl").value_or(std::vector<std::string>{"x"}).empty());
  const auto file_home = fsx::glob(t / "home/real/file.jsonl", "*");  // Bun throws the same error
  REQUIRE_FALSE(file_home.has_value());
  CHECK(file_home.error().message.starts_with("ENOTDIR: not a directory, open '"));
  const auto plain = fsx::glob(t / "home", "real/*");
  REQUIRE(plain.has_value());
  CHECK(plain->size() == 1);
  CHECK(fsx::glob(t.path + "//home/./uni/../", "real/*").value_or(std::vector<std::string>{}) == *plain);
  for (const char* bad : {"a/?", "[ab]", "{a,b}", "!x", "/abs", "a/", "a/../b", "./a", "a\\b"}) {
    CAPTURE(bad);
    const auto r = fsx::glob(t / "home", bad);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.starts_with("glob: "));
  }
  CHECK(fsx::glob(t / "home", "").value_or(std::vector<std::string>{"x"}).empty());
}

// ---- fsx: OS ----

TEST_CASE("home_dir, tmp_dir, platform, hostname and exe_path") {
#ifdef _WIN32  // os.homedir() reads USERPROFILE on Windows and HOME elsewhere; tmpdir() reads TEMP / TMP or TMPDIR
  {
    const EnvGuard home("USERPROFILE", "C:\\Users\\T");
    CHECK(fsx::home_dir() == "C:\\Users\\T");
  }
  const EnvGuard temp("TEMP", "C:\\tmp\\x\\");
  CHECK(fsx::tmp_dir() == "C:\\tmp\\x");
  const EnvGuard root_temp("TEMP", "C:\\");
  CHECK(fsx::tmp_dir() == "C:\\");
  CHECK(fsx::platform() == "win32");
#else
  {
    const EnvGuard home("HOME", "/h/x/");
    CHECK(fsx::home_dir() == "/h/x/");
    const EnvGuard empty("HOME", "");
    CHECK_FALSE(fsx::home_dir().empty());  // falls back to the passwd entry
  }
  // Bun: TMPDIR, TMP, TEMP (first set and not empty) or /tmp, without one trailing '/'.
  const EnvGuard tmpdir("TMPDIR", "/a/b//");
  CHECK(fsx::tmp_dir() == "/a/b/");
  const EnvGuard tmpdir_empty("TMPDIR", "");
  const EnvGuard tmp("TMP", "/x/");
  CHECK(fsx::tmp_dir() == "/x");
  const EnvGuard tmp_unset("TMP", std::nullopt);
  const EnvGuard temp("TEMP", std::nullopt);
  CHECK(fsx::tmp_dir() == "/tmp");
  const EnvGuard root("TMPDIR", "/");
  CHECK(fsx::tmp_dir() == "/");
#endif
#ifdef __linux__  // the kernel's host name file exists only on Linux
  CHECK(fsx::platform() == "linux");
  std::string host = fsx::read_file("/proc/sys/kernel/hostname").value_or("");
  if (host.ends_with('\n')) host.pop_back();
  CHECK(fsx::hostname() == host);
#endif
  CHECK_FALSE(fsx::hostname().empty());
  const auto exe = fsx::exe_path();
  REQUIRE(exe.has_value());
  CHECK(exe->find("test_platform") != std::string::npos);
  CHECK(fsx::stat(*exe).value_or(fsx::Stat{}).is_file);
  CHECK(fsx::env_var("TDB_SURELY_UNSET_VARIABLE") == std::nullopt);
}

// ---- proc ----

/**
 * Not a test on its own: run_child() starts this binary again with only this case selected, and TDB_PROC_CHILD
 * says what the child does. Without the variable it does nothing.
 */
TEST_CASE("proc child") {
  const auto mode = fsx::env_var("TDB_PROC_CHILD");
  if (!mode) return;
#ifdef _WIN32  // binary stdio: no CRLF translation, no Ctrl-Z end of file
  static_cast<void>(_setmode(_fileno(stdin), _O_BINARY));   // a failure shows as wrong bytes in the parent test
  static_cast<void>(_setmode(_fileno(stdout), _O_BINARY));  // as above
  static_cast<void>(_setmode(_fileno(stderr), _O_BINARY));  // as above
#endif
  const std::string chunk(65536, 'o');
  if (*mode == "echo") {  // stdin to stdout, its size to stderr, exit 3
    std::string in;
    std::array<char, 65536> buf{};
    for (size_t n = std::fread(buf.data(), 1, buf.size(), stdin); n > 0; n = std::fread(buf.data(), 1, buf.size(), stdin)) in.append(buf.data(), n);
    static_cast<void>(std::fwrite(in.data(), 1, in.size(), stdout));  // the parent test checks what arrives
    static_cast<void>(std::fprintf(stderr, "read %zu", in.size()));   // as above
    std::exit(3);
  }
  if (*mode == "flood" || *mode == "huge") {  // 8 MB to each of stdout and stderr without reading stdin, or 65 MB to stdout
    const size_t chunks = *mode == "flood" ? 128 : proc::kMaxOutput / chunk.size() + 16;
    for (size_t i = 0; i < chunks; ++i) {
      static_cast<void>(std::fwrite(chunk.data(), 1, chunk.size(), stdout));  // the parent test checks what arrives
      if (*mode == "flood") static_cast<void>(std::fwrite(chunk.data(), 1, chunk.size(), stderr));  // as above
    }
    std::exit(0);
  }
  if (*mode == "sleep") std::this_thread::sleep_for(30s);
#ifdef _WIN32  // print the arguments as the C runtime parsed them from the Windows command line
  if (*mode == "args") {
    bool on = false;
    for (const char* a : std::span(__argv, static_cast<size_t>(__argc))) {
      if (on) static_cast<void>(std::printf("[%s]", a));  // the parent test checks what arrives
      on = on || std::string_view(a) == "tdb-args";
    }
  }
#endif
  std::exit(0);
}

namespace {

/** Runs this test binary as a child in `mode` (see "proc child"). */
tdb::Result<proc::Output> run_child(const std::string& mode, std::string_view input, std::chrono::milliseconds timeout,
                                    const std::vector<std::string>& extra = {}) {
  const auto exe = fsx::exe_path();
  REQUIRE(exe.has_value());
  const TempDir t;
  const EnvGuard env("TDB_PROC_CHILD", mode);
  std::vector<std::string> argv = {*exe, "--test-case=proc child", "--out=" + (t / "doctest.txt"), "--no-intro"};
  argv.insert(argv.end(), extra.begin(), extra.end());
  return proc::run(argv, input, timeout);
}

}  // namespace

TEST_CASE("run feeds stdin and captures stdout, stderr and the exit code") {
  const std::string input = "line\r\n\x1a" + all_bytes(3 << 20);
  const auto r = run_child("echo", input, 60s);
  REQUIRE(r.has_value());
  CHECK(r->code == 3);
  CHECK(r->out == input);
  CHECK(r->err == std::format("read {}", input.size()));
  const auto empty = run_child("echo", "", 60s);
  REQUIRE(empty.has_value());
  CHECK(empty->out.empty());
  CHECK(empty->err == "read 0");
}

TEST_CASE("run does not deadlock on large output, caps it, and enforces the timeout") {
  const auto flood = run_child("flood", std::string(8 << 20, 'i'), 120s);  // the child never reads its stdin
  REQUIRE(flood.has_value());
  CHECK(flood->code == 0);
  CHECK(flood->out == std::string(8 << 20, 'o'));
  CHECK(flood->err == std::string(8 << 20, 'o'));
  const auto huge = run_child("huge", "", 120s);
  REQUIRE_FALSE(huge.has_value());
  CHECK(huge.error().message.ends_with(std::format("output over {} bytes", proc::kMaxOutput)));
  const auto start = std::chrono::steady_clock::now();
  const auto slow = run_child("sleep", "", 500ms);
  REQUIRE_FALSE(slow.has_value());
  CHECK(slow.error().message.ends_with(": timed out"));
  CHECK(std::chrono::steady_clock::now() - start < 20s);
}

TEST_CASE("run reports a missing program and bad arguments") {
  const auto missing = proc::run({"tdb-no-such-program-x"});
  REQUIRE_FALSE(missing.has_value());
  CAPTURE(missing.error().message);
#ifdef _WIN32  // CreateProcessW is the Windows spawn call
  CHECK(missing.error().message.starts_with("ENOENT: no such file or directory, spawn 'tdb-no-such-program-x'"));
#else
  CHECK(missing.error().message == "ENOENT: no such file or directory, posix_spawn 'tdb-no-such-program-x'");
#endif
  CHECK(proc::run({}).error().message == "run: empty argv");
  CHECK_FALSE(proc::run({""}).has_value());
#ifdef _WIN32  // a working folder is a Windows-only option (posix_spawn has no chdir on glibc 2.28)
  CHECK(proc::run({"tdb-no-such-program-x"}, {}, 60s, "C:/tdb-no-such-folder").error().message.contains("in folder 'C:/tdb-no-such-folder'"));
#else
  CHECK(proc::run({"true"}, {}, 60s, "/").error().message == "run: a working folder ('/') is only supported on Windows");
#endif
}

TEST_CASE("arguments reach the child unchanged") {
  const std::vector<std::string> args = {"plain", "two words", "", "quote\"inside", "back\\slash", "trail\\", "dir\\with space\\",
                                         "\\\\server\\share\\", "a\\\\\"b", "tab\there", "\"", "\\\"", "x y \\\"z\\\" \\\\"};
  std::string want;
  for (const std::string& a : args) want += "[" + a + "]";
#ifdef _WIN32  // the C runtime splits the command line that quote_windows_arg built
  std::vector<std::string> extra = {"tdb-args"};
  extra.insert(extra.end(), args.begin(), args.end());
  const auto r = run_child("args", "", 60s, extra);
#else
  std::vector<std::string> argv = {"sh", "-c", "printf '[%s]' \"$@\"", "sh"};
  argv.insert(argv.end(), args.begin(), args.end());
  const auto r = proc::run(argv);
  CHECK(proc::run({"sh", "-c", "exit 7"}).value_or(proc::Output{}).code == 7);
  CHECK(proc::run({"sh", "-c", "kill -TERM $$"}).value_or(proc::Output{}).code == 128 + 15);
#endif
  REQUIRE(r.has_value());
  CHECK(r->out == want);
}

TEST_CASE("quote_windows_arg follows the MSVCRT / CommandLineToArgvW rules") {
  CHECK(proc::quote_windows_arg("plain") == "plain");
  CHECK(proc::quote_windows_arg("") == "\"\"");
  CHECK(proc::quote_windows_arg("two words") == "\"two words\"");
  CHECK(proc::quote_windows_arg("a\\b") == "a\\b");                        // backslashes alone stay literal
  CHECK(proc::quote_windows_arg("a\"b") == "\"a\\\"b\"");                  // a quote is escaped
  CHECK(proc::quote_windows_arg("a\\\"b") == "\"a\\\\\\\"b\"");            // backslashes before a quote double
  CHECK(proc::quote_windows_arg("dir x\\") == "\"dir x\\\\\"");            // ... and before the closing quote
  CHECK(proc::quote_windows_arg("tab\there") == "\"tab\there\"");
  CHECK(proc::quote_windows_arg("C:\\Program Files\\x") == "\"C:\\Program Files\\x\"");
}

// ---- http ----

namespace {

/** A local HTTP server for the curl tests: /echo, /headers, /v1/health, /slow, /trickle, /silent. */
class TestServer {
 public:
  TestServer() {
    srv_.Post("/echo", [](const httplib::Request& req, httplib::Response& res) {
      int status = 200;
      const std::string s = req.get_header_value("x-status");
      static_cast<void>(std::from_chars(s.data(), std::to_address(s.cend()), status));  // no header: stays 200
      res.status = status;
      res.set_content(req.body, "application/octet-stream");
    });
    srv_.Post("/headers", [](const httplib::Request& req, httplib::Response& res) {
      res.set_content(std::format("auth={}|ct={}|enc={}|expect={}|has_ct={}|len={}", req.get_header_value("Authorization"),
                                  req.get_header_value("Content-Type"), req.get_header_value("x-tdb-encoding"),
                                  req.get_header_value("Expect"), req.has_header("Content-Type"), req.body.size()),
                      "text/plain");
    });
    srv_.Get("/v1/health", [](const httplib::Request&, httplib::Response& res) { res.set_content("{\"ok\":true}", "application/json"); });
    srv_.Get("/slow", [](const httplib::Request&, httplib::Response& res) {
      std::this_thread::sleep_for(2s);
      res.set_content("late", "text/plain");
    });
    srv_.Get("/trickle", [](const httplib::Request&, httplib::Response& res) {  // 20 bytes over 5 s: slow, never silent
      res.set_chunked_content_provider("text/plain", [](size_t offset, httplib::DataSink& sink) {
        std::this_thread::sleep_for(250ms);
        if (offset < 20) return sink.write("x", 1);
        sink.done();
        return true;
      });
    });
    srv_.Get("/silent", [this](const httplib::Request&, httplib::Response& res) {  // no byte for 20 s, or until stopped
      for (int i = 0; i < 200 && !stopping_; ++i) std::this_thread::sleep_for(100ms);
      res.set_content("late", "text/plain");
    });
    port_ = srv_.bind_to_any_port("127.0.0.1");
    thread_ = std::jthread([this] { static_cast<void>(srv_.listen_after_bind()); });  // ends when stop() is called
    srv_.wait_until_ready();
  }
  TestServer(const TestServer&) = delete;
  TestServer& operator=(const TestServer&) = delete;
  ~TestServer() {
    stopping_ = true;
    srv_.stop();
  }
  [[nodiscard]] std::string url(std::string_view path) const { return std::format("http://127.0.0.1:{}{}", port_, path); }
  [[nodiscard]] int port() const { return port_; }

 private:
  httplib::Server srv_;
  std::atomic<bool> stopping_ = false;
  int port_ = 0;
  std::jthread thread_;
};

/** Whether curl can run here (wine has no curl.exe). */
bool have_curl() {
  const auto r = proc::run({"curl", "--version"}, {}, 30s);
  return r && r->code == 0;
}

}  // namespace

TEST_CASE("http request: binary bodies, headers and status codes") {
  if (!have_curl()) {
    MESSAGE("skipped: no curl here (wine has none)");
    return;
  }
  const TestServer srv;
  const std::string big = all_bytes(20 << 20) + "200";  // ends in digits, like the status curl appends
  const auto echo = http::request("POST", srv.url("/echo"), {}, big, 60);
  REQUIRE(echo.has_value());
  CHECK(echo->status == 200);
  CHECK(echo->body == big);
  const auto nf = http::request("POST", srv.url("/echo"), {{"x-status", "404"}}, "nope", 30);
  REQUIRE(nf.has_value());
  CHECK(nf->status == 404);
  CHECK(nf->body == "nope");
  CHECK(http::request("POST", srv.url("/echo"), {{"x-status", "503"}}, "", 30).value_or(http::Response{}).status == 503);
  const http::Headers h = {{"authorization", "Bearer tdb_secret"}, {"content-type", "application/json"}, {"x-tdb-encoding", "zstd"}};
  const auto hdr = http::request("POST", srv.url("/headers"), h, "{}", 30);
  REQUIRE(hdr.has_value());
  CHECK(hdr->body == "auth=Bearer tdb_secret|ct=application/json|enc=zstd|expect=|has_ct=true|len=2");
  const auto bare = http::request("POST", srv.url("/headers"), {}, "", 30);  // fetch() sends no Content-Type here
  CHECK(bare.value_or(http::Response{}).body == "auth=|ct=|enc=|expect=|has_ct=false|len=0");
  const auto health = http::request("GET", srv.url("/v1/health"), {}, "", 30);
  REQUIRE(health.has_value());
  CHECK(health->status == 200);
  CHECK(health->body == "{\"ok\":true}");
  CHECK(http::request("GET", srv.url("/missing"), {}, "", 30).value_or(http::Response{}).status == 404);
}

TEST_CASE("http request: network errors, timeouts, bad arguments, header file cleanup") {
  if (!have_curl()) {
    MESSAGE("skipped: no curl here (wine has none)");
    return;
  }
  const TempDir t;
#ifdef _WIN32  // the header file goes to os.tmpdir()
  const EnvGuard tmp("TEMP", t.path);
#else
  const EnvGuard tmp("TMPDIR", t.path);
#endif
  int closed_port = 0;
  {
    const TestServer srv;
    const auto ok = http::request("POST", srv.url("/echo"), {{"authorization", "Bearer x"}}, "a", 30);
    CHECK(ok.value_or(http::Response{}).body == "a");
    const auto late = http::request("GET", srv.url("/slow"), {}, "", 0.5);
    REQUIRE_FALSE(late.has_value());
    CHECK(late.error().message.starts_with("curl exited 28: "));
    closed_port = srv.port();
  }
  std::error_code ec;
  CHECK(std::filesystem::is_empty(t.path, ec));  // the header temp folders are gone
  const auto refused = http::request("GET", std::format("http://127.0.0.1:{}/", closed_port), {}, "", 30);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().message.starts_with("curl exited 7: curl: (7) "));
  CHECK(http::request("get", "http://x/", {}, "", 30).error().message == "http: bad method 'get'");
  CHECK(http::request("HEAD", "http://x/", {}, "", 30).error().message == "http: bad method 'HEAD'");
  CHECK(http::request("GET", "ftp://x/", {}, "", 30).error().message == "http: not an http(s) URL: 'ftp://x/'");
  CHECK(http::request("GET", "http://x/", {{"a", "b\nc"}}, "", 30).error().message.starts_with("http: header 'a'"));
  CHECK(http::request("GET", "http://x/", {}, "", 0).error().message == "http: timeout 0 s is not in (0, 86400]");
}

TEST_CASE("http request: the idle limit ends a silent request but not a slow one; the total limit ends both") {
  if (!have_curl()) {
    MESSAGE("skipped: no curl here (wine has none)");
    return;
  }
  const TestServer srv;
  const auto total = http::request("GET", srv.url("/trickle"), {}, "", 1);  // a whole-request limit fails slow answers
  REQUIRE_FALSE(total.has_value());
  CHECK(total.error().message.starts_with("curl exited 28: "));
  // Like Bun's fetch: only silence ends it. 2 s, not 1: curl's speed check sometimes sees a 1 s gap under wine.
  const auto slow = http::request("GET", srv.url("/trickle"), {}, "", 30, 2);
  REQUIRE(slow.has_value());
  CHECK(slow->body == std::string(20, 'x'));
  const auto start = std::chrono::steady_clock::now();
  const auto silent = http::request("GET", srv.url("/silent"), {}, "", 30, 2);
  REQUIRE_FALSE(silent.has_value());
  CHECK(silent.error().message.starts_with("curl exited 28: "));
  CHECK(std::chrono::steady_clock::now() - start < 15s);  // curl measures speed over its last 5 s, then waits 2 s
  CHECK(http::request("GET", "http://x/", {}, "", 30, 31).error().message == "http: idle limit 31 s is not in [0, 30]");
}

TEST_CASE("http request: the header file works in a temp folder whose name is not ASCII") {
  // Windows: curl.exe reads its arguments in the ANSI code page, which has no "Zoë-日本", so `-H @<path>` must not
  // name that folder.
  if (!have_curl()) {
    MESSAGE("skipped: no curl here (wine has none)");
    return;
  }
  const TempDir t;
  const std::string tmp = t / "Zo\u00eb-\u65e5\u672c";
  REQUIRE(fsx::mkdirs(tmp).has_value());
#ifdef _WIN32  // the header file goes to os.tmpdir()
  const EnvGuard env("TEMP", tmp);
#else
  const EnvGuard env("TMPDIR", tmp);
#endif
  const TestServer srv;
  const auto r = http::request("POST", srv.url("/headers"), {{"authorization", "Bearer tdb_x"}}, "{}", 30);
  REQUIRE_MESSAGE(r.has_value(), r.error().message);
  CHECK(r->body == "auth=Bearer tdb_x|ct=|enc=|expect=|has_ct=false|len=2");
  std::error_code ec;
  CHECK(std::filesystem::is_empty(std::filesystem::path(std::u8string(tmp.begin(), tmp.end())), ec));
}

TEST_CASE("http request: a missing curl is an error and leaves no header file behind") {
  const TempDir t;
#ifdef _WIN32  // Windows finds curl.exe in System32 whatever PATH says, so this runs only where it is missing (wine)
  const EnvGuard tmp("TEMP", t.path);
  if (have_curl()) {
    MESSAGE("skipped: curl is installed");
    return;
  }
#else
  const EnvGuard tmp("TMPDIR", t.path);
  const EnvGuard path("PATH", t.path);  // hides curl
#endif
  const auto r = http::request("POST", "http://127.0.0.1:1/", {{"authorization", "Bearer x"}}, "body", 30);
  REQUIRE_FALSE(r.has_value());
  CAPTURE(r.error().message);
  CHECK(r.error().message.starts_with("ENOENT: no such file or directory, "));
  CHECK(r.error().message.contains("spawn 'curl'"));
  std::error_code ec;
  CHECK(std::filesystem::is_empty(t.path, ec));
}

TEST_CASE("url_join resolves an absolute path like new URL(path, base)") {
  // Bun: new URL('/v1/x', base).href (scheme and host case and default ports are kept here; curl treats them alike).
  CHECK(http::url_join("https://host:7745", "/v1/ingest").value_or("") == "https://host:7745/v1/ingest");
  CHECK(http::url_join("https://host:7745/", "/v1/ingest").value_or("") == "https://host:7745/v1/ingest");
  CHECK(http::url_join("https://h:7745/a/b/", "/v1/x").value_or("") == "https://h:7745/v1/x");
  CHECK(http::url_join("https://h:7745?q", "/v1/x").value_or("") == "https://h:7745/v1/x");
  CHECK(http::url_join("http://h:1/x?y#z", "/v1/x").value_or("") == "http://h:1/v1/x");
  CHECK(http::url_join("http://u:p@h:1/", "/v1/x").value_or("") == "http://u:p@h:1/v1/x");
  CHECK(http::url_join("http://[::1]:7745", "/v1/x").value_or("") == "http://[::1]:7745/v1/x");
  CHECK(http::url_join(" https://h:7745 \n", "/v1/x").value_or("") == "https://h:7745/v1/x");
  CHECK(http::url_join("h:7745", "/v1/x").error().message == "url_join: invalid base URL 'h:7745'");
  CHECK_FALSE(http::url_join("file:///tmp/x", "/v1/x").has_value());
  CHECK_FALSE(http::url_join("https://h", "v1/x").has_value());
  CHECK_FALSE(http::url_join("https://h", "//evil/x").has_value());
}

// ---- paths ----

TEST_CASE("Paths::from_env matches config.ts, db.ts and redact.ts") {
  const std::array<const char*, 4> vars = {"TRANSCRIPTDB_CONFIG", "TRANSCRIPTDB_DIST", "TRANSCRIPTDB_DB", "TRANSCRIPTDB_REDACTION_KEY"};
  std::vector<std::unique_ptr<EnvGuard>> unset;
  for (const char* v : vars) unset.push_back(std::make_unique<EnvGuard>(v, std::nullopt));
#ifdef _WIN32  // path.win32.join (Bun: require('path').win32.join(home, '.config/transcriptdb'))
  const EnvGuard home("USERPROFILE", "C:/Users/T/");
  const tdb::Paths p = tdb::Paths::from_env();
  CHECK(p.home == "C:/Users/T/");
  CHECK(p.config_dir == "C:\\Users\\T\\.config\\transcriptdb");
  CHECK(p.db == "C:\\Users\\T\\.local\\share\\transcriptdb\\transcripts.db");
  CHECK(p.key_path == "C:\\Users\\T\\.config\\transcriptdb\\redaction.key");
  CHECK(tdb::normalize_path("C:\\Users\\..\\T\\.config/transcriptdb") == "C:\\T\\.config\\transcriptdb");
  CHECK(tdb::normalize_path("D:\\.config/transcriptdb") == "D:\\.config\\transcriptdb");
#else
  // Bun, HOME=/h/x/ and no TRANSCRIPTDB_* variables (work-platform/paths.ts).
  const EnvGuard home("HOME", "/h/x/");
  const tdb::Paths p = tdb::Paths::from_env();
  CHECK(p.home == "/h/x/");
  CHECK(p.config_dir == "/h/x/.config/transcriptdb");
  CHECK(p.state_dir == "/h/x/.local/state/transcriptdb");
  CHECK(p.dist_dir == "/h/x/.local/share/transcriptdb/dist");
  CHECK(p.db == "/h/x/.local/share/transcriptdb/transcripts.db");
  CHECK(p.key_path == "/h/x/.config/transcriptdb/redaction.key");
  // Set variables are used as given, even when empty (`??`); the key does not follow TRANSCRIPTDB_CONFIG.
  const EnvGuard home2("HOME", "/h//x/../y");
  const EnvGuard config("TRANSCRIPTDB_CONFIG", "rel/cfg");
  const EnvGuard dist("TRANSCRIPTDB_DIST", "/d/");
  const EnvGuard db("TRANSCRIPTDB_DB", "");
  const tdb::Paths q = tdb::Paths::from_env();
  CHECK(q.home == "/h//x/../y");
  CHECK(q.config_dir == "rel/cfg");
  CHECK(q.state_dir == "/h/y/.local/state/transcriptdb");
  CHECK(q.dist_dir == "/d/");
  CHECK(q.db.empty());
  CHECK(q.key_path == "/h/y/.config/transcriptdb/redaction.key");
  const EnvGuard rel("HOME", "rel/./h");
  CHECK(tdb::Paths::from_env().state_dir == "rel/h/.local/state/transcriptdb");
  CHECK(tdb::normalize_path("/a/../../b/./c//") == "/b/c");
  CHECK(tdb::normalize_path("../a/..") == "..");
  CHECK(tdb::normalize_path("") == ".");
#endif
}
