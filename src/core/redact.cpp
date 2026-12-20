#include "core/redact.hpp"

#include <pcre2.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <utility>

#include "core/crypto.hpp"
#include "core/fsx.hpp"
#include "core/json.hpp"
#include "core/text.hpp"

namespace tdb {
namespace {

using text::U16;
using Units = std::span<const uint16_t>;

struct CodeFree {
  void operator()(pcre2_code* c) const { pcre2_code_free(c); }
};
struct MatchDataFree {
  void operator()(pcre2_match_data* d) const { pcre2_match_data_free(d); }
};
struct MatchContextFree {
  void operator()(pcre2_match_context* c) const { pcre2_match_context_free(c); }
};
using Code = std::unique_ptr<pcre2_code, CodeFree>;
using MatchData = std::unique_ptr<pcre2_match_data, MatchDataFree>;
using MatchContext = std::unique_ptr<pcre2_match_context, MatchContextFree>;

/** The extra test a secret must pass (Rule.check in redact.ts). */
enum class Check : uint8_t { none, not_placeholder, url_password, generic };

/** One rule as written in redact.ts. In `source`, {B} is the JSON-aware word boundary and {S} the JS `\s` set. */
struct RuleSpec {
  std::string_view name;
  std::string_view source;
  bool caseless;  // the JS `i` flag
  Check check;
};

// Rule indexes, in RULES order (the prefilter sets one bit per rule).
// clang-format off
enum RuleId : uint8_t {
  kPrivateKey, kAnthropic, kSk, kGithub, kGitlab, kAws, kGoogle, kSlack, kStripe, kEleven, kHf, kGroq, kXai, kNpm,
  kTdb, kKeyArg, kRender, kCloudflare, kTelegram, kJwt, kBearer, kUrl, kJsonField, kEnvVar, kGeneric, kRuleCount
};
// clang-format on

// Ordered: earlier rules win. Named group `s` is the secret (else the whole match), `p` is kept verbatim.
// A changed or new rule also needs its necessary condition in candidates() (the prefilter), or it never runs.
constexpr std::array<RuleSpec, kRuleCount> kRules{{
    {"private_key",
     R"re(-----BEGIN[A-Z ]{0,30}PRIVATE KEY(?: BLOCK)?-----[^"]{16,16384}?)re"
     R"re(-----END[A-Z ]{0,30}PRIVATE KEY(?: BLOCK)?-----)re",
     false, Check::none},
    {"anthropic_api_key", R"re({B}sk-ant-[a-z]{2,8}\d{2}-[A-Za-z0-9_-]{40,200})re", false, Check::none},
    {"sk_api_key", R"re({B}sk-(?:proj-|svcacct-|admin-|or-v1-)?(?=[A-Za-z0-9_-]{0,200}\d)[A-Za-z0-9_-]{32,200})re",
     false, Check::none},
    {"github_token", R"re({B}(?:(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{36,255}|github_pat_[A-Za-z0-9_]{50,255}))re", false,
     Check::none},
    {"gitlab_token", R"re({B}glpat-[A-Za-z0-9_-]{20,64})re", false, Check::none},
    {"aws_access_key_id", R"re({B}(?:AKIA|ASIA|ABIA|ACCA)[A-Z0-9]{16}(?![A-Za-z0-9]))re", false, Check::none},
    {"google_api_key", R"re({B}AIza[0-9A-Za-z_-]{35}(?![A-Za-z0-9_-]))re", false, Check::none},
    {"slack_token", R"re({B}xox[abposr]-[A-Za-z0-9-]{10,200})re", false, Check::none},
    {"stripe_key", R"re({B}(?:sk|rk)_(?:live|test)_[A-Za-z0-9]{20,200})re", false, Check::none},
    {"elevenlabs_api_key", R"re({B}sk_[0-9a-f]{48}(?![0-9a-f]))re", false, Check::none},
    {"huggingface_token", R"re({B}hf_[A-Za-z0-9]{30,64}(?![A-Za-z0-9]))re", false, Check::none},
    {"groq_api_key", R"re({B}gsk_[A-Za-z0-9]{40,64})re", false, Check::none},
    {"xai_api_key", R"re({B}xai-[A-Za-z0-9]{40,128})re", false, Check::none},
    {"npm_token", R"re({B}npm_[A-Za-z0-9]{36}(?![A-Za-z0-9]))re", false, Check::none},
    {"transcriptdb_token", R"re({B}tdb_[A-Za-z0-9_-]{32})re", false, Check::none},
    {"transcriptdb_key_arg", R"re((?<p>--key[ =]["']?)(?<s>[0-9a-f]{64}))re", false, Check::none},
    {"render_api_key", R"re({B}rnd_[A-Za-z0-9]{20,64})re", false, Check::none},
    {"cloudflare_token", R"re({B}cf[a-z]{2}_[A-Za-z0-9_-]{30,128})re", false, Check::none},
    {"telegram_bot_token", R"re({B}\d{8,10}:AA[A-Za-z0-9_-]{33}(?![A-Za-z0-9_-]))re", false, Check::none},
    {"jwt", R"re({B}eyJ[A-Za-z0-9_-]{10,4096}\.eyJ[A-Za-z0-9_-]{10,8192}\.[A-Za-z0-9_-]{10,1024})re", false,
     Check::none},
    {"bearer_token", R"re((?<p>{B}Bearer[{S}]{1,3})(?<s>(?=[A-Za-z0-9._~+/=-]{0,512}\d)[A-Za-z0-9._~+/=-]{20,512}))re",
     false, Check::not_placeholder},
    {"url_password",
     R"re((?<p>{B}[a-z][a-z0-9+.-]{1,20}:\/\/[^{S}:/@"'<>\\]{1,64}:)(?<s>[^{S}@/"'<>\\]{3,128})(?=@))re", false,
     Check::url_password},
    {"json_secret_field",
     R"re((?<p>\\{0,7}"(?:blobEncryptionKey|encryptionKey|apiKey|api_key|accessToken|access_token|refreshToken|)re"
     R"re(refresh_token|clientSecret|client_secret|secretKey|secret_key|privateKey|private_key|password|passwd|)re"
     R"re(authToken|auth_token|sessionToken|session_token)\\{0,7}"[ \t]{0,3}:[ \t]{0,3}\\{0,7}"))re"
     R"re((?<s>[^"\\]{8,4096}))re",
     false, Check::not_placeholder},
    // Env var lists such as Render/Vercel APIs: {"key":"X_API_KEY","value":"..."}
    {"env_var_field",
     R"re((?<p>\\{0,7}"key\\{0,7}"[ \t]{0,3}:[ \t]{0,3}\\{0,7}")re"
     R"re([A-Za-z0-9_]*(?:KEY|TOKEN|SECRET|PASSWORD|PASSWD)[A-Za-z0-9_]*)re"
     R"re(\\{0,7}"[ \t]{0,3},[ \t]{0,3}\\{0,7}"value\\{0,7}"[ \t]{0,3}:[ \t]{0,3}\\{0,7}")(?<s>[^"\\]{8,4096}))re",
     false, Check::not_placeholder},
    {"generic_secret",
     R"re((?<p>(?:api[_-]?key|secret|token|passw(?:or)?d|private[_-]?key|access[_-]?key|auth[_-]?key))re"
     R"re([A-Za-z0-9_]{0,30})re"
     R"re((?:\\{0,7}["'])?[ \t]{0,3}[=:][ \t]{0,3}(?:\\{0,7}["'])?)(?<s>[A-Za-z0-9_+/=.~-]{16,256}))re",
     true, Check::generic},
}};
static_assert(kRules[kKeyArg].name == "transcriptdb_key_arg" && kRules[kGeneric].name == "generic_secret");

