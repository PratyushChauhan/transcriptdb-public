// Golden values come from Bun 1.4.4 (the TS oracle); see "Text" in docs/cpp-port.md.
#include <doctest/doctest.h>

#include <cmath>
#include <cstdlib>
#include <ctime>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include "core/text.hpp"

using namespace tdb::text;

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kInf = std::numeric_limits<double>::infinity();

/** Bytes from lowercase hex, for readable test data. */
std::string bytes(std::string_view hex) { return hex_decode(hex); }

}  // namespace

TEST_CASE("js_number matches String(n)") {
  const std::pair<double, std::string_view> cases[] = {
      {0, "0"},
      {-0.0, "0"},
      {1, "1"},
      {-1, "-1"},
      {0.1, "0.1"},
      {0.1 + 0.2, "0.30000000000000004"},
      {1.0 / 3, "0.3333333333333333"},
      {-2.0 / 3, "-0.6666666666666666"},
      {100, "100"},
      {1e21, "1e+21"},
      {1e-7, "1e-7"},
      {-1.5e-7, "-1.5e-7"},
      {5e-7, "5e-7"},
      {0.000001, "0.000001"},
      {123e-20, "1.23e-18"},
      {1e20, "100000000000000000000"},
      {999999999999999999999.0, "1e+21"},
      {5e-324, "5e-324"},
      {-5e-324, "-5e-324"},
      {1.7976931348623157e308, "1.7976931348623157e+308"},
      {9007199254740992.0, "9007199254740992"},
      {9223372036854775808.0, "9223372036854776000"},
      {4294967295, "4294967295"},
      {1e23, "1e+23"},
      {8.41e21, "8.41e+21"},
      {1.2345678901234568e+21, "1.2345678901234568e+21"},
      {123456789012345680000.0, "123456789012345680000"},
      {1e100, "1e+100"},
      {0.000001234, "0.000001234"},
      {12345.6789, "12345.6789"},
      {kNaN, "NaN"},
      {kInf, "Infinity"},
      {-kInf, "-Infinity"},
      {2.2250738585072014e-308, "2.2250738585072014e-308"},
  };
  for (const auto& [v, want] : cases) CHECK(js_number(v) == want);
}

TEST_CASE("js_date_parse matches Date.parse for ISO forms") {
  const std::pair<std::string_view, double> cases[] = {
      {"2024", 1704067200000},
      {"2024-01", 1704067200000},
      {"2024-01-02", 1704153600000},
      {"2024-01-02T03:04Z", 1704164640000},
      {"2024-01-02T03:04:05Z", 1704164645000},
      {"2024-01-02T03:04:05.6Z", 1704164645600},
      {"2024-01-02T03:04:05.678Z", 1704164645678},
      {"2024-01-02T03:04:05.6789Z", 1704164645678},
      {"2024-01-02T03:04:05.123456789012345678901234Z", 1704164645123},
      {"2024-01-02T03:04:05.0500000000Z", 1704164645500},  // Bun skips a leading 0 past 9 digits
      {"2024-01-02T03:04:05+01:00", 1704161045000},
      {"2024-01-02T03:04:05-01:30", 1704170045000},
      {"2024-01-02T03:04:05+0100", 1704161045000},
      {"2024-01-02t03:04:05z", 1704164645000},
      {"2024-01-02 03:04:05Z", 1704164645000},
      {"2024-01-02T24:00:00Z", 1704240000000},
      {"2024-02-30", 1709251200000},
      {"2023-02-29T00:00Z", 1677628800000},
      {"+002024-01-02", 1704153600000},
      {"-000001-01-01T00:00:00Z", -62198755200000},
      {"+275760-09-13T00:00:00.000Z", 8640000000000000},
      {"-271821-04-20T00:00:00.000Z", -8640000000000000},
      {std::string_view("2024-01-02T03:04:05.123Z\0junk", 29), 1704164645123},
      {"2024-01-02Z", 1704153600000},
      {"2024-01-02T03:04:05.Z", kNaN},
      {"2024-01-02T03:04:05+01", kNaN},
      {"2024-01-02T03:04:05+24:00", kNaN},
      {"2024-01-02T24:00:01Z", kNaN},
      {"2024-01-02T23:59:60Z", kNaN},
      {"2024-13-01", kNaN},
      {"2024-00-01", kNaN},
      {"2024-01-00", kNaN},
      {"+275760-09-13T00:00:00.001Z", kNaN},
      {"-000000-01-01T00:00:00Z", kNaN},
      {"20240102", kNaN},
      {"2024-01-02T3:04", kNaN},
      {"2024-01-02T", kNaN},
      {"2024-01-02T03:04:05.123Z ", kNaN},
      {"2024-01-02T03:04:05,123Z", kNaN},
      {"2024-01-02T03:04:05 GMT", kNaN},
      {"", kNaN},
      {"now", kNaN},
      {"1700000000000", kNaN},
  };
  for (const auto& [s, want] : cases) {
    CAPTURE(s);
    const auto got = js_date_parse(s);
    CHECK(got.has_value() == !std::isnan(want));
    if (got && !std::isnan(want)) CHECK(*got == want);
  }
}

