#include "DbWalletStore.h"
#include "TownItemStore.h"

#include <chrono>
#include <cstdlib>

namespace mmo::town {

namespace pt = mmo::persistence::town;

namespace {
int64_t SystemMs()
{
    return (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}
}  // namespace

std::string DbWalletStore::EncodePayload(const std::string& fingerprint, int slot)
{
    return fingerprint + "|slot=" + std::to_string(slot);
}

bool DbWalletStore::DecodePayload(const std::string& payload, std::string& fingerprint, int& slot)
{
    const size_t bar = payload.rfind("|slot=");
    if (bar == std::string::npos) return false;
    const std::string num = payload.substr(bar + 6);
    if (num.empty() || num.size() > 4) return false;
    char* end = nullptr;
    const long v = std::strtol(num.c_str(), &end, 10);
    if (!end || *end != '\0' || v < -1 || v > 255) return false;
    fingerprint = payload.substr(0, bar);
    slot = (int)v;
    return true;
}

bool DbWalletStore::Load(int64_t characterId, uint32_t legacyGold, Wallet& out)
{
    if (!store_ || !store_->IsOpen() || characterId <= 0) return false;
    pt::Wallet w;
    if (store_->LoadWallet((uint64_t)characterId, w) != pt::TwStatus::Ok || w.points < 0) return false;
    out.gold = legacyGold;  // legacy authority (never stored here)
    out.points = (uint64_t)w.points;
    return true;
}

bool DbWalletStore::Commit(int64_t characterId, const Wallet& next)
{
    if (!store_ || !store_->IsOpen() || characterId <= 0 || next.points > kCurrencyMax) return false;
    pt::Wallet w;
    if (store_->LoadWallet((uint64_t)characterId, w) != pt::TwStatus::Ok) return false;
    w.points = (int64_t)next.points;  // gold column untouched (stays 0)
    return store_->SaveWallet((uint64_t)characterId, w) == pt::TwStatus::Ok;
}

IWalletStore::OpLookup DbWalletStore::Lookup(int64_t characterId, const OpTag& tag, int& slot)
{
    slot = -1;
    if (!store_ || !store_->IsOpen() || characterId <= 0) return OpLookup::Error;
    pt::OpResult r;
    bool found = false;
    const auto st = store_->LookupReceipt(tag.opId, (uint64_t)characterId, tag.kind, r, found);
    if (st == pt::TwStatus::Conflict) return OpLookup::Conflict;
    if (st != pt::TwStatus::Ok) return OpLookup::Error;
    if (!found) return OpLookup::NotFound;
    std::string fp;
    int s = -1;
    if (!DecodePayload(r.payload, fp, s)) return OpLookup::Error;  // not one of our receipts: never guess
    if (fp != tag.fingerprint) return OpLookup::Conflict;
    slot = s;
    return OpLookup::Replay;
}

IWalletStore::OpCommit DbWalletStore::CommitOp(int64_t characterId, const Wallet& prev, const Wallet& next,
                                               const OpTag& tag, int slot)
{
    if (!store_ || !store_->IsOpen() || characterId <= 0 || prev.points > kCurrencyMax || next.points > kCurrencyMax)
        return OpCommit::Failed;
    pt::OpRequest q;
    q.opId = tag.opId;
    q.characterId = (uint64_t)characterId;
    q.kind = tag.kind;
    q.goldDelta = 0;  // gold: legacy authority
    q.pointsDelta = (int64_t)next.points - (int64_t)prev.points;  // both <= INT64_MAX: no overflow
    q.resultCode = 0;  // tw::ResultCode::Ok (only successful ops are recorded)
    q.payload = EncodePayload(tag.fingerprint, slot);
    q.nowMs = clockMs ? clockMs() : SystemMs();
    q.outbox = true;  // lane outbox: the legacy delivery commits (undelivered) with the receipt
    q.outboxGoldDelta = tag.goldDelta;
    q.outboxDelivery = tag.delivery;
    pt::OpResult r;
    bool replayed = false;
    const auto st = store_->ApplyOp(q, r, replayed);
    if (st == pt::TwStatus::Conflict) return OpCommit::Conflict;
    if (st != pt::TwStatus::Ok) return OpCommit::Failed;
    if (replayed) return OpCommit::Replayed;
    committedOp_ = tag.opId;
    return OpCommit::Ok;
}

}  // namespace mmo::town
