#include "core/paths.hpp"

#include <cctype>
#include <vector>

#include "core/fsx.hpp"

namespace tdb {
namespace {

#ifdef _WIN32  // path.win32 vs path.posix separators
constexpr char kSep = '\\';
constexpr bool is_sep(char c) { return c == '/' || c == '\\'; }
#else
constexpr char kSep = '/';
constexpr bool is_sep(char c) { return c == '/'; }
#endif

}  // namespace

std::string path_join(std::string_view dir, std::string_view name) {
  std::string p(dir);
  if (!p.empty()) p += kSep;
  p += name;
  return normalize_path(p);
}

std::string normalize_path(std::string_view path) {
  std::string root;
#ifdef _WIN32  // a drive prefix ("C:") is only a root on Windows
  if (path.size() >= 2 && path[1] == ':' && std::isalpha(static_cast<unsigned char>(path[0])) != 0) root = path.substr(0, 2);
#endif
  const bool absolute = root.size() < path.size() && is_sep(path[root.size()]);
  std::vector<std::string_view> segs;
  for (size_t start = root.size(); start < path.size();) {  // each pass moves start past one separator
    size_t end = start;
    while (end < path.size() && !is_sep(path[end])) ++end;
    const std::string_view seg = path.substr(start, end - start);
    start = end + 1;
    if (seg.empty() || seg == ".") continue;
    if (seg == ".." && !segs.empty() && segs.back() != "..") {
      segs.pop_back();
    } else if (seg != ".." || !absolute) {  // ".." above the root is dropped; a relative path keeps it
      segs.push_back(seg);
    }
  }
  std::string out = root;
  if (absolute) out += kSep;
  for (size_t i = 0; i < segs.size(); ++i) {
    if (i > 0) out += kSep;
    out += segs[i];
  }
  return out.empty() ? "." : out;
}

Paths Paths::from_env() {
  std::string home = fsx::home_dir();
  return Paths{
      .home = home,
      .config_dir = fsx::env_var("TRANSCRIPTDB_CONFIG").value_or(path_join(home, ".config/transcriptdb")),
      .state_dir = path_join(home, ".local/state/transcriptdb"),
      .dist_dir = fsx::env_var("TRANSCRIPTDB_DIST").value_or(path_join(home, ".local/share/transcriptdb/dist")),
      .db = fsx::env_var("TRANSCRIPTDB_DB").value_or(path_join(home, ".local/share/transcriptdb/transcripts.db")),
      .key_path = fsx::env_var("TRANSCRIPTDB_REDACTION_KEY").value_or(path_join(home, ".config/transcriptdb/redaction.key")),
  };
}

}  // namespace tdb
