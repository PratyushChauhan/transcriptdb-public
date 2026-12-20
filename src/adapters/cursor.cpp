// Cursor (port of the normalizers in src/adapters/cursor.ts).
//
// Cursor CLI chat store (`store.db`): `meta` holds hex-encoded JSON with `latestRootBlobId`; `blobs` is
// content-addressed (id = sha256(data)). JSON blobs are messages; binary blobs are protobuf nodes. A "root" node
// lists the context window's message ids in field 1. Compaction starts new windows, so the full history is the union
// of every root. Roots sharing a non-system message form one conversation (subagents form their own); messages are
// ordered by blob rowid, i.e. creation order.
//
// Cursor's own JSONL export (~/.cursor/projects/<ws>/agent-transcripts) is lossy (no tool results, reasoning,
// timestamps or model); it is normalized as cursor-cli sessions flagged `lossy`.
#include <algorithm>
#include <cmath>
#include <format>
#include <numeric>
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

/** A JSON blob that is a message. */
struct Msg {
  int64_t seq;
  int64_t record_id;
  Value o;
};

/** A binary blob (a Buffer in TS). */
struct Bin {
  Value id;
  int64_t seq;
  std::string bytes;
};

/** A protobuf node whose field-1 ids are all known messages. */
struct Root {
  Value id;
  int64_t seq;
  std::vector<std::string> ids;
  std::vector<Field> fields;  // views into a Bin's bytes
};

/** Everything read from the store's records. */
struct Store {
  Value meta = json::Object{};
  std::unordered_map<std::string, Msg> msgs;
  std::vector<Bin> binary;
};

/** Returns: `typeof v === 'string' && v === s`. */
bool is(const Value& v, std::string_view s) { return v.is_string() && v.str() == s; }

/** Returns: `a ?? b`. */
const Value& either(const Value& a, const Value& b) { return a.is_nullish() ? b : a; }

/** Returns: `ToInt32(k) & 7`, the wire type of a protobuf key computed as a double. */
int low3(double k) {
  if (!std::isfinite(k)) return 0;
  const double m = std::fmod(std::trunc(k), 4294967296.0);
  return static_cast<int>(static_cast<uint64_t>(m < 0 ? m + 4294967296.0 : m) & 7);
}

/** Reads one varint at `i` like the TS closure: `r += (x & 0x7f) * 2 ** s` in doubles. */
Result<double> varint(std::string_view b, size_t& i) {
  double r = 0;
  for (size_t s = 0; i < b.size(); s += 7) {  // each pass consumes one byte
    const auto x = static_cast<uint8_t>(b[i++]);
    r += (x & 0x7f) * std::ldexp(1.0, static_cast<int>(std::min<size_t>(s, 2000)));  // 2 ** s is Infinity past 1023
    if (x < 0x80) return r;
  }
  return fail("Error: truncated varint");
}

/** The parsed meta row: JSON.parse(String(decodeValue(row.r.value))). */
Result<Value> parse_meta(const Value& encoded) {
  auto d = norm::decode_value(encoded);
  if (!d) return std::unexpected(d.error());
  const std::string text = d->bytes ? text::decode_utf8(*d->bytes) : norm::to_string(d->value);
  auto meta = json::parse(text);
  if (!meta) return fail("SyntaxError: " + meta.error().message);
  return std::move(*meta);
}

