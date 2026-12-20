#include "core/proc.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <format>
#include <memory>
#include <thread>
#include <utility>

#include "core/fsx.hpp"

#ifdef _WIN32  // CreateProcessW and reader threads on Windows; posix_spawnp and poll elsewhere
#define WIN32_LEAN_AND_MEAN  // keep windows.h small
#define NOMINMAX             // windows.h must not define min/max macros (they break std::min)
#include <windows.h>

#include <vector>
#else
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#endif
#ifdef __APPLE__  // _NSGetEnviron: macOS has no usable `environ` in shared code
#include <crt_externs.h>
#endif

namespace tdb::proc {
namespace {

using Clock = std::chrono::steady_clock;
constexpr size_t kChunk = size_t{1} << 16;

#ifdef _WIN32  // see the includes
struct HandleCloser {
  void operator()(HANDLE h) const {
    if (h != nullptr && h != INVALID_HANDLE_VALUE) static_cast<void>(CloseHandle(h));  // nothing to undo on failure
  }
};
using Handle = std::unique_ptr<void, HandleCloser>;

std::string win_error(std::string_view syscall, std::string_view what) {
  const DWORD e = GetLastError();
  return std::format("{} (win32 error {})", fsx::os_error(fsx::errno_from_win32(e), syscall, what), e);
}

/** An anonymous pipe; only the child's end is inheritable. */
struct Pipe {
  Handle read;
  Handle write;
};
Result<Pipe> make_pipe(bool child_reads) {
  SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE r = nullptr;
  HANDLE w = nullptr;
  if (!CreatePipe(&r, &w, &sa, 0)) return fail(win_error("CreatePipe", ""));
  Pipe p{Handle(r), Handle(w)};
  if (!SetHandleInformation(child_reads ? w : r, HANDLE_FLAG_INHERIT, 0)) return fail(win_error("SetHandleInformation", ""));
  return p;
}

/** Reads a pipe to EOF; past kMaxOutput it keeps draining (so the child never blocks) but stores nothing. */
void drain(HANDLE h, std::string& sink, bool& overflow) {
  std::array<char, kChunk> buf{};
  for (;;) {  // ends when the child (killed at the deadline) closes its end
    DWORD n = 0;
    if (!ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr) || n == 0) return;  // EOF or broken pipe
    if (sink.size() + n > kMaxOutput) overflow = true;
    if (!overflow) sink.append(buf.data(), n);
  }
}

/** Writes stdin, then closes it so the child sees EOF. */
void feed(const Handle& h, std::string_view input) {
  while (!input.empty()) {  // each pass writes at least one byte or stops
    DWORD n = 0;
    const auto chunk = static_cast<DWORD>(std::min(input.size(), kChunk));
    if (!WriteFile(h.get(), input.data(), chunk, &n, nullptr) || n == 0) return;  // the child stopped reading
    input.remove_prefix(n);
  }
}

struct AttrListDeleter {
  void operator()(LPPROC_THREAD_ATTRIBUTE_LIST a) const { DeleteProcThreadAttributeList(a); }  // the buffer is a vector's
};

/**
 * Starts the child. Only its three pipe ends are inherited (PROC_THREAD_ATTRIBUTE_HANDLE_LIST): a pipe that another
 * thread makes at the same time must not leak into this child, or that thread's child would never see EOF.
 */
Result<PROCESS_INFORMATION> spawn(const std::vector<std::string>& argv, const std::string& cwd, Pipe& in, Pipe& out, Pipe& err) {
  std::wstring cmd;
  for (const std::string& a : argv) cmd += (cmd.empty() ? L"" : L" ") + fsx::widen(quote_windows_arg(a));
  std::array<HANDLE, 3> inherit = {in.read.get(), out.write.get(), err.write.get()};
  SIZE_T size = 0;
  static_cast<void>(InitializeProcThreadAttributeList(nullptr, 1, 0, &size));  // fails by design: it reports the size
  std::vector<char> buf(size);
  auto* const list = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(static_cast<void*>(buf.data()));
  if (!InitializeProcThreadAttributeList(list, 1, 0, &size)) return fail(win_error("InitializeProcThreadAttributeList", argv[0]));
  const std::unique_ptr<_PROC_THREAD_ATTRIBUTE_LIST, AttrListDeleter> attrs(list);  // deleted before `buf` is freed
  if (!UpdateProcThreadAttribute(attrs.get(), 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit.data(), sizeof(inherit), nullptr, nullptr))
    return fail(win_error("UpdateProcThreadAttribute", argv[0]));
  STARTUPINFOEXW si{};
  si.StartupInfo.cb = sizeof(si);
  si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  si.StartupInfo.hStdInput = inherit[0];
  si.StartupInfo.hStdOutput = inherit[1];
  si.StartupInfo.hStdError = inherit[2];
  si.lpAttributeList = attrs.get();
  PROCESS_INFORMATION pi{};
  const DWORD flags = CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT;
  const std::wstring dir = fsx::widen(cwd);
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, flags, nullptr, dir.empty() ? nullptr : dir.c_str(),
                      &si.StartupInfo, &pi))
    return fail(win_error("spawn", dir.empty() ? argv[0] : std::format("{}' in folder '{}", argv[0], cwd)));
  in.read.reset();  // only the child holds these now
  out.write.reset();
  err.write.reset();
  return pi;
}