// Word boundary that also treats JSON escapes (\n \r \t \") as separators, since rules run on raw JSON text.
constexpr std::string_view kBoundary = R"re((?:(?<![A-Za-z0-9_])|(?<=\\[nrt"])))re";
// JS `\s` (WhiteSpace and LineTerminator) as PCRE2 class items; PCRE2's own \s and \v mean other sets.
constexpr std::string_view kSpaces =
    R"re(\t\n\x0b\f\r \x{a0}\x{1680}\x{2000}-\x{200a}\x{2028}\x{2029}\x{202f}\x{205f}\x{3000}\x{feff})re";

// The check regexes of redact.ts. JS `$` (no m flag) is PCRE2 `$` with PCRE2_DOLLAR_ENDONLY.
constexpr std::string_view kPlaceholder = R"re(^(?:\$|\{|<|\[|%|process\.env|os\.environ|x{3,}|\*{3,}|\.{3,}|)re"
                                          R"re(your|example|changeme|redacted|null|undefined))re";
constexpr std::string_view kUuid = R"re(^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$)re";
constexpr std::string_view kCamel = R"re(^[A-Za-z_][a-z0-9_]*(?:[A-Z][a-z0-9_]+)+$)re";
constexpr std::string_view kUserWord = R"re(^(?:pass(?:word)?|pwd|secret|user)$)re";
constexpr std::string_view kApiKey = R"re(api[_-]?key)re";

constexpr uint32_t kMaxGroups = 2;                   // p and s; every other group is non-capturing
constexpr uint64_t kMaxKeyFile = uint64_t{1} << 20;  // a key file is 64 hex digits; refuse to read huge files

/** Bit of a rule in a prefilter mask. */
constexpr uint32_t bit(size_t rule) { return uint32_t{1} << rule; }

/** Widens an ASCII pattern to UTF-16 and substitutes {B} and {S}. */
U16 expand(std::string_view source) {
  std::string out;
  for (size_t i = 0; i < source.size(); ++i) {
    if (source.substr(i, 3) == "{B}" || source.substr(i, 3) == "{S}") {
      out += source[i + 1] == 'B' ? kBoundary : kSpaces;
      i += 2;
    } else {
      out += source[i];
    }
  }
  return text::latin1_to_u16(out);
}

/** PCRE2's text for an error code. */
std::string pcre2_message(int code) {
  std::array<PCRE2_UCHAR, 256> buf{};
  const int n = pcre2_get_error_message(code, buf.data(), buf.size());
  if (n < 0) return std::format("PCRE2 error {}", code);
  return text::from_u16(Units(buf).first(static_cast<size_t>(n)));
}

/** A matched range of code units. */
struct Range {
  size_t start;
  size_t end;
};

/** One match of a rule: the whole match and its p and s groups (nullopt when the group is absent or unset). */
struct Match {
  Range all;
  std::optional<Range> p;
  std::optional<Range> s;
};