/** Reads the meta row and the blobs from the records, like the first loop of the TS normalizer. */
Result<Store> read_store(const std::vector<store::StoredRecord>& records) {
  Store st;
  for (const store::StoredRecord& r : records) {
    const Value row = norm::parse_record(r.bytes);
    const Value& t = row["t"];
    const Value& rr = row["r"];
    if (is(t, "meta")) {
      if (auto ok = norm::need_object(rr, "row.r.key"); !ok) return std::unexpected(ok.error());
      if (is(rr["key"], "0")) {
        auto meta = parse_meta(rr["value"]);
        if (!meta) return std::unexpected(meta.error());
        st.meta = std::move(*meta);
      }
    }
    if (!is(t, "blobs")) continue;
    if (auto ok = norm::need_object(rr, "row.r.data"); !ok) return std::unexpected(ok.error());
    auto d = norm::decode_value(rr["data"]);
    if (!d) return std::unexpected(d.error());
    if (d->bytes) {
      st.binary.push_back({rr["id"], r.seq, std::move(*d->bytes)});
    } else if (d->value.is_string()) {
      auto o = json::parse(d->value.str());  // a JSON-looking blob that is not a message stays raw only
      // A non-string id can never match a hex id from a root, so such a message is never used.
      if (o && o->is_object() && o->has("role") && rr["id"].is_string()) {
        st.msgs.insert_or_assign(std::string(rr["id"].str()), Msg{r.seq, r.id, std::move(*o)});
      }
    }
    // Any other value is not a Buffer: protoFields finds no root in it (or throws inside the TS try).
  }
  return st;
}

/** Finds the root nodes among the binary blobs. Returns: the roots (their fields point into `st.binary`). */
std::vector<Root> find_roots(const Store& st) {
  std::vector<Root> roots;
  for (const Bin& b : st.binary) {
    auto fields = proto_fields(b.bytes);
    if (!fields) continue;  // not a protobuf node we understand; stays raw
    std::vector<std::string> ids;
    for (const Field& x : *fields) {
      if (x.f == 1 && x.w == 2 && x.bytes.size() == 32) ids.push_back(text::hex_encode(x.bytes));
    }
    const bool known = std::ranges::all_of(ids, [&](const std::string& i) { return st.msgs.contains(i); });
    if (!ids.empty() && known) roots.push_back({b.id, b.seq, std::move(ids), std::move(*fields)});
  }
  return roots;
}

/** Union-find over roots without recursion (path compression gives the same roots as the TS findRoot). */
class Groups {
 public:
  /** Args: n: Number of roots, each in its own set at first. */
  explicit Groups(size_t n) : parent_(n) { std::iota(parent_.begin(), parent_.end(), size_t{0}); }

  /** Args: i: A root index. Returns: the representative of its set. */
  size_t find(size_t i) {
    size_t top = i;
    for (size_t n = 0; n < parent_.size() && parent_[top] != top; ++n) top = parent_[top];
    for (size_t n = 0; n < parent_.size() && parent_[i] != top; ++n) {
      const size_t next = parent_[i];
      parent_[i] = top;
      i = next;
    }
    return top;
  }

  /** `parent[findRoot(i)] = findRoot(j)`. Args: i, j: Root indexes. */
  void join(size_t i, size_t j) {
    const size_t a = find(i);
    parent_[a] = find(j);
  }

 private:
  std::vector<size_t> parent_;
};

/** Returns: the message blob with this id (every root id is a known message). */
const Msg& msg_of(const Store& st, const std::string& id) { return st.msgs.find(id)->second; }

/** Groups roots that share any non-system message. Returns: (representative, root indexes) in first-seen order. */
std::vector<std::pair<size_t, std::vector<size_t>>> group_roots(const Store& st, const std::vector<Root>& roots,
                                                                Groups& uf) {
  std::unordered_map<std::string, size_t> owner;
  for (size_t i = 0; i < roots.size(); ++i) {
    for (const std::string& m : roots[i].ids) {
      if (is(msg_of(st, m).o["role"], "system")) continue;
      const auto [it, fresh] = owner.try_emplace(m, i);
      if (!fresh) uf.join(i, it->second);
    }
  }
  std::vector<std::pair<size_t, std::vector<size_t>>> groups;
  std::unordered_map<size_t, size_t> at;
  for (size_t i = 0; i < roots.size(); ++i) {
    const size_t g = uf.find(i);
    const auto [it, fresh] = at.try_emplace(g, groups.size());
    if (fresh) groups.push_back({g, {}});
    groups[it->second].second.push_back(i);
  }
  return groups;
}

