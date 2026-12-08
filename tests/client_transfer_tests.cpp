#include "Transfer.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
using mmo::client::Transfer;
namespace {
unsigned checks=0;
void Check(bool value,int line) { ++checks; if (!value) { std::fprintf(stderr,"FAIL %d\n",line); std::exit(1); } }
#define CHECK(x) Check(bool(x),__LINE__)
S2C_MapTransfer Handoff() {
    S2C_MapTransfer h{}; h.version=1; h.world=1; h.map=2; h.region=3; h.remainingMs=600000;
    for (unsigned i=0;i<32;++i) h.ticket[i]=uint8_t(0xa0+i);
    for (unsigned i=0;i<16;++i) h.transferId[i]=uint8_t(i+1);
    return h;
}
std::array<uint8_t,16> Attempt() { std::array<uint8_t,16> a{}; a.fill(0x35); return a; }
S2C_TransferResult Reply(TransferStatus status=TransferStatus::Claimed) {
    S2C_TransferResult r{}; r.status=uint16_t(status); r.sessionId=902;
    const auto h=Handoff(); std::copy_n(h.transferId,16,r.transferId);
    const auto a=Attempt(); std::copy(a.begin(),a.end(),r.attemptId); return r;
}
bool HoldsTicket(const Transfer& state) {
    const auto h=Handoff(); const auto* first=reinterpret_cast<const uint8_t*>(&state);
    return std::search(first,first+sizeof state,h.ticket,h.ticket+32)!=first+sizeof state;
}
void Basics() {
    Transfer t; CHECK(!t.Active()); C2S_ClaimTransfer claim{};
    CHECK(!t.Claim(claim,1)); CHECK(t.Start(Handoff(),Attempt(),100));
    CHECK(t.Deadline()==30100 && t.Live(30099) && !t.Live(30100)); CHECK(HoldsTicket(t));
    CHECK(t.Claim(claim,101)); CHECK(PortalRules::Valid(claim));
    CHECK(std::memcmp(claim.ticket,Handoff().ticket,32)==0);
    CHECK(t.Retry(1,110)); CHECK(t.RetryAt()==610 && t.Deadline()==30100);
    C2S_ClaimTransfer replay{}; CHECK(t.Claim(replay,610)); CHECK(std::memcmp(&claim,&replay,sizeof claim)==0);
    CHECK(t.Retry(60000,611)); CHECK(t.RetryAt()==2611 && t.Deadline()==30100);
    auto claimed=Reply(); CHECK(t.Claimed(claimed,612)); CHECK(t.TargetSession()==902 && !HoldsTicket(t));
    CHECK(!t.Entered(902,613)); CHECK(!t.Claim(claim,613));
    C2S_FinalizeTransfer finalize{}; CHECK(t.Finalize(finalize,613)); CHECK(PortalRules::Valid(finalize));
    CHECK(t.Claimed(claimed,614)); CHECK(t.Retry(500,615));
    C2S_FinalizeTransfer second{}; CHECK(t.Finalize(second,1115)); CHECK(std::memcmp(&finalize,&second,sizeof second)==0);
    auto complete=Reply(TransferStatus::Complete); CHECK(t.Complete(complete,1116));
    CHECK(t.Complete(complete,1117)); CHECK(t.Claimed(claimed,1117)); CHECK(!t.Finalize(finalize,1118));
    CHECK(!t.Entered(901,1119)); CHECK(t.Entered(902,1120)); CHECK(!t.Entered(902,1121));
    t.Clear(); CHECK(!t.Active() && !HoldsTicket(t) && !t.TargetSession());
    CHECK(!t.Complete(complete,1122)); CHECK(!t.Entered(902,1122));
}
void InvalidAndCorrelation() {
    auto h=Handoff(); Transfer t;
    auto invalid=h; invalid.remainingMs=0; CHECK(!t.Start(invalid,Attempt(),100));
    invalid=h; invalid.map=65536; CHECK(!t.Start(invalid,Attempt(),100));
    CHECK(!t.Start(h,{},100)); CHECK(!t.Start(h,Attempt(),UINT64_MAX-10));
    h.remainingMs=800; CHECK(t.Start(h,Attempt(),100)); CHECK(t.Deadline()==900);
    CHECK(!t.Retry(2000,100)); CHECK(t.Retry(1,100)); CHECK(!t.Retry(500,400));
    C2S_ClaimTransfer claim{}; CHECK(t.Claim(claim,100));
    CHECK(!t.Claimed(Reply(),900)); CHECK(!t.Claim(claim,900));
    for (unsigned byte=0;byte<16;++byte) for (unsigned bit=0;bit<8;++bit) {
        Transfer state; CHECK(state.Start(Handoff(),Attempt(),100)); CHECK(state.Claim(claim,101));
        auto result=Reply(); result.attemptId[byte]^=uint8_t(1u<<bit); CHECK(!state.Claimed(result,102));
        result=Reply(); result.transferId[byte]^=uint8_t(1u<<bit); CHECK(!state.Claimed(result,102));
        CHECK(state.Claimed(Reply(),102)); result=Reply(TransferStatus::Complete);
        result.transferId[byte]^=uint8_t(1u<<bit); CHECK(!state.Complete(result,103));
        result=Reply(TransferStatus::RetryLater); result.sessionId=0; result.retryAfterMs=1;
        result.transferId[byte]^=uint8_t(1u<<bit); CHECK(!state.RetryCorrelated(result));
    }
    CHECK(t.Start(Handoff(),Attempt(),100)); CHECK(t.Claim(claim,101)); auto result=Reply(); result.sessionId=0;
    CHECK(!t.Claimed(result,102)); result=Reply(TransferStatus::Complete); CHECK(!t.Complete(result,102));
    auto retry=Reply(TransferStatus::RetryLater); retry.sessionId=0; retry.retryAfterMs=1000;
    std::memset(retry.transferId,0,sizeof retry.transferId); CHECK(t.RetryCorrelated(retry));
    t.Clear(); CHECK(!HoldsTicket(t));
    uint8_t secret[32]; std::memset(secret,0xa5,sizeof secret); mmo::client::WipeTransferBytes(secret,sizeof secret);
    CHECK(std::all_of(std::begin(secret),std::end(secret),[](uint8_t b){return b==0;}));
}
}
int main() { Basics(); InvalidAndCorrelation(); std::printf("ClientTransferTests: %u checks PASS\n",checks); }
