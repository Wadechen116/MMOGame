#include "MapFormat.h"
#include <algorithm>
#include <fstream>
#include <new>

namespace MapFormat {
namespace {
uint16_t U16(const uint8_t* p) { return uint16_t(uint16_t(p[0]) | uint16_t(uint16_t(p[1])<<8)); }
uint32_t U32(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1])<<8) | (uint32_t(p[2])<<16) | (uint32_t(p[3])<<24); }
struct Header { uint32_t map=0, revision=0; uint16_t width=0,height=0; uint64_t cells=0; };
Error ValidateHeader(const uint8_t* p, std::size_t size, uint32_t expected, Header& h) {
    if (!p || size<kHeaderBytes || !expected || expected>65535 ||
        p[0]!='M' || p[1]!='M' || p[2]!='O' || p[3]!='M' || U16(p+4)!=1 || U16(p+6)!=kHeaderBytes)
        return Error::Header;
    h.map=U32(p+8); h.width=U16(p+12); h.height=U16(p+14); h.revision=U32(p+20);
    if (!h.map || h.map>65535 || h.map!=expected || !h.revision) return Error::Header;
    for (std::size_t i=24;i<48;++i) if (p[i]) return Error::Header;
    if (!h.width || !h.height || h.width>4096 || h.height>4096) return Error::Dimensions;
    h.cells=uint64_t(h.width)*h.height;
    if (h.cells>kMaxCells || U32(p+16)!=h.cells) return Error::Dimensions;
    return Error::Ok;
}
} // namespace
Error Parse(const uint8_t* bytes, std::size_t size, uint32_t expectedMap, DigestBackend backend, Map& out) {
    Header h; const Error valid=ValidateHeader(bytes,size,expectedMap,h);
    if (valid!=Error::Ok) return valid;
    if (uint64_t(size)!=kHeaderBytes+h.cells) return Error::Length;
    // Validate cell bytes before allocating the owned immutable grid.
    for (uint64_t i=0;i<h.cells;++i) {
        const auto cell=bytes[kHeaderBytes+std::size_t(i)];
        if ((cell&0x80) || (cell&0x0f)>8) return Error::Cell;
        if ((cell&0x0f)==2 && (cell&(TerrainCollision::kPlayer|TerrainCollision::kMonster))!=
                (TerrainCollision::kPlayer|TerrainCollision::kMonster)) return Error::Cell;
        const uint64_t x=i%h.width,y=i/h.width;
        if ((x==0 || y==0 || x+1==h.width || y+1==h.height) &&
            (cell&(TerrainCollision::kPlayer|TerrainCollision::kMonster))!=
                (TerrainCollision::kPlayer|TerrainCollision::kMonster)) return Error::Cell;
    }
    Map candidate;
    const std::array<uint8_t,32> zeros{};
    const ByteSpan spans[]={{bytes,48},{zeros.data(),zeros.size()},{bytes+kHeaderBytes,size-kHeaderBytes}};
    if (!backend.sha256 || !backend.sha256(spans,3,candidate.digest)) return Error::Resource;
    if (!std::equal(candidate.digest.begin(),candidate.digest.end(),bytes+48)) return Error::Digest;
    try {
        std::vector<uint8_t> cells(bytes+kHeaderBytes,bytes+size);
        candidate.grid=TerrainCollision::CollisionGrid::Create(h.map,h.revision,h.width,h.height,std::move(cells));
        if (!candidate.grid) return Error::Cell;
        out=std::move(candidate);
        return Error::Ok;
    } catch (const std::bad_alloc&) { return Error::Resource; }
}
Error Read(const std::string& path, uint32_t expectedMap, DigestBackend backend, Map& out) {
    std::ifstream input(path,std::ios::binary);
    std::array<uint8_t,kHeaderBytes> header{};
    if (!input.read(reinterpret_cast<char*>(header.data()),std::streamsize(header.size()))) return Error::File;
    Header h; const Error valid=ValidateHeader(header.data(),header.size(),expectedMap,h);
    if (valid!=Error::Ok) return valid;
    try {
        std::vector<uint8_t> bytes(std::size_t(kHeaderBytes+h.cells));
        std::copy(header.begin(),header.end(),bytes.begin());
        if (!input.read(reinterpret_cast<char*>(bytes.data()+kHeaderBytes),std::streamsize(h.cells))) return Error::File;
        char tail=0;
        if (input.get(tail)) return Error::Length;
        if (!input.eof()) return Error::File;
        return Parse(bytes.data(),bytes.size(),expectedMap,backend,out);
    } catch (const std::bad_alloc&) { return Error::Resource; }
}
} // namespace MapFormat