/** A Cursor content part and the model it names, like `part(c)`. */
std::pair<Part, Value> part(const Value& c) {
  Value model = c["providerOptions"]["cursor"]["modelName"];
  const Value& type = c["type"];
  if (is(type, "text")) return {Part{.kind = PartKind::text, .text = c["text"]}, std::move(model)};
  if (is(type, "reasoning")) {
    const Value& t = c["text"];
    return {Part{.kind = PartKind::reasoning, .text = t.truthy() ? t : Value(nullptr), .opaque = !t.truthy()}, model};
  }
  if (is(type, "redacted-reasoning")) return {Part{.kind = PartKind::reasoning, .opaque = true}, std::move(model)};
  if (is(type, "tool-call")) {
    const Value& args = either(c["args"], c["input"]);
    return {Part{.kind = PartKind::tool_call, .text = norm::str(args), .tool_name = c["toolName"],
                 .tool_call_id = c["toolCallId"], .data = args},
            std::move(model)};
  }
  if (is(type, "tool-result")) {
    return {Part{.kind = PartKind::tool_result, .text = norm::str(either(c["result"], c["output"])),
                 .tool_name = c["toolName"], .tool_call_id = c["toolCallId"],
                 .data = c["isError"].truthy() ? json::object({{"isError", true}}) : Value()},
            Value()};
  }
  const Value& mime = either(c["mimeType"], c["mediaType"]);
  if (is(type, "image")) return {Part{.kind = PartKind::image, .data = json::object({{"mimeType", mime}})}, Value()};
  if (is(type, "file")) {
    return {Part{.kind = PartKind::file, .data = json::object({{"mimeType", mime}, {"filename", c["filename"]}})}, Value()};
  }
  return {Part{.kind = PartKind::data, .data = c}, Value()};
}

/** Builds the message of one blob id. */
Result<norm::Message> blob_message(const Store& st, const std::string& id) {
  const Msg& m = msg_of(st, id);
  const Value& content = m.o["content"];
  norm::Message out{.role = m.o["role"], .external_id = id, .record_id = m.record_id};
  if (content.is_string()) {
    out.parts.push_back(Part{.kind = PartKind::text, .text = content});
    return out;
  }
  auto items = norm::array_items(content, "(o.content ?? []).map");
  if (!items) return std::unexpected(items.error());
  for (const Value& c : *items) {
    auto [p, model] = part(c);
    if (out.model.is_undefined() && model.truthy()) out.model = std::move(model);  // parts.find((p) => p.model)
    out.parts.push_back(std::move(p));
  }
  return out;
}

/** `wsf.find(f === n && w === 2) ? utf8(wsf.find(f === n).v) : undefined` (a varint there makes Buffer.from throw). */
Result<Value> workspace_text(const std::vector<Field>& wsf, double n) {
  const auto has = std::ranges::find_if(wsf, [n](const Field& x) { return x.f == n && x.w == 2; });
  if (has == wsf.end()) return Value();
  const auto first = std::ranges::find_if(wsf, [n](const Field& x) { return x.f == n; });
  if (first->w == 0) {
    return fail("TypeError [ERR_INVALID_ARG_TYPE]: The first argument must be of type string or an instance of "
                "Buffer, ArrayBuffer, or Array or an Array-like Object. Received type number (" +
                norm::to_string(first->num) + ")");
  }
  return Value(text::decode_utf8(first->bytes));
}

/** The message ids of a group (union of its roots, first-seen order), sorted by blob rowid. */
std::vector<std::string> group_ids(const Store& st, const std::vector<Root>& roots, const std::vector<size_t>& idxs) {
  std::vector<std::string> ids;
  std::unordered_set<std::string> seen;
  for (const size_t i : idxs) {
    for (const std::string& id : roots[i].ids) {
      if (seen.insert(id).second) ids.push_back(id);
    }
  }
  std::ranges::stable_sort(ids, [&](const std::string& a, const std::string& b) {
    return static_cast<double>(msg_of(st, a).seq) < static_cast<double>(msg_of(st, b).seq);
  });
  return ids;
}

