// Adapter registry, discovery and normalize dispatch (port of src/adapters/index.ts, util.ts and the discover()
// functions of each adapter).
#include "adapters/adapters.hpp"

#include <algorithm>
#include <format>
#include <initializer_list>
#include <set>
#include <utility>

#include "core/fsx.hpp"
#include "core/text.hpp"

namespace tdb::adapters {
namespace {

/**
 * Expands home-relative glob patterns into sources of one kind, like `find` in util.ts.
 *
 * Args:
 *   home: Home folder to scan from.
 *   kind: Reader type for every match.
 *   patterns: Glob patterns relative to `home`.
 *   log: Logger for scans that fail (TS ignores them silently; here they warn).
 *
 * Returns:
 *   The sources, without duplicates, sorted like `[...set].sort()`.
 */
std::vector<norm::Source> find(const std::string& home, std::string_view kind,
                               std::initializer_list<std::string_view> patterns, Log& log) {
  std::set<std::string> found;
  for (const std::string_view pattern : patterns) {
    auto files = fsx::glob(home, pattern);
    if (!files) {
      // Missing base folders give an empty list, so this is an unreadable folder or a scan cap. The whole pattern
      // then gives no sources, so warn: a hidden failure here would look like a collector with nothing to collect.
      log.warn("discover", "pattern scan failed; no sources from it",
               json::object({{"home", home}, {"pattern", pattern}, {"error", files.error().message}}));
      continue;
    }
    found.insert(std::make_move_iterator(files->begin()), std::make_move_iterator(files->end()));
  }
  std::vector<std::string> paths(found.begin(), found.end());
  std::ranges::sort(paths, [](const std::string& a, const std::string& b) { return text::code_unit_compare(a, b) < 0; });
  std::vector<norm::Source> out;
  out.reserve(paths.size());
  for (std::string& p : paths) out.push_back({std::move(p), std::string(kind), std::nullopt, {}});
  return out;
}

/** Sets the sqlite table allowlist (TS `extra.tables`) on every source. Returns: the sources. */
std::vector<norm::Source> with_tables(std::vector<norm::Source> sources, std::initializer_list<std::string> tables) {
  for (norm::Source& s : sources) s.tables = std::vector<std::string>(tables);
  return sources;
}

/** Appends `more` to `a`, like `[...a, ...more]`. Returns: the joined list. */
std::vector<norm::Source> concat(std::vector<norm::Source> a, std::vector<norm::Source> more) {
  a.insert(a.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
  return a;
}

/** Returns: the Cursor IDE state database for a platform, relative to home. */
std::string_view cursor_ide_path(std::string_view platform) {
  if (platform == "darwin") return "Library/Application Support/Cursor/User/globalStorage/state.vscdb";
  if (platform == "win32") return "AppData/Roaming/Cursor/User/globalStorage/state.vscdb";
  return ".config/Cursor/User/globalStorage/state.vscdb";
}

}  // namespace

std::optional<Adapter> by_name(std::string_view name) {
  for (const Adapter& a : kAdapters) {
    if (a.name == name) return a;
  }
  return std::nullopt;
}

std::vector<norm::Source> discover(Id id, const std::string& home, std::string_view platform, Log& log) {
  switch (id) {
    case Id::cursor_cli:
      return with_tables(find(home, "sqlite",
                              {".config/cursor/chats/*/*/store.db", ".config/cursor/acp-sessions/*/store.db",
                               ".cursor/chats/*/*/store.db", ".cursor/acp-sessions/*/store.db"},
                              log),
                         {"meta", "blobs"});
    case Id::cursor_transcripts: return find(home, "jsonl", {".cursor/projects/*/agent-transcripts/**/*.jsonl"}, log);
    case Id::cursor_sdk: return find(home, "sqlite", {".cursor/projects/*/sdk-agent-store/**/*.db"}, log);
    case Id::cursor_ide:
      return with_tables(find(home, "sqlite", {cursor_ide_path(platform)}, log), {"cursorDiskKV", "composerHeaders"});
    case Id::claude: return find(home, "jsonl", {".claude/projects/**/*.jsonl"}, log);
    case Id::claude_files:
      return find(home, "file",
                  {".claude/projects/*/*/tool-results/*", ".claude/projects/**/*.meta.json",
                   ".claude/projects/*/*/workflows/*.json"},
                  log);
    case Id::codex: return find(home, "jsonl", {".codex/sessions/**/*.jsonl", ".codex/archived_sessions/**/*.jsonl"}, log);
    case Id::opencode: {
      auto out = with_tables(find(home, "sqlite", {".local/share/opencode/opencode.db"}, log),
                             {"project", "session", "message", "part", "todo", "session_v2", "session_message",
                              "session_part"});
      // The opencode server bumps a project's time_active whenever a client connects; alone it is not new content.
      for (norm::Source& s : out) s.ignore = {{"project", {"time_active"}}};
      return out;
    }
    case Id::opencode_files:
      return find(home, "file", {".local/share/opencode/storage/session_diff/**/*.json"}, log);
    case Id::gemini:
      return concat(find(home, "file", {".gemini/tmp/*/chats/*.json"}, log),
                    find(home, "jsonl", {".gemini/tmp/*/chats/*.jsonl"}, log));
    case Id::history:
      return concat(find(home, "jsonl", {".claude/history.jsonl", ".codex/history.jsonl", ".codex/session_index.jsonl"}, log),
                    find(home, "file",
                         {".config/cursor/prompt_history.json", ".cursor/prompt_history.json", ".gemini/history/**/*"},
                         log));
  }
  return {};
}

Result<std::vector<norm::Session>> normalize(Id id, std::vector<store::StoredRecord> records, std::string_view path,
                                             Log& log) {
  switch (id) {
    case Id::cursor_cli: return detail::cursor_cli(records, path, log);
    case Id::cursor_transcripts: return detail::cursor_transcripts(records, path);
    case Id::claude: return detail::claude(records, path);
    case Id::codex: return detail::codex(records, path);
    case Id::opencode: return detail::opencode(std::move(records));
    case Id::gemini: return detail::gemini(records, path);
    case Id::cursor_sdk:
    case Id::cursor_ide:
    case Id::claude_files:
    case Id::opencode_files:
    case Id::history: break;
  }
  const auto i = static_cast<size_t>(id);
  return fail(std::format("adapter {} is raw-only (no normalize)", i < kAdapters.size() ? kAdapters[i].name : "?"));
}

}  // namespace tdb::adapters
