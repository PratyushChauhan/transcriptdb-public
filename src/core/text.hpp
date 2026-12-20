#pragma once
// JavaScript runtime text behaviors (Buffer, TextDecoder, Number, Date, sort, localeCompare) that the archive's
// bytes depend on. See "Text" in docs/cpp-port.md. Strings are UTF-8; JS strings are WTF-8 (UTF-8 that can also
// hold lone surrogates, encoded as 3 bytes; a surrogate pair is always one 4-byte sequence).

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tdb::text {

/** UTF-16 code units, as in a JavaScript string. */
using U16 = std::vector<uint16_t>;

/** CodePoint::cp of an invalid byte sequence. */
inline constexpr uint32_t kInvalid = 0xFFFFFFFF;

/** One decoding step: a code point (or kInvalid) and the number of bytes it used. */
struct CodePoint {
  uint32_t cp;
  size_t len;
};

/**
 * Decodes the code point at byte `i` of a WTF-8 string. An encoded surrogate pair (two 3-byte sequences) is
 * joined into one code point; an invalid sequence gives kInvalid and the length of its maximal subpart (WHATWG).
 *
 * Args:
 *   s: The string.
 *   i: Byte offset, below s.size() (else kInvalid with len 1).
 *
 * Returns:
 *   The code point (a lone surrogate stays a surrogate) and its length in bytes (1-6).
 */
[[nodiscard]] CodePoint next_wtf8(std::string_view s, size_t i);

/**
 * Appends a code point or lone surrogate to a WTF-8 string. A low surrogate right after a high one is joined
 * into one 4-byte sequence, as JavaScript string concatenation pairs them.
 *
 * Args:
 *   out: The string to extend.
 *   cp: A code point up to U+10FFFF.
 */
void append_wtf8(std::string& out, uint32_t cp);

/**
 * Checks strict UTF-8, like node:buffer `isUtf8` (no overlongs, no encoded surrogates, max U+10FFFF).
 *
 * Args:
 *   bytes: Bytes to check.
 *
 * Returns:
 *   True when every byte belongs to a valid sequence (an empty input is valid).
 */
[[nodiscard]] bool is_utf8(std::string_view bytes);

/**
 * Decodes bytes like `Buffer.toString('utf8')` (WHATWG: each maximal invalid subpart becomes U+FFFD).
 *
 * Args:
 *   bytes: Bytes to decode.
 *   strip_bom: Drop one leading U+FEFF, like `TextDecoder.decode` (Buffer.toString keeps it).
 *
 * Returns:
 *   Valid UTF-8.
 */
[[nodiscard]] std::string decode_utf8(std::string_view bytes, bool strip_bom = false);

/**
 * Converts a WTF-8 string to UTF-16 code units. Invalid bytes become U+FFFD (WHATWG maximal subparts).
 *
 * Args:
 *   wtf8: The string.
 *
 * Returns:
 *   Its UTF-16 code units.
 */
[[nodiscard]] U16 to_u16(std::string_view wtf8);

/**
 * Converts UTF-16 code units to WTF-8 (lone surrogates are kept as 3-byte sequences).
 *
 * Args:
 *   units: UTF-16 code units.
 *
 * Returns:
 *   The WTF-8 string.
 */
[[nodiscard]] std::string from_u16(std::span<const uint16_t> units);

/**
 * Encodes a JS string as UTF-8 like `Buffer.from(string)`: lone surrogates become U+FFFD (EF BF BD).
 *
 * Args:
 *   wtf8: The string.
 *
 * Returns:
 *   Valid UTF-8.
 */
[[nodiscard]] std::string to_utf8(std::string_view wtf8);

/**
 * Maps each byte to one code unit, like `Buffer.from(b).toString('latin1')`.
 *
 * Args:
 *   bytes: Any bytes.
 *
 * Returns:
 *   One code unit (0-255) per byte.
 */
[[nodiscard]] U16 latin1_to_u16(std::string_view bytes);

/**
 * Keeps the low byte of each code unit, like `Buffer.from(s, 'latin1')`.
 *
 * Args:
 *   units: UTF-16 code units.
 *
 * Returns:
 *   One byte per code unit.
 */
[[nodiscard]] std::string u16_to_latin1(std::span<const uint16_t> units);

/**
 * Encodes bytes as padded base64, like `toString('base64')`.
 *
 * Args:
 *   bytes: Any bytes.
 *
 * Returns:
 *   Base64 text with `=` padding.
 */
[[nodiscard]] std::string base64_encode(std::string_view bytes);

/**
 * Encodes bytes as base64url without padding, like `toString('base64url')`.
 *
 * Args:
 *   bytes: Any bytes.
 *
 * Returns:
 *   Base64url text.
 */
[[nodiscard]] std::string base64url_encode(std::string_view bytes);

/**
 * Decodes base64 leniently, like Bun's `Buffer.from(s, 'base64')`: accepts both alphabets, skips other
 * characters, stops at the first `=`, drops a lone trailing character. Non-ASCII characters count as the low
 * byte of their UTF-16 code unit (so U+0141 reads as `A`).
 *
 * Args:
 *   text: A WTF-8 string.
 *
 * Returns:
 *   The decoded bytes.
 */
[[nodiscard]] std::string base64_decode(std::string_view text);

/**
 * Encodes bytes as lowercase hex, like `toString('hex')`.
 *
 * Args:
 *   bytes: Any bytes.
 *
 * Returns:
 *   Two hex digits per byte.
 */
[[nodiscard]] std::string hex_encode(std::string_view bytes);

/**
 * Decodes hex like `Buffer.from(s, 'hex')`: stops at the first pair that is not hex; an odd last digit is dropped.
 * Non-ASCII characters count as the low byte of their UTF-16 code unit.
 *
 * Args:
 *   text: A WTF-8 string.
 *
 * Returns:
 *   The decoded bytes.
 */
[[nodiscard]] std::string hex_decode(std::string_view text);

/**
 * Formats a number like `String(n)` (ECMAScript Number::toString: shortest round-trip digits).
 *
 * Args:
 *   v: Any double.
 *
 * Returns:
 *   For example `0.1`, `1e+21`, `1.5e-7`, `-5`, `0` (also for -0), `NaN`, `-Infinity`.
 */
[[nodiscard]] std::string js_number(double v);

/**
 * Tells whether a code point is in the JS `\s` set (white space and line terminators), which `trim()` and
 * `Number()` strip.
 *
 * Args:
 *   cp: A code point, a lone surrogate or kInvalid.
 *
 * Returns:
 *   True for U+0009-000D, U+0020, U+00A0, U+1680, U+2000-200A, U+2028, U+2029, U+202F, U+205F, U+3000 and U+FEFF.
 */
[[nodiscard]] bool js_space(uint32_t cp);

/**
 * Removes js_space code points at both ends, like `String.prototype.trim`.
 *
 * Args:
 *   s: A WTF-8 string (invalid bytes are kept).
 *
 * Returns:
 *   The trimmed part of `s`. It points into `s`, so `s` must outlive it.
 */
[[nodiscard]] std::string_view js_trim(std::string_view s);

/**
 * Converts a string like `Number(s)` (StringToNumber): js_trim first, then "" is 0, `[+-]Infinity`, 0x/0o/0b
 * without a sign, else a StrDecimalLiteral (`5.`, `.5`, `1e3`), rounded like JSON.parse (1e400 is Infinity).
 * Radix literals above 2^53 can differ from JS in the last bits.
 *
 * Args:
 *   raw: A WTF-8 string.
 *
 * Returns:
 *   The number, or NaN when `raw` is not a numeric literal.
 */
[[nodiscard]] double string_to_number(std::string_view raw);

/**
 * Parses a date like Bun's `Date.parse` for the ISO forms: `YYYY`, `YYYY-MM`, `YYYY-MM-DD` (or `±YYYYYY`), then
 * optionally `T`/`t`/space `HH:mm[:ss[.fff…]]`, then `Z`/`z`, `±HH:mm`, `±HHmm` or nothing (date-time = local time,
 * date-only = UTC; date-only may also end in `Z`). The space and date-only `Z` forms come from Bun's legacy parser,
 * which guesses a century for years 0-99: those give nullopt here. Day 1-31 rolls over in short months.
 * Fractions: the first 3 digits are ms (truncated); past 9 digits Bun first skips up to (digits - 9) leading zeros.
 * Anything after a NUL is ignored. Other forms (`Jan 2, 2024`, `2024/01/02`, leading spaces) give nullopt;
 * Bun's legacy parser accepts some of them.
 *
 * Args:
 *   s: The date string.
 *
 * Returns:
 *   Milliseconds since the epoch, or nullopt where Date.parse gives NaN (and for the legacy forms above).
 */
[[nodiscard]] std::optional<double> js_date_parse(std::string_view s);

/**
 * Formats a time like `new Date(ms).toISOString()` (`YYYY-MM-DDTHH:mm:ss.sssZ`, `±YYYYYY` outside 0-9999).
 *
 * Args:
 *   ms: Milliseconds since the epoch; fractions are truncated toward zero like `new Date`.
 *
 * Returns:
 *   The ISO string, or nullopt where toISOString throws (NaN, Infinity, |ms| > 8.64e15).
 */
[[nodiscard]] std::optional<std::string> iso_string(double ms);

/**
 * Compares two WTF-8 strings in UTF-16 code unit order (default `Array.prototype.sort`, `<` on strings).
 *
 * Args:
 *   a: First string.
 *   b: Second string.
 *
 * Returns:
 *   Negative, zero or positive.
 */
[[nodiscard]] int code_unit_compare(std::string_view a, std::string_view b);

/**
 * Compares like Bun's `a.localeCompare(b)` (ICU root collation, tertiary strength; Bun uses en-US whatever LANG
 * says). Exact for ASCII: controls are ignored, punctuation < digits < letters, case only breaks ties (lowercase
 * first). Strings with non-ASCII characters fall back to code_unit_compare (differs from ICU, e.g. `é` sorts after
 * `f` here and before it in Bun).
 *
 * Args:
 *   a: First string.
 *   b: Second string.
 *
 * Returns:
 *   -1, 0 or 1.
 */
[[nodiscard]] int locale_compare(std::string_view a, std::string_view b);

}  // namespace tdb::text