// ---- Prefilter on bytes (see candidates()) ----

// Byte classes, as lambdas so they can be passed to run() without function pointers.
constexpr auto is_digit = [](char c) { return c >= '0' && c <= '9'; };
constexpr auto is_lower = [](char c) { return c >= 'a' && c <= 'z'; };
constexpr auto is_word = [](char c) { return is_digit(c) || is_lower(c) || (c >= 'A' && c <= 'Z') || c == '_'; };
constexpr auto is_blank = [](char c) { return c == ' ' || c == '\t'; };
constexpr auto is_backslash = [](char c) { return c == '\\'; };
constexpr auto is_quote = [](char c) { return c == '"' || c == '\''; };
constexpr auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
constexpr bool in(char c, std::string_view set) {
  return std::ranges::find(set, c) != set.end();
}  // inlines, unlike find()
// Bytes that end a url_password part: ASCII `\s` and `/@"'<>\`.
constexpr auto url_stop = [](char c) { return in(c, " \t\n\v\f\r/@\"'<>\\"); };
// generic_secret's secret characters.
constexpr auto is_value_char = [](char c) { return is_word(c) || in(c, "+/=.~-"); };

/** Whether `lit` starts at byte i. */
bool at(std::string_view s, size_t i, std::string_view lit) { return i <= s.size() && s.substr(i).starts_with(lit); }

/** Whether the boundary {B} holds at byte j. A non-ASCII byte is not a word byte, as non-ASCII units are not. */
bool boundary(std::string_view s, size_t j) {
  if (j == 0 || !is_word(s[j - 1])) return true;
  return j >= 2 && s[j - 2] == '\\' && in(s[j - 1], "nrt");
}

/** Counts the bytes from i on that satisfy `pred`, at most `cap`. */
template <class Pred>
size_t run(std::string_view s, size_t i, size_t cap, Pred pred) {
  size_t n = 0;
  while (n < cap && i + n < s.size() && pred(s[i + n])) ++n;
  return n;
}

/** Counts the bytes before j that satisfy `pred`, at most `cap`. */
template <class Pred>
size_t run_back(std::string_view s, size_t j, size_t cap, Pred pred) {
  size_t n = 0;
  while (n < cap && n < j && pred(s[j - 1 - n])) ++n;
  return n;
}

/**
 * The word before byte i, as candidates for a literal that {B} must precede: the whole run of word bytes (a non-word
 * byte or the start comes before it), or the run without its first letter when that letter ends a \n, \r or \t
 * escape. A literal matches with {B} before it exactly when it equals one of the two.
 */
struct WordBefore {
  std::string_view word;
  std::string_view tail;  // empty unless the word starts with an escape letter

  [[nodiscard]] bool is(std::string_view lit) const { return lit == word || lit == tail; }
  /** Whether either candidate has `prefix` followed by `n` more bytes from `set`. */
  [[nodiscard]] bool is(std::string_view prefix, size_t n, std::string_view set) const {
    return std::ranges::any_of(std::array{word, tail}, [&](std::string_view w) {
      return w.size() == prefix.size() + n && w.starts_with(prefix) &&
             std::ranges::all_of(w.substr(prefix.size()), [&](char c) { return in(c, set); });
    });
  }
};

/** Splits off the word before byte i (at most 8 bytes; every literal is shorter). */
WordBefore word_at(std::string_view s, size_t i) {
  const size_t w = run_back(s, i, 8, is_word);
  const std::string_view word = s.substr(i - w, w);
  const bool escaped = w > 0 && i - w >= 1 && s[i - w - 1] == '\\' && in(word[0], "nrt");
  return {word, escaped ? word.substr(1) : std::string_view{}};
}

constexpr std::string_view kLowers = "abcdefghijklmnopqrstuvwxyz";

/** Literal rules whose anchor contains the '-' at byte i. */
uint32_t at_dash(std::string_view s, size_t i) {
  uint32_t m = 0;
  if (at(s, i, "-----BEGIN")) m |= bit(kPrivateKey);
  if (at(s, i, "--key ") || at(s, i, "--key=")) m |= bit(kKeyArg);
  const WordBefore wb = word_at(s, i);
  if (wb.is("sk")) m |= bit(kSk) | (at(s, i + 1, "ant-") ? bit(kAnthropic) : 0);
  if (wb.is("glpat")) m |= bit(kGitlab);
  if (wb.is("xox", 1, "abposr")) m |= bit(kSlack);
  if (wb.is("xai")) m |= bit(kXai);
  return m;
}

/** Literal rules whose anchor contains the '_' at byte i. */
uint32_t at_underscore(std::string_view s, size_t i) {
  const WordBefore wb = word_at(s, i);
  uint32_t m = 0;
  if (wb.is("gh", 1, "pousr") || (wb.is("github") && at(s, i, "_pat_"))) m |= bit(kGithub);
  const bool stripe = at(s, i + 1, "live_") || at(s, i + 1, "test_");
  if (wb.is("sk")) m |= bit(kEleven) | (stripe ? bit(kStripe) : 0);
  if (stripe && wb.is("rk")) m |= bit(kStripe);
  if (wb.is("hf")) m |= bit(kHf);
  if (wb.is("gsk")) m |= bit(kGroq);
  if (wb.is("npm")) m |= bit(kNpm);
  if (wb.is("tdb")) m |= bit(kTdb);
  if (wb.is("rnd")) m |= bit(kRender);
  if (wb.is("cf", 2, kLowers)) m |= bit(kCloudflare);
  return m;
}

