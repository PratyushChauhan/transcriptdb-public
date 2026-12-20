#include "core/crypto.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <format>
#include <span>
#include <vector>

#if defined(_WIN32)  // OS random source: BCryptGenRandom on Windows, arc4random_buf on macOS, getrandom on Linux
// clang-format off
#include <windows.h>
#include <bcrypt.h>
// clang-format on
#elif defined(__APPLE__)
#include <cstdlib>
#else
#include <sys/random.h>

#include <cerrno>
#include <system_error>
#endif

namespace tdb::crypto {
namespace {

constexpr std::array<uint32_t, 64> kRound = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
    0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
    0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

/** Byte `i` of `s` as an unsigned 32-bit value. */
constexpr uint32_t byte_at(std::string_view s, size_t i) { return static_cast<uint8_t>(s[i]); }

/** Incremental SHA-256 (FIPS 180-4). */
class Sha256 {
 public:
  void update(std::string_view data) {
    bits_ += uint64_t{data.size()} * 8;
    if (fill_ > 0) {  // complete the buffered partial block first
      const size_t n = std::min(data.size(), kBlock - fill_);
      std::ranges::copy(data.substr(0, n), std::span(block_).subspan(fill_).begin());
      fill_ += n;
      data.remove_prefix(n);
      if (fill_ < kBlock) return;
      compress(std::string_view(block_.data(), kBlock));
      fill_ = 0;
    }
    for (; data.size() >= kBlock; data.remove_prefix(kBlock)) compress(data.substr(0, kBlock));  // whole blocks in place
    std::ranges::copy(data, block_.begin());
    fill_ = data.size();
  }

  /** Pads, finishes and returns the 32-byte digest. The object must not be used afterwards. */
  [[nodiscard]] std::string digest() {
    const uint64_t bits = bits_;
    std::array<char, kBlock> pad{};
    pad[0] = static_cast<char>(0x80);
    update(std::string_view(pad.data(), fill_ < 56 ? 56 - fill_ : 120 - fill_));
    std::array<char, 8> len{};
    for (size_t i = 0; i < len.size(); ++i) len[i] = static_cast<char>(bits >> (56 - 8 * i));
    update(std::string_view(len.data(), len.size()));
    std::string out(32, '\0');
    for (size_t i = 0; i < out.size(); ++i) out[i] = static_cast<char>(h_[i / 4] >> (24 - 8 * (i % 4)));
    return out;
  }

 private:
  static constexpr size_t kBlock = 64;

  void compress(std::string_view block) {
    std::array<uint32_t, 64> w{};
    for (size_t i = 0; i < 16; ++i) {
      w[i] = byte_at(block, 4 * i) << 24 | byte_at(block, 4 * i + 1) << 16 | byte_at(block, 4 * i + 2) << 8 | byte_at(block, 4 * i + 3);
    }
    for (size_t i = 16; i < 64; ++i) {
      const uint32_t s0 = std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const uint32_t s1 = std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h_[0];
    uint32_t b = h_[1];
    uint32_t c = h_[2];
    uint32_t d = h_[3];
    uint32_t e = h_[4];
    uint32_t f = h_[5];
    uint32_t g = h_[6];
    uint32_t h = h_[7];
    for (size_t i = 0; i < 64; ++i) {
      const uint32_t t1 = h + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) + ((e & f) ^ (~e & g)) + kRound[i] + w[i];
      const uint32_t t2 = (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      h = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    const std::array<uint32_t, 8> add = {a, b, c, d, e, f, g, h};
    for (size_t i = 0; i < h_.size(); ++i) h_[i] += add[i];
  }

  std::array<uint32_t, 8> h_ = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  std::array<char, kBlock> block_{};
  size_t fill_ = 0;
  uint64_t bits_ = 0;
};

constexpr size_t kMaxRandom = 65536;

}  // namespace

std::string sha256(std::string_view data) {
  Sha256 s;
  s.update(data);
  return s.digest();
}

std::string hmac_sha256(std::string_view key, std::string_view msg) {
  std::string k = key.size() > 64 ? sha256(key) : std::string(key);
  k.resize(64, '\0');
  std::string ipad = k;
  std::string opad = k;
  for (size_t i = 0; i < k.size(); ++i) {
    ipad[i] = static_cast<char>(k[i] ^ 0x36);
    opad[i] = static_cast<char>(k[i] ^ 0x5c);
  }
  Sha256 inner;
  inner.update(ipad);
  inner.update(msg);
  Sha256 outer;
  outer.update(opad);
  outer.update(inner.digest());
  return outer.digest();
}

Result<std::string> random_bytes(size_t n) {
  if (n > kMaxRandom) return fail(std::format("random_bytes: {} bytes requested, at most {}", n, kMaxRandom));
  if (n == 0) return std::string();  // BCryptGenRandom refuses an empty buffer
#if defined(_WIN32)  // one OS source per platform, as at the top of the file
  std::vector<UCHAR> buf(n);
  const NTSTATUS st = BCryptGenRandom(nullptr, buf.data(), static_cast<ULONG>(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
  if (st != 0) return fail(std::format("BCryptGenRandom failed: NTSTATUS {:#x}", static_cast<unsigned long>(st)));
  return std::string(buf.begin(), buf.end());
#elif defined(__APPLE__)
  std::string out(n, '\0');
  arc4random_buf(out.data(), n);  // cannot fail
  return out;
#else
  std::string out(n, '\0');
  size_t got = 0;
  // getrandom returns at most 33554431 bytes per call and only short reads when interrupted; 64 tries is plenty.
  for (int tries = 0; got < n && tries < 64; ++tries) {
    const ssize_t r = ::getrandom(std::span(out).subspan(got).data(), n - got, 0);
    if (r < 0 && errno != EINTR) return fail("getrandom failed: " + std::system_category().message(errno));
    if (r > 0) got += static_cast<size_t>(r);
  }
  if (got < n) return fail(std::format("getrandom: only {} of {} bytes after 64 tries", got, n));
  return out;
#endif
}

}  // namespace tdb::crypto
