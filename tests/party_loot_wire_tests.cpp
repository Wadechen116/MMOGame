#include "PacketStream.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
unsigned checks = 0;
void Check(bool value, int line)
{
    ++checks;
    if (!value) { std::fprintf(stderr, "loot wire failure line %d\n", line); std::exit(1); }
}
#define CHECK(x) Check(bool(x), __LINE__)

void GoldenAndBounds()
{
    CHECK(sizeof(C2S_PartyLootMode) == 9 && sizeof(S2C_PartyLootMode) == 5);
    CHECK(sizeof(S2C_PartySnapshot) == 266 && sizeof(S2C_PartyResult) == 14);
    CHECK(uint16_t(PacketType::C2S_PartyLootMode) == 43 && uint16_t(PacketType::S2C_PartyLootMode) == 1047);
    const C2S_PartyLootMode request{0x12345678u, 0x90abcdefu, 2};
    const std::array<unsigned char, 15> golden{
        0x2b,0, 9,0,0,0, 0x78,0x56,0x34,0x12, 0xef,0xcd,0xab,0x90, 2};
    const auto frame = mmo::client::EncodeClientFrame(PacketType::C2S_PartyLootMode,
        reinterpret_cast<const char*>(&request), sizeof request);
    CHECK(frame && frame->size() == golden.size());
    CHECK(std::memcmp(frame->data(), golden.data(), golden.size()) == 0);
    PacketHeader header{};
    for (std::size_t n = 0; n < golden.size(); ++n)
        CHECK(PacketValidation::InspectClientPacket(reinterpret_cast<const char*>(golden.data()), n, header) == PacketValidation::FrameStatus::Incomplete);
    CHECK(PacketValidation::InspectClientPacket(reinterpret_cast<const char*>(golden.data()), golden.size(), header) == PacketValidation::FrameStatus::Ready);
    for (uint32_t length : {0u, 8u, 10u, UINT32_MAX}) {
        const PacketHeader invalid{PacketType::C2S_PartyLootMode, length};
        CHECK(PacketValidation::InspectClientPacket(reinterpret_cast<const char*>(&invalid), sizeof invalid, header) == PacketValidation::FrameStatus::Invalid);
    }
    CHECK(!mmo::client::EncodeClientFrame(PacketType::C2S_PartyLootMode, nullptr, sizeof request));
    CHECK(!PartyRules::Valid(C2S_PartyLootMode{0, 1, 0}));
    CHECK(!PartyRules::Valid(C2S_PartyLootMode{1, 0, 0}));
    for (unsigned mode = 0; mode <= 255; ++mode) {
        const C2S_PartyLootMode value{UINT32_MAX, UINT32_MAX, uint8_t(mode)};
        CHECK(PartyRules::Valid(value) == (mode <= 2));
        CHECK(bool(mmo::client::EncodeClientFrame(PacketType::C2S_PartyLootMode,
            reinterpret_cast<const char*>(&value), sizeof value)) == (mode <= 2));
        CHECK(PartyRules::Valid(S2C_PartyLootMode{17, uint8_t(mode)}) == (mode <= 2));
        CHECK(PartyRules::Valid(S2C_PartyLootMode{0, uint8_t(mode)}) == (mode == 0));
    }
}

void StateFramingAndVersions()
{
    const std::array<unsigned char, 11> state{0x17,4, 5,0,0,0, 0x78,0x56,0x34,0x12, 1};
    for (std::size_t split = 0; split <= state.size(); ++split) {
        mmo::client::PacketStream stream;
        mmo::client::ServerFrame frame;
        CHECK(stream.Append(reinterpret_cast<const char*>(state.data()), split));
        if (split < state.size()) CHECK(stream.Next(frame) == mmo::client::PacketStream::Result::Pending);
        CHECK(stream.Append(reinterpret_cast<const char*>(state.data()) + split, state.size() - split));
        CHECK(stream.Next(frame) == mmo::client::PacketStream::Result::Ready);
        CHECK(frame.type == PacketType::S2C_PartyLootMode && frame.payload.size() == 5);
        const auto value = PacketValidation::Read<S2C_PartyLootMode>(frame.payload.data());
        CHECK(value.partyId == 0x12345678u && value.mode == 1);
        CHECK(stream.Next(frame) == mmo::client::PacketStream::Result::Pending);
    }
    const S2C_PartyResult result{1, uint8_t(PartyOperation::LootMode), uint8_t(PartyResultCode::Ok), 17, 0};
    struct VersionCase { uint16_t version; bool supported, vitals, loot; };
    const VersionCase versions[] = {
        {0, false, false, false}, {1, true, false, false},
        {2, true, true, false}, {3, true, true, true},
        {4, false, false, false}, {255, false, false, false}, {65535, false, false, false}};
    for (const auto& item : versions) {
        CHECK(PartyRules::SupportedVersion(item.version) == item.supported);
        CHECK(PartyRules::SupportsVitals(item.version) == item.vitals);
        CHECK(PartyRules::SupportsLoot(item.version) == item.loot);
        CHECK(PartyRules::Valid(result, item.version) == item.loot);
        CHECK(PartyRules::Valid(S2C_PartyLootMode{17, 0}, item.version) == item.loot);
    }
    auto bad = result; bad.inviteId = 1; CHECK(!PartyRules::Valid(bad, uint16_t(3)));
    for (uint16_t v : {uint16_t(1), uint16_t(2), uint16_t(3)}) {
        CHECK(PartyRules::Valid(C2S_PartyCapabilities{v}));
        CHECK(PartyRules::Valid(S2C_PartyReady{v, 7, 30000}));
        CHECK(PartyRules::Valid(S2C_PartyResult{1, 6, 0, 17, 0}, v));
    }
}
} // namespace
int main()
{
    GoldenAndBounds(); StateFramingAndVersions();
    std::printf("party_loot_wire_tests: %u checks passed\n", checks);
}