TEST_CASE("js_date_parse leaves Bun's legacy (non-ISO) forms out") {
  // Known gap: Bun's fallback parser accepts these (its value in TZ=UTC on the right); transcripts hold ISO times.
  const std::pair<std::string_view, double> legacy[] = {
      {"Tue, 15 Nov 1994 08:12:31 GMT", 784887151000},
      {"Jan 2, 2024", 1704153600000},
      {"2024/01/02", 1704153600000},
      {"01/02/2024", 1704153600000},
      {"1 January 2024", 1704067200000},
      {" 2024-01-02", 1704153600000},
      {"2024-1-02", 1704153600000},
      {"02024-01-02", 1704153600000},
      {"0", 946684800000},
      {"78-09", 273456000000},
      {"2024-01-02  10:00", 1704189600000},
      {"0053-03-23 00:55:32", -529455868000},  // a 2-digit year with a space: Bun guesses the century
  };
  for (const auto& [s, bun] : legacy) {
    CAPTURE(s);
    CHECK(bun != 0);
    CHECK_FALSE(js_date_parse(s).has_value());
  }
}

// Local time needs POSIX TZ rules (TZ=EST5EDT,...); the Windows C runtime reads TZ differently, so POSIX only.
#ifndef _WIN32
TEST_CASE("js_date_parse reads a date-time without offset as local time") {
  const char* old = std::getenv("TZ");
  const std::string saved = old != nullptr ? old : "";
  REQUIRE(setenv("TZ", "EST5EDT,M3.2.0,M11.1.0", 1) == 0);  // America/New_York rules since 2007
  tzset();
  const std::pair<std::string_view, double> cases[] = {
      {"2024-01-02T03:04:05", 1704182645000},
      {"2024-01-02T03:04:05.123", 1704182645123},
      {"2024-01-02 03:04:05", 1704182645000},
      {"2024-03-10T02:30:00", 1710055800000},  // skipped hour: the offset before the change wins
      {"2024-11-03T01:30:00", 1730611800000},  // repeated hour: the earlier instant wins
      {"2024-07-01T12:00", 1719849600000},
      {"2024-03-10T03:00", 1710054000000},
      {"2024-11-03T02:00", 1730617200000},
      {"2024-01-02", 1704153600000},  // date-only forms stay UTC
  };
  for (const auto& [s, want] : cases) {
    CAPTURE(s);
    CHECK(js_date_parse(s) == want);
  }
  if (old != nullptr) {
    CHECK(setenv("TZ", saved.c_str(), 1) == 0);
  } else {
    CHECK(unsetenv("TZ") == 0);
  }
  tzset();
}
#endif