/** Literal rules that start with the 'A' at byte i. */
uint32_t at_upper_a(std::string_view s, size_t i) {
  if (!boundary(s, i)) return 0;
  const bool aws = at(s, i, "AKIA") || at(s, i, "ASIA") || at(s, i, "ABIA") || at(s, i, "ACCA");
  return (aws ? bit(kAws) : 0) | (at(s, i, "AIza") ? bit(kGoogle) : 0);
}

/** url_password around the "://" at byte i: host{1,64} ':' password{3,128} '@' (a unit is at most 3 bytes). */
bool url_at(std::string_view s, size_t i) {
  if (i == 0 || !(is_lower(s[i - 1]) || is_digit(s[i - 1]) || in(s[i - 1], "+.-"))) return false;
  const size_t host = run(s, i + 3, 3 * 64 + 1, [](char c) { return !url_stop(c) && c != ':'; });
  const size_t k = i + 3 + host;
  if (host == 0 || host > 3 * 64 || !at(s, k, ":")) return false;
  const size_t pw = run(s, k + 1, 3 * 128 + 1, [](char c) { return !url_stop(c); });
  return pw >= 3 && pw <= 3 * 128 && at(s, k + 1 + pw, "@");
}

/** Skips `[ \t]{0,3}\\{0,7}"` from byte k. Returns the byte after the quote, or npos. */
size_t open_quote(std::string_view s, size_t k) {
  const size_t sp = run(s, k, 4, is_blank);
  if (sp > 3) return std::string_view::npos;
  const size_t bs = run(s, k + sp, 8, is_backslash);
  if (bs > 7 || !at(s, k + sp + bs, "\"")) return std::string_view::npos;
  return k + sp + bs + 1;
}

/** Whether `"NAME\\{0,7}"[ \t]{0,3}` ends at byte j for one of `names`. */
bool quoted_name_before(std::string_view s, size_t j, std::span<const std::string_view> names) {
  const size_t sp = run_back(s, j, 4, is_blank);
  if (sp > 3 || j == sp || s[j - sp - 1] != '"') return false;
  const size_t bs = run_back(s, j - sp - 1, 8, is_backslash);
  if (bs > 7) return false;
  const size_t e = j - sp - 1 - bs;
  return std::ranges::any_of(names, [&](std::string_view n) {
    return e > n.size() && s[e - 1] == n.back() && s.substr(e - n.size(), n.size()) == n && s[e - n.size() - 1] == '"';
  });
}

constexpr std::array<std::string_view, 20> kSecretFields{
    "blobEncryptionKey", "encryptionKey", "apiKey",        "api_key",    "accessToken",  "access_token", "refreshToken",
    "refresh_token",     "clientSecret",  "client_secret", "secretKey",  "secret_key",   "privateKey",   "private_key",
    "password",          "passwd",        "authToken",     "auth_token", "sessionToken", "session_token"};
constexpr std::array<std::string_view, 1> kKeyField{"key"};
constexpr std::array<std::string_view, 4> kEnvWords{"KEY", "TOKEN", "SECRET", "PASSW"};
constexpr std::array<std::string_view, 16> kGenericKeys{
    "apikey",      "api_key",     "api-key",   "secret",     "token",      "passwd",  "password", "privatekey",
    "private_key", "private-key", "accesskey", "access_key", "access-key", "authkey", "auth_key", "auth-key"};

/** Whether a generic_secret keyword (any ASCII case) ends at byte e. */
bool keyword_ends_at(std::string_view s, size_t e) {
  if (e == 0 || !in(lower(s[e - 1]), "ytnd")) return false;  // every keyword ends in one of these
  return std::ranges::any_of(kGenericKeys, [&](std::string_view k) {
    return e >= k.size() && std::ranges::equal(s.substr(e - k.size(), k.size()), k, {}, lower);
  });
}

/** generic_secret around the [=:] at byte i: keyword W{0,30} Q? [ \t]{0,3} [=:] [ \t]{0,3} Q? value{16}. */
bool generic_at(std::string_view s, size_t i) {
  size_t k = i + 1 + run(s, i + 1, 4, is_blank);
  const size_t bs = run(s, k, 8, is_backslash);
  if (k > i + 4 || bs > 7) return false;
  if (k + bs < s.size() && is_quote(s[k + bs])) {
    k += bs + 1;
  } else if (bs > 0) {
    return false;
  }
  if (run(s, k, 16, is_value_char) < 16) return false;
  size_t j = i - run_back(s, i, 4, is_blank);
  if (j + 3 < i) return false;
  if (j > 0 && is_quote(s[j - 1])) {
    const size_t back = run_back(s, j - 1, 8, is_backslash);
    if (back > 7) return false;
    j -= back + 1;
  }
  const size_t w = run_back(s, j, 30, is_word);
  for (size_t d = 0; d <= w; ++d) {
    if (keyword_ends_at(s, j - d)) return true;
  }
  return false;
}

