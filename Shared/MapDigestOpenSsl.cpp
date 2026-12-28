#include "MapDigestOpenSsl.h"
#include <openssl/evp.h>
namespace MapFormat {
namespace {
bool Sha256(const ByteSpan* spans, std::size_t count, std::array<uint8_t,32>& out) noexcept {
    std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(),EVP_MD_CTX_free);
    if (!ctx || EVP_DigestInit_ex(ctx.get(),EVP_sha256(),nullptr)!=1) return false;
    for (std::size_t i=0;i<count;++i)
        if (EVP_DigestUpdate(ctx.get(),spans[i].data,spans[i].size)!=1) return false;
    unsigned written=0;
    return EVP_DigestFinal_ex(ctx.get(),out.data(),&written)==1 && written==out.size();
}
}
DigestBackend OpenSslBackend() { return {Sha256}; }
}