#else

/** An owned file descriptor. */
class Fd {
 public:
  Fd() = default;
  explicit Fd(int fd) : fd_(fd) {}
  Fd(Fd&& o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
  Fd& operator=(Fd&& o) noexcept {
    reset(std::exchange(o.fd_, -1));
    return *this;
  }
  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;
  ~Fd() { reset(); }
  [[nodiscard]] int get() const { return fd_; }
  void reset(int fd = -1) {
    if (fd_ >= 0) static_cast<void>(::close(fd_));  // a pipe's close error is not actionable
    fd_ = fd;
  }

 private:
  int fd_ = -1;
};

/** A pipe whose ends close on exec, so no other child inherits them. */
Result<std::pair<Fd, Fd>> make_pipe() {
  std::array<int, 2> p{};
#ifdef __APPLE__  // macOS has no pipe2
  if (::pipe(p.data()) != 0) return fail(fsx::os_error(errno, "pipe", ""));
  std::pair<Fd, Fd> fds{Fd(p[0]), Fd(p[1])};
  if (::fcntl(p[0], F_SETFD, FD_CLOEXEC) != 0 || ::fcntl(p[1], F_SETFD, FD_CLOEXEC) != 0) return fail(fsx::os_error(errno, "fcntl", ""));
  return fds;
#else
  if (::pipe2(p.data(), O_CLOEXEC) != 0) return fail(fsx::os_error(errno, "pipe", ""));
  return std::pair<Fd, Fd>{Fd(p[0]), Fd(p[1])};
#endif
}

/** The running child and our ends of its stdio pipes. */
struct Child {
  pid_t pid = 0;
  Fd in, out, err;
};

Result<Child> spawn(const std::vector<std::string>& argv) {
  auto in = make_pipe();
  auto out = make_pipe();
  auto err = make_pipe();
  if (!in || !out || !err) return std::unexpected(!in ? in.error() : !out ? out.error() : err.error());
  posix_spawn_file_actions_t fa{};
  posix_spawnattr_t attr{};
  if (posix_spawn_file_actions_init(&fa) != 0) return fail("posix_spawn_file_actions_init failed");
  if (posix_spawnattr_init(&attr) != 0) {
    static_cast<void>(posix_spawn_file_actions_destroy(&fa));  // only fails for an uninitialized object
    return fail("posix_spawnattr_init failed");
  }
  sigset_t def{};
  static_cast<void>(sigemptyset(&def));       // cannot fail for a valid set
  static_cast<void>(sigaddset(&def, SIGPIPE));  // we ignore SIGPIPE; the child gets the default back
  sigset_t none{};
  static_cast<void>(sigemptyset(&none));  // the child starts with no blocked signals, whatever this thread blocks
  int flags = POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK;
#ifdef __APPLE__  // macOS has no pipe2, so FD_CLOEXEC came late
  flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;  // also closes fds of other threads' pipes made before FD_CLOEXEC was set
#endif
  const bool ok = posix_spawn_file_actions_adddup2(&fa, in->first.get(), 0) == 0 &&
                  posix_spawn_file_actions_adddup2(&fa, out->second.get(), 1) == 0 &&
                  posix_spawn_file_actions_adddup2(&fa, err->second.get(), 2) == 0 &&
                  posix_spawnattr_setsigdefault(&attr, &def) == 0 && posix_spawnattr_setsigmask(&attr, &none) == 0 &&
                  posix_spawnattr_setflags(&attr, static_cast<short>(flags)) == 0;
  std::vector<std::string> args = argv;  // posix_spawnp wants mutable strings
  std::vector<char*> ptrs;
  for (std::string& a : args) ptrs.push_back(a.data());
  ptrs.push_back(nullptr);
#ifdef __APPLE__  // see the includes
  char** env = *_NSGetEnviron();
#else
  char** env = environ;
#endif
  pid_t pid = 0;
  const int rc = ok ? ::posix_spawnp(&pid, ptrs[0], &fa, &attr, ptrs.data(), env) : EINVAL;
  static_cast<void>(posix_spawn_file_actions_destroy(&fa));  // only fails for an uninitialized object
  static_cast<void>(posix_spawnattr_destroy(&attr));  // as above
  if (rc != 0) return fail(fsx::os_error(rc, "posix_spawn", argv[0]));
  return Child{pid, std::move(in->second), std::move(out->first), std::move(err->first)};
}

/** Writes the next chunk of stdin; closes it when done or when the child stops reading (EPIPE). */
void write_some(Fd& in, std::string_view& input) {
  const ssize_t n = ::write(in.get(), input.data(), std::min(input.size(), kChunk));
  if (n > 0) input.remove_prefix(static_cast<size_t>(n));
  if ((n < 0 && errno != EAGAIN && errno != EINTR) || input.empty()) in.reset();
}

/** Reads one chunk; closes the stream at EOF (or a read error, which ends it the same way). */
void read_some(Fd& fd, std::string& sink, bool& overflow) {
  std::array<char, kChunk> buf{};
  const ssize_t n = ::read(fd.get(), buf.data(), buf.size());
  if (n < 0 && (errno == EINTR || errno == EAGAIN)) return;
  if (n <= 0) return fd.reset();
  if (sink.size() + static_cast<size_t>(n) > kMaxOutput) overflow = true;  // keep draining so the child never blocks
  if (!overflow) sink.append(buf.data(), static_cast<size_t>(n));
}

/** Moves stdin into the child and its stdout/stderr into `res` until both close or the deadline passes. */
Result<void> pump(Child& c, std::string_view input, Clock::time_point deadline, Output& res) {
  if (input.empty()) c.in.reset();
  if (c.in.get() >= 0 && ::fcntl(c.in.get(), F_SETFL, O_NONBLOCK) != 0) return fail(fsx::os_error(errno, "fcntl", ""));
  bool overflow = false;
  while (c.out.get() >= 0 || c.err.get() >= 0) {  // bounded by the deadline
    const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
    if (left <= 0) return fail("timed out");
    std::array<pollfd, 3> fds{{{c.in.get(), POLLOUT, 0}, {c.out.get(), POLLIN, 0}, {c.err.get(), POLLIN, 0}}};  // fd -1 is skipped
    const int r = ::poll(fds.data(), fds.size(), static_cast<int>(std::min<int64_t>(left, INT_MAX)));
    if (r < 0 && errno != EINTR) return fail(fsx::os_error(errno, "poll", ""));
    if (r <= 0) continue;
    if (fds[0].revents != 0) write_some(c.in, input);
    if (fds[1].revents != 0) read_some(c.out, res.out, overflow);
    if (fds[2].revents != 0) read_some(c.err, res.err, overflow);
  }
  if (overflow) return fail(std::format("output over {} bytes", kMaxOutput));
  return {};
}

/** Reaps the child; the exit code, or 128 + signal like a shell. */
Result<int> wait_exit(pid_t pid, Clock::time_point deadline) {
  for (;;) {  // bounded by the deadline
    int status = 0;
    const pid_t w = ::waitpid(pid, &status, WNOHANG);
    if (w == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    if (w < 0 && errno != EINTR) return fail(fsx::os_error(errno, "waitpid", ""));
    if (Clock::now() >= deadline) return fail("timed out");
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

#endif

}  // namespace

std::string quote_windows_arg(std::string_view arg) {
  if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string_view::npos) return std::string(arg);
  std::string out = "\"";
  size_t slashes = 0;
  for (const char c : arg) {
    if (c == '\\') {
      ++slashes;
      continue;
    }
    out.append(c == '"' ? 2 * slashes + 1 : slashes, '\\');  // backslashes are literal unless a quote follows
    out += c;
    slashes = 0;
  }
  out.append(2 * slashes, '\\');  // the closing quote must not be escaped
  out += '"';
  return out;
}

#ifdef _WIN32  // see the includes

Result<Output> run(const std::vector<std::string>& argv, std::string_view input, std::chrono::milliseconds timeout,
                   const std::string& cwd) {
  if (argv.empty() || argv[0].empty()) return fail("run: empty argv");
  auto in = make_pipe(true);
  auto out = make_pipe(false);
  auto err = make_pipe(false);
  if (!in || !out || !err) return std::unexpected(!in ? in.error() : !out ? out.error() : err.error());
  auto pi = spawn(argv, cwd, *in, *out, *err);
  if (!pi) return std::unexpected(pi.error());
  const Handle process(pi->hProcess);
  const Handle thread(pi->hThread);
  Output res;
  bool over_out = false;
  bool over_err = false;
  bool timed_out = false;
  {
    const std::jthread writer([h = std::move(in->write), input] { feed(h, input); });
    const std::jthread r1(drain, out->read.get(), std::ref(res.out), std::ref(over_out));
    const std::jthread r2(drain, err->read.get(), std::ref(res.err), std::ref(over_err));
    const auto ms = static_cast<DWORD>(std::clamp<int64_t>(timeout.count(), 0, INFINITE - 1));
    if (WaitForSingleObject(process.get(), ms) != WAIT_OBJECT_0) {
      timed_out = true;
      // The pipes close once it is gone. A failed kill leaves nothing to do but wait for the readers.
      if (TerminateProcess(process.get(), 1)) static_cast<void>(WaitForSingleObject(process.get(), 5000));
    }
  }  // the threads finish when the pipes close
  if (timed_out) return fail(std::format("{}: timed out", argv[0]));
  if (over_out || over_err) return fail(std::format("{}: output over {} bytes", argv[0], kMaxOutput));
  DWORD code = 0;
  if (!GetExitCodeProcess(process.get(), &code)) return fail(win_error("GetExitCodeProcess", argv[0]));
  res.code = static_cast<int>(code);
  return res;
}

#else

Result<Output> run(const std::vector<std::string>& argv, std::string_view input, std::chrono::milliseconds timeout,
                   const std::string& cwd) {
  if (argv.empty() || argv[0].empty()) return fail("run: empty argv");
  if (!cwd.empty()) return fail(std::format("run: a working folder ('{}') is only supported on Windows", cwd));
  // Writing to a child that stopped reading must give EPIPE, not kill us (Bun and Node ignore SIGPIPE too).
  if (::signal(SIGPIPE, SIG_IGN) == SIG_ERR) return fail(fsx::os_error(errno, "signal", "SIGPIPE"));
  const auto deadline = Clock::now() + timeout;
  auto child = spawn(argv);
  if (!child) return std::unexpected(child.error());
  Output res;
  const auto pumped = pump(*child, input, deadline, res);
  child->in.reset();
  child->out.reset();
  child->err.reset();
  const auto code = pumped ? wait_exit(child->pid, deadline) : Result<int>(std::unexpected(pumped.error()));
  if (!code) {
    static_cast<void>(::kill(child->pid, SIGKILL));        // cannot fail for our own unreaped child
    static_cast<void>(::waitpid(child->pid, nullptr, 0));  // reaps it; returns as soon as the kill lands
    return fail(std::format("{}: {}", argv[0], code.error().message));
  }
  res.code = *code;
  return res;
}

#endif

}  // namespace tdb::proc
