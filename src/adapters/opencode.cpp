// OpenCode (port of src/adapters/opencode.ts): one SQLite db holding every session. The v1 schema
// (session/message/part) is primary; sessions that exist only in the v2 schema (session_v2/session_message) are
// normalized from there. Credential and account tables are never captured.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "adapters/adapters.hpp"
#include "core/text.hpp"

namespace tdb::adapters::detail {
namespace {

using json::Value;
using norm::Part;
using norm::PartKind;

/** One captured row: `{...o.r, __rid: r.id}`. */
struct Row {
  Value v;      // the row's columns (an empty object when o.r is not an object: its spread adds no named key)
  int64_t rid;  // the record id
};

/** Rows by table (TS `rows[o.t]`). */
using Tables = std::unordered_map<std::string, std::vector<Row>>;

/** Row indexes grouped by a column, like `Map.groupBy(rows, (x) => x[col])` (object keys are never looked up). */
using Groups = std::unordered_map<std::string, std::vector<size_t>>;

/** Returns: `typeof v === 'string' && v === s`. */
bool is(const Value& v, std::string_view s) { return v.is_string() && v.str() == s; }

/** Returns: `a ?? b`. */
const Value& either(const Value& a, const Value& b) { return a.is_nullish() ? b : a; }

/** Returns: whether `rows[key]` already holds an Object.prototype member (so `??= []` keeps it and push throws). */
bool inherited(std::string_view key) {
  constexpr std::array<std::string_view, 12> kNames{"toString", "toLocaleString", "valueOf", "hasOwnProperty",
                                                    "propertyIsEnumerable", "isPrototypeOf", "__defineGetter__",
                                                    "__defineSetter__", "__lookupGetter__", "__lookupSetter__",
                                                    "__proto__", "constructor"};
  return std::ranges::find(kNames, key) != kNames.end();
}

/**
 * Sorts indexes stably by `less` (JS `cmp(a, b) < 0`): binary insertion in runs of 32, then bottom-up merges that take
 * from the right run only when it is strictly less. Same result as Bun for any consistent comparator; never reads out
 * of range when the comparator is inconsistent (std::stable_sort would be undefined behavior then).
 */
template <class Less>
void js_sort(std::vector<size_t>& v, Less less) {
  constexpr size_t kRun = 32;
  const size_t n = v.size();
  for (size_t lo = 0; lo < n; lo += kRun) {
    for (size_t i = lo + 1; i < std::min(n, lo + kRun); ++i) {
      size_t l = lo;
      size_t r = i;
      while (l < r) {  // binary search: the range halves each pass
        const size_t m = l + (r - l) / 2;
        if (less(v[i], v[m])) {
          r = m;
        } else {
          l = m + 1;
        }
      }
      std::rotate(v.begin() + static_cast<ptrdiff_t>(l), v.begin() + static_cast<ptrdiff_t>(i),
                  v.begin() + static_cast<ptrdiff_t>(i) + 1);
    }
  }
  std::vector<size_t> left;
  for (size_t width = kRun; width < n; width *= 2) {
    for (size_t lo = 0; lo + width < n; lo += 2 * width) {
      const size_t hi = std::min(n, lo + 2 * width);
      left.assign(v.begin() + static_cast<ptrdiff_t>(lo), v.begin() + static_cast<ptrdiff_t>(lo + width));
      size_t a = 0;
      size_t b = lo + width;
      for (size_t out = lo; out < hi; ++out) v[out] = a < left.size() && (b >= hi || !less(v[b], left[a])) ? left[a++] : v[b++];
    }
  }
}

/** Sorts a table's rows by time_created, then id (localeCompare), like `byTime`. */
void sort_by_time(std::vector<Row>& rows) {
  std::vector<double> time;
  std::vector<std::string> id;
  for (const Row& r : rows) {
    time.push_back(norm::to_number(r.v["time_created"]));
    id.push_back(norm::to_string(r.v["id"]));
  }
  std::vector<size_t> order(rows.size());
  for (size_t i = 0; i < order.size(); ++i) order[i] = i;
  js_sort(order, [&](size_t a, size_t b) {
    const double d = time[a] - time[b];  // `d || ...`: 0 and NaN fall through to the id
    return d != 0 && !std::isnan(d) ? d < 0 : text::locale_compare(id[a], id[b]) < 0;
  });
  std::vector<Row> sorted;
  sorted.reserve(rows.size());
  for (const size_t i : order) sorted.push_back(std::move(rows[i]));
  rows = std::move(sorted);
}

/** Sorts session_message rows by seq (`a.seq - b.seq`; NaN counts as equal). */
void sort_by_seq(std::vector<Row>& rows) {
  std::vector<double> seq;
  for (const Row& r : rows) seq.push_back(norm::to_number(r.v["seq"]));
  std::vector<size_t> order(rows.size());
  for (size_t i = 0; i < order.size(); ++i) order[i] = i;
  js_sort(order, [&](size_t a, size_t b) { return seq[a] - seq[b] < 0; });
  std::vector<Row> sorted;
  sorted.reserve(rows.size());
  for (const size_t i : order) sorted.push_back(std::move(rows[i]));
  rows = std::move(sorted);
}

/** Returns: the row indexes grouped by `col` (Map.groupBy with SameValueZero keys). */
Groups group_by(const std::vector<Row>& rows, std::string_view col) {
  Groups g;
  for (size_t i = 0; i < rows.size(); ++i) {
    if (auto key = norm::same_value_key(rows[i].v[col])) g[*key].push_back(i);
  }
  return g;
}

/** Returns: the indexes of the group with key `v` (`map.get(v) ?? []`). */
std::vector<size_t> group_of(const Groups& g, const Value& v) {
  const auto key = norm::same_value_key(v);
  const auto it = key ? g.find(*key) : g.end();
  return it == g.end() ? std::vector<size_t>{} : it->second;
}

/** Reads every record (latest version per key) into rows by table. */
Result<Tables> read_tables(std::vector<store::StoredRecord> records) {
  Tables rows;
  for (const store::StoredRecord& r : store::latest_by_key(std::move(records))) {
    Value o = norm::parse_record(r.bytes);
    if (!o.truthy()) continue;
    const std::string table = norm::to_string(o["t"]);
    if (inherited(table)) {
      // JSC's exact text; "?" "?=" is split so that it does not read as a trigraph.
      return fail("TypeError: (rows[o.t] ?" "?= []).push is not a function. (In '(rows[o.t] ?" "?= []).push({ ...o.r, "
                  "__rid: r.id })', '(rows[o.t] ?" "?= []).push' is undefined)");
    }
    Value cols = json::Object{};
    if (json::Object* m = o.mutable_obj()) {
      const auto it = std::ranges::find(*m, std::string_view("r"), &json::Member::first);
      if (it != m->end() && it->second.is_object()) cols = std::move(it->second);
    }
    rows[table].push_back({std::move(cols), r.id});
  }
  return rows;
}

/** `parse(v)`: JSON.parse for a string, `v ?? {}` otherwise. */
Result<Value> parse(const Value& v) {
  if (v.is_nullish()) return Value(json::Object{});
  if (!v.is_string()) return v;
  auto out = json::parse(v.str());
  if (!out) return fail("SyntaxError: " + out.error().message);
  return std::move(*out);
}

/** The tool parts of a `tool` part. */
std::vector<Part> tool(const Value& p) {
  const Value& st = p["state"];  // `p.state ?? {}`: reading from null or undefined here gives undefined, as from {}
  const Value& input = either(st["input"], p["input"]);
  const Value& out = either(either(either(st["output"], st["error"]), p["output"]), p["result"]);
  const Value& name = either(p["tool"], p["name"]);
  const Value& call_id = either(p["callID"], p["id"]);
  std::vector<Part> parts{Part{.kind = PartKind::tool_call, .text = norm::str(input), .tool_name = name,
                               .tool_call_id = call_id, .data = input}};
  if (out.is_undefined()) return parts;
  parts.push_back(Part{.kind = PartKind::tool_result, .text = norm::str(out), .tool_name = name, .tool_call_id = call_id,
                       .data = json::object({{"status", st["status"]}, {"title", st["title"]}})});
  return parts;
}

/** Maps one OpenCode part (v1 `part.data` or a v2 content item) to normalized parts, like `parts(p)`. */
Result<std::vector<Part>> parts_of(const Value& p) {
  if (auto ok = norm::need_object(p, "p.type"); !ok) return std::unexpected(ok.error());
  const Value& type = p["type"];
  if (is(type, "text")) {
    return std::vector<Part>{Part{.kind = PartKind::text, .text = p["text"],
                                  .data = p["synthetic"].truthy() ? json::object({{"synthetic", true}}) : Value()}};
  }
  if (is(type, "reasoning")) {
    const Value& t = p["text"];
    return std::vector<Part>{Part{.kind = PartKind::reasoning, .text = t.truthy() ? t : Value(nullptr), .opaque = !t.truthy()}};
  }
  if (is(type, "tool")) return tool(p);
  if (is(type, "file")) {
    const Value& url = p["url"];
    const bool inline_data = norm::to_string(either(url, "")).starts_with("data:");
    return std::vector<Part>{Part{.kind = PartKind::file, .data = json::object({{"mime", p["mime"]},
                                                                                {"filename", p["filename"]},
                                                                                {"url", inline_data ? Value() : url}})}};
  }
  if (is(type, "compaction")) {
    return std::vector<Part>{Part{.kind = PartKind::summary, .text = norm::str(either(p["summary"], nullptr)), .data = p}};
  }
  if (is(type, "subtask")) return std::vector<Part>{Part{.kind = PartKind::data, .text = either(p["prompt"], nullptr), .data = p}};
  if (is(type, "step-start") || is(type, "step-finish")) return std::vector<Part>{};  // usage is folded into the message
  return std::vector<Part>{Part{.kind = PartKind::data, .data = p}};
}

/** Appends `ps.flatMap(parts)` to `out`. */
Result<void> flat_parts(std::span<const Value> ps, std::vector<Part>& out) {
  for (const Value& p : ps) {
    auto more = parts_of(p);
    if (!more) return std::unexpected(more.error());
    for (Part& x : *more) out.push_back(std::move(x));
  }
  return {};
}

/** The session fields shared by v1 and v2, like `base(s)`. */
norm::Session base(const Value& s) {
  return norm::Session{.external_id = s["id"],
                       .parent_external_id = s["parent_id"].is_nullish() ? Value() : s["parent_id"],
                       .cwd = s["directory"],
                       .title = s["title"].is_nullish() ? Value() : s["title"],
                       .agent_version = s["version"],
                       .started_at = s["time_created"],
                       .ended_at = s["time_updated"],
                       .meta = json::object({{"slug", s["slug"]}, {"projectId", s["project_id"]}})};
}

/** Builds one v1 message from its row and its part rows. */
Result<norm::Message> v1_message(const Row& m, const std::vector<Row>& part_rows, const std::vector<size_t>& idxs) {
  auto d = parse(m.v["data"]);
  if (!d) return std::unexpected(d.error());
  json::Array ps;
  for (const size_t i : idxs) {
    auto p = parse(part_rows[i].v["data"]);
    if (!p) return std::unexpected(p.error());
    ps.push_back(std::move(*p));
  }
  json::Array finish;
  for (const Value& p : ps) {
    if (auto ok = norm::need_object(p, "p.type"); !ok) return std::unexpected(ok.error());
    if (is(p["type"], "step-finish")) finish.push_back(p["tokens"]);  // finish.map((p) => p.tokens)
  }
  if (auto ok = norm::need_object(*d, "d.role"); !ok) return std::unexpected(ok.error());
  const Value& model = (*d)["model"];
  norm::Message out{
      .role = (*d)["role"],
      .external_id = m.v["id"],
      .parent_external_id = either((*d)["parentID"], nullptr),
      .model = either((*d)["modelID"], model["modelID"]),
      .created_at = m.v["time_created"],
      .usage = either((*d)["tokens"], finish.empty() ? Value() : Value(std::move(finish))),
      .meta = json::object({{"agent", (*d)["agent"]},
                            {"provider", either((*d)["providerID"], model["providerID"])},
                            {"cost", (*d)["cost"]}}),
      .record_id = m.rid,
  };
  if (auto ok = flat_parts(ps, out.parts); !ok) return std::unexpected(ok.error());
  return out;
}

/** Builds one v2 message from its session_message row. */
Result<norm::Message> v2_message(const Row& m) {
  auto d = parse(m.v["data"]);
  if (!d) return std::unexpected(d.error());
  if (auto ok = norm::need_object(*d, "d.text"); !ok) return std::unexpected(ok.error());
  norm::Message out{.role = m.v["type"], .external_id = m.v["id"], .model = (*d)["model"]["id"],
                    .created_at = m.v["time_created"], .usage = (*d)["tokens"], .record_id = m.rid};
  if ((*d)["text"].truthy()) {
    out.parts.push_back(Part{.kind = is(m.v["type"], "system") ? PartKind::system : PartKind::text, .text = (*d)["text"]});
  }
  auto items = norm::array_items((*d)["content"], "(d.content ?? []).flatMap");
  if (!items) return std::unexpected(items.error());
  if (auto ok = flat_parts(*items, out.parts); !ok) return std::unexpected(ok.error());
  return out;
}

/** Returns: `messages.findLast((m) => m.model)?.model`. */
Value last_model(const std::vector<norm::Message>& messages) {
  const auto it = std::ranges::find_if(messages.rbegin(), messages.rend(), [](const norm::Message& m) { return m.model.truthy(); });
  return it == messages.rend() ? Value() : it->model;
}

/** Returns: the rows of a table, or an empty list (`rows[t] ?? []`). */
std::vector<Row>& table(Tables& rows, const std::string& name) { return rows[name]; }

}  // namespace

Result<std::vector<norm::Session>> opencode(std::vector<store::StoredRecord> records) {
  auto rows = read_tables(std::move(records));
  if (!rows) return std::unexpected(rows.error());
  std::vector<Row>& part_rows = table(*rows, "part");
  std::vector<Row>& msg_rows = table(*rows, "message");
  std::vector<Row>& v2_rows = table(*rows, "session_message");
  sort_by_time(part_rows);
  sort_by_time(msg_rows);
  sort_by_seq(v2_rows);
  const Groups parts_by_msg = group_by(part_rows, "message_id");
  const Groups msgs_by_session = group_by(msg_rows, "session_id");
  const Groups v2_by_session = group_by(v2_rows, "session_id");
  std::vector<norm::Session> sessions;
  std::unordered_set<std::string> v1;
  for (const Row& s : table(*rows, "session")) {
    norm::Session out = base(s.v);
    for (const size_t i : group_of(msgs_by_session, s.v["id"])) {
      auto m = v1_message(msg_rows[i], part_rows, group_of(parts_by_msg, msg_rows[i].v["id"]));
      if (!m) return std::unexpected(m.error());
      out.messages.push_back(std::move(*m));
    }
    out.model = last_model(out.messages);
    sessions.push_back(std::move(out));
    if (auto key = norm::same_value_key(s.v["id"])) v1.insert(std::move(*key));
  }
  for (const Row& s : table(*rows, "session_v2")) {
    const auto key = norm::same_value_key(s.v["id"]);
    if (key && v1.contains(*key)) continue;
    norm::Session out = base(s.v);
    out.meta = json::object({{"slug", s.v["slug"]}, {"projectId", s.v["project_id"]}, {"v2", true}, {"cost", s.v["cost"]}});
    for (const size_t i : group_of(v2_by_session, s.v["id"])) {
      auto m = v2_message(v2_rows[i]);
      if (!m) return std::unexpected(m.error());
      out.messages.push_back(std::move(*m));
    }
    out.model = last_model(out.messages);
    sessions.push_back(std::move(out));
  }
  return sessions;
}

}  // namespace tdb::adapters::detail
