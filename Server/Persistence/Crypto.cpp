#include "Crypto.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#else
#include <openssl/evp.h>
#include <openssl/rand.h>
#endif

#include <climits>

namespace mmo::persist::crypto {

Bytes Pbkdf2HmacSha256(const std::string& password, const Bytes& salt, uint32_t iterations, size_t outLen)
{
    if (iterations == 0 || outLen == 0 || outLen > 1024 || password.size() > INT_MAX || salt.size() > INT_MAX)
        throw CryptoError("pbkdf2: bad parameters");
    Bytes out(outLen);
#ifdef _WIN32
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG)))
        throw CryptoError("pbkdf2: BCryptOpenAlgorithmProvider failed");
    NTSTATUS st = BCryptDeriveKeyPBKDF2(alg,
        reinterpret_cast<PUCHAR>(const_cast<char*>(password.data())), ULONG(password.size()),
        const_cast<PUCHAR>(salt.data()), ULONG(salt.size()), iterations, out.data(), ULONG(out.size()), 0);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!BCRYPT_SUCCESS(st)) throw CryptoError("pbkdf2: BCryptDeriveKeyPBKDF2 failed");
#else
    if (PKCS5_PBKDF2_HMAC(password.data(), int(password.size()), salt.data(), int(salt.size()), int(iterations),
                          EVP_sha256(), int(out.size()), out.data()) != 1)
        throw CryptoError("pbkdf2: PKCS5_PBKDF2_HMAC failed");
#endif
    return out;
}

Bytes RandomBytes(size_t n)
{
    Bytes out(n);
    if (n == 0) return out;
#ifdef _WIN32
    if (n > ULONG_MAX || !BCRYPT_SUCCESS(BCryptGenRandom(nullptr, out.data(), ULONG(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
        throw CryptoError("rng: BCryptGenRandom failed");
#else
    if (n > INT_MAX || RAND_bytes(out.data(), int(n)) != 1) throw CryptoError("rng: RAND_bytes failed");
#endif
    return out;
}

Bytes Sha256(const uint8_t* data, size_t len)
{
    Bytes out(32);
#ifdef _WIN32
    if (len > ULONG_MAX) throw CryptoError("sha256: input too large");
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)))
        throw CryptoError("sha256: BCryptOpenAlgorithmProvider failed");
    BCRYPT_HASH_HANDLE hh = nullptr;
    bool ok = BCRYPT_SUCCESS(BCryptCreateHash(alg, &hh, nullptr, 0, nullptr, 0, 0));
    ok = ok && BCRYPT_SUCCESS(BCryptHashData(hh, const_cast<PUCHAR>(data), ULONG(len), 0));
    ok = ok && BCRYPT_SUCCESS(BCryptFinishHash(hh, out.data(), ULONG(out.size()), 0));
    if (hh) BCryptDestroyHash(hh);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok) throw CryptoError("sha256: BCrypt hash failed");
#else
    unsigned int n = 0;
    if (EVP_Digest(data, len, out.data(), &n, EVP_sha256(), nullptr) != 1 || n != out.size())
        throw CryptoError("sha256: EVP_Digest failed");
#endif
    return out;
}

bool ConstantTimeEqual(const Bytes& a, const Bytes& b)
{
    if (a.size() != b.size()) return false;
    volatile uint8_t diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff = uint8_t(diff | (a[i] ^ b[i]));
    return diff == 0;
}

std::string ToHex(const uint8_t* data, size_t len)
{
    static const char* hex = "0123456789abcdef";
    std::string s;
    s.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) { s.push_back(hex[data[i] >> 4]); s.push_back(hex[data[i] & 15]); }
    return s;
}

bool FromHex(const std::string& hex, Bytes& out)
{
    if (hex.size() % 2) return false;
    auto val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    out.clear();
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = val(hex[i]), lo = val(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back(uint8_t(hi * 16 + lo));
    }
    return true;
}

namespace {
struct Parsed {
    uint32_t iterations = 0;
    Bytes salt, hash;
};

// Strict parse with all bounds checked before any KDF work.
bool Parse(const std::string& encoded, Parsed& p)
{
    static const std::string prefix = "$pbkdf2-sha256$";
    // "$pbkdf2-sha256$" + up to 7 digits + "$" + 32 hex + "$" + 64 hex
    if (encoded.size() > 15 + 7 + 1 + kSaltBytes * 2 + 1 + kHashBytes * 2 || encoded.compare(0, prefix.size(), prefix) != 0) return false;
    size_t p1 = encoded.find('$', prefix.size());
    if (p1 == std::string::npos) return false;
    size_t p2 = encoded.find('$', p1 + 1);
    if (p2 == std::string::npos) return false;
    std::string it = encoded.substr(prefix.size(), p1 - prefix.size());
    if (it.empty() || it.size() > 7 || it[0] == '0' || it.find_first_not_of("0123456789") != std::string::npos) return false;
    unsigned long v = std::stoul(it);
    if (v < kMinIterations || v > kMaxIterations) return false;
    p.iterations = uint32_t(v);
    std::string saltHex = encoded.substr(p1 + 1, p2 - p1 - 1), hashHex = encoded.substr(p2 + 1);
    if (saltHex.size() != kSaltBytes * 2 || hashHex.size() != kHashBytes * 2) return false;
    return FromHex(saltHex, p.salt) && FromHex(hashHex, p.hash);
}
} // namespace

std::string HashPassword(const std::string& password, uint32_t iterations)
{
    if (iterations < kMinIterations || iterations > kMaxIterations) throw CryptoError("hash: iterations out of bounds");
    Bytes salt = RandomBytes(kSaltBytes);
    Bytes dk = Pbkdf2HmacSha256(password, salt, iterations, kHashBytes);
    return "$pbkdf2-sha256$" + std::to_string(iterations) + "$" + ToHex(salt.data(), salt.size()) + "$" + ToHex(dk.data(), dk.size());
}

bool VerifyPassword(const std::string& password, const std::string& encoded)
{
    Parsed p;
    if (!Parse(encoded, p)) return false;
    return ConstantTimeEqual(Pbkdf2HmacSha256(password, p.salt, p.iterations, p.hash.size()), p.hash);
}

bool NeedsRehash(const std::string& encoded, uint32_t wantedIterations)
{
    Parsed p;
    return !Parse(encoded, p) || p.iterations < wantedIterations;
}

} // namespace mmo::persist::crypto
