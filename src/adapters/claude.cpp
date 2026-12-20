// Claude Code (port of src/adapters/claude.ts): ~/.claude/projects/<cwd>/<session>.jsonl, plus subagent and workflow
// JSONL under <session>/. Messages keep uuid/parentUuid, so branches, rewinds and compactions survive. Records such
// as api-request-blob (exact system prompt and tools) stay in the raw layer.
#include <array>
#include <string>
#include <utility>

#include "adapters/adapters.hpp"

namespace tdb::adapters::detail {
namespace {

using json::Value;
using norm::Part;
using norm::PartKind;

/** Returns: `typeof v === 'string' && v === s`. */
bool is(const Value& v, std::string_view s) { return v.is_string() && v.str() == s; }

/** The text of a tool_result block: a string, the joined item texts (`c.text ?? `[${c.type}]``), or str(content). */
Result<Value> result_text(const Value& content) {
  if (content.is_string()) return content;
  if (!content.is_array()) return norm::str(content);
  std::string out;
  for (size_t i = 0; i < content.arr().size(); ++i) {
    const Value& c = content.arr()[i];
    if (auto ok = norm::need_object(c, "c.text"); !ok) return std::unexpected(ok.error());
    if (i > 0) out += '\n';
    out += c["text"].is_nullish() ? "[" + norm::to_string(c["type"]) + "]" : norm::to_string(c["text"]);
  }
  return out;
}

/** Maps one Claude content block to a normalized part, like `block(b)`. */
Result<Part> block(const Value& b) {
  const Value& type = b["type"];
  if (is(type, "text")) return Part{.kind = PartKind::text, .text = b["text"]};
  if (is(type, "thinking")) {
    const Value& t = b["thinking"];
    return Part{.kind = PartKind::reasoning, .text = t.truthy() ? t : Value(nullptr), .opaque = !t.truthy()};
  }
  if (is(type, "redacted_thinking")) return Part{.kind = PartKind::reasoning, .opaque = true};
  if (is(type, "tool_use") || is(type, "server_tool_use")) {
    return Part{.kind = PartKind::tool_call, .text = norm::str(b["input"]), .tool_name = b["name"],
                .tool_call_id = b["id"], .data = b["input"]};
  }
  if (is(type, "tool_result") || is(type, "web_search_tool_result")) {
    auto text = result_text(b["content"]);
    if (!text) return std::unexpected(text.error());
    return Part{.kind = PartKind::tool_result, .text = std::move(*text), .tool_call_id = b["tool_use_id"],
                .data = b["is_error"].truthy() ? json::object({{"isError", true}}) : Value()};
  }
  if (is(type, "image")) {
    const Value& src = b["source"];
    return Part{.kind = PartKind::image, .data = json::object({{"mediaType", src["media_type"]}, {"sourceType", src["type"]}})};
  }
  if (is(type, "document")) {
    return Part{.kind = PartKind::file, .data = json::object({{"mediaType", b["source"]["media_type"]}, {"title", b["title"]}})};
  }
  return Part{.kind = PartKind::data, .text = nullptr, .data = b};
}

/** The parts of a user/assistant/system/attachment record. */
Result<std::vector<Part>> record_parts(const Value& o, std::string_view type) {
  if (type == "system") {
    const Value& sub = o["subtype"];
    return std::vector<Part>{Part{.kind = PartKind::system, .text = norm::str(o["content"]),
                                  .data = sub.truthy() ? json::object({{"subtype", sub}}) : Value()}};
  }
  if (type == "attachment") {
    const Value& a = o["attachment"];
    return std::vector<Part>{Part{.kind = PartKind::data, .text = a["content"].is_string() ? a["content"] : Value(nullptr),
                                  .data = a}};
  }
  const Value& c = o["message"]["content"];
  if (c.is_string()) return std::vector<Part>{Part{.kind = PartKind::text, .text = c}};
  std::vector<Part> parts;
  for (const Value& b : c.arr()) {  // empty unless c is an array
    auto p = block(b);
    if (!p) return std::unexpected(p.error());
    parts.push_back(std::move(*p));
  }
  return parts;
}

/** Builds one message from a user/assistant/system/attachment record. */
Result<norm::Message> record_message(const Value& o, std::string_view type, int64_t record_id) {
  auto parts = record_parts(o, type);
  if (!parts) return std::unexpected(parts.error());
  json::Object meta;
  for (const std::string_view k : std::array<std::string_view, 4>{"isSidechain", "isMeta", "isCompactSummary", "isApiErrorMessage"}) {
    if (o[k].truthy()) json::set(meta, k, true);
  }
  const Value& msg = o["message"];
  const bool chat = type == "assistant" || type == "user";
  const Value& parent = o["parentUuid"].is_nullish() ? o["logicalParentUuid"] : o["parentUuid"];
  return norm::Message{
      .role = chat && !msg["role"].is_nullish() ? msg["role"] : Value(type),
      .external_id = o["uuid"],
      .parent_external_id = parent.is_nullish() ? Value(nullptr) : parent,
      .model = msg["model"],
      .created_at = norm::ts(o["timestamp"]),
      .usage = msg["usage"],
      .meta = meta.empty() ? Value() : Value(std::move(meta)),
      .record_id = record_id,
      .parts = std::move(*parts),
  };
}

/** `a ??= b`. */
void fill(Value& a, const Value& b) {
  if (a.is_nullish()) a = b;
}

}  // namespace

Result<std::vector<norm::Session>> claude(const std::vector<store::StoredRecord>& records, std::string_view path) {
  norm::Session s;
  Value session_id;
  Value agent_id;
  for (const store::StoredRecord& r : records) {
    const Value o = norm::parse_record(r.bytes);
    if (!o.truthy()) continue;
    fill(session_id, o["sessionId"]);
    fill(agent_id, o["agentId"]);
    fill(s.cwd, o["cwd"]);
    fill(s.git_branch, o["gitBranch"]);
    fill(s.agent_version, o["version"]);
    const Value& type = o["type"];
    if (is(type, "ai-title")) s.title = o["aiTitle"];
    if (is(type, "summary")) fill(s.title, o["summary"]);
    if (!is(type, "user") && !is(type, "assistant") && !is(type, "system") && !is(type, "attachment")) continue;
    auto m = record_message(o, type.str(), r.id);
    if (!m) return std::unexpected(m.error());
    if (m->model.truthy() && !is(m->model, "<synthetic>")) s.model = m->model;
    s.messages.push_back(std::move(*m));
  }
  if (!session_id.truthy() && s.messages.empty()) return std::vector<norm::Session>{};
  const std::string base = norm::to_string(norm::path_piece(path, 1));
  const std::string name = base.ends_with(".jsonl") ? base.substr(0, base.size() - 6) : base;
  if (agent_id.truthy()) {
    s.external_id = norm::to_string(session_id) + "/" + name;
    s.parent_external_id = session_id;
  } else {
    s.external_id = session_id.is_nullish() ? Value(name) : session_id;
  }
  std::vector<norm::Session> out;
  out.push_back(std::move(s));
  return out;
}

}  // namespace tdb::adapters::detail
