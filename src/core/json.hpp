#pragma once
// JavaScript-compatible JSON values, JSON.parse and JSON.stringify. See "JSON" in docs/cpp-port.md.
// Strings are WTF-8. Objects keep JS property order: integer-like keys first (ascending), then insertion order.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "core/common.hpp"

namespace tdb::json {

/** The JavaScript `undefined` value. */
struct Undefined {};

class Value;
using Array = std::vector<Value>;
using Member = std::pair<std::string, Value>;
using Object = std::vector<Member>;

/** Deepest nesting `parse` accepts (Bun has no fixed limit; real transcripts nest < 100 levels). */
inline constexpr size_t kMaxDepth = 10000;

/**
 * A JavaScript value that JSON can hold, plus `undefined`. Constructors are implicit, so values read like JS
 * literals. Copying and destroying use explicit stacks (no recursion, any depth).
 */
class Value {
 public:
  enum class Kind : uint8_t { undefined, null, boolean, number, string, array, object };

  Value() = default;
  Value(Undefined /*unused*/) {}
  Value(std::nullptr_t /*unused*/) : v_(std::in_place_type<std::nullptr_t>) {}
  Value(bool b) : v_(std::in_place_type<bool>, b) {}
  Value(double n) : v_(std::in_place_type<double>, n) {}
  /** Integers become doubles, as in JS (beyond 2^53 they round). */
  template <class T>
    requires(std::is_integral_v<T> && !std::is_same_v<T, bool>)
  Value(T n) : v_(std::in_place_type<double>, static_cast<double>(n)) {}
  Value(std::string s) : v_(std::in_place_type<std::string>, std::move(s)) {}
  Value(std::string_view s) : v_(std::in_place_type<std::string>, s) {}
  Value(const char* s) : v_(std::in_place_type<std::string>, s) {}
  Value(Array a) : v_(std::in_place_type<Array>, std::move(a)) {}
  /** Takes members as given; build with object() or set() to get JS key order and unique keys. */
  Value(Object o) : v_(std::in_place_type<Object>, std::move(o)) {}

  Value(const Value& other);
  Value(Value&& other) noexcept = default;
  Value& operator=(const Value& other);
  Value& operator=(Value&& other) noexcept = default;
  ~Value();

  /** Returns: the kind of value (null is its own kind here, unlike `typeof`). */
  [[nodiscard]] Kind kind() const { return static_cast<Kind>(v_.index()); }
  /** Returns: true for undefined. */
  [[nodiscard]] bool is_undefined() const { return kind() == Kind::undefined; }
  /** Returns: true for null. */
  [[nodiscard]] bool is_null() const { return kind() == Kind::null; }
  /** Returns: true for null and undefined (JS `v == null`). */
  [[nodiscard]] bool is_nullish() const { return kind() <= Kind::null; }
  /** Returns: true for a boolean. */
  [[nodiscard]] bool is_bool() const { return kind() == Kind::boolean; }
  /** Returns: true for a number (also NaN and Infinity). */
  [[nodiscard]] bool is_number() const { return kind() == Kind::number; }
  /** Returns: true for a string. */
  [[nodiscard]] bool is_string() const { return kind() == Kind::string; }
  /** Returns: true for an array. */
  [[nodiscard]] bool is_array() const { return kind() == Kind::array; }
  /** Returns: true for an object. */
  [[nodiscard]] bool is_object() const { return kind() == Kind::object; }

  /** Returns: JS ToBoolean (false for undefined, null, false, 0, -0, NaN and ""). */
  [[nodiscard]] bool truthy() const;
  /** Returns: the WTF-8 string, or an empty view when the value is not a string. */
  [[nodiscard]] std::string_view str() const;
  /** Returns: the number, or NaN when the value is not a number. */
  [[nodiscard]] double num() const;
  /** Returns: the boolean, or false when the value is not a boolean. */
  [[nodiscard]] bool boolean() const;
  /** Returns: the array items, or an empty array when the value is not an array. */
  [[nodiscard]] const Array& arr() const;
  /** Returns: the object members in JS order, or an empty list when the value is not an object. */
  [[nodiscard]] const Object& obj() const;
  /** Returns: write access to the array items, or nullptr when the value is not an array. */
  [[nodiscard]] Array* mutable_arr() { return std::get_if<Array>(&v_); }
  /** Returns: write access to the members (add keys with set() to keep JS order), or nullptr for a non-object. */
  [[nodiscard]] Object* mutable_obj() { return std::get_if<Object>(&v_); }

