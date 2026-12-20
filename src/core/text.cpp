#include "core/text.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <ctime>
#include <format>
#include <iterator>
#include <limits>
#include <memory>
#include <utility>

#include "core/json.hpp"

namespace tdb::text {
namespace {

constexpr int64_t kMsPerDay = 86'400'000;
constexpr double kMaxTime = 8.64e15;  // ECMAScript time value limit (TimeClip)

[[nodiscard]] uint8_t byte_at(std::string_view s, size_t i) { return static_cast<uint8_t>(s[i]); }
[[nodiscard]] bool is_high(uint32_t cp) { return cp >= 0xD800 && cp <= 0xDBFF; }
[[nodiscard]] bool is_low(uint32_t cp) { return cp >= 0xDC00 && cp <= 0xDFFF; }

/** Returns the offset of the first non-ASCII byte at or after i (s.size() if none), 8 bytes at a time. */
[[nodiscard]] size_t ascii_end(std::string_view s, size_t i) {
  for (; i + 8 <= s.size(); i += 8) {
    uint64_t word = 0;
    std::memcpy(&word, s.substr(i, 8).data(), sizeof word);
    if ((word & 0x8080808080808080U) != 0) break;
  }
  while (i < s.size() && byte_at(s, i) < 0x80) ++i;
  return i;
}

[[nodiscard]] bool is_ascii(std::string_view s) { return ascii_end(s, 0) == s.size(); }

/**
 * One step of the WHATWG UTF-8 decoder.
 *
 * Args:
 *   s: Bytes.
 *   i: Offset of the step, below s.size().
 *   surrogates: Accept encoded surrogates (ED A0..BF xx), as WTF-8 does.
 *
 * Returns:
 *   The code point, or kInvalid with the length of the maximal invalid subpart.
 */
[[nodiscard]] CodePoint decode_at(std::string_view s, size_t i, bool surrogates) {
  const uint8_t b0 = byte_at(s, i);
  if (b0 < 0x80) return {b0, 1};
  if (b0 < 0xC2 || b0 > 0xF4) return {kInvalid, 1};
  const size_t need = b0 < 0xE0 ? 1 : (b0 < 0xF0 ? 2 : 3);  // continuation bytes
  uint32_t cp = b0 & (0x3FU >> need);
  // The second byte's range rules out overlongs (E0, F0), surrogates (ED) and code points past U+10FFFF (F4).
  uint8_t lo = b0 == 0xE0 ? 0xA0 : (b0 == 0xF0 ? 0x90 : 0x80);
  uint8_t hi = b0 == 0xF4 ? 0x8F : (b0 == 0xED && !surrogates ? 0x9F : 0xBF);
  for (size_t k = 1; k <= need; ++k) {
    if (i + k >= s.size()) return {kInvalid, k};
    const uint8_t b = byte_at(s, i + k);
    if (b < lo || b > hi) return {kInvalid, k};
    lo = 0x80;
    hi = 0xBF;
    cp = (cp << 6U) | (b & 0x3FU);
  }
  return {cp, need + 1};
}

/** Appends a code point as UTF-8 bytes (surrogates as 3 bytes, no pairing). */
void put_utf8(std::string& out, uint32_t cp) {
  if (cp < 0x80) {
    out.push_back(static_cast<char>(cp));
    return;
  }
  const size_t tail = cp < 0x800 ? 1 : (cp < 0x10000 ? 2 : 3);  // continuation bytes
  constexpr std::array<uint32_t, 4> kLead = {0, 0xC0, 0xE0, 0xF0};
  out.push_back(static_cast<char>(kLead.at(tail) | (cp >> (6 * tail))));
  for (size_t k = tail; k > 0; --k) out.push_back(static_cast<char>(0x80U | ((cp >> (6 * (k - 1))) & 0x3FU)));
}

/**
 * Replaces each invalid subpart with U+FFFD.
 *
 * Args:
 *   s: Bytes.
 *   wtf8: Read s as WTF-8 (lone surrogates become U+FFFD, a pair split into two 3-byte sequences is joined);
 *     else encoded surrogates are invalid bytes, as in UTF-8.
 *
 * Returns:
 *   Valid UTF-8.
 */
[[nodiscard]] std::string replace_invalid(std::string_view s, bool wtf8) {
  std::string out;
  size_t run = 0;  // start of the bytes not yet copied
  size_t i = ascii_end(s, 0);
  while (i < s.size()) {  // each pass consumes at least one byte
    const CodePoint c = wtf8 ? next_wtf8(s, i) : decode_at(s, i, false);
    if (c.cp == kInvalid || is_high(c.cp) || is_low(c.cp) || c.len > 4) {
      out.append(s.substr(run, i - run));
      put_utf8(out, c.len > 4 ? c.cp : 0xFFFD);
      run = i + c.len;
    }
    i = ascii_end(s, i + c.len);
  }
  return out.append(s.substr(run));
}

/** Base64 digit values for both alphabets (-1 = not a digit). */
constexpr std::array<int8_t, 256> kSextet = [] {
  std::array<int8_t, 256> t{};
  t.fill(-1);
  constexpr std::string_view digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  for (size_t i = 0; i < digits.size(); ++i) t.at(static_cast<uint8_t>(digits[i])) = static_cast<int8_t>(i);
  t.at('-') = 62;
  t.at('_') = 63;
  return t;
}();

[[nodiscard]] int hex_value(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

/** Appends the first `count` bytes of a 24-bit group. */
void put_group(std::string& out, uint32_t group, size_t count) {
  for (size_t k = 0; k < count; ++k) out.push_back(static_cast<char>(group >> (16 - 8 * k)));
}

/** Base64 with the given alphabet; `pad` adds `=` to a multiple of 4. */
[[nodiscard]] std::string base64(std::string_view bytes, std::string_view alphabet, bool pad) {
  std::string out;
  out.reserve((bytes.size() + 2) / 3 * 4);
  for (size_t i = 0; i < bytes.size(); i += 3) {
    const size_t n = std::min<size_t>(3, bytes.size() - i);
    uint32_t v = static_cast<uint32_t>(byte_at(bytes, i)) << 16U;
    if (n > 1) v |= static_cast<uint32_t>(byte_at(bytes, i + 1)) << 8U;
    if (n > 2) v |= byte_at(bytes, i + 2);
    for (size_t k = 0; k <= n; ++k) out.push_back(alphabet[(v >> (18 - 6 * k)) & 0x3FU]);
    if (pad) out.append(3 - n, '=');
  }
  return out;
}

/** Bun decodes base64 and hex from the low byte of each UTF-16 unit; ASCII input needs no conversion. */
[[nodiscard]] std::string latin1_view(std::string_view text) {
  return is_ascii(text) ? std::string(text) : u16_to_latin1(to_u16(text));
}

/** Days since 1970-01-01 of a proleptic Gregorian date (H. Hinnant's algorithm; month 1-12, any day). */
[[nodiscard]] int64_t days_from_civil(int64_t y, int64_t m, int64_t d) {
  y -= m <= 2 ? 1 : 0;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const int64_t yoe = y - era * 400;
  const int64_t doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
  return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

struct Civil {
  int64_t y;
  int64_t m;
  int64_t d;
};

/** Inverse of days_from_civil. */
[[nodiscard]] Civil civil_from_days(int64_t z) {
  z += 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const int64_t doe = z - era * 146097;
  const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const int64_t mp = (5 * doy + 2) / 153;
  const int64_t m = mp < 10 ? mp + 3 : mp - 9;
  return {yoe + era * 400 + (m <= 2 ? 1 : 0), m, doy - (153 * mp + 2) / 5 + 1};
}

/** Local time minus UTC, in ms, at a UTC instant (C library time zone rules, which read TZ). */
[[nodiscard]] int64_t local_offset_ms(int64_t utc_ms) {
  // Floor to whole seconds (C time_t); the range is bounded by kMaxTime plus a day, so it fits.
  std::time_t t = static_cast<std::time_t>(utc_ms >= 0 ? utc_ms / 1000 : (utc_ms - 999) / 1000);
  std::tm tm{};
  for (int attempt = 0; attempt < 2; ++attempt) {
#ifdef _WIN32  // Windows has localtime_s (argument order differs from C11's) instead of POSIX localtime_r
    const bool ok = localtime_s(&tm, &t) == 0;
#else
    const bool ok = localtime_r(&t, &tm) != nullptr;
#endif
    if (ok) {
      const int64_t days = days_from_civil(int64_t{tm.tm_year} + 1900, int64_t{tm.tm_mon} + 1, tm.tm_mday);
      const int64_t local = days * 86400 + int64_t{tm.tm_hour} * 3600 + int64_t{tm.tm_min} * 60 + tm.tm_sec;
      return (local - static_cast<int64_t>(t)) * 1000;
    }
    // Windows only knows 1970-3000: use the rules of the nearest supported time instead.
    t = std::clamp<std::time_t>(t, 0, 32'503'679'999);
  }
  return 0;  // no time zone data at all: treat local time as UTC
}

/**
 * Turns a local time into UTC. In a repeated hour (DST end) or a skipped hour (DST start), the offset from
 * before the transition wins, like Bun (ICU UCAL_TZ_LOCAL_FORMER) and the ECMAScript spec.
 */
[[nodiscard]] int64_t local_to_utc(int64_t local_ms) {
  const int64_t before = local_offset_ms(local_ms - kMsPerDay);
  if (local_offset_ms(local_ms - before) == before) return local_ms - before;
  const int64_t after = local_offset_ms(local_ms + kMsPerDay);
  if (local_offset_ms(local_ms - after) == after) return local_ms - after;
  return local_ms - before;
}

/** Reads the parts of an ISO date string, left to right. */
struct DateReader {
  std::string_view s;
  size_t i = 0;

  [[nodiscard]] bool done() const { return i >= s.size(); }
  [[nodiscard]] bool eat(std::string_view any_of) {
    if (done() || any_of.find(s[i]) == std::string_view::npos) return false;
    ++i;
    return true;
  }
  /** Reads exactly n ASCII digits. */
  [[nodiscard]] std::optional<int64_t> digits(size_t n) {
    int64_t v = 0;
    for (size_t k = 0; k < n; ++k, ++i) {
      if (done() || s[i] < '0' || s[i] > '9') return std::nullopt;
      v = v * 10 + (s[i] - '0');
    }
    return v;
  }
};

/** Parses `YYYY[-MM[-DD]]` or `±YYYYYY[-MM[-DD]]` into days since the epoch (days 1-31 roll over). */
[[nodiscard]] std::optional<int64_t> parse_date_part(DateReader& r, int64_t& year_out) {
  const char sign = r.done() ? '\0' : r.s[r.i];
  const bool extended = r.eat("+-");
  const auto year = r.digits(extended ? 6 : 4);
  if (!year || (sign == '-' && *year == 0)) return std::nullopt;  // -000000 is not a year
  int64_t month = 1;
  int64_t day = 1;
  if (r.eat("-")) {
    const auto m = r.digits(2);
    if (!m) return std::nullopt;
    month = *m;
    if (r.eat("-")) {
      const auto d = r.digits(2);
      if (!d) return std::nullopt;
      day = *d;
    }
  }
  if (month < 1 || month > 12 || day < 1 || day > 31) return std::nullopt;
  year_out = sign == '-' ? -*year : *year;
  return days_from_civil(year_out, month, 1) + day - 1;
}

/** Parses `.f…` (at least one digit) into ms (truncated); `nonzero` tells if any digit, even past ms, is not 0. */
[[nodiscard]] std::optional<int64_t> parse_fraction(DateReader& r, bool& nonzero) {
  size_t start = r.i;
  for (; !r.done() && r.s[r.i] >= '0' && r.s[r.i] <= '9'; ++r.i) nonzero = nonzero || r.s[r.i] != '0';
  if (r.i == start) return std::nullopt;
  // Bun quirk: with more than 9 digits, up to (digits - 9) leading zeros are skipped (".0500000000" is 500 ms).
  for (size_t skip = r.i - start; skip > 9 && r.s[start] == '0'; --skip) ++start;
  int64_t ms = 0;
  for (size_t k = 0; k < 3; ++k) ms = ms * 10 + (start + k < r.i ? r.s[start + k] - '0' : 0);
  return ms;
}

/** Parses `HH:mm[:ss[.f…]]` into ms since midnight (24:00 allowed). */
[[nodiscard]] std::optional<int64_t> parse_time_part(DateReader& r) {
  const auto h = r.digits(2);
  if (!h || !r.eat(":")) return std::nullopt;
  const auto m = r.digits(2);
  if (!m) return std::nullopt;
  int64_t sec = 0;
  int64_t ms = 0;
  bool fraction = false;  // any non-zero fraction digit, even beyond ms precision
  if (r.eat(":")) {
    const auto s = r.digits(2);
    if (!s) return std::nullopt;
    sec = *s;
    const auto f = r.eat(".") ? parse_fraction(r, fraction) : std::optional<int64_t>(0);
    if (!f) return std::nullopt;
    ms = *f;
  }
  if (*h > 24 || *m > 59 || sec > 59 || (*h == 24 && (*m != 0 || sec != 0 || fraction))) return std::nullopt;
  return ((*h * 60 + *m) * 60 + sec) * 1000 + ms;
}

/** Parses `Z`, `±HH:mm`, `±HHmm` (offset in ms) or nothing (nullopt inside: local time). */
[[nodiscard]] std::optional<std::optional<int64_t>> parse_zone(DateReader& r) {
  if (r.done()) return std::optional<int64_t>{};
  if (r.eat("Zz")) return r.done() ? std::optional<std::optional<int64_t>>(0) : std::nullopt;
  const bool minus = !r.done() && r.s[r.i] == '-';
  if (!r.eat("+-")) return std::nullopt;
  const auto h = r.digits(2);
  if (!h) return std::nullopt;
  static_cast<void>(r.eat(":"));  // the colon is optional
  const auto m = r.digits(2);
  if (!m || !r.done() || *h > 23 || *m > 59) return std::nullopt;
  const int64_t off = (*h * 60 + *m) * 60'000;
  return minus ? -off : off;
}

/** Iterates the UTF-16 code units of a WTF-8 string. */
struct UnitReader {
  std::string_view s;
  size_t i;
  uint32_t low = 0;  // pending low surrogate of a supplementary code point

  /** Returns the next code unit, or -1 at the end. */
  [[nodiscard]] int32_t next() {
    if (low != 0) return static_cast<int32_t>(std::exchange(low, 0));
    if (i >= s.size()) return -1;
    const CodePoint c = next_wtf8(s, i);
    i += c.len;
    if (c.cp == kInvalid) return 0xFFFD;
    if (c.cp < 0x10000) return static_cast<int32_t>(c.cp);
    low = 0xDC00 | ((c.cp - 0x10000) & 0x3FFU);
    return static_cast<int32_t>(0xD800 | ((c.cp - 0x10000) >> 10U));
  }
};

/** ICU root collation primary order of the ASCII characters that are not ignorable (controls are). */
constexpr std::string_view kCollation =
    "\t\n\v\f\r _-,;:!?.'\"()[]{}@*/\\&#%`^+<=>|~$0123456789aAbBcCdDeEfFgGhHiIjJkKlLmMnNoOpPqQrRsStTuUvVwWxXyYzZ";

/** Primary weight per ASCII character (0 = ignorable); letters share one weight per case pair. */
constexpr std::array<uint8_t, 128> kPrimary = [] {
  std::array<uint8_t, 128> w{};
  uint8_t next = 1;
  for (const char c : kCollation) {
    const bool upper = c >= 'A' && c <= 'Z';
    w.at(static_cast<size_t>(c)) = upper ? w.at(static_cast<size_t>(c - 'A' + 'a')) : next++;
  }
  return w;
}();

/** Compares ASCII strings at one collation level: primary weights, or (tertiary) uppercase flags. */
[[nodiscard]] int collate_level(std::string_view a, std::string_view b, bool tertiary) {
  const auto weight = [tertiary](char c) -> int {
    if (tertiary) return c >= 'A' && c <= 'Z' ? 2 : 1;
    return kPrimary.at(static_cast<size_t>(c));
  };
  size_t i = 0;
  size_t j = 0;
  for (size_t step = 0; step <= a.size(); ++step) {  // each pass consumes a byte of a, or returns
    while (i < a.size() && kPrimary.at(static_cast<size_t>(a[i])) == 0) ++i;
    while (j < b.size() && kPrimary.at(static_cast<size_t>(b[j])) == 0) ++j;
    if (i == a.size() || j == b.size()) return i == a.size() ? (j == b.size() ? 0 : -1) : 1;
    const int wa = weight(a[i++]);
    const int wb = weight(b[j++]);
    if (wa != wb) return wa < wb ? -1 : 1;
  }
  return 0;  // not reached: a runs out within a.size() + 1 passes
}

/** Returns: the length of the run of ASCII digits at `i`. */
size_t digits_at(std::string_view s, size_t i) {
  const size_t end = std::min(s.find_first_not_of("0123456789", i), s.size());
  return i < end ? end - i : 0;
}

/** Returns: the value of a 0x/0o/0b literal's digits (NaN when a digit is not valid in the radix). */
double radix_number(std::string_view digits, int radix) {
  double v = 0;
  for (const char c : digits) {
    const char lower = static_cast<char>(c | 0x20);
    const int d = c >= '0' && c <= '9' ? c - '0' : lower >= 'a' && lower <= 'z' ? lower - 'a' + 10 : 99;
    if (d >= radix) return std::numeric_limits<double>::quiet_NaN();
    v = v * radix + d;
  }
  return v;
}

}  // namespace

CodePoint next_wtf8(std::string_view s, size_t i) {
  if (i >= s.size()) return {kInvalid, 1};
  const CodePoint c = decode_at(s, i, true);
  if (!is_high(c.cp) || i + 3 >= s.size()) return c;
  const CodePoint d = decode_at(s, i + 3, true);
  if (!is_low(d.cp)) return c;
  return {0x10000 + ((c.cp - 0xD800) << 10U) + (d.cp - 0xDC00), 6};
}

void append_wtf8(std::string& out, uint32_t cp) {
  const size_t n = out.size();
  // An encoded high surrogate is ED A0..AF xx; no other UTF-8 sequence ends with those three bytes.
  if (is_low(cp) && n >= 3 && byte_at(out, n - 3) == 0xED && (byte_at(out, n - 2) & 0xF0U) == 0xA0) {
    const uint32_t high = 0xD000 | ((byte_at(out, n - 2) & 0x3FU) << 6U) | (byte_at(out, n - 1) & 0x3FU);
    out.resize(n - 3);
    cp = 0x10000 + ((high - 0xD800) << 10U) + (cp - 0xDC00);
  }
  put_utf8(out, cp);
}

bool is_utf8(std::string_view bytes) {
  size_t i = ascii_end(bytes, 0);
  while (i < bytes.size()) {  // each pass consumes at least one byte
    const CodePoint c = decode_at(bytes, i, false);
    if (c.cp == kInvalid) return false;
    i = ascii_end(bytes, i + c.len);
  }
  return true;
}

std::string decode_utf8(std::string_view bytes, bool strip_bom) {
  if (strip_bom && bytes.starts_with("\xEF\xBB\xBF")) bytes.remove_prefix(3);
  return replace_invalid(bytes, false);
}

U16 to_u16(std::string_view wtf8) {
  U16 out;
  out.reserve(wtf8.size());
  UnitReader r{.s = wtf8, .i = 0};
  for (int32_t u = r.next(); u >= 0; u = r.next()) out.push_back(static_cast<uint16_t>(u));
  return out;
}

std::string from_u16(std::span<const uint16_t> units) {
  std::string out;
  out.reserve(units.size() * 3);
  for (const uint16_t u : units) append_wtf8(out, u);
  return out;
}

std::string to_utf8(std::string_view wtf8) { return replace_invalid(wtf8, true); }

U16 latin1_to_u16(std::string_view bytes) {
  U16 out(bytes.size());
  std::ranges::transform(bytes, out.begin(), [](char c) { return static_cast<uint16_t>(static_cast<uint8_t>(c)); });
  return out;
}

std::string u16_to_latin1(std::span<const uint16_t> units) {
  std::string out(units.size(), '\0');
  std::ranges::transform(units, out.begin(), [](uint16_t u) { return static_cast<char>(u & 0xFFU); });
  return out;
}

std::string base64_encode(std::string_view bytes) {
  return base64(bytes, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/", true);
}

std::string base64url_encode(std::string_view bytes) {
  return base64(bytes, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_", false);
}

std::string base64_decode(std::string_view text) {
  const std::string in = latin1_view(text);
  std::string out;
  out.reserve(in.size() / 4 * 3 + 2);
  uint32_t acc = 0;
  size_t n = 0;  // digits in acc
  for (const char c : in) {
    if (c == '=') break;  // padding ends the data, even in the middle
    const int v = kSextet.at(static_cast<uint8_t>(c));
    if (v < 0) continue;  // whitespace and other characters are skipped
    acc = (acc << 6U) | static_cast<uint32_t>(v);
    ++n;
    if (n == 4) {
      put_group(out, acc, 3);
      acc = 0;
      n = 0;
    }
  }
  if (n >= 2) put_group(out, acc << (6 * (4 - n)), n - 1);  // 2 or 3 digits left carry 1 or 2 bytes; 1 carries none
  return out;
}

std::string hex_encode(std::string_view bytes) {
  constexpr std::string_view digits = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (const char c : bytes) {
    const auto b = static_cast<uint8_t>(c);
    out.push_back(digits[b >> 4U]);
    out.push_back(digits[b & 0xFU]);
  }
  return out;
}

std::string hex_decode(std::string_view text) {
  const std::string in = latin1_view(text);
  std::string out;
  out.reserve(in.size() / 2);
  for (size_t i = 0; i + 1 < in.size(); i += 2) {
    const int hi = hex_value(in[i]);
    const int lo = hex_value(in[i + 1]);
    if (hi < 0 || lo < 0) break;
    out.push_back(static_cast<char>(hi * 16 + lo));
  }
  return out;
}

std::string js_number(double v) {
  if (std::isnan(v)) return "NaN";
  if (std::isinf(v)) return v > 0 ? "Infinity" : "-Infinity";
  if (v == 0) return "0";  // also -0
  std::array<char, 40> buf{};  // zero-filled, so the output is NUL-terminated
  // Shortest round-trip digits (the same digits ECMAScript picks), as [-]d[.ddd]e±xx.
  const auto r = std::to_chars(buf.data(), std::to_address(buf.end()), std::abs(v), std::chars_format::scientific);
  if (r.ec != std::errc()) return "NaN";  // cannot happen: 40 bytes fit any double
  const std::string_view sci(buf.data());
  const size_t e = sci.find('e');
  std::string digits;
  for (const char c : sci.substr(0, e)) {
    if (c != '.') digits.push_back(c);
  }
  int exp = 0;
  const std::string_view es = sci.substr(sci[e + 1] == '+' ? e + 2 : e + 1);
  static_cast<void>(std::from_chars(es.data(), std::to_address(es.end()), exp));  // to_chars wrote a valid exponent
  const auto k = static_cast<int>(digits.size());
  const int n = exp + 1;  // position of the decimal point relative to the digits
  std::string out = v < 0 ? "-" : "";
  if (k <= n && n <= 21) return out.append(digits).append(static_cast<size_t>(n - k), '0');
  if (0 < n && n <= 21) {
    return out.append(digits, 0, static_cast<size_t>(n)).append(".").append(digits, static_cast<size_t>(n));
  }
  if (-6 < n && n <= 0) return out.append("0.").append(static_cast<size_t>(-n), '0').append(digits);
  out.push_back(digits[0]);
  if (k > 1) out.append(".").append(digits, 1);
  return out.append(n - 1 >= 0 ? "e+" : "e-").append(std::to_string(std::abs(n - 1)));
}

bool js_space(uint32_t cp) {
  if (cp <= 0x20) return cp == 0x20 || (cp >= 0x09 && cp <= 0x0D);
  return cp == 0xA0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x2028 || cp == 0x2029 ||
         cp == 0x202F || cp == 0x205F || cp == 0x3000 || cp == 0xFEFF;
}

std::string_view js_trim(std::string_view s) {
  size_t begin = s.size();
  size_t end = 0;
  for (size_t i = 0; i < s.size();) {  // each pass consumes at least one byte
    const CodePoint c = next_wtf8(s, i);
    if (!js_space(c.cp)) {
      begin = std::min(begin, i);
      end = i + c.len;
    }
    i += c.len;
  }
  return begin < end ? s.substr(begin, end - begin) : s.substr(0, 0);
}

double string_to_number(std::string_view raw) {
  constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
  constexpr double kInf = std::numeric_limits<double>::infinity();
  const std::string_view s = js_trim(raw);
  if (s.empty()) return 0;
  const bool neg = s[0] == '-';
  const size_t i0 = neg || s[0] == '+' ? 1 : 0;
  if (s.substr(i0) == "Infinity") return neg ? -kInf : kInf;
  const char p = s.size() > 2 && s[0] == '0' ? static_cast<char>(s[1] | 0x20) : '\0';
  if (p == 'x' || p == 'o' || p == 'b') return radix_number(s.substr(2), p == 'x' ? 16 : p == 'o' ? 8 : 2);
  const std::string_view whole = s.substr(i0, digits_at(s, i0));
  size_t i = i0 + whole.size();
  const std::string_view frac = i < s.size() && s[i] == '.' ? s.substr(i + 1, digits_at(s, i + 1)) : std::string_view();
  i += i < s.size() && s[i] == '.' ? 1 + frac.size() : 0;
  if (whole.empty() && frac.empty()) return kNaN;
  std::string exp;
  if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
    const size_t sign = i + 1 < s.size() && (s[i + 1] == '+' || s[i + 1] == '-') ? 1 : 0;
    const size_t n = digits_at(s, i + 1 + sign);
    if (n == 0) return kNaN;
    exp = "e" + std::string(s.substr(i + 1, sign + n));
    i += 1 + sign + n;
  }
  if (i != s.size()) return kNaN;
  // Rewritten as a JSON number, so json::parse rounds it exactly like JS.
  const size_t lead = std::min(whole.find_first_not_of('0'), whole.size());
  const std::string int_part = lead == whole.size() ? "0" : std::string(whole.substr(lead));
  const auto v = json::parse((neg ? "-" : "") + int_part + (frac.empty() ? "" : "." + std::string(frac)) + exp);
  return v ? v->num() : kNaN;
}

std::optional<double> js_date_parse(std::string_view s) {
  s = s.substr(0, s.find('\0'));  // Bun reads the string as a C string
  DateReader r{.s = s};
  int64_t year = 0;
  const auto days = parse_date_part(r, year);
  if (!days) return std::nullopt;
  int64_t t = *days * kMsPerDay;
  std::optional<int64_t> offset = 0;  // date-only forms are UTC
  // Bun's legacy parser handles a date-only form with Z and the space separator, but guesses a century for years
  // 0-99 there; those stay NaN here.
  const bool legacy_year = year >= 0 && year < 100;
  if (r.eat("Zz") && (!r.done() || legacy_year)) return std::nullopt;
  if (!r.done()) {
    const bool space = r.s[r.i] == ' ';
    if (!r.eat("Tt ") || (space && legacy_year)) return std::nullopt;
    const auto time = parse_time_part(r);
    const auto zone = time ? parse_zone(r) : std::nullopt;
    if (!zone) return std::nullopt;
    t += *time;
    offset = *zone;
  }
  t = offset ? t - *offset : local_to_utc(t);
  if (std::abs(static_cast<double>(t)) > kMaxTime) return std::nullopt;
  return static_cast<double>(t);
}

std::optional<std::string> iso_string(double ms) {
  if (!std::isfinite(ms) || std::abs(ms) > kMaxTime) return std::nullopt;
  const auto t = static_cast<int64_t>(ms);  // truncates toward zero, like TimeClip
  const int64_t days = (t >= 0 ? t : t - kMsPerDay + 1) / kMsPerDay;
  const int64_t in_day = t - days * kMsPerDay;
  const Civil c = civil_from_days(days);
  const bool plain = c.y >= 0 && c.y <= 9999;
  const char sign = c.y < 0 ? '-' : '+';
  const std::string year = plain ? std::format("{:04}", c.y) : std::format("{}{:06}", sign, std::abs(c.y));
  return std::format("{}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z", year, c.m, c.d, in_day / 3'600'000,
                     in_day / 60'000 % 60, in_day / 1000 % 60, in_day % 1000);
}

int code_unit_compare(std::string_view a, std::string_view b) {
  const auto [ia, ib] = std::ranges::mismatch(a, b);
  auto p = static_cast<size_t>(std::distance(a.begin(), ia));
  const auto cont = [](std::string_view s, size_t i) { return i < s.size() && (byte_at(s, i) & 0xC0U) == 0x80; };
  // Back up to a code point boundary of both strings (the bytes before p are equal).
  while (p > 0 && (cont(a, p) || cont(b, p))) --p;
  UnitReader ra{.s = a, .i = p};
  UnitReader rb{.s = b, .i = p};
  for (size_t step = 0; step <= a.size(); ++step) {  // a has at most a.size() code units, so this returns
    const int32_t ua = ra.next();
    const int32_t ub = rb.next();
    if (ua != ub) return ua < ub ? -1 : 1;
    if (ua < 0) return 0;
  }
  return 0;  // not reached
}

int locale_compare(std::string_view a, std::string_view b) {
  if (!is_ascii(a) || !is_ascii(b)) {
    const int c = code_unit_compare(a, b);
    return c < 0 ? -1 : (c > 0 ? 1 : 0);
  }
  const int primary = collate_level(a, b, false);
  return primary != 0 ? primary : collate_level(a, b, true);
}

}  // namespace tdb::text
