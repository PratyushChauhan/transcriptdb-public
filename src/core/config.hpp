#pragma once
// Config files and onboarding (port of src/core/config.ts). Files are JSON in Paths::config_dir (server.json,
// collector.json) or Paths::state_dir (collector-state.json), written as `JSON.stringify(v, null, 2) + "\n"` with
// mode 0600. Values stay json::Value, so unknown fields and key order survive a load/save round trip.

#include <optional>
#include <string>
#include <string_view>

#include "core/common.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "core/paths.hpp"

namespace tdb::config {

/** The server's default port (DEFAULT_PORT). */
inline constexpr int kDefaultPort = 7745;

/**
 * Reads a JSON config file, like `load(name, fallback, dir)`.
 *
 * Args:
 *   dir: Folder, e.g. Paths::config_dir or Paths::state_dir.
 *   name: File name, e.g. "server.json".
 *   fallback: Returned when the file does not exist.
 *
 * Returns:
 *   The parsed value or `fallback`, or an error when the file cannot be read or is not valid JSON (the message
 *   names the path).
 */
[[nodiscard]] Result<json::Value> load(std::string_view dir, std::string_view name, json::Value fallback);

/**
 * Writes a JSON config file as `JSON.stringify(value, null, 2) + "\n"` with mode 0600 (it may hold a token),
 * creating the folder, like `save(name, value, dir)`.
 *
 * Args:
 *   dir: Folder.
 *   name: File name.
 *   value: The value (undefined writes "undefined\n", as in TS).
 *
 * Returns:
 *   Nothing, or an error.
 */
[[nodiscard]] Result<void> save(std::string_view dir, std::string_view name, const json::Value& value);

/**
 * Hashes an upload token, like `hashToken`: sha256 of its UTF-8 bytes (lone surrogates as U+FFFD), as hex.
 *
 * Args:
 *   token: The raw token (WTF-8).
 *
 * Returns:
 *   64 lowercase hex characters, the key under server.json `tokens`.
 */
[[nodiscard]] std::string hash_token(std::string_view token);

/**
 * Creates a token for `host` and stores its hash in server.json, like `addToken`.
 *
 * Args:
 *   paths: File locations (server.json is in config_dir).
 *   host: The machine the token belongs to.
 *
 * Returns:
 *   The raw token (`tdb_` + base64url of 24 random bytes; shown once, never stored), or an error (also when
 *   server.json has no `tokens` object, where TS threw a TypeError).
 */
[[nodiscard]] Result<std::string> add_token(const Paths& paths, std::string_view host);

/** The two one-time setup scripts for a new collector. */
struct OnboardScripts {
  std::string sh;   // macOS and Linux: `curl -fsSL <server>/v1/onboard/<code>.sh | sh`
  std::string ps1;  // Windows: `irm <server>/v1/onboard/<code>.ps1 | iex`
};

/**
 * Renders the setup scripts byte for byte like the templates in `createOnboarding`: download the binary, run
 * `setup` with the token and key, upload once, install the service.
 *
 * Args:
 *   host: Machine name (only in a comment).
 *   server: Server URL, e.g. "https://archlinux.tail1234.ts.net:7745".
 *   token: Raw upload token.
 *   key: Redaction key (64 hex characters).
 *
 * Returns:
 *   Both scripts.
 */
[[nodiscard]] OnboardScripts onboarding_scripts(std::string_view host, std::string_view server, std::string_view token,
                                                std::string_view key);

/**
 * Creates a token for `host` and writes both setup scripts (mode 0600) to `<config_dir>/onboard/<code>.sh|.ps1`, like
 * `createOnboarding`.
 *
 * Args:
 *   paths: File locations.
 *   host: The new machine's name.
 *   server: Server URL the scripts download from.
 *   key: Redaction key (64 hex characters).
 *
 * Returns:
 *   The random code (base64url of 12 random bytes, 16 characters); the server serves /v1/onboard/<code>.sh|.ps1
 *   once, within 24 hours. Or an error.
 */
[[nodiscard]] Result<std::string> create_onboarding(const Paths& paths, std::string_view host, std::string_view server,
                                                    std::string_view key);

/**
 * Takes a one-time setup script, like `takeOnboarding`: any request for a known code deletes both variants.
 *
 * Args:
 *   log: Logger (says why a script older than 24 hours was refused).
 *   paths: File locations.
 *   file: The requested name; must match `^[\w-]{16}\.(sh|ps1)$`.
 *
 * Returns:
 *   The script text (decoded like readFileSync 'utf8'), nullopt for a bad name, an unknown code or a script older
 *   than 24 hours (by mtime), or an error when a file cannot be read or deleted.
 */
[[nodiscard]] Result<std::optional<std::string>> take_onboarding(Log& log, const Paths& paths, std::string_view file);

}  // namespace tdb::config
