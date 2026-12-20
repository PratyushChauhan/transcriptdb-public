#pragma once
// Secret redaction (port of src/core/redact.ts). See "Redaction" in docs/cpp-port.md. The rules are JavaScript
// regexes; PCRE2 (16-bit, no UTF mode) runs them on UTF-16 code units, so they match exactly what the TS code
// matched. Tags are `<REDACTED:<rule>:<first 8 hex of HMAC-SHA256(key, secret)>>`, so equal secrets get equal tags.

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "core/common.hpp"
#include "core/log.hpp"

namespace tdb {

/** Redacted text and one Hit per replaced secret, in replacement order. */
struct Redacted {
  std::string text;  // WTF-8
  std::vector<Hit> hits;
};

/** Redacted bytes (same length as the input) and one Hit per replaced secret. */
struct RedactedBytes {
  std::string bytes;
  std::vector<Hit> hits;
};

/**
 * Holds the compiled rules and the HMAC key. All methods are const and thread-safe: matching uses per-call match
 * data, and the key is read (or created) once, under a lock, at the first hit, like key() in redact.ts.
 */
class Redactor {
 public:
  /**
   * Compiles the rules (JIT when available, else the PCRE2 interpreter). Does not touch the key file.
   *
   * Args:
   *   log: Logger for the key-creation warning and fallbacks; must outlive the Redactor.
   *   key_path: The redaction key file (Paths::key_path).
   *
   * Returns:
   *   The redactor, or an error if a rule does not compile.
   */
  [[nodiscard]] static Result<Redactor> create(Log& log, std::string key_path);

  Redactor(Redactor&& other) noexcept;
  Redactor& operator=(Redactor&& other) noexcept;
  Redactor(const Redactor&) = delete;
  Redactor& operator=(const Redactor&) = delete;
  ~Redactor();

  /**
   * Redacts secrets in text, like `redactText`. Tags are JSON-safe, so raw JSON stays valid in the common case.
   *
   * Args:
   *   s: WTF-8 text (a JS string: from text::decode_utf8 or json::parse).
   *
   * Returns:
   *   The redacted text (`s` itself when nothing was replaced) and the hits, or an error when the key cannot be
   *   read or created or PCRE2 fails.
   */
  [[nodiscard]] Result<Redacted> redact_text(std::string_view s) const;

  /**
   * Redacts a JSON document given as text, like `redactJson`: the output still parses if the input did. When a
   * raw-text replacement broke the JSON, each decoded string value is redacted instead and the value is
   * re-serialized with JSON.stringify rules.
   *
   * Args:
   *   s: WTF-8 text.
   *
   * Returns:
   *   The redacted text and the hits, or an error as in redact_text().
   */
  [[nodiscard]] Result<Redacted> redact_json(std::string_view s) const;

  /**
   * Redacts secrets inside arbitrary bytes without changing their length, like `redactBytes` (keeps protobuf
   * framing valid). The rules see each byte as one latin1 code unit; tags are cut or padded with '*' to the
   * secret's length.
   *
   * Args:
   *   b: Any bytes.
   *
   * Returns:
   *   The bytes (unchanged when nothing was replaced) and the hits, or an error as in redact_text().
   */
  [[nodiscard]] Result<RedactedBytes> redact_bytes(std::string_view b) const;

  /**
   * Names the key file.
   *
   * Returns:
   *   The path given to create().
   */
  [[nodiscard]] const std::string& key_path() const;

 private:
  struct Impl;
  /** Args: impl: The compiled rules and key state, from create(). */
  explicit Redactor(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;  // PCRE2 handles stay out of this header
};

}  // namespace tdb
