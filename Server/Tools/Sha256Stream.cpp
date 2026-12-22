#include "Sha256Stream.h"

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
#endif

#include <algorithm>
#include <climits>

namespace mmo::tools::exp16cli {

using persist::crypto::CryptoError;

#ifdef _WIN32
struct Sha256Stream::Impl {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    bool done = false;
    ~Impl()
    {
        if (h) BCryptDestroyHash(h);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    }
};

Sha256Stream::Sha256Stream() : impl_(new Impl)
{
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&impl_->alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)))
        throw CryptoError("sha256 stream: BCryptOpenAlgorithmProvider failed");
    if (!BCRYPT_SUCCESS(BCryptCreateHash(impl_->alg, &impl_->h, nullptr, 0, nullptr, 0, 0)))
        throw CryptoError("sha256 stream: BCryptCreateHash failed");
}

void Sha256Stream::Update(const void* data, std::size_t len)
{
    if (impl_->done) throw CryptoError("sha256 stream: Update after Final");
    auto* p = static_cast<const unsigned char*>(data);
    while (len > 0) {
        const ULONG n = ULONG(std::min<std::size_t>(len, std::size_t(1) << 30));
        if (!BCRYPT_SUCCESS(BCryptHashData(impl_->h, const_cast<PUCHAR>(p), n, 0)))
            throw CryptoError("sha256 stream: BCryptHashData failed");
        p += n;
        len -= n;
    }
}

std::string Sha256Stream::FinalHex()
{
    if (impl_->done) throw CryptoError("sha256 stream: Final called twice");
    impl_->done = true;
    unsigned char out[32];
    if (!BCRYPT_SUCCESS(BCryptFinishHash(impl_->h, out, ULONG(sizeof out), 0)))
        throw CryptoError("sha256 stream: BCryptFinishHash failed");
    return persist::crypto::ToHex(out, sizeof out);
}
#else
struct Sha256Stream::Impl {
    EVP_MD_CTX* ctx = nullptr;
    bool done = false;
    ~Impl() { EVP_MD_CTX_free(ctx); }
};

Sha256Stream::Sha256Stream() : impl_(new Impl)
{
    impl_->ctx = EVP_MD_CTX_new();
    if (!impl_->ctx || EVP_DigestInit_ex(impl_->ctx, EVP_sha256(), nullptr) != 1)
        throw CryptoError("sha256 stream: EVP_DigestInit_ex failed");
}

void Sha256Stream::Update(const void* data, std::size_t len)
{
    if (impl_->done) throw CryptoError("sha256 stream: Update after Final");
    if (len > 0 && EVP_DigestUpdate(impl_->ctx, data, len) != 1) throw CryptoError("sha256 stream: EVP_DigestUpdate failed");
}

std::string Sha256Stream::FinalHex()
{
    if (impl_->done) throw CryptoError("sha256 stream: Final called twice");
    impl_->done = true;
    unsigned char out[EVP_MAX_MD_SIZE];
    unsigned int n = 0;
    if (EVP_DigestFinal_ex(impl_->ctx, out, &n) != 1 || n != 32) throw CryptoError("sha256 stream: EVP_DigestFinal_ex failed");
    return persist::crypto::ToHex(out, n);
}
#endif

Sha256Stream::~Sha256Stream() = default;

}  // namespace mmo::tools::exp16cli
