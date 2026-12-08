#include "Motion.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {
int checks = 0;
void check(bool value) { ++checks; if (!value) { std::fprintf(stderr,"FAIL check %d\n",checks); std::exit(1); } }
std::string part(uint32_t tick,uint16_t index,uint16_t count,std::initializer_list<MotionEntity> entries,uint8_t flags = 1)
{
    S2C_WorldSnapshot header{tick,uint16_t(entries.size()),flags,index,count};
    std::string result(reinterpret_cast<const char*>(&header),sizeof header);
    for (const auto& entry : entries) result.append(reinterpret_cast<const char*>(&entry),sizeof entry);
    return result;
}
}
int main()
{
    using namespace mmo::client;
    using Result = SnapshotAssembler::Result;
    check(Newer(0,0xffffffffu)); check(!Newer(0xffffffffu,0)); check(!Newer(1,1));
    SnapshotAssembler assembler;
    auto one = part(0xffffffffu,1,2,{{2,2,64,128,0,1}});
    auto zero = part(0xffffffffu,0,2,{{1,1,128,64,3,0}});
    check(assembler.Push(one.data(),one.size()) == Result::Pending); check(assembler.Batch().empty());
    check(assembler.Push(one.data(),one.size()) == Result::Ignored);
    check(assembler.Push(zero.data(),zero.size()) == Result::Complete);
    check(assembler.Batch().size() == 2 && assembler.Tick() == 0xffffffffu && assembler.Keyframe());
    check(assembler.Push(zero.data(),zero.size()) == Result::Ignored);
    auto next = part(0,0,1,{{7,2,1,1,0,0}},0);
    check(assembler.Push(next.data(),next.size()) == Result::Complete && !assembler.Keyframe());
    auto duplicateA = part(1,0,2,{{1,1,0,0,0,0}});
    auto duplicateB = part(1,1,2,{{1,1,64,64,0,0}});
    check(assembler.Push(duplicateA.data(),duplicateA.size()) == Result::Pending);
    check(assembler.Push(duplicateB.data(),duplicateB.size()) == Result::Invalid);
    check(assembler.Tick() == 0 && assembler.Batch().size() == 1);
    auto incomplete = part(2,0,2,{{1,1,0,0,0,0}});
    auto superseding = part(3,0,1,{});
    check(assembler.Push(incomplete.data(),incomplete.size()) == Result::Pending);
    check(assembler.Push(superseding.data(),superseding.size()) == Result::Complete && assembler.Batch().empty());
    auto mismatch = part(4,0,2,{}),bad = part(4,1,3,{});
    check(assembler.Push(mismatch.data(),mismatch.size()) == Result::Pending);
    check(assembler.Push(bad.data(),bad.size()) == Result::Invalid);
    for (size_t size = 0; size < zero.size(); ++size) check(assembler.Push(zero.data(),size) == Result::Invalid);
    auto invalid = part(5,0,1,{{1,1,640000001,0,0,0}});
    check(assembler.Push(invalid.data(),invalid.size()) == Result::Invalid);
    SelfPrediction prediction; prediction.Reset({50,50},1000,100,100);
    auto first = prediction.Move({51,50},3,1100,100); check(first && first->seq == 1);
    check(std::abs(prediction.Predicted().x-50.3f) < 0.001f);
    auto second = prediction.Move({51,50},3,1200,100); check(second && second->seq == 2);
    check(std::abs(prediction.Predicted().x-50.6f) < 0.001f);
    check(!prediction.Acknowledge({3,4,50,50,0},1210,100));
    check(prediction.Acknowledge({1,4,50.2f,50,1},1210,100));
    check(prediction.Pending() == 1 && std::abs(prediction.Predicted().x-50.5f) < 0.001f);
    check(std::abs(prediction.Presented(1210).x-50.6f) < 0.001f);
    check(std::abs(prediction.Presented(2210).x-50.5f) < 0.001f);
    check(prediction.Acknowledge({2,5,40,40,2},1220,100));
    check(prediction.Pending() == 0 && prediction.Presented(1220).x == 40);
    check(!prediction.Move({41,40},3,1300,0));
    check(!prediction.Move({NAN,0},0,1400,100));
    for (unsigned index = 0; index < 128; ++index) check(bool(prediction.Move({45,40},3,1500+index,100)));
    check(!prediction.Move({45,40},3,1700,100));
    prediction.Reposition({20,21},2000,100,100);
    check(prediction.Pending() == 0 && prediction.LastAck() == 130);
    check(prediction.Predicted().x == 20 && prediction.Presented(2000).y == 21);
    check(prediction.Acknowledge({130,6,40,40,0},2010,100));
    check(prediction.Predicted().x == 20 && prediction.Presented(2010).y == 21);
    auto resumed = prediction.Move({20.1f,21},3,2100,100);
    check(resumed && resumed->seq == 131 && prediction.Pending() == 1);
    check(prediction.Acknowledge({129,6,40,40,0},2110,100));
    check(prediction.Pending() == 1 && prediction.Predicted().x > 20);
    check(prediction.Acknowledge({131,7,20.1f,21,0},2120,100));
    check(prediction.Pending() == 0 && prediction.LastAck() == 131);
    SelfPrediction fresh; fresh.Reposition({10,11},1000,100,100);
    const auto freshInput = fresh.Move({10.1f,11},3,1100,100);
    check(fresh.LastAck() == 0 && freshInput && freshInput->seq == 1);
    SnapshotAssembler relocated;
    const auto oldPart = part(0xffffffffu,0,2,{}), oldTail = part(0xffffffffu,1,2,{});
    check(relocated.Push(oldPart.data(),oldPart.size()) == Result::Pending);
    relocated.DiscardPending();
    check(relocated.Push(oldTail.data(),oldTail.size()) == Result::Ignored);
    const auto wrapped = part(0,0,1,{});
    check(relocated.Push(wrapped.data(),wrapped.size()) == Result::Complete);
    relocated.DiscardPending();
    check(relocated.Push(wrapped.data(),wrapped.size()) == Result::Ignored);
    const auto after = part(1,0,1,{});
    check(relocated.Push(after.data(),after.size()) == Result::Complete);
    RemoteTrack track; track.Push({0,0},1000); track.Push({0.3f,0},1100);
    check(track.At(999,{}).x == 0); check(std::abs(track.At(1050,{}).x-0.15f) < 0.001f);
    check(std::abs(track.At(1150,{}).x-0.45f) < 0.001f);
    check(std::abs(track.At(5000,{}).x-0.6f) < 0.001f);
    track.Push({80,80},1200); check(track.At(1150,{}).x == 80);
    track.Push({10,10},1100); check(track.At(1300,{}).x == 80);
    track.Push({81,80},1200); check(track.At(1300,{}).x == 81);
    std::printf("PASS client motion %d checks\n",checks); return 0;
}
