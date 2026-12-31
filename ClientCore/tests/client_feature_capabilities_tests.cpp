#include "ClientFeatureCapabilities.h"
#include <array>
#include <cstdio>
#include <limits>
namespace c=ClientFeatureCapabilities;
static unsigned checks=0,failures=0;
#define CHECK(v) do{++checks;if(!(v)){++failures;std::printf("FAIL line%u: %s\n",unsigned(__LINE__),#v);}}while(false)
int main(){
    static_assert(c::kOpcode==55&&c::kBodyVersion==1&&c::kBodySize==5,"agreed body identity");
    static_assert(sizeof(c::Body)==5,"body has no ABI padding");
    static_assert(c::Valid({0})&&c::Valid({3})&&!c::Valid({4}),"known-mask syntax");
    const std::array<c::Body,4> goldens{{c::Body{{1,0,0,0,0}},c::Body{{1,1,0,0,0}},c::Body{{1,2,0,0,0}},c::Body{{1,3,0,0,0}}}};
    const c::Body sentinel{{0x91,0x82,0x73,0x64,0x55}};
    for(std::uint32_t mask=0;mask<4;++mask){
        c::Body out=sentinel;CHECK(c::Valid({mask}));CHECK(c::Encode({mask},out));CHECK(out==goldens[mask]);
        c::Declaration decoded{0xdeadbeefu};CHECK(c::Decode(goldens[mask].data(),goldens[mask].size(),decoded));CHECK(decoded.features==mask);
        for(std::uint32_t argument=0;argument<256;++argument){
            const bool expected=(argument==1||argument==2)&&((mask&argument)!=0);
            CHECK(c::KnownHasFeature({mask},argument)==expected);
        }
    }
    for(unsigned version=0;version<256;++version)for(std::uint32_t mask=0;mask<4;++mask){
        auto body=goldens[mask];body[0]=std::uint8_t(version);c::Declaration out{0xdeadbeefu};const bool expected=version==1;
        CHECK(c::Decode(body.data(),body.size(),out)==expected);CHECK(out.features==(expected?mask:0xdeadbeefu));
    }
    // Independent byte-domain oracle: only the first feature byte can be0..3;
    // every nonzero byte at positions2..4 is a reserved feature bit.
    for(std::size_t position=1;position<5;++position)for(unsigned value=0;value<256;++value){
        c::Body body{{1,0,0,0,0}};body[position]=std::uint8_t(value);c::Declaration out{0xcafebabeu};
        const bool expected=position==1?value<4:value==0;
        CHECK(c::Decode(body.data(),body.size(),out)==expected);
        CHECK(out.features==(expected?(position==1?value:0):0xcafebabeu));
    }
    for(unsigned bit=0;bit<32;++bit){
        const std::uint32_t mask=std::uint32_t(1)<<bit;const bool expected=bit<2;c::Body out=sentinel;
        CHECK(c::Valid({mask})==expected);CHECK(c::Encode({mask},out)==expected);CHECK(expected?out==goldens[mask]:out==sentinel);
        if(!expected){out=sentinel;CHECK(!c::Encode({mask|3u},out));CHECK(out==sentinel);CHECK(!c::KnownHasFeature({mask|3u},1));CHECK(!c::KnownHasFeature({mask|3u},2));}
        CHECK(!c::KnownHasFeature({3},mask|3u));
    }
    for(std::uint32_t mask:{4u,7u,0x80000000u,std::numeric_limits<std::uint32_t>::max()}){
        c::Body out=sentinel;CHECK(!c::Encode({mask},out));CHECK(out==sentinel);
        for(std::uint32_t argument:{0u,1u,2u,3u,4u,0xffffffffu})CHECK(!c::KnownHasFeature({mask},argument));
    }
    std::array<std::uint8_t,10> storage{{1,3,0,0,0,0,0,0,0,0}};
    for(std::size_t size=0;size<=storage.size();++size){
        c::Declaration out{0xa5a5a5a5u};const bool expected=size==5;
        CHECK(c::Decode(storage.data(),size,out)==expected);CHECK(out.features==(expected?3u:0xa5a5a5a5u));
        out.features=0xa5a5a5a5u;CHECK(!c::Decode(nullptr,size,out));CHECK(out.features==0xa5a5a5a5u);
    }
    c::Declaration out{123};CHECK(!c::Decode(storage.data(),std::numeric_limits<std::size_t>::max(),out));CHECK(out.features==123);
    CHECK(!c::Decode(nullptr,5,out));CHECK(out.features==123);
    std::printf("client_feature_capabilities_tests: %u checks, %u failures\n",checks,failures);return failures?1:0;
}