  /**
   * Reads a property, like `v[key]`.
   *
   * Args:
   *   key: Property name.
   *
   * Returns:
   *   The value, or undefined when the key is missing or this is not an object.
   */
  [[nodiscard]] const Value& operator[](std::string_view key) const;

  /**
   * Reads an array item, like `v[i]`.
   *
   * Args:
   *   i: Index.
   *
   * Returns:
   *   The item, or undefined when out of range or this is not an array.
   */
  [[nodiscard]] const Value& operator[](size_t i) const;

  /**
   * Checks for an own property (also one whose value is undefined), like `Object.hasOwn(v, key)`.
   *
   * Args:
   *   key: Property name.
   *
   * Returns:
   *   Whether this is an object with that key.
   */
  [[nodiscard]] bool has(std::string_view key) const;

 private:
  using Variant = std::variant<Undefined, std::nullptr_t, bool, double, std::string, Array, Object>;
  /** Returns: whether an item or member is a non-empty array or object (destruction would recurse into it). */
  [[nodiscard]] bool has_nested() const;
  /** Moves each item or member that is a non-empty array or object to `out`, for ~Value's queue. */
  void take_nested(std::deque<Value>& out);

  Variant v_;
};

/**
 * Assigns a property like `o[key] = value`: an existing key keeps its position; a new integer-like key goes to its
 * numeric position, any other new key to the end.
 *
 * Args:
 *   o: The object's members.
 *   key: Property name.
 *   value: New value (undefined is stored, and JSON.stringify leaves it out).
 */
void set(Object& o, std::string_view key, Value value);

/**
 * Deletes a property, like `delete o[key]` (a missing key is no error). Named remove, not erase, so that ADL does
 * not pick std::erase for an Object.
 *
 * Args:
 *   o: The object's members.
 *   key: Property name.
 */
void remove(Object& o, std::string_view key);

/**
 * Builds an object with assignment semantics (JS `{a: 1, b: 2}`: a repeated key keeps the first position and the
 * last value, integer-like keys sort first).
 *
 * Args:
 *   members: Key and value pairs in source order.
 *
 * Returns:
 *   The object.
 */
[[nodiscard]] Value object(std::initializer_list<std::pair<std::string_view, Value>> members);

/**
 * Parses JSON exactly like `JSON.parse`. Invalid UTF-8 inside strings becomes U+FFFD; a leading BOM is a syntax
 * error. For raw bytes, call text::decode_utf8 first, as JS code decodes before it parses (encoded surrogates are
 * invalid UTF-8 but valid WTF-8, so only decoding turns them into U+FFFD).
 *
 * Args:
 *   text: WTF-8 (or UTF-8) JSON text.
 *
 * Returns:
 *   The value, or an error naming the byte offset (also for nesting deeper than kMaxDepth).
 */
[[nodiscard]] Result<Value> parse(std::string_view text);

/**
 * Serializes like `JSON.stringify(v)`.
 *
 * Args:
 *   v: The value.
 *
 * Returns:
 *   The JSON text (WTF-8; lone surrogates are escaped, so it is valid UTF-8), or nullopt where JS returns undefined
 *   (v is undefined).
 */
[[nodiscard]] std::optional<std::string> stringify(const Value& v);

/**
 * Serializes like `JSON.stringify(v, null, 2)` (config files).
 *
 * Args:
 *   v: The value.
 *
 * Returns:
 *   The indented JSON text, or nullopt when v is undefined.
 */
[[nodiscard]] std::optional<std::string> stringify_pretty(const Value& v);

/**
 * Reads a key as an array index (canonical decimal below 2^32 - 1). JS lists such keys first, in ascending order.
 *
 * Args:
 *   k: An object key.
 *
 * Returns:
 *   The index, or nullopt when the key is not integer-like.
 */
[[nodiscard]] std::optional<uint32_t> array_index(std::string_view k);

/**
 * Quotes a string like `JSON.stringify(s)`.
 *
 * Args:
 *   s: A WTF-8 string.
 *
 * Returns:
 *   The JSON string literal, with quotes.
 */
[[nodiscard]] std::string quote(std::string_view s);

}  // namespace tdb::json