/** What one group's session needs besides its roots. */
struct GroupCtx {
  const Store& st;
  const std::vector<Root>& roots;
  const Value& agent_id;
};

/** Builds the session of one group, like the body of the TS `for (const [g, idxs] of groups)` loop. */
Result<norm::Session> group_session(const GroupCtx& cx, const std::vector<size_t>& idxs, bool main) {
  const std::vector<std::string> ids = group_ids(cx.st, cx.roots, idxs);
  size_t newest = idxs.front();
  for (const size_t i : idxs) {
    if (static_cast<double>(cx.roots[i].seq) > static_cast<double>(cx.roots[newest].seq)) newest = i;
  }
  const auto& nf = cx.roots[newest].fields;
  const auto ws = std::ranges::find_if(nf, [](const Field& x) { return x.f == 21 && x.w == 2; });
  auto wsf = ws == nf.end() ? Result<std::vector<Field>>() : proto_fields(ws->bytes);
  if (!wsf) return std::unexpected(wsf.error());
  norm::Session s;
  for (const std::string& id : ids) {
    auto m = blob_message(cx.st, id);
    if (!m) return std::unexpected(m.error());
    s.messages.push_back(std::move(*m));
  }
  const auto own = std::ranges::find_if(ids, [&](const std::string& i) { return !is(msg_of(cx.st, i).o["role"], "system"); });
  const std::string& first_own = own == ids.end() ? ids.front() : *own;
  const Value& meta = cx.st.meta;
  s.external_id = main ? cx.agent_id : Value(norm::to_string(cx.agent_id) + "/sub-" + first_own.substr(0, 12));
  s.parent_external_id = main ? Value() : cx.agent_id;
  s.title = main ? meta["name"] : Value();
  const auto last = std::ranges::find_if(s.messages.rbegin(), s.messages.rend(), [](const norm::Message& m) { return m.model.truthy(); });
  s.model = main ? meta["lastUsedModel"] : last == s.messages.rend() ? Value() : last->model;
  s.started_at = main ? meta["createdAt"] : Value();
  auto cwd = workspace_text(*wsf, 1);
  auto branch = workspace_text(*wsf, 2);
  if (!cwd) return std::unexpected(cwd.error());
  if (!branch) return std::unexpected(branch.error());
  s.cwd = std::move(*cwd);
  s.git_branch = std::move(*branch);
  const auto n = static_cast<double>(idxs.size());
  s.meta = main ? json::object({{"mode", meta["mode"]}, {"approvalMode", meta["approvalMode"]}, {"roots", n}})
                : json::object({{"roots", n}});
  return s;
}

}  // namespace

Result<std::vector<Field>> proto_fields(std::string_view b) {
  std::vector<Field> out;
  for (size_t i = 0; i < b.size();) {  // each pass consumes at least the key's byte
    const auto k = varint(b, i);
    if (!k) return std::unexpected(k.error());
    const int w = low3(*k);
    const double f = std::floor(*k / 8);
    if (w == 0) {
      const auto v = varint(b, i);
      if (!v) return std::unexpected(v.error());
      out.push_back({f, w, *v, {}});
    } else if (w == 2) {
      const auto n = varint(b, i);
      if (!n) return std::unexpected(n.error());
      if (std::isnan(*n)) {  // `i + NaN > len` is false, subarray(i, NaN) is empty and i becomes NaN: the loop ends
        out.push_back({f, w, 0, {}});
        break;
      }
      if (static_cast<double>(i) + *n > static_cast<double>(b.size())) return fail("Error: length overrun");
      const auto len = static_cast<size_t>(*n);
      out.push_back({f, w, 0, b.substr(i, len)});
      i += len;
    } else if (w == 1 || w == 5) {
      const size_t len = w == 1 ? 8 : 4;
      out.push_back({f, w, 0, b.substr(i, len)});  // like subarray, cut at the end of the buffer
      i += len;
    } else {
      return fail(std::format("Error: wire type {}", w));
    }
  }
  return out;
}