/** Key/value rules around the ':' at byte i. */
uint32_t at_colon(std::string_view s, size_t i) {
  uint32_t m = generic_at(s, i) ? bit(kGeneric) : 0;
  if (at(s, i + 1, "AA") && run_back(s, i, 8, is_digit) == 8) m |= bit(kTelegram);
  if (at(s, i + 1, "//") && url_at(s, i)) m |= bit(kUrl);
  const size_t v = open_quote(s, i + 1);
  if (v == std::string_view::npos) return m;
  if (run(s, v, 8, [](char c) { return c != '"' && c != '\\'; }) == 8 && quoted_name_before(s, i, kSecretFields)) {
    m |= bit(kJsonField);
  }
  if (quoted_name_before(s, i, kKeyField)) {
    const std::string_view name = s.substr(v, run(s, v, s.size(), is_word));
    if (std::ranges::any_of(kEnvWords, [&](std::string_view w) { return name.contains(w); })) m |= bit(kEnvVar);
  }
  return m;
}

/**
 * Prefilter: one pass over the bytes that sets the bit of each rule whose necessary condition holds (its ASCII
 * literal after the boundary {B}, or the shape around a ':' or '=' for the key/value rules). A rule whose bit is
 * clear cannot match, so text with no bit set skips the UTF-16 conversion and PCRE2. The checks hold for UTF-8 and
 * latin1 alike: ASCII bytes are the same code units, a non-ASCII byte is never an ASCII literal, and byte counts
 * are never below unit counts (upper bounds allow 3 bytes per unit).
 *
 * Args:
 *   s: WTF-8 text, or bytes read as latin1.
 *
 * Returns:
 *   One bit per rule (bit(RuleId)) that may match.
 */
uint32_t candidates(std::string_view s) {
  static constexpr std::array<bool, 256> kTrigger = [] {
    std::array<bool, 256> t{};
    for (const char c : std::string_view("-_:=AJB")) t[static_cast<uint8_t>(c)] = true;
    return t;
  }();
  uint32_t m = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    if (!kTrigger[static_cast<uint8_t>(s[i])]) continue;  // most bytes: one predictable branch
    switch (s[i]) {
      case '-':
        m |= at_dash(s, i);
        break;
      case '_':
        m |= at_underscore(s, i);
        break;
      case ':':
        m |= at_colon(s, i);
        break;
      case '=':
        m |= generic_at(s, i) ? bit(kGeneric) : 0;
        break;
      case 'A':
        m |= at_upper_a(s, i);
        break;
      case 'J':
        m |= word_at(s, i).is("ey") ? bit(kJwt) : 0;
        break;
      case 'B':
        m |= at(s, i, "Bearer") && boundary(s, i) ? bit(kBearer) : 0;
        break;
      default:
        break;
    }
  }
  return m;
}

// ---- Checks on UTF-16 units ----

/** Shannon entropy like redact.ts: per code point, divided by the UTF-16 length, summed in Object.values order. */
double entropy(Units s) {
  std::array<double, 10> digits{};                  // keys '0'-'9' are integer-like, so they come first, ascending
  std::vector<std::pair<uint32_t, double>> others;  // then the other keys in insertion order
  for (size_t i = 0; i < s.size();) {
    uint32_t cp = s[i];
    const bool pair = cp >= 0xD800 && cp <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF;
    if (pair) cp = 0x10000 + ((cp - 0xD800) << 10) + (s[i + 1] - 0xDC00u);
    i += pair ? 2 : 1;
    if (cp >= '0' && cp <= '9') {
      digits[cp - '0'] += 1;
      continue;
    }
    auto it = std::ranges::find(others, cp, &std::pair<uint32_t, double>::first);
    if (it == others.end()) {
      others.emplace_back(cp, 1.0);
    } else {
      it->second += 1;
    }
  }
  const auto n = static_cast<double>(s.size());
  double sum = 0;
  const auto add = [&](double k) {
    const double p = k / n;
    const double term = p * std::log2(p);  // separate statements: no fused multiply-add, as in JS
    sum = sum + term;
  };
  for (const double k : digits) {
    if (k > 0) add(k);
  }
  for (const auto& entry : others) add(entry.second);
  return -sum;
}

/** Counts the units in `s` for which `pred` holds. */
template <class Pred>
size_t count(Units s, Pred pred) {
  return static_cast<size_t>(std::ranges::count_if(s, pred));
}

/** A fitted tag for length-preserving (binary) redaction, like `fit` in redact.ts. */
std::string fit_tag(std::string tag, size_t len) {
  if (len < tag.size()) return std::string(len, '*');
  tag.pop_back();
  tag.resize(len - 1, '*');
  tag.push_back('>');
  return tag;
}

/** One compiled rule. */
struct CompiledRule {
  std::string_view name;
  Code code;
  Check check = Check::none;
  uint32_t p = 0;  // group numbers of the named groups (0: the rule has none)
  uint32_t s = 0;
};

}  // namespace

struct Redactor::Impl {
  Impl(Log& l, std::string path) : log(l), key_path(std::move(path)) {}

  Log& log;
  const std::string key_path;
  std::vector<CompiledRule> rules;
  Code placeholder, uuid, camel, user_word, api_key;
  MatchContext context;
  bool jit_warned = false;
  mutable std::mutex key_mu;
  mutable std::optional<std::string> key;  // loaded at the first hit, then never changed

