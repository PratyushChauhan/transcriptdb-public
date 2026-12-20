// Gemini CLI (port of src/adapters/gemini.ts): ~/.gemini/tmp/<projectHash>/chats/session-*.json (whole file rewritten
// on save; the newest stored version wins) or session-*.jsonl (a header line, message lines, and `$set` metadata
// updates).
#include <algorithm>
#include <string>
#include <unordered_map>
#include <utility>

#include "adapters/adapters.hpp"

namespace tdb::adapters::detail {
namespace {

using json::Value;
using norm::Part;
using norm::PartKind;

/** The reasoning part of one thought: `[t.subject, t.description].filter(Boolean).join(': ') || null`. */
Part thought(const Value& t) {
  std::string text;
  size_t n = 0;
  for (const Value* v : {&t["subject"], &t["description"]}) {
    if (!v->truthy()) continue;
    if (n++ > 0) text += ": ";
    text += norm::to_string(*v);
  }
  return Part{.kind = PartKind::reasoning, .text = text.empty() ? Value(nullptr) : Value(std::move(text))};
}

/** The content parts: a string, or one part per array item (`c.text !== undefined`). */
Result<std::vector<Part>> content_parts(const Value& content) {
  std::vector<Part> parts;
  if (content.is_string()) parts.push_back(Part{.kind = PartKind::text, .text = content});
  for (const Value& c : content.arr()) {  // empty unless content is an array
    if (auto ok = norm::need_object(c, "c.text"); !ok) return std::unexpected(ok.error());
    parts.push_back(c["text"].is_undefined() ? Part{.kind = PartKind::data, .data = c}
                                             : Part{.kind = PartKind::text, .text = c["text"]});
  }
  return parts;
}

/** Appends the tool call (and result) parts of `m.toolCalls`. */
Result<void> tool_parts(const Value& calls, std::vector<Part>& parts) {
  json::Array chars;
  auto items = norm::iterate(calls, chars, false);
  if (!items) return std::unexpected(items.error());
  for (const Value& c : *items) {
    if (auto ok = norm::need_object(c, "c.name"); !ok) return std::unexpected(ok.error());
    parts.push_back(Part{.kind = PartKind::tool_call, .text = norm::str(c["args"]), .tool_name = c["name"],
                         .tool_call_id = c["id"], .data = c["args"]});
    if (c["result"].is_undefined()) continue;
    parts.push_back(Part{.kind = PartKind::tool_result, .text = norm::str(c["result"]), .tool_name = c["name"],
                         .tool_call_id = c["id"], .data = json::object({{"status", c["status"]}})});
  }
  return {};
}

/** Maps one Gemini CLI chat message to a normalized message, like `message(m, recordId)`. */
Result<norm::Message> message(const Value& m, int64_t record_id) {
  if (auto ok = norm::need_object(m, "m.content"); !ok) return std::unexpected(ok.error());
  auto content = content_parts(m["content"]);
  if (!content) return std::unexpected(content.error());
  json::Array chars;
  auto thoughts = norm::iterate(m["thoughts"], chars, false);
  if (!thoughts) return std::unexpected(thoughts.error());
  std::vector<Part> parts;
  for (size_t i = thoughts->size(); i > 0; --i) {  // parts.unshift(...) puts later thoughts first
    if (auto ok = norm::need_object((*thoughts)[i - 1], "t.subject"); !ok) return std::unexpected(ok.error());
    parts.push_back(thought((*thoughts)[i - 1]));
  }
  for (Part& p : *content) parts.push_back(std::move(p));
  if (auto ok = tool_parts(m["toolCalls"], parts); !ok) return std::unexpected(ok.error());
  const Value& type = m["type"];
  return norm::Message{.role = type.is_string() && type.str() == "gemini" ? Value("assistant") : type,
                       .external_id = m["id"],
                       .model = m["model"],
                       .created_at = norm::ts(m["timestamp"]),
                       .usage = m["tokens"],
                       .record_id = record_id,
                       .parts = std::move(parts)};
}

/** Applies a header or `$set` update to the session, like `head(o)`. */
void head(norm::Session& s, const Value& o) {
  if (!o["sessionId"].is_nullish()) s.external_id = o["sessionId"];
  Value started = norm::ts(o["startTime"]);
  Value ended = norm::ts(o["lastUpdated"]);
  if (!started.is_nullish()) s.started_at = std::move(started);
  if (!ended.is_nullish()) s.ended_at = std::move(ended);
  s.meta = json::object({{"projectHash", o["projectHash"]}});
}

/** The messages of a JSONL session: later lines with the same id replace earlier ones in place (a Map). */
Result<void> jsonl_messages(const std::vector<store::StoredRecord>& records, norm::Session& s) {
  std::unordered_map<std::string, size_t> seen;
  for (const store::StoredRecord& r : records) {
    const Value o = norm::parse_record(r.bytes);
    if (!o.truthy()) continue;
    if (o["$set"].truthy() || o["sessionId"].truthy()) {
      head(s, o["$set"].is_nullish() ? o : o["$set"]);
      continue;
    }
    if (!o["type"].truthy()) continue;
    auto m = message(o, r.id);
    if (!m) return std::unexpected(m.error());
    const auto key = norm::same_value_key(o["id"].is_nullish() ? Value(norm::to_string(Value(r.id))) : o["id"]);
    const auto [it, fresh] = key ? seen.try_emplace(*key, s.messages.size()) : std::pair{seen.end(), true};
    if (fresh) {
      s.messages.push_back(std::move(*m));
    } else {
      s.messages[it->second] = std::move(*m);
    }
  }
  return {};
}

}  // namespace

Result<std::vector<norm::Session>> gemini(const std::vector<store::StoredRecord>& records, std::string_view path) {
  norm::Session s;
  std::string base = norm::to_string(norm::path_piece(path, 1));
  if (base.ends_with(".jsonl")) {
    base.resize(base.size() - 6);
  } else if (base.ends_with(".json")) {
    base.resize(base.size() - 5);
  }
  s.external_id = base;
  if (path.ends_with(".json")) {
    if (records.empty()) return std::vector<norm::Session>{};
    const Value o = norm::parse_record(records.back().bytes);
    if (!o.truthy()) return std::vector<norm::Session>{};
    head(s, o);
    auto items = norm::array_items(o["messages"], "(o.messages ?? []).map");
    if (!items) return std::unexpected(items.error());
    for (const Value& m : *items) {
      auto msg = message(m, records.back().id);
      if (!msg) return std::unexpected(msg.error());
      s.messages.push_back(std::move(*msg));
    }
  } else if (auto ok = jsonl_messages(records, s); !ok) {
    return std::unexpected(ok.error());
  }
  const auto last = std::ranges::find_if(s.messages.rbegin(), s.messages.rend(),
                                         [](const norm::Message& m) { return m.model.truthy(); });
  s.model = last == s.messages.rend() ? Value() : last->model;
  std::vector<norm::Session> out;
  out.push_back(std::move(s));
  return out;
}

}  // namespace tdb::adapters::detail
