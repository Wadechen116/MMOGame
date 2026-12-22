#pragma once
// Streaming (chunked) SHA-256 for the exp16 upgrade CLI: hashes files of any size in bounded memory.
// Backend: Windows CNG (BCryptHashData, called once per chunk) or OpenSSL EVP_DigestUpdate - the same OS/library
// primitives as persist::crypto::Sha256 (Crypto.h); no hand-written hash code (decision D7).
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace mmo::tools::exp16cli {

class Sha256Stream {
public:
    Sha256Stream();  // throws persist::crypto::CryptoError on backend failure
    ~Sha256Stream();
    Sha256Stream(const Sha256Stream&) = delete;
    Sha256Stream& operator=(const Sha256Stream&) = delete;
    // Any length, any number of calls (internally split so each backend call fits its length type).
    void Update(const void* data, std::size_t len);
    // 64 lowercase hex characters. The object is finished afterwards: further Update/Final throw.
    std::string FinalHex();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Chunk size used by every file loop of the CLI (copy, hash, compare). Peak extra memory is O(this), not O(file).
constexpr std::size_t kFileChunkBytes = std::size_t(1) << 20;

}  // namespace mmo::tools::exp16cli