  [[nodiscard]] Result<Code> compile(std::string_view what, std::string_view source, uint32_t options);
  [[nodiscard]] Result<void> compile_all();
  [[nodiscard]] Result<void> create_key() const;
  [[nodiscard]] Result<std::string> hmac_key() const;
  [[nodiscard]] Result<bool> find(std::string_view what, const pcre2_code& code, Units subject, size_t start,
                                  pcre2_match_data& md) const;
  [[nodiscard]] Result<bool> test(const Code& code, Units subject, pcre2_match_data& md) const;
  [[nodiscard]] Result<bool> looks_random(Units s, pcre2_match_data& md) const;
  [[nodiscard]] Result<bool> passes(Check check, Units secret, Units prefix, pcre2_match_data& md) const;
  [[nodiscard]] Result<std::string> tag_for(std::string_view rule, Units secret) const;
  [[nodiscard]] Result<bool> run_rule(const CompiledRule& rule, U16& units, bool fit, pcre2_match_data& md,
                                      std::vector<Hit>& hits) const;
  [[nodiscard]] Result<std::vector<Hit>> apply(U16& units, bool fit, uint32_t mask) const;
  [[nodiscard]] Result<Redacted> redact(std::string_view s, bool binary) const;
};

Result<Code> Redactor::Impl::compile(std::string_view what, std::string_view source, uint32_t options) {
  const U16 pattern = expand(source);
  int err = 0;
  PCRE2_SIZE offset = 0;
  Code code(pcre2_compile(pattern.data(), pattern.size(), options, &err, &offset, nullptr));
  if (!code)
    return fail(std::format("redact: rule {} does not compile: {} at offset {}", what, pcre2_message(err), offset));
  uint32_t groups = 0;
  if (pcre2_pattern_info(code.get(), PCRE2_INFO_CAPTURECOUNT, &groups) != 0 || groups > kMaxGroups) {
    return fail(std::format("redact: rule {} has {} capture groups (at most {})", what, groups, kMaxGroups));
  }
  const int jit = pcre2_jit_compile(code.get(), PCRE2_JIT_COMPLETE);
  if (jit != 0 && !jit_warned) {  // matching still works, only slower
    log.warn("redact", "PCRE2 JIT unavailable; using the interpreter",
             json::object({{"rule", what}, {"error", pcre2_message(jit)}}));
    jit_warned = true;
  }
  return code;
}

Result<void> Redactor::Impl::compile_all() {
  constexpr std::array<uint16_t, 2> kP{'p', 0};
  constexpr std::array<uint16_t, 2> kS{'s', 0};
  for (const RuleSpec& spec : kRules) {
    auto code = compile(spec.name, spec.source, spec.caseless ? PCRE2_CASELESS : 0);
    if (!code) return std::unexpected(code.error());
    const int p = pcre2_substring_number_from_name(code->get(), kP.data());
    const int s = pcre2_substring_number_from_name(code->get(), kS.data());
    rules.push_back({spec.name, std::move(*code), spec.check, p > 0 ? static_cast<uint32_t>(p) : 0,
                     s > 0 ? static_cast<uint32_t>(s) : 0});
  }
  struct CheckSpec {
    Code& slot;
    std::string_view name;
    std::string_view source;
    uint32_t options;
  };
  const std::array<CheckSpec, 5> checks{{
      {placeholder, "PLACEHOLDER", kPlaceholder, PCRE2_CASELESS},
      {uuid, "UUID", kUuid, PCRE2_CASELESS | PCRE2_DOLLAR_ENDONLY},
      {camel, "camelCase", kCamel, PCRE2_DOLLAR_ENDONLY},
      {user_word, "url_password word", kUserWord, PCRE2_CASELESS | PCRE2_DOLLAR_ENDONLY},
      {api_key, "api key name", kApiKey, PCRE2_CASELESS},
  }};
  for (const CheckSpec& c : checks) {
    auto code = compile(c.name, c.source, c.options);
    if (!code) return std::unexpected(code.error());
    c.slot = std::move(*code);
  }
  context.reset(pcre2_match_context_create(nullptr));
  if (!context) return fail("redact: cannot allocate a PCRE2 match context");
  // JS regexes have no step limit; these rules are bounded, so lift PCRE2's limits instead of failing early.
  static_cast<void>(pcre2_set_match_limit(context.get(), std::numeric_limits<uint32_t>::max()));  // always 0
  static_cast<void>(pcre2_set_depth_limit(context.get(), std::numeric_limits<uint32_t>::max()));  // always 0
  return {};
}

Result<void> Redactor::Impl::create_key() const {
#ifdef _WIN32  // path.dirname: Windows accepts both separators
  const size_t cut = key_path.find_last_of("/\\");
#else
  const size_t cut = key_path.find_last_of('/');
#endif
  if (cut != std::string::npos && cut > 0) {
    auto made = fsx::mkdirs(key_path.substr(0, cut));
    if (!made) return std::unexpected(made.error());
  }
  auto bytes = crypto::random_bytes(32);
  if (!bytes) return std::unexpected(bytes.error());
  auto written = fsx::write_file(key_path, text::hex_encode(*bytes), true);
  if (!written) return std::unexpected(written.error());
  log.warn("redact", "created new redaction key; copy it to every collector machine so tags match",
           json::object({{"path", key_path}}));
  return {};
}

