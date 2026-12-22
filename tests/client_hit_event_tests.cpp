#include "HitEventRules.h"
#include "ClientReleaseRules.h"

#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace {
unsigned checks = 0;
void Check(bool condition,int line)
{
    ++checks;
    if (!condition) { std::fprintf(stderr,"FAIL client hit event line %d\n",line); std::exit(1); }
}
#define CHECK(condition) Check(bool(condition),__LINE__)

S2C_HitEvent Hit()
{ return {7,uint8_t(HitEntityKind::Player),8,uint8_t(HitEntityKind::Monster),123,0}; }

void KindAndIdContract()
{
    CHECK(uint8_t(HitEntityKind::Player) == 1);
    CHECK(uint8_t(HitEntityKind::Monster) == 2);
    for (const uint8_t attacker : {uint8_t(1),uint8_t(2)}) {
        for (const uint8_t target : {uint8_t(1),uint8_t(2)}) {
            auto event = Hit(); event.attackerKind = attacker; event.targetKind = target;
            CHECK(HitEventRules::Valid(event));
            // Player and monster identifiers can overlap. The kind, not an
            // integer lookup order, identifies the entity namespace.
            event.attackerId = event.targetId = 7;
            CHECK(HitEventRules::Valid(event));
            event.attackerId = 0;
            CHECK(HitEventRules::Valid(event) == (attacker == uint8_t(HitEntityKind::Player)));
            event.attackerId = 7; event.targetId = 0;
            CHECK(!HitEventRules::Valid(event));
        }
    }
    for (unsigned kind = 0; kind <= 255; ++kind) {
        const bool validKind = kind == 1 || kind == 2;
        CHECK(HitEventRules::Kind(uint8_t(kind)) == validKind);
        auto event = Hit(); event.attackerKind = uint8_t(kind);
        CHECK(HitEventRules::Valid(event) == validKind);
        event = Hit(); event.targetKind = uint8_t(kind);
        CHECK(HitEventRules::Valid(event) == validKind);
    }
    auto redacted = Hit(); redacted.attackerId = 0;
    CHECK(HitEventRules::Valid(redacted)); // Hidden/redacted player identity is permitted.
    redacted.attackerKind = uint8_t(HitEntityKind::Monster);
    CHECK(!HitEventRules::Valid(redacted)); // A monster cannot use that redaction sentinel.
    auto high = Hit(); high.attackerId = high.targetId = UINT32_MAX;
    CHECK(HitEventRules::Valid(high));
}

void AmountAndFlagContract()
{
    CHECK(HitEventRules::Critical == 1 && HitEventRules::Skill == 2);
    CHECK(HitEventRules::MaxDamage == 1000000000);
    for (const int32_t amount : {int32_t(0),int32_t(1),int32_t(123),HitEventRules::MaxDamage}) {
        auto event = Hit(); event.damage = amount;
        CHECK(HitEventRules::Valid(event));
    }
    for (const int32_t amount : {int32_t(-1),(std::numeric_limits<int32_t>::min)(),
                               HitEventRules::MaxDamage+1,(std::numeric_limits<int32_t>::max)()}) {
        auto event = Hit(); event.damage = amount;
        CHECK(!HitEventRules::Valid(event));
    }
    for (unsigned flags = 0; flags <= 255; ++flags) {
        auto event = Hit(); event.flags = uint8_t(flags);
        CHECK(HitEventRules::Valid(event) == (flags <= 3));
    }
}

void WireLayout()
{
    CHECK(uint16_t(PacketType::S2C_HitEvent) == 1049);
    CHECK(sizeof(S2C_HitEvent) == 15);
    CHECK(offsetof(S2C_HitEvent,attackerId) == 0);
    CHECK(offsetof(S2C_HitEvent,attackerKind) == 4);
    CHECK(offsetof(S2C_HitEvent,targetId) == 5);
    CHECK(offsetof(S2C_HitEvent,targetKind) == 9);
    CHECK(offsetof(S2C_HitEvent,damage) == 10);
    CHECK(offsetof(S2C_HitEvent,flags) == 14);
    const S2C_HitEvent event{0x01020304u,1,0x01020304u,2,0x12345,3};
    const std::array<uint8_t,15> golden{4,3,2,1,1,4,3,2,1,2,0x45,0x23,1,0,3};
    std::array<uint8_t,15> actual{}; std::memcpy(actual.data(),&event,sizeof event);
    CHECK(actual == golden);
    // Decode from an intentionally offset byte buffer with memcpy; never cast
    // unaligned incoming bytes to a struct pointer.
    std::array<uint8_t,17> unaligned{};
    std::memcpy(unaligned.data()+1,golden.data(),golden.size());
    S2C_HitEvent decoded{}; std::memcpy(&decoded,unaligned.data()+1,sizeof decoded);
    CHECK(HitEventRules::Valid(decoded));
    CHECK(decoded.attackerId == 0x01020304u && decoded.targetId == decoded.attackerId);
    CHECK(decoded.attackerKind == 1 && decoded.targetKind == 2);
    CHECK(decoded.damage == 0x12345 && decoded.flags == 3);
}

void ExactBuildGate()
{
    CHECK(ClientReleaseRules::kClientBuildId == 2);
    CHECK(ClientReleaseRules::kHitEventBuildId == 2);
    CHECK(!ClientReleaseRules::SupportsHitEvents(0));
    CHECK(!ClientReleaseRules::SupportsHitEvents(1));
    CHECK(ClientReleaseRules::SupportsHitEvents(2));
    CHECK(!ClientReleaseRules::SupportsHitEvents(3));
    CHECK(!ClientReleaseRules::SupportsHitEvents(UINT32_MAX));
    CHECK(ClientReleaseRules::Classify(ClientReleaseRules::Hello(1)) == ClientHelloResultCode::UpdateRequired);
    CHECK(ClientReleaseRules::Classify(ClientReleaseRules::Hello(2)) == ClientHelloResultCode::Ok);
    CHECK(ClientReleaseRules::Classify(ClientReleaseRules::Hello(3)) == ClientHelloResultCode::UpdateRequired);
}
}

int main()
{
    KindAndIdContract(); AmountAndFlagContract(); WireLayout(); ExactBuildGate();
    std::printf("PASS client hit event %u checks\n",checks);
    return 0;
}
