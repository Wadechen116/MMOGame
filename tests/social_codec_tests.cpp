#include "SocialCodec.h"
#include <cstdio>
#include <random>

using namespace mmo::services;
static int checks = 0;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } ++checks; } while (false)

static bool Rejected(const SocialMessage& value) {
    try { static_cast<void>(EncodeSocial(value)); return false; }
    catch (const std::invalid_argument&) { return true; }
}
static std::vector<uint8_t> Hex(const char* text) {
    std::vector<uint8_t> bytes;
    const auto digit = [](char c) { return c <= '9' ? c-'0' : c-'a'+10; };
    for (size_t i = 0; text[i]; i += 2) bytes.push_back(static_cast<uint8_t>(digit(text[i])*16 + digit(text[i+1])));
    return bytes;
}

int main() {
    const SocialPublish publish{0x0102030405060708ULL,9,10,{0,11},ChatScope::Whisper,12,"Hi"};
    const auto golden = Hex("01000000080706050403020109000000000000000a00000000000000"
        "00000000000000000b00000000000000010c0000000000000002004869");
    CHECK(EncodeSocial(publish) == golden);
    CHECK(SocialTypeOf(publish) == 100);
    const SocialDelivery delivery{1,2,3,4,{5,6},{7,8},ChatScope::Whisper,3,9,"hello"};
    const SocialAck ack{1,3,4,{7,8},9};
    const SocialPoll poll{1,3,4};
    CHECK(SocialTypeOf(poll) == 105);
    CHECK(EncodeSocial(poll) == Hex("01000000010000000000000003000000000000000400000000000000"));
    const std::vector<SocialMessage> messages{
        publish, SocialReceipt{SocialStatus::Ok,1,2,{0,3},ChatId{4,0},uint32_t{0}},
        SocialReceipt{SocialStatus::RetryLater,1,2,{3,4},std::nullopt,std::nullopt},
        delivery, ack, SocialAckResult{SocialStatus::Ok,ack}, SocialAckResult{SocialStatus::StaleEpoch,ack}, SocialAckResult{SocialStatus::Unsupported,ack},
        poll, SocialPollResult{SocialStatus::Ok,poll,std::nullopt}, SocialPollResult{SocialStatus::Ok,poll,delivery},
        SocialPollResult{SocialStatus::NotOwner,poll,std::nullopt}, SocialAccept{delivery},
        SocialAcceptResult{SocialStatus::Ok,ack,SocialAcceptOutcome::Accepted},
        SocialAcceptResult{SocialStatus::Ok,ack,SocialAcceptOutcome::Duplicate},
        SocialAcceptResult{SocialStatus::Ok,ack,SocialAcceptOutcome::Cancelled},
        SocialAcceptResult{SocialStatus::ExpiredLease,ack,SocialAcceptOutcome::Unknown}
    };
    for (const auto& message : messages) {
        const auto encoded = EncodeSocial(message);
        SocialMessage decoded;
        CHECK(DecodeSocial(SocialTypeOf(message),encoded,decoded));
        CHECK(SocialTypeOf(decoded) == SocialTypeOf(message) && EncodeSocial(decoded) == encoded);
        for (size_t i = 0; i < encoded.size(); ++i) {
            SocialMessage unchanged = publish;
            CHECK(!DecodeSocial(SocialTypeOf(message),std::vector<uint8_t>(encoded.begin(),encoded.begin()+static_cast<std::ptrdiff_t>(i)),unchanged));
            CHECK(EncodeSocial(unchanged) == golden);
        }
        auto extra = encoded; extra.push_back(0);
        CHECK(!DecodeSocial(SocialTypeOf(message),extra,decoded));
        for (size_t index : {size_t{0},size_t{2},size_t{3}}) {
            auto bad = encoded; bad[index] = 2;
            CHECK(!DecodeSocial(SocialTypeOf(message),bad,decoded));
        }
    }
    const std::vector<std::string> malformed{
        "", std::string("x\0y",3), "\xc0\x80", "\xc1\xbf", "\x80", "\xdf", "\xe0\x80\x80",
        "\xed\xa0\x80", "\xed\xbf\xbf", "\xf0\x80\x80\x80", "\xf4\x90\x80\x80", "\xf5\x80\x80\x80",
        "\xff", "\xe2\x82", "\xe2x\xac", "\t", "\n", "\r", "\x7f", "\xc2\x80", "\xc2\x9f"
    };
    for (const auto& text : malformed) { auto v = publish; v.text = text; CHECK(Rejected(v)); }
    for (const std::string& text : {std::string("\xc2\xa0"),std::string("\xe4\xb8\xad"),std::string("\xf4\x8f\xbf\xbf")}) {
        auto v = publish; v.text = text;
        SocialMessage decoded; CHECK(DecodeSocial(100,EncodeSocial(v),decoded));
    }
    auto boundary = publish; boundary.text.clear();
    for (int i = 0; i < 128; ++i) boundary.text += "\xf0\x9f\x98\x80";
    SocialMessage output;
    CHECK(boundary.text.size() == SocialMaxTextBytes && DecodeSocial(100,EncodeSocial(boundary),output));
    boundary.text += 'a'; CHECK(Rejected(boundary));
    for (unsigned mutation = 0; mutation < 7; ++mutation) {
        auto bad = publish;
        switch (mutation) {
        case 0: bad.world = 0; break; case 1: bad.sender = 0; break; case 2: bad.senderLeaseEpoch = 0; break;
        case 3: bad.client = {}; break; case 4: bad.scope = static_cast<ChatScope>(0); break;
        case 5: bad.scope = static_cast<ChatScope>(4); break; case 6: bad.target = 0; break;
        }
        CHECK(Rejected(bad));
    }
    auto wrongRecipient = delivery; wrongRecipient.target = 4; CHECK(Rejected(wrongRecipient));
    auto noSequence = ack; noSequence.recipientSequence = 0; CHECK(Rejected(noSequence));
    auto refusal = std::get<SocialReceipt>(messages[2]); refusal.server = ChatId{1,2}; CHECK(Rejected(refusal));
    auto success = std::get<SocialReceipt>(messages[1]); success.server.reset(); CHECK(Rejected(success));
    success = std::get<SocialReceipt>(messages[1]); success.recipientCount = SocialMaxRecipients+1; CHECK(Rejected(success));
    CHECK(Rejected(SocialAckResult{static_cast<SocialStatus>(16),ack}));
    CHECK(Rejected(SocialPoll{0,3,4}));
    CHECK(Rejected(SocialPoll{1,0,4}));
    CHECK(Rejected(SocialPoll{1,3,0}));
    CHECK(Rejected(SocialPollResult{SocialStatus::Unauthorized,poll,delivery}));
    auto mismatched = delivery; mismatched.recipientLeaseEpoch = 5;
    CHECK(Rejected(SocialPollResult{SocialStatus::Ok,poll,mismatched}));
    mismatched = delivery; mismatched.world = 2;
    CHECK(Rejected(SocialPollResult{SocialStatus::Ok,poll,mismatched}));
    mismatched = delivery; mismatched.recipient = mismatched.target = 8;
    CHECK(Rejected(SocialPollResult{SocialStatus::Ok,poll,mismatched}));
    CHECK(Rejected(SocialAcceptResult{SocialStatus::Ok,ack,SocialAcceptOutcome::Unknown}));
    CHECK(Rejected(SocialAcceptResult{SocialStatus::Unauthorized,ack,SocialAcceptOutcome::Accepted}));
    CHECK(Rejected(SocialAcceptResult{SocialStatus::Ok,ack,static_cast<SocialAcceptOutcome>(4)}));
    auto invalidFlag = EncodeSocial(SocialPollResult{SocialStatus::Ok,poll,delivery});
    invalidFlag[30] = 2;
    CHECK(!DecodeSocial(106,invalidFlag,output));
    auto longestDelivery = delivery; longestDelivery.text.assign(SocialMaxTextBytes,'x');
    CHECK(EncodeSocial(SocialPollResult{SocialStatus::Ok,poll,longestDelivery}).size() == 626);
    CHECK(EncodeSocial(SocialAcceptResult{SocialStatus::Ok,ack,SocialAcceptOutcome::Accepted}).size() == 55);
    auto badScope = golden; badScope[44] = 4; CHECK(!DecodeSocial(100,badScope,output));
    auto badLength = golden; badLength[53] = 0xff; badLength[54] = 0xff; CHECK(!DecodeSocial(100,badLength,output));
    CHECK(!DecodeSocial(99,golden,output)); CHECK(!DecodeSocial(65535,golden,output));
    CHECK(!DecodeSocial(100,std::vector<uint8_t>(SocialMaxPayloadBytes+1),output));

    std::mt19937 rng(9341);
    for (unsigned attempt = 0; attempt < 2000; ++attempt) {
        std::vector<uint8_t> bytes(rng() % 1100);
        for (auto& byte : bytes) byte = static_cast<uint8_t>(rng());
        if (bytes.size() >= 4 && attempt % 2 == 0) { bytes[0] = 1; bytes[1] = bytes[2] = bytes[3] = 0; }
        SocialMessage state = publish;
        if (!DecodeSocial(static_cast<uint16_t>(100+attempt%10),bytes,state)) CHECK(EncodeSocial(state) == golden);
        else { SocialMessage again; CHECK(DecodeSocial(SocialTypeOf(state),EncodeSocial(state),again)); }
    }
    std::printf("social_codec_tests: %d checks passed (codec only; no social authority/delivery guarantee)\n",checks);
    return 0;
}