Result<std::string> Redactor::Impl::hmac_key() const {
  const std::scoped_lock lock(key_mu);  // the first hit may come from several threads at once
  if (key) return *key;
  if (!fsx::exists(key_path)) {
    auto made = create_key();
    if (!made) return fail(std::format("redact: cannot create the redaction key: {}", made.error().message));
  }
  auto raw = fsx::read_file(key_path, 0, kMaxKeyFile);
  if (!raw) return fail(std::format("redact: cannot read the redaction key: {}", raw.error().message));
  key = text::hex_decode(text::js_trim(text::decode_utf8(*raw)));  // Buffer.from(readFileSync(p, 'utf8').trim(), 'hex')
  log.debug("redact", "loaded redaction key", json::object({{"path", key_path}, {"bytes", key->size()}}));
  return *key;
}

Result<bool> Redactor::Impl::find(std::string_view what, const pcre2_code& code, Units subject, size_t start,
                                  pcre2_match_data& md) const {
  static constexpr std::array<uint16_t, 1> kNone{};  // PCRE2 wants a non-null subject
  const Units sub = subject.empty() ? Units(kNone).first(0) : subject;
  int rc = pcre2_match(&code, sub.data(), sub.size(), start, 0, &md, context.get());
  if (rc ==
      PCRE2_ERROR_JIT_STACKLIMIT) {  // the JIT's 32 KiB stack ran out; the interpreter keeps its frames on the heap
    log.debug("redact", "PCRE2 JIT stack limit; retrying with the interpreter",
              json::object({{"rule", what}, {"units", sub.size()}}));
    rc = pcre2_match(&code, sub.data(), sub.size(), start, PCRE2_NO_JIT, &md, context.get());
  }
  if (rc == PCRE2_ERROR_NOMATCH) return false;
  if (rc < 0) {
    const std::string msg =
        std::format("redact: rule {} failed at unit {} of {}: {}", what, start, sub.size(), pcre2_message(rc));
    log.error("redact", "PCRE2 match failed", json::object({{"rule", what}, {"error", msg}}));
    return fail(msg);
  }
  return true;
}

Result<bool> Redactor::Impl::test(const Code& code, Units subject, pcre2_match_data& md) const {
  return find("check", *code, subject, 0, md);
}

Result<bool> Redactor::Impl::looks_random(Units s, pcre2_match_data& md) const {
  auto placeholder_hit = test(placeholder, s, md);
  if (!placeholder_hit || *placeholder_hit) return placeholder_hit.transform([](bool) { return false; });
  const size_t digits = count(s, [](uint16_t c) { return c >= '0' && c <= '9'; });
  const size_t letters = count(s, [](uint16_t c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); });
  if (digits < 2 || letters < 2 || entropy(s) < 3.5) return false;
  auto camel_hit = test(camel, s, md);
  if (!camel_hit || *camel_hit) return camel_hit.transform([](bool) { return false; });
  return test(uuid, s, md).transform([](bool hit) { return !hit; });
}

Result<bool> Redactor::Impl::passes(Check check, Units secret, Units prefix, pcre2_match_data& md) const {
  switch (check) {
    case Check::none:
      return true;
    case Check::not_placeholder:
      return test(placeholder, secret, md).transform([](bool hit) { return !hit; });
    case Check::url_password: {
      auto ph = test(placeholder, secret, md);
      if (!ph || *ph) return ph.transform([](bool) { return false; });
      return test(user_word, secret, md).transform([](bool hit) { return !hit; });
    }
    case Check::generic: {
      auto random = looks_random(secret, md);
      if (!random || *random) return random;
      auto id = test(uuid, secret, md);  // e.g. Exa keys are UUIDs
      if (!id || !*id) return id;
      return test(api_key, prefix, md);
    }
  }
  return fail("redact: unknown check");
}

Result<std::string> Redactor::Impl::tag_for(std::string_view rule, Units secret) const {
  auto k = hmac_key();
  if (!k) return std::unexpected(k.error());
  // createHmac().update(string) hashes UTF-8, with lone surrogates as U+FFFD (Buffer.from rules).
  const std::string mac = crypto::hmac_sha256(*k, text::to_utf8(text::from_u16(secret)));
  return std::format("<REDACTED:{}:{}>", rule, text::hex_encode(std::string_view(mac).substr(0, 4)));
}