TEST_CASE("iso_string matches toISOString") {
  const std::pair<double, std::string_view> cases[] = {
      {0, "1970-01-01T00:00:00.000Z"},
      {-1, "1969-12-31T23:59:59.999Z"},
      {1.5, "1970-01-01T00:00:00.001Z"},
      {-1.5, "1969-12-31T23:59:59.999Z"},
      {8640000000000000, "+275760-09-13T00:00:00.000Z"},
      {-8640000000000000, "-271821-04-20T00:00:00.000Z"},
      {-62198755200000, "-000001-01-01T00:00:00.000Z"},
      {253402300800000, "+010000-01-01T00:00:00.000Z"},
      {1704164645678, "2024-01-02T03:04:05.678Z"},
      {-62167219200001, "-000001-12-31T23:59:59.999Z"},
  };
  for (const auto& [ms, want] : cases) CHECK(iso_string(ms) == want);
  CHECK_FALSE(iso_string(kNaN).has_value());
  CHECK_FALSE(iso_string(kInf).has_value());
  CHECK_FALSE(iso_string(8.64e15 + 1).has_value());
}

TEST_CASE("UTF-8 checks and decoding match isUtf8, Buffer.toString and TextDecoder") {
  struct Case {
    std::string_view in;
    bool valid;
    std::string_view buffer;   // Buffer.toString('utf8'), as hex
    std::string_view decoder;  // TextDecoder.decode, as hex
  };
  const Case cases[] = {
      {"c080", false, "efbfbdefbfbd", "efbfbdefbfbd"},
      {"e08080", false, "efbfbdefbfbdefbfbd", "efbfbdefbfbdefbfbd"},
      {"eda080", false, "efbfbdefbfbdefbfbd", "efbfbdefbfbdefbfbd"},
      {"f09f98", false, "efbfbd", "efbfbd"},
      {"f4908080", false, "efbfbdefbfbdefbfbdefbfbd", "efbfbdefbfbdefbfbdefbfbd"},
      {"efbbbf61", true, "efbbbf61", "61"},
      {"f09f9880", true, "f09f9880", "f09f9880"},
      {"e282ac", true, "e282ac", "e282ac"},
      {"ff", false, "efbfbd", "efbfbd"},
      {"80", false, "efbfbd", "efbfbd"},
      {"c2", false, "efbfbd", "efbfbd"},
      {"edbfbf", false, "efbfbdefbfbdefbfbd", "efbfbdefbfbdefbfbd"},
      {"f0908080", true, "f0908080", "f0908080"},
      {"414243444546474849ff4a", false, "414243444546474849efbfbd4a", "414243444546474849efbfbd4a"},
  };
  for (const Case& c : cases) {
    CAPTURE(c.in);
    CHECK(is_utf8(bytes(c.in)) == c.valid);
    CHECK(hex_encode(decode_utf8(bytes(c.in))) == c.buffer);
    CHECK(hex_encode(decode_utf8(bytes(c.in), true)) == c.decoder);
  }
  CHECK(is_utf8(""));
}

TEST_CASE("WTF-8 strings convert like JS strings") {
  // Buffer.from(string): lone surrogates become U+FFFD; a pair split into two 3-byte sequences is one character.
  CHECK(hex_encode(to_utf8(bytes("61eda08062"))) == "61efbfbd62");
  CHECK(hex_encode(to_utf8(bytes("edb080f09f9880"))) == "efbfbdf09f9880");
  CHECK(hex_encode(to_utf8(bytes("eda0bdedb880"))) == "f09f9880");
  const U16 units = {0x61, 0xD800, 0xD83D, 0xDE00, 0xDC00, 0xFFFF, 0xE9};
  const std::string w = from_u16(units);
  CHECK(hex_encode(w) == "61eda080f09f9880edb080efbfbfc3a9");
  CHECK(to_u16(w) == units);
  CHECK(to_u16(bytes("ff41")) == U16{0xFFFD, 0x41});
  std::string joined = from_u16(U16{0xD83D});
  append_wtf8(joined, 0xDE00);  // concatenation pairs the surrogates, as in JS
  CHECK(hex_encode(joined) == "f09f9880");
  CHECK(next_wtf8(joined, 0).cp == 0x1F600);
  CHECK(next_wtf8(bytes("e282"), 0).cp == kInvalid);
}

TEST_CASE("latin1 conversions keep one byte per code unit") {
  CHECK(latin1_to_u16(bytes("00ff41")) == U16{0x00, 0xFF, 0x41});
  CHECK(hex_encode(u16_to_latin1(U16{0x141, 0x41, 0xFF})) == "4141ff");
}

