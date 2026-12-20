// Codex CLI (port of src/adapters/codex.ts): ~/.codex/sessions/YYYY/MM/DD/rollout-*.jsonl (`{timestamp, type,
// payload}` lines). `response_item` lines are the model-visible conversation; `event_msg` lines duplicate them for the
// UI and stay raw-only. `base_instructions` becomes the leading system message.
#include <string>
#include <utility>

#include "adapters/adapters.hpp"

namespace tdb::adapters::detail {
namespace {

using json::Value;
using norm::Part;
using norm::PartKind;

/** A role and its parts (TS `item()` result). */
struct Item {
  Value role;
  std::vector<Part> parts;
};

/** Returns: `typeof v === 'string' && v === s`. */
bool is(const Value& v, std::string_view s) { return v.is_string() && v.str() == s; }

/** Returns: `a ?? b`. */
const Value& either(const Value& a, const Value& b) { return a.is_nullish() ? b : a; }

/** The parts of a `message` item: `(p.content ?? []).map(...)`. */
Result<std::vector<Part>> message_parts(const Value& p) {
  auto items = norm::array_items(p["content"], "(p.content ?? []).map");
  if (!items) return std::unexpected(items.error());
  std::vector<Part> parts;
  for (const Value& c : *items) {
    if (auto ok = norm::need_object(c, "c.type"); !ok) return std::unexpected(ok.error());
    if (is(c["type"], "input_image")) {
      const std::string url = norm::slice_units(norm::to_string(either(c["image_url"], "")), 64);
      parts.push_back(Part{.kind = PartKind::image, .data = json::object({{"url", url}})});
    } else {
      parts.push_back(Part{.kind = PartKind::text, .text = c["text"].is_nullish() ? norm::str(c) : c["text"]});
    }
  }
  return parts;
}

/** The reasoning part: summary and content texts joined, like the `reasoning` case of `item()`. */
Result<Part> reasoning(const Value& p) {
  json::Array summary_chars;
  json::Array content_chars;
  // [...(p.summary ?? []), ...(p.content ?? [])]: both spreads run before any item is read.
  auto summary = norm::iterate(p["summary"], summary_chars, true);
  if (!summary) return std::unexpected(summary.error());
  auto content = norm::iterate(p["content"], content_chars, true);
  if (!content) return std::unexpected(content.error());
  std::string text;
  size_t n = 0;
  for (const auto items : {*summary, *content}) {
    for (const Value& x : items) {
      if (auto ok = norm::need_object(x, "x.text"); !ok) return std::unexpected(ok.error());
      const Value& t = x["text"];
      if (!t.truthy()) continue;  // .filter(Boolean)
      if (n++ > 0) text += "\n\n";
      text += norm::to_string(t);
    }
  }
  return Part{.kind = PartKind::reasoning, .text = text.empty() ? Value(nullptr) : Value(text),
              .opaque = text.empty() && p["encrypted_content"].truthy()};
}

/** Maps one `response_item` payload to a role and parts, like `item(p)`. */
Result<Item> item(const Value& p) {
  const Value& type = p["type"];
  if (is(type, "message")) {
    auto parts = message_parts(p);
    if (!parts) return std::unexpected(parts.error());
    return Item{p["role"], std::move(*parts)};
  }
  if (is(type, "function_call") || is(type, "custom_tool_call") || is(type, "local_shell_call")) {
    const Value& status = p["status"];
    return Item{"assistant", {Part{.kind = PartKind::tool_call,
                                   .text = norm::str(either(either(p["arguments"], p["input"]), p["action"])),
                                   .tool_name = either(p["name"], type), .tool_call_id = p["call_id"],
                                   .data = status.truthy() ? json::object({{"status", status}}) : Value()}}};
  }
  if (is(type, "function_call_output") || is(type, "custom_tool_call_output")) {
    const Value& out = p["output"];
    return Item{"tool", {Part{.kind = PartKind::tool_result,
                              .text = out.is_string() ? out : norm::str(either(out["content"], out)),
                              .tool_call_id = p["call_id"]}}};
  }
  if (is(type, "web_search_call")) {
    return Item{"assistant", {Part{.kind = PartKind::tool_call, .text = norm::str(p["action"]), .tool_name = "web_search",
                                   .data = json::object({{"status", p["status"]}})}}};
  }
  if (is(type, "reasoning")) {
    auto part = reasoning(p);
    if (!part) return std::unexpected(part.error());
    return Item{"assistant", {std::move(*part)}};
  }
  return Item{"assistant", {Part{.kind = PartKind::data, .data = p}}};
}

}  // namespace

Result<std::vector<norm::Session>> codex(const std::vector<store::StoredRecord>& records, std::string_view path) {
  norm::Session s;
  const std::string base = norm::to_string(norm::path_piece(path, 1));
  s.external_id = base.ends_with(".jsonl") ? base.substr(0, base.size() - 6) : base;
  for (const store::StoredRecord& r : records) {
    const Value o = norm::parse_record(r.bytes);
    const Value& p = o["payload"];
    if (!p.truthy()) continue;
    const Value at = norm::ts(o["timestamp"]);
    const Value& type = o["type"];
    if (is(type, "session_meta")) {
      if (!p["id"].is_nullish()) s.external_id = p["id"];  // p.id ?? s.externalId
      s.cwd = p["cwd"];
      s.agent_version = p["cli_version"];
      s.git_branch = p["git"]["branch"];
      s.meta = json::object({{"originator", p["originator"]}, {"source", p["source"]}, {"git", p["git"]},
                             {"modelProvider", p["model_provider"]}});
      const Value& text = either(p["base_instructions"]["text"], p["instructions"]);
      if (text.truthy()) {
        s.messages.push_back({.role = "system", .created_at = at, .record_id = r.id,
                              .parts = {Part{.kind = PartKind::system, .text = text}}});
      }
    } else if (is(type, "turn_context")) {
      if (!p["model"].is_nullish()) s.model = p["model"];  // p.model ?? s.model
    } else if (is(type, "compacted")) {
      s.messages.push_back({.role = "system", .created_at = at, .record_id = r.id,
                            .parts = {Part{.kind = PartKind::summary, .text = norm::str(p["message"])}}});
    } else if (is(type, "response_item")) {
      auto x = item(p);
      if (!x) return std::unexpected(x.error());
      const bool assistant = is(x->role, "assistant");
      s.messages.push_back({.role = std::move(x->role), .model = assistant ? s.model : Value(), .created_at = at,
                            .record_id = r.id, .parts = std::move(x->parts)});
    }
  }
  std::vector<norm::Session> out;
  if (!s.messages.empty() || s.cwd.truthy()) out.push_back(std::move(s));
  return out;
}

}  // namespace tdb::adapters::detail
