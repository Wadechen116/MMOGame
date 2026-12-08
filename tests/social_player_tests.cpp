#include "PacketValidation.h"
#include "SocialInbox.h"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace {
unsigned checks = 0;
void Check(bool value) { ++checks; if (!value) { std::printf("FAIL social player check %u\n",checks); std::exit(1); } }
template<class T>
std::vector<char> Packet(PacketType type,const T& body)
{
    const PacketHeader header{type,sizeof body};
    std::vector<char> bytes(sizeof header+sizeof body);
    std::memcpy(bytes.data(),&header,sizeof header); std::memcpy(bytes.data()+sizeof header,&body,sizeof body);
    return bytes;
}
S2C_SocialDelivery Delivery()
{
    S2C_SocialDelivery d{};
    d.world = 1; d.recipientCharacter = 2; d.senderCharacter = 3; d.serverHi = 4; d.serverLo = 5;
    d.recipientSeq = 1; d.scope = 1; d.target = 2;
    std::memcpy(d.senderName,"Alice",5); std::memcpy(d.text,"hello",5); d.textLength = 5;
    return d;
}
}
int main()
{
    C2S_SocialPublish p{}; p.scope = 1; std::memcpy(p.targetName,"Alice",5);
    std::memcpy(p.text,"hello",5); p.textLength = 5;
    Check(SocialPlayerRules::Valid(p));
    auto bytes = Packet(PacketType::C2S_SocialPublish,p);
    PacketHeader header{};
    for (size_t size = 0; size < bytes.size(); ++size)
        Check(PacketValidation::InspectClientPacket(bytes.data(),size,header) == PacketValidation::FrameStatus::Incomplete);
    Check(PacketValidation::InspectClientPacket(bytes.data(),bytes.size(),header) == PacketValidation::FrameStatus::Ready);
    for (unsigned mutation = 0; mutation < 8; ++mutation) {
        auto bad = p;
        if (mutation == 0) bad.scope = 3;
        if (mutation == 1) bad.textLength = 0;
        if (mutation == 2) bad.textLength = 513;
        if (mutation == 3) bad.text[100] = 'x';
        if (mutation == 4) bad.text[0] = '\n';
        if (mutation == 5) bad.targetName[20] = 'x';
        if (mutation == 6) bad.targetName[0] = '@';
        if (mutation == 7) bad.targetName[0] = '\0';
        const auto frame = Packet(PacketType::C2S_SocialPublish,bad);
        Check(PacketValidation::InspectClientPacket(frame.data(),frame.size(),header) == PacketValidation::FrameStatus::Invalid);
    }
    p.scope = 2; std::memset(p.targetName,0,sizeof p.targetName);
    Check(SocialPlayerRules::Valid(p));
    p.targetName[31] = 'x'; Check(!SocialPlayerRules::Valid(p));
    p = {}; p.scope = 2; p.textLength = 512;
    for (size_t offset = 0; offset < sizeof p.text; offset += 4) std::memcpy(p.text+offset,"\xf0\x9f\x98\x80",4);
    Check(SocialPlayerRules::Valid(p));
    p.text[511] = '\0'; Check(!SocialPlayerRules::Valid(p));
    for (const auto& text : {std::string("\xc0\xaf"),std::string("\xed\xa0\x80"),std::string("\xc2\x80"),
                             std::string("\xf4\x90\x80\x80"),std::string("\xef\xbf\xbd"),std::string("\xe4\xbd\xa0\xe5\xa5\xbd")}) {
        const bool expected = text == "\xef\xbf\xbd" || text == "\xe4\xbd\xa0\xe5\xa5\xbd";
        Check(ChatTextRules::Valid(text) == expected);
    }
    Check(SocialPlayerRules::Valid(C2S_SocialCapabilities{1}));
    Check(!SocialPlayerRules::Valid(C2S_SocialCapabilities{2}));
    Check(SocialPlayerRules::Valid(C2S_SocialReceipt{1,2,0,3,4}));
    Check(!SocialPlayerRules::Valid(C2S_SocialReceipt{1,2,0,0,4}));
    Check(!SocialPlayerRules::Valid(C2S_SocialReceipt{1,2,3,4,0}));
    Check(SocialPlayerRules::Valid(S2C_SocialReady{1,1,2}));
    Check(SocialPlayerRules::Valid(S2C_SocialReady{0,0,0}));
    Check(!SocialPlayerRules::Valid(S2C_SocialReady{0,1,2}));
    Check(!SocialPlayerRules::Valid(S2C_SocialReady{1,1,0}));
    SocialInbox inbox(2);
    auto a = Delivery();
    Check(SocialPlayerRules::Valid(a));
    Check(inbox.Inspect(a) == SocialInbox::Observation::New && inbox.Size() == 0);
    Check(inbox.RememberDisplayed(a) && inbox.Size() == 1);
    Check(inbox.Inspect(a) == SocialInbox::Observation::Duplicate && inbox.RememberDisplayed(a));
    auto changed = a; changed.text[0] = 'j';
    Check(inbox.Inspect(changed) == SocialInbox::Observation::Conflict && !inbox.RememberDisplayed(changed));
    changed = a; ++changed.recipientSeq;
    Check(inbox.Inspect(changed) == SocialInbox::Observation::Conflict);
    auto b = a; b.recipientCharacter = b.target = 8;
    Check(inbox.Inspect(b) == SocialInbox::Observation::New && inbox.RememberDisplayed(b));
    auto c = a; ++c.serverLo;
    Check(inbox.RememberDisplayed(c) && inbox.Size() == 2);
    Check(inbox.Inspect(a) == SocialInbox::Observation::New); // bounded eviction is explicit
    c.world = 0;
    Check(inbox.Inspect(c) == SocialInbox::Observation::Invalid && !inbox.RememberDisplayed(c) && inbox.Size() == 2);
    SocialInbox disabled(0); Check(!disabled.RememberDisplayed(a));
    std::printf("social_player_tests: %u framing/UTF8/UI-receipt-cache checks PASS\n",checks);
}
