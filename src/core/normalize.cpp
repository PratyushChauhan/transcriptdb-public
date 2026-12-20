// Port of src/core/normalize.ts plus the JS value rules the adapters need. See normalize.hpp.
#include "core/normalize.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <string>
#include <utility>

#include "core/text.hpp"

namespace tdb::norm {
namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

/** Returns: String(v) for every kind but array. */
std::string scalar_string(const json::Value& v) {
  switch (v.kind()) {
    case json::Value::Kind::undefined: return "undefined";
    case json::Value::Kind::null: return "null";
    case json::Value::Kind::boolean: return v.boolean() ? "true" : "false";
    case json::Value::Kind::number: return text::js_number(v.num());
    case json::Value::Kind::string: return std::string(v.str());
    default: return "[object Object]";
  }
}

/** Returns: `a.join(',')` with nested arrays joined the same way (null and undefined items print nothing). */
std::string join_array(const json::Array& top) {
  struct Frame {
    const json::Array* items;
    size_t next;
  };
  std::vector<Frame> stack{{&top, 0}};
  std::string out;
  while (!stack.empty()) {  // each pass emits one item or closes one array, so the value's size bounds it
    Frame& f = stack.back();
    if (f.next == f.items->size()) {
      stack.pop_back();
      continue;
    }
    const json::Value& x = (*f.items)[f.next];
    if (f.next++ > 0) out += ',';
    if (x.is_array()) {
      stack.push_back({&x.arr(), 0});
    } else if (!x.is_nullish()) {
      out += scalar_string(x);
    }
  }
  return out;
}

/** Returns: Math.min(a, b) (`latest` false) or Math.max(a, b), with JS NaN and signed-zero rules. */
double min_max(double a, double b, bool latest) {
  if (std::isnan(a) || std::isnan(b)) return kNaN;
  if (a == b) return std::signbit(a) == latest ? b : a;  // min prefers -0, max prefers +0
  return latest ? std::max(a, b) : std::min(a, b);
}

/**
 * The started_at / ended_at fallback: `times.reduce((a, b) => Math.min(a, b))` over the truthy message times. One
 * time is used as it is (reduce never calls the callback); two or more give a number.
 */
json::Value time_fallback(const std::vector<Message>& messages, bool latest) {
  const json::Value* first = nullptr;
  double acc = 0;
  size_t n = 0;
  for (const Message& m : messages) {
    if (!m.created_at.truthy()) continue;
    if (n == 0) first = &m.created_at;
    acc = n == 0 ? to_number(m.created_at) : min_max(acc, to_number(m.created_at), latest);
    ++n;
  }
  if (n == 0) return nullptr;
  return n == 1 ? *first : json::Value(acc);
}

/** Returns: `j(v)`: JSON.stringify(v), or NULL (nullopt) for undefined. */
std::optional<std::string> j(const json::Value& v) {
  return v.is_undefined() ? std::nullopt : json::stringify(v);
}

/** Inserts one session row. Returns: its rowid, or an error. */
Result<int64_t> insert_session(db::Db& db, db::Stmt& st, int64_t file_id, std::string_view agent, const Session& s) {
  const json::Value started = s.started_at.is_nullish() ? time_fallback(s.messages, false) : s.started_at;
  const json::Value ended = s.ended_at.is_nullish() ? time_fallback(s.messages, true) : s.ended_at;
  if (auto ok = st.bind_all(file_id, agent, s.external_id, s.parent_external_id, s.cwd, s.git_branch, s.title, s.model,
                            s.agent_version, started, ended, j(s.meta));
      !ok) {
    return std::unexpected(ok.error());
  }
  if (auto ok = st.run(); !ok) return std::unexpected(ok.error());
  return db.last_insert_rowid();
}

/** Inserts one message and its parts. Returns: the number of parts, or an error. */
Result<int64_t> insert_message(db::Db& db, db::Stmt& msg, db::Stmt& part, int64_t sid, size_t seq, const Message& m) {
  if (auto ok = msg.bind_all(sid, static_cast<int64_t>(seq), m.external_id, m.parent_external_id, m.role, m.model,
                             m.created_at, j(m.usage), j(m.meta), m.record_id);
      !ok) {
    return std::unexpected(ok.error());
  }
  if (auto ok = msg.run(); !ok) return std::unexpected(ok.error());
  const int64_t mid = db.last_insert_rowid();
  for (size_t idx = 0; idx < m.parts.size(); ++idx) {
    const Part& p = m.parts[idx];
    if (auto ok = part.bind_all(mid, static_cast<int64_t>(idx), kind_name(p.kind), p.tool_name, p.tool_call_id, p.text,
                                j(p.data), p.opaque ? 1 : 0);
        !ok) {
      return std::unexpected(ok.error());
    }
    if (auto ok = part.run(); !ok) return std::unexpected(ok.error());
  }
  return static_cast<int64_t>(m.parts.size());
}

}  // namespace