Result<bool> Redactor::Impl::run_rule(const CompiledRule& rule, U16& units, bool fit, pcre2_match_data& md,
                                      std::vector<Hit>& hits) const {
  const Units all(units);
  U16 out;
  size_t copied = 0;  // all[0, copied) is already in `out`
  const auto append = [&](size_t from, size_t to) {
    const Units part = all.subspan(from, to - from);
    out.insert(out.end(), part.begin(), part.end());
  };
  bool replaced = false;
  size_t pos = 0;
  // Like String.prototype.replace with a global regex: left to right, no overlaps, all matches on this rule's input.
  for (size_t round = 0; round <= all.size() && pos <= all.size(); ++round) {
    auto found = find(rule.name, *rule.code, all, pos, md);
    if (!found) return std::unexpected(found.error());
    if (!*found) break;
    const std::span<const PCRE2_SIZE> ov(pcre2_get_ovector_pointer(&md), size_t{2} * pcre2_get_ovector_count(&md));
    const auto group = [&](uint32_t g) -> std::optional<Range> {
      if (g == 0 || 2 * g + 1 >= ov.size() || ov[2 * g] == PCRE2_UNSET) return std::nullopt;
      return Range{ov[2 * g], ov[2 * g + 1]};
    };
    const Match m{{ov[0], ov[1]}, group(rule.p), group(rule.s)};
    pos = m.all.end > m.all.start ? m.all.end : m.all.end + 1;  // AdvanceStringIndex after an empty match
    const Range sr = m.s.value_or(m.all);                       // secret = g.s ?? m
    const Units secret = all.subspan(sr.start, sr.end - sr.start);
    const Units prefix = m.p ? all.subspan(m.p->start, m.p->end - m.p->start) : Units{};
    auto ok = passes(rule.check, secret, prefix, md);
    if (!ok) return std::unexpected(ok.error());
    if (!*ok) continue;  // keep the match as it is; scanning goes on after it
    auto tag = tag_for(rule.name, secret);
    if (!tag) return std::unexpected(tag.error());
    const std::string t = fit ? fit_tag(std::move(*tag), secret.size()) : std::move(*tag);
    // (g.p ?? '') + tag + (g.s !== undefined ? m.slice(p.length + secret.length) : '')
    const size_t tail = m.s ? std::min(m.all.start + prefix.size() + secret.size(), m.all.end) : m.all.end;
    append(copied, m.all.start);
    out.insert(out.end(), prefix.begin(), prefix.end());
    out.insert(out.end(), t.begin(), t.end());
    append(tail, m.all.end);
    hits.push_back({std::string(rule.name), t});
    copied = m.all.end;
    replaced = true;
  }
  if (!replaced) return false;
  append(copied, all.size());
  units = std::move(out);
  return true;
}

Result<std::vector<Hit>> Redactor::Impl::apply(U16& units, bool fit, uint32_t mask) const {
  const MatchData md(pcre2_match_data_create(kMaxGroups + 1, nullptr));
  if (!md) return fail("redact: cannot allocate PCRE2 match data");
  std::vector<Hit> hits;
  bool changed = false;
  for (size_t r = 0; r < rules.size(); ++r) {
    // Until a rule changes the text, a rule the prefilter ruled out cannot match.
    if (!changed && (mask & bit(r)) == 0) continue;
    auto replaced = run_rule(rules[r], units, fit, *md, hits);
    if (!replaced) return std::unexpected(replaced.error());
    changed = changed || *replaced;
  }
  return hits;
}

Result<Redacted> Redactor::Impl::redact(std::string_view s, bool binary) const {
  const uint32_t mask = candidates(s);
  if (mask == 0) return Redacted{std::string(s), {}};
  U16 units = binary ? text::latin1_to_u16(s) : text::to_u16(s);
  auto hits = apply(units, binary, mask);
  if (!hits) return std::unexpected(hits.error());
  if (hits->empty()) return Redacted{std::string(s), {}};
  return Redacted{binary ? text::u16_to_latin1(units) : text::from_u16(units), std::move(*hits)};
}

Redactor::Redactor(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Redactor::Redactor(Redactor&& other) noexcept = default;
Redactor& Redactor::operator=(Redactor&& other) noexcept = default;
Redactor::~Redactor() = default;

Result<Redactor> Redactor::create(Log& log, std::string key_path) {
  auto impl = std::make_unique<Impl>(log, std::move(key_path));
  auto compiled = impl->compile_all();
  if (!compiled) return std::unexpected(compiled.error());
  return Redactor(std::move(impl));
}

const std::string& Redactor::key_path() const { return impl_->key_path; }

Result<Redacted> Redactor::redact_text(std::string_view s) const { return impl_->redact(s, false); }

Result<Redacted> Redactor::redact_json(std::string_view s) const {
  auto r = impl_->redact(s, false);
  if (!r || r->hits.empty() || json::parse(r->text)) return r;
  auto doc = json::parse(s);
  if (!doc) return r;
  impl_->log.debug("redact", "raw-text redaction broke JSON; falling back to value walk");
  // Redact every string value, depth first in property order (the recursive walk in redact.ts, with a stack).
  std::vector<Hit> hits;
  std::vector<json::Value*> stack{&*doc};
  for (size_t n = 0; !stack.empty() && n <= s.size(); ++n) {  // each value takes at least one byte of `s`
    json::Value& v = *stack.back();
    stack.pop_back();
    if (v.is_string()) {
      auto x = impl_->redact(v.str(), false);
      if (!x) return std::unexpected(x.error());
      if (x->hits.empty()) continue;
      hits.insert(hits.end(), std::make_move_iterator(x->hits.begin()), std::make_move_iterator(x->hits.end()));
      v = json::Value(std::move(x->text));
    } else if (json::Array* a = v.mutable_arr()) {
      for (auto it = a->rbegin(); it != a->rend(); ++it) stack.push_back(&*it);
    } else if (json::Object* o = v.mutable_obj()) {
      for (auto it = o->rbegin(); it != o->rend(); ++it) stack.push_back(&it->second);
    }
  }
  if (!stack.empty()) return fail("redact: JSON walk did not finish");  // cannot happen: see the loop bound
  auto out = json::stringify(*doc);
  if (!out) return fail("redact: JSON.stringify gave undefined");
  return Redacted{std::move(*out), std::move(hits)};
}

Result<RedactedBytes> Redactor::redact_bytes(std::string_view b) const {
  auto r = impl_->redact(b, true);
  if (!r) return std::unexpected(r.error());
  return RedactedBytes{std::move(r->text), std::move(r->hits)};
}

}  // namespace tdb
