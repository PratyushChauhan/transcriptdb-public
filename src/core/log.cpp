#include "core/log.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <fstream>
#include <iterator>
#include <utility>

#include "core/text.hpp"

namespace tdb {
namespace {

constexpr std::array<std::string_view, 4> kNames = {"debug", "info", "warn", "error"};
constexpr std::array<std::string_view, 4> kLabels = {"DEBUG", "INFO ", "WARN ", "ERROR"};  // padEnd(5)

/** LOG_LEVEL as a level; unset or unknown means info, like log.ts. */
[[nodiscard]] Log::Level level_from_env() {
  const char* v = std::getenv("LOG_LEVEL");
  const std::string_view s = v != nullptr ? v : "";
  for (size_t i = 0; i < kNames.size(); ++i) {
    if (s == kNames.at(i)) return static_cast<Log::Level>(i);
  }
  return Log::Level::info;
}

[[nodiscard]] double now_ms() {
  using std::chrono::duration_cast, std::chrono::milliseconds, std::chrono::system_clock;
  return static_cast<double>(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

/** Appends a line to a file (opened per line, like appendFileSync, so a rotated file is recreated). */
[[nodiscard]] bool append(const std::filesystem::path& path, std::string_view line) {
  std::ofstream f(path, std::ios::binary | std::ios::app);
  f.write(line.data(), static_cast<std::streamsize>(line.size()));
  f.flush();
  return f.good();
}

}  // namespace

Log::Log() : min_(level_from_env()) {}

Log::Log(Level min) : min_(min) {}

Result<void> Log::to_file(const std::string& path) {
  std::filesystem::path p(std::u8string(path.begin(), path.end()));  // char8_t: UTF-8 on every platform
  std::error_code ec;
  if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
  if (ec) return fail(std::format("cannot create log folder for {}: {}", path, ec.message()));
  const std::scoped_lock lock(mu_);
  file_ = std::move(p);
  return {};
}

void Log::enable_queue(size_t capacity) {
  const std::scoped_lock lock(mu_);
  capacity_ = std::max<size_t>(1, capacity);
  for (; queue_.size() > capacity_; ++dropped_) queue_.pop_front();
}

std::vector<Log::Entry> Log::drain() {
  const std::scoped_lock lock(mu_);
  std::vector<Entry> out(std::make_move_iterator(queue_.begin()), std::make_move_iterator(queue_.end()));
  queue_.clear();
  return out;
}

uint64_t Log::dropped() const {
  const std::scoped_lock lock(mu_);
  return dropped_;
}

void Log::write(Level level, std::string_view scope, std::string_view msg, const json::Value& data) {
  if (!enabled(level)) return;
  const double t = now_ms();
  const std::string line = format(t, level, scope, msg, data);
  const std::scoped_lock lock(mu_);  // one writer at a time, so lines never interleave
  // A file that cannot be written (full disk, removed folder) falls back to stderr instead of losing the line.
  if (file_.empty() || !append(file_, line)) {
    static_cast<void>(std::fwrite(line.data(), 1, line.size(), stderr));  // last resort: nowhere to report a failure
  }
  if (capacity_ == 0) return;
  if (queue_.size() >= capacity_) {
    queue_.pop_front();
    ++dropped_;
  }
  queue_.push_back({level, std::string(scope), std::string(msg), data, t});
}

std::string_view Log::name(Level level) { return kNames.at(static_cast<size_t>(level)); }

std::string Log::format(double time_ms, Level level, std::string_view scope, std::string_view msg,
                        const json::Value& data) {
  std::string line = text::iso_string(time_ms).value_or("Invalid Date");
  line.append(" ").append(kLabels.at(static_cast<size_t>(level))).append(" [").append(scope).append("] ").append(msg);
  // log.ts prints data only when it is truthy (an object); its JSON drops undefined fields.
  if (const auto extra = data.truthy() ? json::stringify(data) : std::nullopt) line.append(" ").append(*extra);
  return line.append("\n");
}

}  // namespace tdb