TEST_CASE("base64 matches Buffer") {
  const std::pair<std::string_view, std::string_view> decode[] = {
      {"YQ", "61"},
      {"YQ=", "61"},
      {"YQ==", "61"},
      {"Y", ""},
      {"YW=Jj", "61"},
      {"Y W\nJ j", "616263"},
      {"-_8", "fbff"},
      {"+/8=", "fbff"},
      {"YWJj", "616263"},
      {"\xC5\x81x", "03"},           // U+0141 counts as its low byte 'A'
      {"\xC3\xBF\xC5\x81Q", "01"},   // U+00FF is skipped
      {"YQ===YQ", "61"},
      {"====", ""},
      {"!!YQ", "61"},
  };
  for (const auto& [in, want] : decode) {
    CAPTURE(in);
    CHECK(hex_encode(base64_decode(in)) == want);
  }
  CHECK(base64_encode(bytes("fbff0061")) == "+/8AYQ==");
  CHECK(base64url_encode(bytes("fbff0061")) == "-_8AYQ");
  CHECK(base64_encode(bytes("fb")) == "+w==");
  CHECK(base64url_encode(bytes("fb")) == "-w");
  CHECK(base64_encode("") == "");
}

TEST_CASE("hex matches Buffer") {
  const std::pair<std::string_view, std::string_view> decode[] = {
      {"abc", "ab"},
      {"zz12", ""},
      {"12zz34", "12"},
      {"1", ""},
      {"AbCd", "abcd"},
      {"0g12", ""},
      {"\xC4\xB0\xC4\xB1", "01"},  // U+0130 U+0131 count as '0' '1'
      {"ab cd", "ab"},
  };
  for (const auto& [in, want] : decode) {
    CAPTURE(in);
    CHECK(hex_encode(hex_decode(in)) == want);
  }
  CHECK(hex_encode(bytes("00ff7f")) == "00ff7f");
}

TEST_CASE("code_unit_compare is JS string order") {
  const std::tuple<std::string, std::string, int> cases[] = {
      {"\xEF\xBD\xA1", "\xF0\x9F\x98\x80", 1},  // U+FF61 > U+1F600 in UTF-16 (D83D), unlike UTF-8 byte order
      {"a", "b", -1},
      {"", "a", -1},
      {"abc", "abc", 0},
      {"\xED\xA0\x80", "\xED\x9F\xBF", 1},  // lone U+D800 > U+D7FF
      {"\xEE\x80\x80", "\xF0\x90\x80\x80", 1},
      {"Z", "a", -1},
      {std::string("a\0", 2), "a", 1},
  };
  for (const auto& [a, b, want] : cases) {
    CAPTURE(a);
    const int got = code_unit_compare(a, b);
    CHECK((got > 0) - (got < 0) == want);
  }
}

TEST_CASE("locale_compare matches localeCompare for ASCII") {
  const std::tuple<std::string, std::string, int> cases[] = {
      {"a", "B", -1},
      {"a", "A", -1},
      {"A", "a", 1},
      {"a_b", "a-b", -1},
      {"msg_1", "msg_a", -1},
      {"a", "a\x01", 0},  // controls are ignorable
      {"ab", "aB", -1},
      {"aB", "Ab", -1},
      {"a b", "ab", -1},
      {"a\tb", "a b", -1},
      {"1", "$", 1},
      {"~", "$", -1},
      {"Z", "a", 1},
      {"msg_9a1b2cABCdef_x-1", "msg_9a1b2cabcdef_x-1", 1},
      {"prt_01JZ", "prt_01jz0", -1},
      {"ses_A", "ses_a", 1},
      {"x\x7f", "x", 0},
      {"_", "-", -1},
      {"", "\x01", 0},
  };
  for (const auto& [a, b, want] : cases) {
    CAPTURE(a);
    CHECK(locale_compare(a, b) == want);
  }
  // Known gap: non-ASCII falls back to code unit order (Bun: "é" < "f", "ä" < "z").
  CHECK(locale_compare("\xC3\xA9", "f") == 1);
  CHECK(locale_compare("e", "\xC3\xA9") == -1);
}
