// SocialStore decision logic shared by the SQLite and PostgreSQL backends (SocialStoreCommon.h).
#include "SocialStoreCommon.h"

#include <algorithm>
#include <initializer_list>

namespace mmo::store::social {

namespace {

using services::ControlRole;
namespace codec = services::social_codec_detail;

void Put64(std::string& s, uint64_t v) { for (int i = 0; i < 8; ++i) s.push_back(char((v >> (i * 8)) & 0xff)); }
void PutText(std::string& s, const std::string& t)
{
    s.push_back(char(t.size() & 0xff));
    s.push_back(char((t.size() >> 8) & 0xff));
    s += t;
}

SocialReceipt Refuse(const SocialPublish& p, SocialStatus st) { return {st, p.world, p.sender, p.client, std::nullopt, std::nullopt}; }

// Row keys are stored as signed BIGINT: every id the API accepts must be <= INT64_MAX so that the SQL ORDER BY
// (signed) and the C++ lock-order sorts (KeyLess, unsigned) agree (see SocialStoreCommon.h lock order).
bool DbIds(std::initializer_list<uint64_t> ids)
{
    for (uint64_t v : ids)
        if (v > kMaxCounter) return false;
    return true;
}

bool PeerIsMap(const AuthenticatedPeer& m) { return m.role == ControlRole::Map && m.node != 0 && m.boot != 0; }

// Rolls the transaction back on every exit path that did not commit (Rollback after Commit is a no-op).
struct TxGuard {
    SocialTx& t;
    ~TxGuard() { t.Rollback(); }
};

bool Allowed(const NodeSnapshot& s, const NodeIdentity& who, int64_t role)
{
    return s.exists && s.policy && who.node != 0 && who.boot != 0 && s.activeBoot == who.boot && s.role == role &&
           s.registrationEpoch > 0 && s.enabled && s.authorizedRole == role;
}

SocialStatus FenceStatus(persist::Error e)
{
    switch (e) {
    case persist::Error::Ok: return SocialStatus::Ok;
    case persist::Error::LeaseExpired: return SocialStatus::ExpiredLease;
    default: return SocialStatus::NotOwner;
    }
}

} // namespace

bool Validate(const SocialConfig& c)
{
    const SocialLimits& l = c.limits;
    return c.self.node != 0 && c.self.boot != 0 && c.world != 0 && c.world <= kMaxCounter && l.maxFanout >= 1 &&
           l.maxFanout <= services::SocialMaxRecipients && l.maxPendingPerRecipient >= 1 &&
           l.maxPendingBytesPerRecipient >= services::SocialMaxTextBytes && l.maxPendingBytesPerRecipient <= kMaxCounter &&
           l.rateWindowMs >= 1 && l.publishesPerWindow >= 1 && l.bytesPerWindow >= services::SocialMaxTextBytes &&
           l.bytesPerWindow <= kMaxCounter && l.retentionMs >= 1 && l.dedupHorizonMs >= l.retentionMs &&
           l.dedupHorizonMs <= 100LL * 365 * 24 * 3600 * 1000 && l.maxBatch >= 1 && l.maxBatch <= 10000;
}

std::string PublishFingerprint(const SocialPublish& p)
{
    std::string s;
    Put64(s, p.world); Put64(s, p.sender);
    s.push_back(char(static_cast<uint8_t>(p.scope)));
    Put64(s, p.target);
    PutText(s, p.text);
    return s;
}

std::string InboxFingerprint(const SocialDelivery& d)
{
    std::string s;
    Put64(s, d.world); Put64(s, d.sender); Put64(s, d.recipient);
    Put64(s, d.client.hi); Put64(s, d.client.lo); Put64(s, d.server.hi); Put64(s, d.server.lo);
    s.push_back(char(static_cast<uint8_t>(d.scope)));
    Put64(s, d.target); Put64(s, d.recipientSequence);
    PutText(s, d.text);
    return s;
}

// Registry nodes in node-id order (FOR SHARE on PG), policy read after the lock. Self = Social, map = Map.
SocialStatus SocialEngine::CheckRegistration(SocialTx& t, const AuthenticatedPeer* map)
{
    if (!cfg_.requireRegistration) return SocialStatus::Ok;
    struct Want { NodeIdentity who; int64_t role; };
    std::vector<Want> want{{cfg_.self, kRoleSocial}};
    if (map) {
        if (map->node == cfg_.self.node) return SocialStatus::Unauthorized;  // identities are never interchangeable
        want.push_back({{map->node, map->boot}, kRoleMap});
    }
    std::sort(want.begin(), want.end(), [](const Want& a, const Want& b) { return a.who.node < b.who.node; });
    for (const Want& w : want) {
        NodeSnapshot s;
        if (!t.ReadNode(w.who.node, s)) return SocialStatus::RetryLater;
        if (!Allowed(s, w.who, w.role)) return SocialStatus::Unauthorized;
    }
    return SocialStatus::Ok;
}

// characters row (FOR SHARE) -> character_leases row (FOR SHARE) -> fresh DB clock -> fence check.
SocialStatus SocialEngine::CheckActor(SocialTx& t, uint64_t character, const AuthenticatedPeer& map, uint64_t epoch,
                                      int64_t& now)
{
    const int c = t.LockCharacter(character);
    if (c < 0) return SocialStatus::RetryLater;
    if (c == 0) return SocialStatus::NotFound;
    persist::lease::Row row;
    if (!t.LockLease(character, row) || !t.Now(now)) return SocialStatus::RetryLater;
    return FenceStatus(persist::lease::CheckFence(row, {persist::CharacterId(character), {map.node, map.boot}, epoch}, now));
}

namespace {
// Final fence recheck right before COMMIT: same (already locked) lease row, FRESH DB clock.
SocialStatus Recheck(SocialTx& t, uint64_t character, const AuthenticatedPeer& map, uint64_t epoch)
{
    persist::lease::Row row;
    int64_t now = 0;
    if (!t.LockLease(character, row) || !t.Now(now)) return SocialStatus::RetryLater;
    return FenceStatus(persist::lease::CheckFence(row, {persist::CharacterId(character), {map.node, map.boot}, epoch}, now));
}
} // namespace

SocialStatus SocialEngine::FinalRecheck(SocialTx& t, uint64_t character, const AuthenticatedPeer& map, uint64_t epoch)
{
    if (preCommitHook_) preCommitHook_();
    return Recheck(t, character, map, epoch);
}

bool SocialEngine::CancelEntry(SocialTx& t, uint64_t world, uint64_t recipient, const OutboxRow& r, MailboxRow& m)
{
    if (r.state != EntryState::Pending) return true;
    if (!t.SetOutboxState(world, recipient, r.messageId, EntryState::Cancelled)) return false;
    m.pendingCount -= 1;
    m.pendingBytes -= r.bytes;
    if (m.reclaimed < int64_t(kMaxCounter)) m.reclaimed += 1;  // statistic only; saturates
    return m.pendingCount >= 0 && m.pendingBytes >= 0;
}

// ---------------- Publish ----------------

SocialReceipt SocialEngine::Publish(const AuthenticatedPeer& map, const services::SocialRequestId&, const SocialPublish& p)
{
    if (!codec::Valid(p) || !DbIds({p.world, p.sender, p.target})) return Refuse(p, SocialStatus::InvalidInput);
    if (p.scope == ChatScope::Party) return Refuse(p, SocialStatus::Unsupported);
    if (!PeerIsMap(map) || p.world != cfg_.world) return Refuse(p, SocialStatus::Unauthorized);
    SocialTx& t = Tx();
    if (!t.Begin()) return Refuse(p, SocialStatus::RetryLater);
    TxGuard guard{t};
    SocialReceipt out;
    const SocialStatus st = PublishOnce(t, map, p, out);
    if (st != SocialStatus::Ok) return Refuse(p, st);
    return out;
}

SocialStatus SocialEngine::PublishOnce(SocialTx& t, const AuthenticatedPeer& map, const SocialPublish& p, SocialReceipt& out)
{
    const SocialLimits& L = cfg_.limits;
    if (SocialStatus s = CheckRegistration(t, &map); s != SocialStatus::Ok) return s;
    // characters in id order: sender and (Whisper) the target; then the sender lease.
    std::vector<uint64_t> chars{p.sender};
    if (p.scope == ChatScope::Whisper && p.target != p.sender) chars.push_back(p.target);
    std::sort(chars.begin(), chars.end());
    for (uint64_t c : chars) {
        const int r = t.LockCharacter(c);
        if (r < 0) return SocialStatus::RetryLater;
        if (r == 0) return SocialStatus::NotFound;
    }
    persist::lease::Row lease;
    int64_t now = 0;
    if (!t.LockLease(p.sender, lease) || !t.Now(now)) return SocialStatus::RetryLater;
    if (SocialStatus s = FenceStatus(persist::lease::CheckFence(lease, {persist::CharacterId(p.sender), {map.node, map.boot},
                                                                        p.senderLeaseEpoch}, now));
        s != SocialStatus::Ok)
        return s;
    // Client ID contract: hi = creation lease epoch (never above the current authorized one), lo = positive sequence.
    if (p.client.hi == 0 || p.client.lo == 0 || p.client.hi > p.senderLeaseEpoch) return SocialStatus::InvalidInput;

    // Dedup AFTER the sender authorization: same content -> original receipt, nothing written / charged.
    const std::string fp = PublishFingerprint(p);
    MessageRow old;
    if (!t.FindMessage(p.world, p.sender, p.client, old)) return SocialStatus::RetryLater;
    if (old.exists) {
        if (old.fingerprint != fp) return SocialStatus::Conflict;
        if (now > old.dedupUntilMs) return SocialStatus::ResyncRequired;
        out = {SocialStatus::Ok, p.world, p.sender, p.client, ChatId{old.serverHi, uint64_t(old.id)}, old.recipientCount};
        return SocialStatus::Ok;
    }
    // No row: an ID at or below the sender's dedup floor was purged (or is an out-of-order unseen smaller ID) and is
    // never recreated. Unlocked early check (deterministic status before quotas); re-checked under the lock below.
    ChatId floor;
    if (!t.SenderFloor(p.world, p.sender, SocialTx::FloorLock::None, floor)) return SocialStatus::RetryLater;
    if (ClientIdLessEq(p.client, floor)) return SocialStatus::ResyncRequired;

    // Recipient set: Whisper = target; Guild = every current member (sender included) with its generation.
    std::vector<std::pair<uint64_t, int64_t>> recipients;
    uint64_t guild = 0;
    if (p.scope == ChatScope::Guild) {
        guild = p.target;
        const int g = t.LockGuild(guild);
        if (g < 0) return SocialStatus::RetryLater;
        if (g == 0) return SocialStatus::NotFound;
        if (!t.GuildMembers(guild, size_t(L.maxFanout) + 1, recipients)) return SocialStatus::RetryLater;
        if (recipients.size() > L.maxFanout) return SocialStatus::Overloaded;
        const bool member = std::any_of(recipients.begin(), recipients.end(),
                                        [&](const std::pair<uint64_t, int64_t>& m) { return m.first == p.sender; });
        if (!member) return SocialStatus::Unauthorized;
    } else {
        recipients.push_back({p.target, 0});
    }
    // Mailbox lock order = KeyLess (same as the SQL ORDER BY: ids are <= INT64_MAX, checked above / BIGINT rows).
    for (const auto& r : recipients)
        if (!DbIds({r.first})) return SocialStatus::RetryLater;  // corrupt row: never lock out of order
    std::sort(recipients.begin(), recipients.end());

    // Sender rate window (DB clock).
    const int64_t bytes = int64_t(p.text.size());
    const int64_t window = now - (now % int64_t(L.rateWindowMs));
    int64_t used = 0, usedBytes = 0;
    if (!t.LockSenderLimit(p.world, p.sender, window, used, usedBytes)) return SocialStatus::RetryLater;
    if (used >= int64_t(L.publishesPerWindow) || usedBytes > int64_t(L.bytesPerWindow) - bytes) return SocialStatus::Overloaded;

    // Mailboxes in (world, recipient) order: every quota must fit or nothing is written.
    std::vector<MailboxRow> boxes(recipients.size());
    for (size_t i = 0; i < recipients.size(); ++i) {
        MailboxRow& m = boxes[i];
        if (t.LockMailbox(p.world, recipients[i].first, true, m) != 1) return SocialStatus::RetryLater;
        if (m.lastSeq >= int64_t(kMaxCounter) || m.pendingCount >= int64_t(L.maxPendingPerRecipient) ||
            m.pendingBytes > int64_t(L.maxPendingBytesPerRecipient) - bytes)
            return SocialStatus::Overloaded;
    }

    // Floor row (created if missing) FOR SHARE after the mailboxes: a concurrent purge (FOR UPDATE) of this sender
    // either committed (raised floor visible here) or waits for this transaction.
    if (!t.SenderFloor(p.world, p.sender, SocialTx::FloorLock::Share, floor)) return SocialStatus::RetryLater;
    if (ClientIdLessEq(p.client, floor)) return SocialStatus::ResyncRequired;

    if (now > INT64_MAX - L.dedupHorizonMs) return SocialStatus::InvalidInput;  // clock beyond representable range
    NewMessage nm;
    nm.world = p.world; nm.sender = p.sender; nm.target = p.target; nm.client = p.client;
    nm.serverHi = uint64_t(now); nm.scope = int(p.scope); nm.text = p.text; nm.fingerprint = fp;
    nm.recipientCount = uint32_t(recipients.size());
    nm.createdMs = now; nm.expiresMs = now + L.retentionMs; nm.dedupUntilMs = now + L.dedupHorizonMs;
    int64_t id = 0;
    const int ins = t.InsertMessage(nm, id);
    if (ins < 0) return SocialStatus::RetryLater;
    if (ins == 0) return SocialStatus::RetryLater;  // concurrent publish of the same client ID won: retry -> dedup path
    if (id <= 0) return SocialStatus::RetryLater;

    for (size_t i = 0; i < recipients.size(); ++i) {
        MailboxRow& m = boxes[i];
        m.lastSeq += 1; m.pendingCount += 1; m.pendingBytes += bytes;
        NewOutbox o;
        o.world = p.world; o.recipient = recipients[i].first; o.guild = guild; o.messageId = id; o.seq = m.lastSeq;
        o.memberGen = recipients[i].second; o.bytes = bytes; o.expiresMs = nm.expiresMs;
        if (!t.InsertOutbox(o) || !t.SetMailbox(p.world, recipients[i].first, m)) return SocialStatus::RetryLater;
    }
    if (!t.SetSenderLimit(p.world, p.sender, window, used + 1, usedBytes + bytes)) return SocialStatus::RetryLater;

    if (SocialStatus s = FinalRecheck(t, p.sender, map, p.senderLeaseEpoch); s != SocialStatus::Ok) return s;
    if (!t.Commit()) return SocialStatus::RetryLater;
    out = {SocialStatus::Ok, p.world, p.sender, p.client, ChatId{nm.serverHi, uint64_t(id)}, nm.recipientCount};
    return SocialStatus::Ok;
}

// ---------------- Ack ----------------

SocialAckResult SocialEngine::Ack(const AuthenticatedPeer& map, const services::SocialRequestId&, const SocialAck& a)
{
    if (!codec::Valid(a) || !DbIds({a.world, a.recipient})) return {SocialStatus::InvalidInput, a};
    if (!PeerIsMap(map) || a.world != cfg_.world) return {SocialStatus::Unauthorized, a};
    SocialTx& t = Tx();
    if (!t.Begin()) return {SocialStatus::RetryLater, a};
    TxGuard guard{t};
    if (SocialStatus s = CheckRegistration(t, &map); s != SocialStatus::Ok) return {s, a};
    int64_t now = 0;
    if (SocialStatus s = CheckActor(t, a.recipient, map, a.recipientLeaseEpoch, now); s != SocialStatus::Ok) return {s, a};
    if (a.server.lo > kMaxCounter || a.recipientSequence > kMaxCounter) return {SocialStatus::NotFound, a};
    MailboxRow m;
    const int mb = t.LockMailbox(a.world, a.recipient, false, m);
    if (mb < 0) return {SocialStatus::RetryLater, a};
    if (mb == 0) return {SocialStatus::NotFound, a};
    OutboxRow r;
    if (!t.FindOutbox(a.world, a.recipient, int64_t(a.server.lo), r)) return {SocialStatus::RetryLater, a};
    // Exact identity only: server ID (both halves) and the recipient sequence.
    if (!r.exists || r.serverHi != a.server.hi || uint64_t(r.seq) != a.recipientSequence) return {SocialStatus::NotFound, a};
    if (r.state == EntryState::Cancelled) return {SocialStatus::NotFound, a};
    std::string fp;
    const int inbox = t.FindInbox(a.world, a.recipient, a.server, fp);
    if (inbox < 0) return {SocialStatus::RetryLater, a};
    if (inbox == 0) return {SocialStatus::NotFound, a};  // never delivered durably: nothing to acknowledge
    if (r.state == EntryState::Pending) {
        if (!t.SetOutboxState(a.world, a.recipient, r.messageId, EntryState::Acked)) return {SocialStatus::RetryLater, a};
        m.pendingCount -= 1;
        m.pendingBytes -= r.bytes;
        if (m.pendingCount < 0 || m.pendingBytes < 0 || !t.SetMailbox(a.world, a.recipient, m)) return {SocialStatus::RetryLater, a};
    }
    if (SocialStatus s = FinalRecheck(t, a.recipient, map, a.recipientLeaseEpoch); s != SocialStatus::Ok) return {s, a};
    if (!t.Commit()) return {SocialStatus::RetryLater, a};
    return {SocialStatus::Ok, a};
}

// ---------------- PollPending ----------------

PollResult SocialEngine::PollPending(const AuthenticatedPeer& map, uint64_t world, uint64_t recipient, uint64_t epoch,
                                     uint32_t limit, uint32_t byteBudget)
{
    PollResult res;
    if (!world || !recipient || !epoch || !DbIds({world, recipient}) || limit < 1 || limit > cfg_.limits.maxBatch ||
        byteBudget < services::SocialMaxTextBytes) {
        res.status = SocialStatus::InvalidInput;
        return res;
    }
    if (!PeerIsMap(map) || world != cfg_.world) { res.status = SocialStatus::Unauthorized; return res; }
    SocialTx& t = Tx();
    if (!t.Begin()) return res;
    TxGuard guard{t};
    auto fail = [&res](SocialStatus s) { res.status = s; res.deliveries.clear(); return res; };
    if (SocialStatus s = CheckRegistration(t, &map); s != SocialStatus::Ok) return fail(s);
    int64_t now = 0;
    if (SocialStatus s = CheckActor(t, recipient, map, epoch, now); s != SocialStatus::Ok) return fail(s);
    MailboxRow m;
    const int mb = t.LockMailbox(world, recipient, false, m);
    if (mb < 0) return fail(SocialStatus::RetryLater);
    if (mb == 1) {
        std::vector<OutboxRow> rows;
        if (!t.PendingBatch(world, recipient, limit, rows)) return fail(SocialStatus::RetryLater);
        bool changed = false;
        uint64_t used = 0;
        for (const OutboxRow& r : rows) {
            bool stale = r.expiresMs <= now;
            if (!stale && r.scope == int(ChatScope::Guild)) {
                // Generation rows are never reused: once (guild, recipient, gen) is gone it never comes back, so a
                // plain read after the entry committed decides stale-ness permanently (no guild lock needed here;
                // InboxAccept re-checks under the guild lock).
                int64_t gen = 0;
                const int g = t.MemberGeneration(r.guild, recipient, false, gen);
                if (g < 0) return fail(SocialStatus::RetryLater);
                stale = g == 0 || gen != r.memberGen;
            }
            if (stale) {
                if (!CancelEntry(t, world, recipient, r, m)) return fail(SocialStatus::RetryLater);
                changed = true;
                continue;
            }
            if (used + r.text.size() > byteBudget) break;
            used += r.text.size();
            SocialDelivery d;
            d.world = world; d.sender = r.sender; d.recipient = recipient; d.recipientLeaseEpoch = epoch;
            d.client = r.client; d.server = {r.serverHi, uint64_t(r.messageId)};
            d.scope = static_cast<ChatScope>(r.scope); d.target = r.target; d.recipientSequence = uint64_t(r.seq);
            d.text = r.text;
            res.deliveries.push_back(std::move(d));
        }
        if (changed && !t.SetMailbox(world, recipient, m)) return fail(SocialStatus::RetryLater);
    }
    if (SocialStatus s = FinalRecheck(t, recipient, map, epoch); s != SocialStatus::Ok) return fail(s);
    if (!t.Commit()) return fail(SocialStatus::RetryLater);
    res.status = SocialStatus::Ok;
    return res;
}

// ---------------- InboxAccept ----------------

InboxResult SocialEngine::InboxAccept(const AuthenticatedPeer& map, const SocialDelivery& d)
{
    InboxResult res;
    if (!codec::Valid(d) || !DbIds({d.world, d.sender, d.recipient, d.target})) {
        res.status = SocialStatus::InvalidInput;
        return res;
    }
    if (d.scope == ChatScope::Party) { res.status = SocialStatus::Unsupported; return res; }
    if (!PeerIsMap(map) || d.world != cfg_.world) { res.status = SocialStatus::Unauthorized; return res; }
    auto done = [&res](SocialStatus s, InboxOutcome o = InboxOutcome::Cancelled) { res.status = s; res.outcome = o; return res; };
    SocialTx& t = Tx();
    if (!t.Begin()) return done(SocialStatus::RetryLater);
    TxGuard guard{t};
    if (SocialStatus s = CheckRegistration(t, &map); s != SocialStatus::Ok) return done(s);
    int64_t now = 0;
    if (SocialStatus s = CheckActor(t, d.recipient, map, d.recipientLeaseEpoch, now); s != SocialStatus::Ok) return done(s);
    // Guild: guilds FOR SHARE -> guild_members FOR SHARE (blocks a concurrent leave / kick / disband until COMMIT).
    bool memberKnown = false;
    int64_t curGen = 0;
    if (d.scope == ChatScope::Guild) {
        const int g = t.LockGuild(d.target);
        if (g < 0) return done(SocialStatus::RetryLater);
        if (g == 1) {
            const int r = t.MemberGeneration(d.target, d.recipient, true, curGen);
            if (r < 0) return done(SocialStatus::RetryLater);
            memberKnown = r == 1;
        }
    }
    if (d.server.lo > kMaxCounter || d.recipientSequence > kMaxCounter) return done(SocialStatus::NotFound);
    MailboxRow m;
    const int mb = t.LockMailbox(d.world, d.recipient, false, m);
    if (mb < 0) return done(SocialStatus::RetryLater);
    if (mb == 0) return done(SocialStatus::NotFound);
    OutboxRow r;
    if (!t.FindOutbox(d.world, d.recipient, int64_t(d.server.lo), r)) return done(SocialStatus::RetryLater);
    if (!r.exists || r.serverHi != d.server.hi) return done(SocialStatus::NotFound);
    // Same server ID with other content or sequence: Conflict (never update the old content).
    if (r.sender != d.sender || !(r.client == d.client) || r.scope != int(d.scope) || r.target != d.target ||
        uint64_t(r.seq) != d.recipientSequence || r.text != d.text)
        return done(SocialStatus::Conflict);
    const std::string fp = InboxFingerprint(d);
    std::string oldFp;
    const int inbox = t.FindInbox(d.world, d.recipient, d.server, oldFp);
    if (inbox < 0) return done(SocialStatus::RetryLater);
    InboxOutcome outcome = InboxOutcome::Accepted;
    if (inbox == 1) {
        if (oldFp != fp) return done(SocialStatus::Conflict);
        outcome = InboxOutcome::Duplicate;  // authorization above was still re-checked
    } else if (r.state != EntryState::Pending) {
        outcome = InboxOutcome::Cancelled;  // Acked entries always have an inbox row; this is Cancelled
    } else {
        const bool stale = r.expiresMs <= now || (d.scope == ChatScope::Guild && (!memberKnown || curGen != r.memberGen));
        if (stale) {
            if (!CancelEntry(t, d.world, d.recipient, r, m) || !t.SetMailbox(d.world, d.recipient, m))
                return done(SocialStatus::RetryLater);
            outcome = InboxOutcome::Cancelled;
        } else if (!t.InsertInbox(d.world, d.recipient, d.server, r.seq, fp, now)) {
            return done(SocialStatus::RetryLater);
        }
    }
    if (SocialStatus s = FinalRecheck(t, d.recipient, map, d.recipientLeaseEpoch); s != SocialStatus::Ok) return done(s);
    if (!t.Commit()) return done(SocialStatus::RetryLater);
    return done(SocialStatus::Ok, outcome);
}

// ---------------- CancelExpired ----------------

CancelResult SocialEngine::CancelExpired(uint32_t limit)
{
    CancelResult res;
    if (limit < 1 || limit > cfg_.limits.maxBatch) { res.status = SocialStatus::InvalidInput; return res; }
    SocialTx& t = Tx();
    if (!t.Begin()) return res;
    TxGuard guard{t};
    if (SocialStatus s = CheckRegistration(t, nullptr); s != SocialStatus::Ok) { res.status = s; return res; }
    int64_t now = 0;
    std::vector<std::pair<uint64_t, uint64_t>> boxes;
    if (!t.Now(now) || !t.ExpiredMailboxes(now, limit, boxes)) return res;
    // Lock mailboxes in KeyLess order regardless of the backend's ORDER BY (ids <= INT64_MAX: signed = unsigned).
    for (const auto& b : boxes)
        if (!DbIds({b.first, b.second})) return res;  // corrupt row: never lock out of order
    std::sort(boxes.begin(), boxes.end(), KeyLess);
    uint32_t total = 0;
    for (const auto& b : boxes) {
        if (total >= limit) break;
        MailboxRow m;
        const int mb = t.LockMailbox(b.first, b.second, false, m);
        if (mb < 0) return res;
        if (mb == 0) continue;
        std::vector<OutboxRow> rows;
        if (!t.ExpiredIn(b.first, b.second, now, limit - total, rows)) return res;
        if (rows.empty()) continue;
        for (const OutboxRow& r : rows)
            if (!CancelEntry(t, b.first, b.second, r, m)) return res;
        if (!t.SetMailbox(b.first, b.second, m)) return res;
        total += uint32_t(rows.size());
    }
    // Tombstone purge after the cancellations (a just-cancelled entry no longer keeps its message alive).
    // Lock order: (mailboxes above) -> sender floors in (world, sender) order FOR UPDATE -> messages -> outbox/inbox.
    uint32_t purged = 0;
    std::vector<SocialTx::Tombstone> cand;
    if (!t.PurgeCandidates(now, limit, cand)) return res;
    struct Floor { uint64_t world, sender; ChatId value; bool raised; };
    std::vector<Floor> floors;
    for (const auto& c : cand) floors.push_back({c.world, c.sender, {}, false});
    std::sort(floors.begin(), floors.end(), [](const Floor& x, const Floor& y) {
        return x.world != y.world ? x.world < y.world : x.sender < y.sender;
    });
    floors.erase(std::unique(floors.begin(), floors.end(), [](const Floor& x, const Floor& y) {
        return x.world == y.world && x.sender == y.sender;
    }), floors.end());
    for (Floor& f : floors)
        if (!t.SenderFloor(f.world, f.sender, SocialTx::FloorLock::Update, f.value)) return res;
    for (const auto& c : cand) {
        const int r = t.PurgeTombstone(c.id, now);
        if (r < 0) return res;
        if (r == 0) continue;
        ++purged;
        auto f = std::lower_bound(floors.begin(), floors.end(), c, [](const Floor& x, const SocialTx::Tombstone& k) {
            return x.world != k.world ? x.world < k.world : x.sender < k.sender;
        });
        if (f == floors.end() || f->world != c.world || f->sender != c.sender) return res;
        if (!ClientIdLessEq(c.client, f->value)) {
            f->value = c.client;  // lexicographic max; never lowers
            f->raised = true;
        }
    }
    for (const Floor& f : floors)
        if (f.raised && !t.SetSenderFloor(f.world, f.sender, f.value)) return res;
    if (!t.Commit()) return res;
    res.status = SocialStatus::Ok;
    res.cancelled = total;
    res.purged = purged;
    return res;
}

} // namespace mmo::store::social
