#include "core/json.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <deque>
#include <format>
#include <limits>
#include <memory>
#include <unordered_map>

#include "core/text.hpp"

namespace tdb::json {
namespace {

const Value kUndefined;
const Array kNoItems;
const Object kNoMembers;
constexpr std::string_view kReplacement = "\xEF\xBF\xBD";  // U+FFFD in UTF-8

/** Objects at most this big find repeated keys by pairwise compares; bigger ones use a hash map. */
constexpr size_t kSmallObject = 16;

[[nodiscard]] bool is_surrogate(uint32_t cp) { return cp >= 0xD800 && cp <= 0xDFFF; }
[[nodiscard]] bool is_digit(char c) { return c >= '0' && c <= '9'; }

/** Returns: the value of a hex digit, or -1. */
[[nodiscard]] int hex_digit(char c) {
  if (is_digit(c)) return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

}  // namespace

std::optional<uint32_t> array_index(std::string_view k) {
  if (k.empty() || k.size() > 10 || (k[0] == '0' && k.size() > 1)) return std::nullopt;
  uint64_t v = 0;
  for (const char c : k) {
    if (!is_digit(c)) return std::nullopt;
    v = v * 10 + static_cast<uint64_t>(c - '0');
  }
  if (v > 4'294'967'294) return std::nullopt;
  return static_cast<uint32_t>(v);
}

namespace {

/** Keeps the first position and the last value of each repeated key, like JS property assignment. */
void dedupe(Object& o) {
  std::vector<bool> drop;  // sized on the first repeat; most objects have none
  const auto repeat = [&](size_t first, size_t i) {
    o[first].second = std::move(o[i].second);
    if (drop.empty()) drop.resize(o.size());
    drop[i] = true;
  };
  if (o.size() <= kSmallObject) {
    for (size_t i = 1; i < o.size(); ++i) {
      size_t j = 0;
      while (j < i && o[j].first != o[i].first) ++j;
      if (j < i) repeat(j, i);
    }
  } else {
    std::unordered_map<std::string_view, size_t> first;  // views into the keys, which do not move here
    first.reserve(o.size());
    for (size_t i = 0; i < o.size(); ++i) {
      const auto [it, fresh] = first.try_emplace(o[i].first, i);
      if (!fresh) repeat(it->second, i);
    }
  }
  if (drop.empty()) return;
  size_t w = 0;
  for (size_t r = 0; r < o.size(); ++r) {
    if (drop[r]) continue;
    if (w != r) o[w] = std::move(o[r]);
    ++w;
  }
  o.resize(w);
}

/** Brings parsed members into JS order: repeated keys merged, integer-like keys first in ascending order. */
void finish_object(Object& o) {
  dedupe(o);
  const auto index = [](const Member& m) { return array_index(m.first).value_or(0); };
  const auto is_index = [](const Member& m) { return array_index(m.first).has_value(); };
  if (std::ranges::none_of(o, is_index)) return;
  const auto mid = std::stable_partition(o.begin(), o.end(), is_index);
  std::sort(o.begin(), mid, [&](const Member& a, const Member& b) { return index(a) < index(b); });
}

/** Returns: whether a byte is copied as is inside a JSON string literal (ASCII, not a control, `"` or `\\`). */
[[nodiscard]] bool is_plain(char c) {
  const auto b = static_cast<uint8_t>(c);
  return b >= 0x20 && b < 0x80 && c != '"' && c != '\\';
}

/** Returns the offset of the first byte at or after i that is not plain (s.size() if none), 8 bytes at a time. */
[[nodiscard]] size_t plain_end(std::string_view s, size_t i) {
  constexpr uint64_t kOnes = 0x0101010101010101U;
  for (; i + 8 <= s.size(); i += 8) {
    uint64_t w = 0;
    std::memcpy(&w, s.substr(i, 8).data(), sizeof w);
    const uint64_t quote = w ^ (kOnes * '"');
    const uint64_t slash = w ^ (kOnes * '\\');
    // (x - 0x01..) & ~x sets a byte's high bit exactly when some byte of x is 0 (or, with 0x20.., below 0x20);
    // w itself has it set for non-ASCII bytes.
    const uint64_t special = ((quote - kOnes) & ~quote) | ((slash - kOnes) & ~slash) | ((w - kOnes * 0x20) & ~w) | w;
    if ((special & 0x8080808080808080U) != 0) break;
  }
  while (i < s.size() && is_plain(s[i])) ++i;
  return i;
}

/** Returns: the short escape JSON.stringify uses for a character, or an empty view when it has none. */
[[nodiscard]] std::string_view short_escape(uint32_t c) {
  switch (c) {
    case '"': return "\\\"";
    case '\\': return "\\\\";
    case '\b': return "\\b";
    case '\f': return "\\f";
    case '\n': return "\\n";
    case '\r': return "\\r";
    case '\t': return "\\t";
    default: return {};
  }
}

/** Appends what JSON.stringify writes for a character that is not copied as is. */
void append_escaped(std::string& out, text::CodePoint cp) {
  if (const std::string_view e = short_escape(cp.cp); !e.empty()) {
    out.append(e);
  } else if (cp.cp == text::kInvalid) {
    out.append(kReplacement);  // as if the bytes were decoded first
  } else if (cp.cp < 0x20 || is_surrogate(cp.cp)) {
    out.append(std::format("\\u{:04x}", cp.cp));
  } else {
    text::append_wtf8(out, cp.cp);  // a surrogate pair split into two 3-byte sequences is joined
  }
}

/** Appends `s` as a JSON string literal, like JSON.stringify (lone surrogates as lowercase \\udxxx). */
void append_quoted(std::string& out, std::string_view s) {
  out.push_back('"');
  size_t run = 0;  // start of the bytes not yet copied
  size_t i = plain_end(s, 0);
  while (i < s.size()) {  // each pass consumes at least one byte
    const auto c = static_cast<uint8_t>(s[i]);
    const text::CodePoint cp = c < 0x80 ? text::CodePoint{c, 1} : text::next_wtf8(s, i);
    if (c < 0x80 || cp.cp == text::kInvalid || cp.len > 4 || is_surrogate(cp.cp)) {
      out.append(s.substr(run, i - run));
      append_escaped(out, cp);
      run = i + cp.len;
    }
    i = plain_end(s, i + cp.len);
  }
  out.append(s.substr(run)).push_back('"');
}

/** Appends a value that has no children (an empty array or object prints as [] or {}). */
void append_leaf(std::string& out, const Value& v) {
  if (v.is_string()) {
    append_quoted(out, v.str());
  } else if (v.is_number() && std::isfinite(v.num())) {
    out.append(text::js_number(v.num()));
  } else if (v.is_bool()) {
    out.append(v.boolean() ? "true" : "false");
  } else if (v.is_array() || v.is_object()) {
    out.append(v.is_array() ? "[]" : "{}");
  } else {
    out.append("null");  // null, NaN, Infinity; undefined array items also print null
  }
}

/** JSON.stringify with an explicit stack (rule 1); `pretty` indents by 2 like `JSON.stringify(v, null, 2)`. */
[[nodiscard]] std::optional<std::string> write(const Value& root, bool pretty) {
  if (root.is_undefined()) return std::nullopt;
  struct Frame {
    const Value* v;
    size_t next;  // next child to write
    bool any;     // a child was written
  };
  std::string out;
  std::vector<Frame> stack;
  const auto emit = [&](const Value& v) {
    const bool open = (v.is_array() && !v.arr().empty()) || (v.is_object() && !v.obj().empty());
    if (!open) return append_leaf(out, v);
    out.push_back(v.is_array() ? '[' : '{');
    stack.push_back({&v, 0, false});
  };
  emit(root);
  while (!stack.empty()) {  // each pass writes or skips one child, or closes one container
    Frame& f = stack.back();
    const bool is_arr = f.v->is_array();
    const size_t n = is_arr ? f.v->arr().size() : f.v->obj().size();
    while (!is_arr && f.next < n && f.v->obj()[f.next].second.is_undefined()) ++f.next;  // JSON leaves these out
    const size_t depth = stack.size();
    if (f.next == n) {
      if (f.any && pretty) out.append("\n").append(2 * (depth - 1), ' ');
      out.push_back(is_arr ? ']' : '}');
      stack.pop_back();
      continue;
    }
    if (f.any) out.push_back(',');
    if (pretty) out.append("\n").append(2 * depth, ' ');
    f.any = true;
    const Value& child = is_arr ? f.v->arr()[f.next] : f.v->obj()[f.next].second;
    if (!is_arr) {
      append_quoted(out, f.v->obj()[f.next].first);
      out.append(pretty ? ": " : ":");
    }
    ++f.next;
    emit(child);  // may push a frame: f is not used after this
  }
  return out;
}

/** JSON.parse as a state machine with an explicit stack of open containers. */
class Parser {
 public:
  explicit Parser(std::string_view s) : s_(s) {}

  /** Parses the whole input. */
  [[nodiscard]] Result<Value> run() {
    for (size_t step = 0; step <= s_.size(); ++step) {  // each pass consumes input, so the input size bounds it
      auto start = begin_value();
      if (!start) return std::unexpected(start.error());
      if (!*start) continue;  // a container opened: parse its first child
      auto root = finish_value(std::move(**start));
      if (!root) return std::unexpected(root.error());
      if (*root) return std::move(**root);
    }
    return error("parser made no progress");  // not reached
  }

 private:
  struct Frame {
    Value container;
    std::string key;  // key of the member whose value is being parsed
  };

  std::string_view s_;
  size_t i_ = 0;
  std::vector<Frame> stack_;

  [[nodiscard]] std::unexpected<Error> error(std::string_view what) const {
    return fail(std::format("JSON Parse error: {} at offset {}", what, i_));
  }
  void skip_ws() {
    while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\n' || s_[i_] == '\r')) ++i_;
  }
  [[nodiscard]] bool eat(char c) {
    if (i_ >= s_.size() || s_[i_] != c) return false;
    ++i_;
    return true;
  }

  /** Reads a scalar or an empty container (returned), or opens a container (nullopt). */
  [[nodiscard]] Result<std::optional<Value>> begin_value() {
    skip_ws();
    if (i_ >= s_.size()) return error("Unexpected EOF");
    const char c = s_[i_];
    if (c == '"') {
      auto s = string();
      if (!s) return std::unexpected(s.error());
      return Value(std::move(*s));
    }
    if (c != '[' && c != '{') return scalar();
    if (stack_.size() >= kMaxDepth) return error(std::format("nesting deeper than {}", kMaxDepth));
    ++i_;
    skip_ws();
    if (eat(c == '[' ? ']' : '}')) return c == '[' ? Value(Array{}) : Value(Object{});
    stack_.push_back({c == '[' ? Value(Array{}) : Value(Object{}), {}});
    if (c == '{') {
      auto k = member_key();
      if (!k) return std::unexpected(k.error());
      stack_.back().key = std::move(*k);
    }
    return std::nullopt;
  }

  /** Attaches a finished value to its parents; returns the root at the end of the input, nullopt after a comma. */
  [[nodiscard]] Result<std::optional<Value>> finish_value(Value v) {
    for (size_t step = 0; step <= s_.size(); ++step) {  // each pass consumes a separator or a closer
      if (stack_.empty()) {
        skip_ws();
        if (i_ != s_.size()) return error("Unexpected content after the value");
        return v;
      }
      auto up = attach(std::move(v));
      if (!up || !*up) return up;  // an error, or a separator: parse the next child
      v = std::move(**up);
    }
    return error("parser made no progress");  // not reached
  }

  /** Adds a finished value to the open container; returns the container if it closed, nullopt after a comma. */
  [[nodiscard]] Result<std::optional<Value>> attach(Value v) {
    Frame& f = stack_.back();
    skip_ws();
    if (Array* a = f.container.mutable_arr()) {
      a->push_back(std::move(v));
      if (eat(',')) return std::nullopt;
      if (!eat(']')) return error("Expected ',' or ']'");
    } else if (Object* o = f.container.mutable_obj()) {
      o->emplace_back(std::move(f.key), std::move(v));
      if (eat(',')) {
        auto k = member_key();
        if (!k) return std::unexpected(k.error());
        f.key = std::move(*k);
        return std::nullopt;
      }
      if (!eat('}')) return error("Expected ',' or '}'");
      finish_object(*o);
    }
    Value done = std::move(f.container);
    stack_.pop_back();
    return done;
  }

  /** Reads `"key" :`. */
  [[nodiscard]] Result<std::string> member_key() {
    skip_ws();
    if (i_ >= s_.size() || s_[i_] != '"') return error("Expected a property name");
    auto k = string();
    if (!k) return k;
    skip_ws();
    if (!eat(':')) return error("Expected ':' after a property name");
    return k;
  }

  /** Reads a string literal (at its opening quote). */
  [[nodiscard]] Result<std::string> string() {
    ++i_;
    std::string out;
    size_t run = i_;  // start of the bytes not yet copied
    for (i_ = plain_end(s_, i_); i_ < s_.size(); i_ = plain_end(s_, i_)) {  // each pass consumes at least one byte
      const auto c = static_cast<uint8_t>(s_[i_]);
      if (c < 0x20) return error("Unterminated string");
      const bool quote = c == '"' || c == '\\';
      const text::CodePoint cp = quote ? text::CodePoint{c, 1} : text::next_wtf8(s_, i_);
      if (!quote && cp.cp != text::kInvalid && cp.len <= 4 && !is_surrogate(cp.cp)) {
        i_ += cp.len;  // valid UTF-8: copied with its run
        continue;
      }
      out.append(s_.substr(run, i_ - run));
      i_ += cp.len;
      if (c == '"') return out;
      if (c == '\\') {
        if (auto e = escape(out); !e) return std::unexpected(e.error());
      } else {
        // Invalid bytes become U+FFFD, as if the bytes were decoded first; surrogates pair with a neighbor if they can.
        text::append_wtf8(out, cp.cp == text::kInvalid ? 0xFFFD : cp.cp);
      }
      run = i_;
    }
    return error("Unterminated string");
  }

  /** Reads one escape (after its backslash) into `out`. */
  [[nodiscard]] Result<void> escape(std::string& out) {
    if (i_ >= s_.size()) return error("Unterminated string");
    const char c = s_[i_++];
    constexpr std::string_view from = "\"\\/bfnrt";
    constexpr std::string_view to = "\"\\/\b\f\n\r\t";
    if (const size_t k = from.find(c); k != std::string_view::npos) {
      out.push_back(to[k]);
      return {};
    }
    if (c != 'u') return error("Invalid escape");
    uint32_t cp = 0;
    for (size_t k = 0; k < 4; ++k, ++i_) {
      const int d = hex_digit(i_ < s_.size() ? s_[i_] : '\0');
      if (d < 0) return error("Invalid \\u escape");
      cp = cp * 16 + static_cast<uint32_t>(d);
    }
    text::append_wtf8(out, cp);
    return {};
  }

  /** Reads true, false, null or a number. */
  [[nodiscard]] Result<std::optional<Value>> scalar() {
    constexpr std::array<std::string_view, 3> words = {"true", "false", "null"};
    for (size_t k = 0; k < words.size(); ++k) {
      if (s_.substr(i_).starts_with(words.at(k))) {
        i_ += words.at(k).size();
        return k == 2 ? Value(nullptr) : Value(k == 0);
      }
    }
    const size_t start = i_;
    const auto digits = [this] {
      const size_t from = i_;
      while (i_ < s_.size() && is_digit(s_[i_])) ++i_;
      return i_ > from;
    };
    static_cast<void>(eat('-'));  // optional sign
    if (!eat('0') && !digits()) return error("Unrecognized token");
    if (eat('.') && !digits()) return error("Expected digits after '.'");
    if (eat('e') || eat('E')) {
      if (!eat('+')) static_cast<void>(eat('-'));  // optional sign
      if (!digits()) return error("Expected digits in the exponent");
    }
    return Value(to_double(s_.substr(start, i_ - start)));
  }

  /** Converts a valid JSON number with correct rounding; out of range gives ±Infinity or ±0, like JS. */
  [[nodiscard]] static double to_double(std::string_view tok) {
    double d = 0;
    const auto r = std::from_chars(tok.data(), std::to_address(tok.end()), d);
    if (r.ec != std::errc::result_out_of_range) return d;
    const bool neg = tok.starts_with('-');
    const size_t e = std::min(tok.find_first_of("eE"), tok.size());
    const std::string_view mant = tok.substr(neg ? 1 : 0, e - (neg ? 1 : 0));
    const std::string_view exp_text = tok.substr(std::min(e + 1, tok.size()));
    int64_t exp = 0;  // saturates: any exponent past 10^15 is far out of range either way
    for (const char c : exp_text) {
      if (is_digit(c)) exp = std::min<int64_t>(exp * 10 + (c - '0'), 1'000'000'000'000'000);
    }
    if (exp_text.starts_with('-')) exp = -exp;
    // The decimal exponent of the first significant digit decides overflow (> 0) or underflow.
    const auto dot = static_cast<int64_t>(std::min(mant.find('.'), mant.size()));
    const auto lead = static_cast<int64_t>(std::min(mant.find_first_not_of("0."), mant.size()));
    const int64_t pos = exp + (lead < dot ? dot - lead - 1 : dot - lead);
    const bool zero = lead == static_cast<int64_t>(mant.size());  // all digits are 0
    const double mag = pos > 0 && !zero ? std::numeric_limits<double>::infinity() : 0.0;
    return neg ? -mag : mag;
  }
};

}  // namespace

Value::Value(const Value& other) {
  // Copies level by level with an explicit stack (rule 1). Each destination vector is reserved before it is
  // filled, so pointers to its items stay valid.
  std::vector<std::pair<const Value*, Value*>> todo{{&other, this}};
  while (!todo.empty()) {  // each pass copies one node of `other`
    const auto [src, dst] = todo.back();
    todo.pop_back();
    if (src->is_array()) {
      Array& out = dst->v_.emplace<Array>();
      out.reserve(src->arr().size());
      for (const Value& x : src->arr()) todo.emplace_back(&x, &out.emplace_back());
    } else if (src->is_object()) {
      Object& out = dst->v_.emplace<Object>();
      out.reserve(src->obj().size());
      for (const auto& [k, x] : src->obj()) todo.emplace_back(&x, &out.emplace_back(k, Value()).second);
    } else if (src->is_string()) {
      dst->v_.emplace<std::string>(src->str());
    } else if (src->is_number()) {
      dst->v_.emplace<double>(src->num());
    } else if (src->is_bool()) {
      dst->v_.emplace<bool>(src->boolean());
    } else if (src->is_null()) {
      dst->v_.emplace<std::nullptr_t>();
    }  // undefined: dst already is
  }
}

Value& Value::operator=(const Value& other) {
  if (this != &other) *this = Value(other);
  return *this;
}

Value::~Value() {
  if (!has_nested()) return;  // leaves and flat containers: default member destruction recurses one level at most
  // Nested containers move to a local queue, level by level, and die with it at the end of this scope. Each one
  // has no nested children left by then, so native depth stays at 2 for any nesting depth (rule 1).
  std::deque<Value> parts;
  take_nested(parts);
  for (size_t i = 0; i < parts.size(); ++i) parts[i].take_nested(parts);  // ends: each container is queued once
}

bool Value::has_nested() const {
  const auto nested = [](const Value& v) { return !v.arr().empty() || !v.obj().empty(); };
  const auto nested_member = [&](const Member& m) { return nested(m.second); };
  return std::ranges::any_of(arr(), nested) || std::ranges::any_of(obj(), nested_member);
}

void Value::take_nested(std::deque<Value>& out) {
  const auto nested = [](const Value& v) { return !v.arr().empty() || !v.obj().empty(); };
  if (Array* a = mutable_arr()) {
    for (Value& x : *a) {
      if (nested(x)) out.push_back(std::move(x));
    }
  } else if (Object* o = mutable_obj()) {
    for (Member& m : *o) {
      if (nested(m.second)) out.push_back(std::move(m.second));
    }
  }
}

bool Value::truthy() const {
  switch (kind()) {
    case Kind::boolean: return boolean();
    case Kind::number: return num() != 0 && !std::isnan(num());
    case Kind::string: return !str().empty();
    case Kind::array:
    case Kind::object: return true;
    default: return false;  // undefined, null
  }
}

std::string_view Value::str() const {
  const auto* s = std::get_if<std::string>(&v_);
  return s ? std::string_view(*s) : std::string_view();
}

double Value::num() const {
  const auto* n = std::get_if<double>(&v_);
  return n ? *n : std::nan("");
}

bool Value::boolean() const {
  const auto* b = std::get_if<bool>(&v_);
  return b && *b;
}

const Array& Value::arr() const {
  const auto* a = std::get_if<Array>(&v_);
  return a ? *a : kNoItems;
}

const Object& Value::obj() const {
  const auto* o = std::get_if<Object>(&v_);
  return o ? *o : kNoMembers;
}

const Value& Value::operator[](std::string_view key) const {
  const Object& o = obj();
  const auto it = std::ranges::find(o, key, &Member::first);
  return it == o.end() ? kUndefined : it->second;
}

const Value& Value::operator[](size_t i) const { return i < arr().size() ? arr()[i] : kUndefined; }

bool Value::has(std::string_view key) const { return std::ranges::find(obj(), key, &Member::first) != obj().end(); }

void set(Object& o, std::string_view key, Value value) {
  if (const auto it = std::ranges::find(o, key, &Member::first); it != o.end()) {
    it->second = std::move(value);
    return;
  }
  auto pos = o.end();
  if (const auto idx = array_index(key)) {  // integer-like keys stay in front, in ascending order
    const uint32_t n = *idx;
    pos = std::ranges::find_if(o, [n](const Member& m) { return array_index(m.first).value_or(UINT32_MAX) > n; });
  }
  o.emplace(pos, std::string(key), std::move(value));
}

void remove(Object& o, std::string_view key) {
  const auto it = std::ranges::find(o, key, &Member::first);
  if (it != o.end()) o.erase(it);
}

Value object(std::initializer_list<std::pair<std::string_view, Value>> members) {
  Object o;
  o.reserve(members.size());
  for (const auto& [k, x] : members) set(o, k, x);
  return o;
}

Result<Value> parse(std::string_view text) { return Parser(text).run(); }

std::optional<std::string> stringify(const Value& v) { return write(v, false); }

std::optional<std::string> stringify_pretty(const Value& v) { return write(v, true); }

std::string quote(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 2);
  append_quoted(out, s);
  return out;
}

}  // namespace tdb::json
