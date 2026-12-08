#include "MotionRules.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

namespace {
unsigned checks = 0;
void Check(bool value,int line)
{ ++checks; if (!value) { std::fprintf(stderr,"FAIL MotionRules line %d\n",line); std::exit(1); } }
#define CHECK(value) Check(bool(value),__LINE__)
// Independent quadratic duplicate oracle from the established wire contract.
bool Reference(const char* bytes,size_t size)
{
    if (!bytes || size < sizeof(S2C_WorldSnapshot)) return false;
    S2C_WorldSnapshot header{}; std::memcpy(&header,bytes,sizeof header);
    if (header.flags > 1 || header.count > 200 || !header.partCount || header.partCount > 64 ||
        header.partIndex >= header.partCount || size != sizeof header+size_t(header.count)*sizeof(MotionEntity)) return false;
    std::vector<MotionEntity> entities(header.count);
    for (size_t i = 0; i < header.count; ++i) {
        std::memcpy(&entities[i],bytes+sizeof header+i*sizeof(MotionEntity),sizeof(MotionEntity));
        if (!MotionRules::Valid(entities[i])) return false;
        for (size_t j = 0; j < i; ++j)
            if (entities[j].kind == entities[i].kind && entities[j].id == entities[i].id) return false;
    }
    return true;
}
std::vector<char> Frame(unsigned count)
{
    const S2C_WorldSnapshot header{100,uint16_t(count),1,0,1};
    std::vector<char> bytes(sizeof header+count*sizeof(MotionEntity)); std::memcpy(bytes.data(),&header,sizeof header);
    for (unsigned i = 0; i < count; ++i) {
        const MotionEntity entity{i+1,uint8_t(1+i%2),int32_t(i*64),-int32_t(i*64),uint8_t(i%4),uint8_t(i%4)};
        std::memcpy(bytes.data()+sizeof header+i*sizeof entity,&entity,sizeof entity);
    }
    return bytes;
}
void Differential()
{
    std::mt19937 random(0x6d6f7469u);
    for (unsigned trial = 0; trial < 6000; ++trial) {
        const unsigned count = random()%201;
        auto bytes = Frame(count);
        if (count) {
            const unsigned index = random()%count;
            MotionEntity entity{}; const auto offset = sizeof(S2C_WorldSnapshot)+index*sizeof entity;
            std::memcpy(&entity,bytes.data()+offset,sizeof entity);
            switch (random()%9) {
            case 0: entity.id = 0; break;
            case 1: entity.kind = 3; break;
            case 2: entity.qx = 640000001; break;
            case 3: entity.qy = -640000001; break;
            case 4: entity.direction = 4; break;
            case 5: entity.state = 4; break;
            case 6: if (index) std::memcpy(&entity,bytes.data()+sizeof(S2C_WorldSnapshot),sizeof entity); break;
            default: break;
            }
            std::memcpy(bytes.data()+offset,&entity,sizeof entity);
        }
        switch (random()%9) {
        case 0: bytes.resize(bytes.size()-1); break;
        case 1: bytes.push_back(0); break;
        case 2: bytes[6] = 2; break; // reserved flags
        case 3: bytes[9] = 65; bytes[10] = 0; break;
        case 4: bytes[7] = bytes[9]; bytes[8] = bytes[10]; break;
        default: break;
        }
        CHECK(MotionRules::Snapshot(bytes.data(),bytes.size()) == Reference(bytes.data(),bytes.size()));
    }
}
void Boundaries()
{
    CHECK(!MotionRules::Snapshot(nullptr,sizeof(S2C_WorldSnapshot)));
    auto bytes = Frame(200); CHECK(MotionRules::Snapshot(bytes.data(),bytes.size()));
    for (size_t length = 0; length < bytes.size(); ++length) CHECK(!MotionRules::Snapshot(bytes.data(),length));
    MotionEntity first{}; std::memcpy(&first,bytes.data()+sizeof(S2C_WorldSnapshot),sizeof first);
    auto sameId = first; sameId.kind = 2;
    std::memcpy(bytes.data()+sizeof(S2C_WorldSnapshot)+199*sizeof sameId,&sameId,sizeof sameId);
    CHECK(MotionRules::Snapshot(bytes.data(),bytes.size())); // id is scoped by entity kind
    std::memcpy(bytes.data()+sizeof(S2C_WorldSnapshot)+199*sizeof first,&first,sizeof first);
    CHECK(!MotionRules::Snapshot(bytes.data(),bytes.size()));
    bytes = Frame(0); CHECK(MotionRules::Snapshot(bytes.data(),bytes.size()));
    auto header = S2C_WorldSnapshot{0,0,1,63,64}; std::memcpy(bytes.data(),&header,sizeof header);
    CHECK(MotionRules::Snapshot(bytes.data(),bytes.size()));
    header.partIndex = 64; std::memcpy(bytes.data(),&header,sizeof header); CHECK(!MotionRules::Snapshot(bytes.data(),bytes.size()));
    bytes = Frame(201); CHECK(!MotionRules::Snapshot(bytes.data(),bytes.size()));
    bytes = Frame(0); header = {0,0,0,0,1}; std::memcpy(bytes.data(),&header,sizeof header);
    CHECK(MotionRules::Snapshot(bytes.data(),bytes.size())); // empty delta
    header.partCount = 0; std::memcpy(bytes.data(),&header,sizeof header); CHECK(!MotionRules::Snapshot(bytes.data(),bytes.size()));
    bytes = Frame(2);
    MotionEntity edge{UINT32_MAX,1,-640000000,640000000,3,3};
    std::memcpy(bytes.data()+sizeof(S2C_WorldSnapshot),&edge,sizeof edge);
    edge.kind = 2; edge.qx = 640000000; edge.qy = -640000000;
    std::memcpy(bytes.data()+sizeof(S2C_WorldSnapshot)+sizeof edge,&edge,sizeof edge);
    CHECK(MotionRules::Snapshot(bytes.data(),bytes.size()));
    edge.kind = 1; std::memcpy(bytes.data()+sizeof(S2C_WorldSnapshot)+sizeof edge,&edge,sizeof edge);
    CHECK(!MotionRules::Snapshot(bytes.data(),bytes.size()));
    edge.id = UINT32_MAX-1; edge.qy = -640000001;
    std::memcpy(bytes.data()+sizeof(S2C_WorldSnapshot)+sizeof edge,&edge,sizeof edge);
    CHECK(!MotionRules::Snapshot(bytes.data(),bytes.size()));
}
void Bench()
{
    auto bytes = Frame(200); volatile unsigned sum = 0;
    const auto measure = [&](auto validate) {
        const auto start = std::chrono::steady_clock::now();
        for (unsigned i = 0; i < 5000; ++i) { std::memcpy(bytes.data(),&i,sizeof i); sum += unsigned(validate(bytes.data(),bytes.size())); }
        return std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
    };
    const double oldMs = measure(Reference),newMs = measure(MotionRules::Snapshot);
    std::printf("Snapshot validator microbench: quadratic %.3f ms, sorted %.3f ms (5000 x 200 entities; checksum %u)\n",oldMs,newMs,unsigned(sum));
}
}
int main(int argc,char** argv)
{
    Boundaries(); Differential();
    std::printf("PASS MotionRules %u checks\n",checks);
    if (argc == 2 && std::string(argv[1]) == "--bench") Bench();
}
