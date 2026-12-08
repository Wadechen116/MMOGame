#pragma once
// Password hashing for account storage. Backend: Windows CNG (bcrypt.dll) or OpenSSL libcrypto.
// No hand-written hash primitives on the production path (joint decision D7, Claude+Codex 2026-12-05).
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace mmo::persist::crypto {

using Bytes = std::vector<uint8_t>;

// Thrown when the OS/library crypto fails (RNG or KDF). Callers fail closed.
struct CryptoError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

Bytes Pbkdf2HmacSha256(const std::string& password, const Bytes& salt, uint32_t iterations, size_t outLen);
Bytes RandomBytes(size_t n);
// SHA-256 digest (32 bytes) of data. Throws CryptoError on backend failure.
Bytes Sha256(const uint8_t* data, size_t len);
bool ConstantTimeEqual(const Bytes& a, const Bytes& b);
std::string ToHex(const uint8_t* data, size_t len);
bool FromHex(const std::string& hex, Bytes& out);

// OWASP 2023 guidance for PBKDF2-HMAC-SHA256.
constexpr uint32_t kDefaultIterations = 600000;
// Verifier bounds, checked before any expensive work.
constexpr uint32_t kMinIterations = 1000;
constexpr uint32_t kMaxIterations = 2000000;
constexpr size_t kSaltBytes = 16;   // fixed
constexpr size_t kHashBytes = 32;   // fixed

// Encoded form: $pbkdf2-sha256$<iterations>$<salt hex>$<hash hex>
std::string HashPassword(const std::string& password, uint32_t iterations = kDefaultIterations);
// False for wrong password or any malformed/out-of-bounds encoding (rejected before KDF work).
// Throws CryptoError on backend failure (AccountRepo maps it to Error::Io).
bool VerifyPassword(const std::string& password, const std::string& encoded);
// True if encoded was made with fewer iterations than wanted (rehash on next successful login).
bool NeedsRehash(const std::string& encoded, uint32_t wantedIterations = kDefaultIterations);

} // namespace mmo::persist::crypto