std::string_view kind_name(PartKind k) {
  switch (k) {
    case PartKind::text: return "text";
    case PartKind::reasoning: return "reasoning";
    case PartKind::tool_call: return "tool_call";
    case PartKind::tool_result: return "tool_result";
    case PartKind::image: return "image";
    case PartKind::file: return "file";
    case PartKind::system: return "system";
    case PartKind::summary: return "summary";
    case PartKind::data: return "data";
  }
  return "data";
}

json::Value parse_record(std::string_view bytes) {
  auto v = json::parse(text::decode_utf8(bytes, true));
  return v ? std::move(*v) : json::Value();
}

json::Value str(const json::Value& v) {
  if (v.is_nullish()) return nullptr;
  if (v.is_string()) return v;
  auto s = json::stringify(v);
  return s ? json::Value(std::move(*s)) : json::Value();
}

json::Value ts(const json::Value& v) {
  if (v.is_number()) return v;
  if (!v.is_string()) return {};
  const auto t = text::js_date_parse(v.str());
  return t && *t != 0 ? json::Value(*t) : json::Value();  // Date.parse(v) || undefined
}

std::string to_string(const json::Value& v) { return v.is_array() ? join_array(v.arr()) : scalar_string(v); }

double to_number(const json::Value& v) {
  switch (v.kind()) {
    case json::Value::Kind::undefined: return kNaN;
    case json::Value::Kind::null: return 0;
    case json::Value::Kind::boolean: return v.boolean() ? 1 : 0;
    case json::Value::Kind::number: return v.num();
    case json::Value::Kind::string: return text::string_to_number(v.str());
    case json::Value::Kind::array: return text::string_to_number(join_array(v.arr()));  // ToPrimitive gives join(',')
    case json::Value::Kind::object: return kNaN;                                  // "[object Object]"
  }
  return kNaN;
}

bool strict_equals(const json::Value& a, const json::Value& b) {
  if (a.kind() != b.kind()) return false;
  switch (a.kind()) {
    case json::Value::Kind::undefined:
    case json::Value::Kind::null: return true;
    case json::Value::Kind::boolean: return a.boolean() == b.boolean();
    case json::Value::Kind::number: return a.num() == b.num();
    case json::Value::Kind::string: return a.str() == b.str();
    default: return false;
  }
}

std::optional<std::string> same_value_key(const json::Value& v) {
  switch (v.kind()) {
    case json::Value::Kind::undefined: return "u";
    case json::Value::Kind::null: return "l";
    case json::Value::Kind::boolean: return v.boolean() ? "b1" : "b0";
    case json::Value::Kind::number: return "n" + text::js_number(v.num());  // -0 prints 0; NaN equals NaN
    case json::Value::Kind::string: return "s" + std::string(v.str());
    default: return std::nullopt;
  }
}

Result<void> need_object(const json::Value& v, std::string_view expr) {
  if (!v.is_nullish()) return {};
  return fail(std::format("TypeError: {} is not an object (evaluating '{}')", v.is_null() ? "null" : "undefined", expr));
}

Result<std::span<const json::Value>> array_items(const json::Value& v, std::string_view expr) {
  if (v.is_nullish() || v.is_array()) return std::span<const json::Value>(v.arr());
  return fail(std::format("TypeError: {} is not a function", expr));
}

Result<std::span<const json::Value>> iterate(const json::Value& v, json::Array& chars, bool spread) {
  if (v.is_nullish() || v.is_array()) return std::span<const json::Value>(v.arr());
  if (spread && !v.is_string()) {
    return fail("TypeError: Spread syntax requires ...iterable[Symbol.iterator] to be a function");
  }
  if (!v.is_string()) {  // JSC names a number by its type, a boolean by its value and any object as {}
    const std::string shown = v.is_number() ? "number" : v.is_object() ? "{}" : to_string(v);
    return fail(std::format("TypeError: {} is not iterable", shown));
  }
  const std::string_view s = v.str();
  chars.clear();
  for (size_t i = 0; i < s.size();) {  // each pass consumes one code point
    const size_t len = text::next_wtf8(s, i).len;
    chars.emplace_back(s.substr(i, len));
    i += len;
  }
  return std::span<const json::Value>(chars);
}