Result<std::vector<norm::Session>> cursor_cli(const std::vector<store::StoredRecord>& records, std::string_view path,
                                              Log& log) {
  auto st = read_store(records);
  if (!st) return std::unexpected(st.error());
  const std::vector<Root> roots = find_roots(*st);
  Groups uf(roots.size());
  const auto groups = group_roots(*st, roots, uf);
  const Value& meta = st->meta;
  if (auto ok = norm::need_object(meta, roots.empty() ? "meta.agentId" : "meta.latestRootBlobId"); !ok) {
    return std::unexpected(ok.error());
  }
  const auto latest = std::ranges::find_if(roots, [&](const Root& r) { return norm::strict_equals(r.id, meta["latestRootBlobId"]); });
  std::optional<size_t> main_group;
  if (latest != roots.end()) {
    main_group = uf.find(static_cast<size_t>(latest - roots.begin()));
  } else if (!groups.empty()) {
    // [...groups.entries()].sort((a, b) => b[1].length - a[1].length)[0]: the first of the largest groups.
    main_group = std::ranges::max_element(groups, std::less<>(), [](const auto& g) { return g.second.size(); })->first;
  }
  const Value agent_id = either(meta["agentId"], norm::path_piece(path, 2));
  if (latest == roots.end()) {
    log.debug("cursor", "latest root not found; using largest conversation as main", json::object({{"path", path}}));
  }
  std::vector<norm::Session> sessions;
  const GroupCtx cx{*st, roots, agent_id};
  for (const auto& [g, idxs] : groups) {
    auto s = group_session(cx, idxs, main_group && g == *main_group);
    if (!s) return std::unexpected(s.error());
    sessions.push_back(std::move(*s));
  }
  return sessions;
}

Result<std::vector<norm::Session>> cursor_transcripts(const std::vector<store::StoredRecord>& records,
                                                      std::string_view path) {
  std::vector<norm::Message> messages;
  for (const store::StoredRecord& r : records) {
    const Value o = norm::parse_record(r.bytes);
    if (!o["role"].truthy()) continue;
    const Value& c = o["message"]["content"];
    std::vector<Part> parts;
    if (c.is_string()) {
      parts.push_back(Part{.kind = PartKind::text, .text = c});
    } else {
      auto items = norm::array_items(c, "(c ?? []).map");
      if (!items) return std::unexpected(items.error());
      for (const Value& b : *items) {
        if (auto ok = norm::need_object(b, "b.type"); !ok) return std::unexpected(ok.error());
        const Value& type = b["type"];
        parts.push_back(is(type, "tool_use") ? Part{.kind = PartKind::tool_call, .text = norm::str(b["input"]),
                                                    .tool_name = b["name"], .tool_call_id = b["id"], .data = b["input"]}
                        : is(type, "text")   ? Part{.kind = PartKind::text, .text = b["text"]}
                                             : Part{.kind = PartKind::data, .data = b});
      }
    }
    messages.push_back({.role = o["role"], .record_id = r.id, .parts = std::move(parts)});
  }
  std::vector<norm::Session> out;
  if (messages.empty()) return out;
  const std::string base = norm::to_string(norm::path_piece(path, 1));
  norm::Session s{.external_id = base.ends_with(".jsonl") ? base.substr(0, base.size() - 6) : base,
                  .meta = json::object({{"lossy", true}, {"workspace", norm::path_piece(path, 4)}}),
                  .messages = std::move(messages)};
  out.push_back(std::move(s));
  return out;
}

}  // namespace tdb::adapters::detail
