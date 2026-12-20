#pragma once
// node:crypto subset: SHA-256, HMAC-SHA-256 and OS random bytes. Digests are raw bytes; use text::hex_encode for hex.

#include <cstddef>
#include <string>
#include <string_view>

#include "core/common.hpp"

namespace tdb::crypto {

/**
 * Hashes bytes with SHA-256 (FIPS 180-4), like `createHash('sha256').update(b).digest()`.
 *
 * Args:
 *   data: The bytes to hash.
 *
 * Returns:
 *   The 32-byte digest.
 */
[[nodiscard]] std::string sha256(std::string_view data);

/**
 * Computes HMAC-SHA-256 (RFC 2104), like `createHmac('sha256', key).update(msg).digest()`.
 *
 * Args:
 *   key: The key bytes (any length; keys over 64 bytes are hashed first).
 *   msg: The message bytes.
 *
 * Returns:
 *   The 32-byte MAC.
 */
[[nodiscard]] std::string hmac_sha256(std::string_view key, std::string_view msg);

/**
 * Reads cryptographically secure random bytes from the OS, like `randomBytes(n)`.
 *
 * Args:
 *   n: How many bytes, at most 65536.
 *
 * Returns:
 *   n random bytes, or an error if n is too large or the OS source fails.
 */
[[nodiscard]] Result<std::string> random_bytes(size_t n);

}  // namespace tdb::crypto