std::string slice_units(std::string_view s, size_t n) {
  std::string out;
  size_t units = 0;
  for (size_t i = 0; i < s.size() && units < n;) {  // each pass consumes one code point
    const text::CodePoint c = text::next_wtf8(s, i);
    const bool pair = c.cp != text::kInvalid && c.cp > 0xFFFF;
    if (pair && units + 1 == n) {
      text::append_wtf8(out, 0xD800 + ((c.cp - 0x10000) >> 10));  // the slice ends inside the pair
      break;
    }
    units += pair ? 2 : 1;
    out += s.substr(i, c.len);
    i += c.len;
  }
  return out;
}

json::Value path_piece(std::string_view path, size_t from_end) {
  size_t end = path.size();
  for (size_t k = 1; k <= path.size() + 1; ++k) {  // a path has at most size + 1 pieces
    const size_t slash = end == 0 ? std::string_view::npos : path.rfind('/', end - 1);
    const size_t begin = slash == std::string_view::npos ? 0 : slash + 1;
    if (k == from_end) return std::string(path.substr(begin, end - begin));
    if (slash == std::string_view::npos) break;
    end = slash;
  }
  return {};
}

Result<Decoded> decode_value(const json::Value& v) {
  if (v.has("$utf8")) return Decoded{v["$utf8"], std::nullopt};
  if (v.has("$hexjson")) return Decoded{v["$hexjson"], std::nullopt};
  if (!v.has("$b64")) return Decoded{v, std::nullopt};
  const json::Value& b = v["$b64"];
  if (b.is_string()) return Decoded{{}, text::base64_decode(b.str())};
  if (!b.is_array()) {
    // Bun's "Received ..." part (String(v) for a primitive): JSON gives only null, a number, a boolean or an object.
    const std::string type = b.is_number() ? "number" : "boolean";
    const std::string got = b.is_null()     ? "null"
                            : b.is_object() ? "an instance of Object"
                                            : std::format("type {} ({})", type, to_string(b));
    return fail("TypeError [ERR_INVALID_ARG_TYPE]: The first argument must be of type string or an instance of "
                "Buffer, ArrayBuffer, or Array or an Array-like Object. Received " + got);
  }
  std::string bytes;
  bytes.reserve(b.arr().size());
  for (const json::Value& x : b.arr()) {  // Buffer.from(array): each item as a Uint8 (mod 256, NaN is 0)
    const double n = std::trunc(to_number(x));
    const double m = std::isfinite(n) ? std::fmod(n, 256.0) : 0;
    bytes += static_cast<char>(static_cast<uint8_t>(m < 0 ? m + 256 : m));
  }
  return Decoded{{}, std::move(bytes)};
}

Result<Counts> replace_sessions(db::Db& db, int64_t file_id, std::string_view agent, const std::vector<Session>& sessions) {
  auto del = db.prepare("delete from sessions where source_file_id = ?");
  if (!del) return std::unexpected(del.error());
  if (auto ok = del->bind_all(file_id); !ok) return std::unexpected(ok.error());
  if (auto ok = del->run(); !ok) return std::unexpected(ok.error());
  auto ins_s = db.prepare(
      "insert into sessions (source_file_id, agent, external_id, parent_external_id, cwd, git_branch, title, model, "
      "agent_version, started_at, ended_at, meta) values (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
  auto ins_m = db.prepare(
      "insert into messages (session_id, seq, external_id, parent_external_id, role, model, created_at, usage, meta, "
      "record_id) values (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");
  auto ins_p = db.prepare(
      "insert into parts (message_id, idx, kind, tool_name, tool_call_id, text, data, opaque) "
      "values (?, ?, ?, ?, ?, ?, ?, ?)");
  if (!ins_s) return std::unexpected(ins_s.error());
  if (!ins_m) return std::unexpected(ins_m.error());
  if (!ins_p) return std::unexpected(ins_p.error());
  Counts n;
  for (const Session& s : sessions) {
    const auto sid = insert_session(db, *ins_s, file_id, agent, s);
    if (!sid) return std::unexpected(sid.error());
    ++n.sessions;
    for (size_t seq = 0; seq < s.messages.size(); ++seq) {
      const auto parts = insert_message(db, *ins_m, *ins_p, *sid, seq, s.messages[seq]);
      if (!parts) return std::unexpected(parts.error());
      ++n.messages;
      n.parts += *parts;
    }
  }
  return n;
}

}  // namespace tdb::norm
