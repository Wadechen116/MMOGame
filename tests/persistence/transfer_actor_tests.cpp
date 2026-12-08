// TransferActor: every source transition, duplicates, timeouts, aborts, secret wiping; target admission rules.
#include "TransferActor.h"

#include <cstdio>

using namespace mmo;
using namespace mmo::core::transfer;

static int g_pass = 0, g_fail = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static const net::IngressSecurity kTls = net::IngressSecurity::FrontendTlsAttested;
static const persist::TransferDestination kDest{ 7, 2, 9 };

static Secret Filled(uint8_t v)
{
    Secret s;
    s.fill(v);
    return s;
}
static persist::TransferId Tid(uint8_t v)
{
    persist::TransferId t;
    t.fill(v);
    return t;
}

// Drives a fresh actor to Issued with a nonzero secret.
static void ToIssued(SourceTransferActor& a, uint64_t now = 0)
{
    a.Begin({ 5, 1, 100 }, kTls, now);
    a.StartIssue(42, now);
    Secret s = Filled(0xAB);
    a.OnIssueReply(42, persist::Error::Ok, Tid(1), s, 3, kDest, 1.f, 2.f, now);
}

static void SourceHappyPath()
{
    SourceTransferActor a;
    CHECK(a.state() == State::Idle && !a.Live() && !a.Terminal());
    CHECK(!a.StartIssue(1, 0));  // not Requested
    CHECK(a.Begin({ 5, 1, 100 }, kTls, 1000));
    CHECK(a.state() == State::Requested && a.Live());
    CHECK(!a.Begin({ 5, 1, 100 }, kTls, 1000));  // only from Idle
    CHECK(!a.StartIssue(0, 1000));               // ticket 0 refused
    CHECK(a.StartIssue(42, 1001) && a.state() == State::Issuing && a.ticket() == 42);
    Secret wrong = Filled(0x11);
    CHECK(!a.OnIssueReply(41, persist::Error::Ok, Tid(1), wrong, 3, kDest, 1.f, 2.f, 1002));  // other ticket ignored
    CHECK(IsZero(wrong) && a.state() == State::Issuing && IsZero(a.SecretSlot()));
    Secret s = Filled(0xAB);
    CHECK(a.OnIssueReply(42, persist::Error::Ok, Tid(1), s, 3, kDest, 1.f, 2.f, 1003));
    CHECK(a.state() == State::Issued);
    CHECK(IsZero(s));                       // the reply's copy is wiped
    CHECK(a.SecretSlot() == Filled(0xAB));  // held only in the actor's fixed array
    {
        TransferHandoff h;
        CHECK(a.TakeHandoff(h, 1004));
        CHECK(a.state() == State::Handed);
        CHECK(IsZero(a.SecretSlot()));  // wiped on leaving Issued
        CHECK(h.secret == Filled(0xAB) && h.transferId == Tid(1) && h.destination == kDest && h.x == 1.f && h.y == 2.f);
        CHECK(h.resultDataVersion == 3 && h.issuedAtMs == 1003);
        CHECK(!a.TakeHandoff(h, 1005));  // once
    }
    CHECK(!a.Tick(1000000));  // Handed has no timeout
    CHECK(a.Complete() && a.state() == State::Done && a.Terminal() && a.reason() == Reason::None);
    CHECK(!a.Complete() && !a.Abort(Reason::Cancelled) && a.state() == State::Done);
    CHECK(IsZero(a.SecretSlot()));
}

static void SourceHandoffWipesOnDestroy()
{
    // TransferHandoff wipes its copy on destruction: check the storage right after the destructor ran.
    alignas(TransferHandoff) unsigned char buf[sizeof(TransferHandoff)];
    TransferHandoff* h = new (buf) TransferHandoff();
    h->secret = Filled(0xCD);
    const size_t off = offsetof(TransferHandoff, secret);
    h->~TransferHandoff();
    bool zero = true;
    for (size_t i = 0; i < sizeof(Secret); i++) zero = zero && buf[off + i] == 0;
    CHECK(zero);
}

static void SourceFailures()
{
    // Ingress not attested: aborted at Begin, nothing held.
    {
        SourceTransferActor a;
        CHECK(!a.Begin({ 5, 1, 100 }, net::IngressSecurity::Plaintext, 0));
        CHECK(a.state() == State::Aborted && a.reason() == Reason::IngressNotAttested);
        SourceTransferActor b;
        CHECK(!b.Begin({ 5, 1, 100 }, net::IngressSecurity::Unknown, 0));
        CHECK(b.state() == State::Aborted && b.reason() == Reason::IngressNotAttested);
    }
    // Refused / unknown issue -> Failed, secret wiped.
    for (persist::Error e : { persist::Error::InvalidInput, persist::Error::OpConflict, persist::Error::NotOwner,
                              persist::Error::LeaseExpired, persist::Error::StaleSnapshot, persist::Error::Io }) {
        SourceTransferActor a;
        a.Begin({ 5, 1, 100 }, kTls, 0);
        a.StartIssue(42, 0);
        Secret s = Filled(0x77);  // a buggy reply carrying bytes on an error must still be wiped
        CHECK(a.OnIssueReply(42, e, Tid(1), s, 0, kDest, 0, 0, 1));
        CHECK(a.state() == State::Failed && a.LastError() == e);
        CHECK(a.reason() == (e == persist::Error::Io ? Reason::IssueUnknown : Reason::IssueRefused));
        CHECK(IsZero(s) && IsZero(a.SecretSlot()));
    }
    // Late reply after a terminal state: ignored, wiped.
    {
        SourceTransferActor a;
        a.Begin({ 5, 1, 100 }, kTls, 0);
        a.StartIssue(42, 0);
        CHECK(a.Abort(Reason::Disconnected) && a.state() == State::Aborted && a.reason() == Reason::Disconnected);
        Secret s = Filled(0x66);
        CHECK(!a.OnIssueReply(42, persist::Error::Ok, Tid(1), s, 0, kDest, 0, 0, 1));
        CHECK(IsZero(s) && IsZero(a.SecretSlot()) && a.state() == State::Aborted);
    }
    // Abort from every live state wipes the slot; Idle can be aborted too.
    for (int from = 0; from < 4; from++) {
        SourceTransferActor a;
        if (from >= 1) a.Begin({ 5, 1, 100 }, kTls, 0);
        if (from >= 2) a.StartIssue(42, 0);
        if (from >= 3) { Secret s = Filled(0x99); a.OnIssueReply(42, persist::Error::Ok, Tid(1), s, 0, kDest, 0, 0, 0); }
        CHECK(from < 3 || !IsZero(a.SecretSlot()));
        const Reason r = from == 1 ? Reason::LeaseLost : from == 2 ? Reason::IngressNotAttested : Reason::Disconnected;
        CHECK(a.Abort(r) && a.state() == State::Aborted && a.reason() == r);
        CHECK(IsZero(a.SecretSlot()));
    }
    // Abort from Handed.
    {
        SourceTransferActor a;
        ToIssued(a);
        TransferHandoff h;
        a.TakeHandoff(h, 0);
        CHECK(a.Abort(Reason::Disconnected) && a.state() == State::Aborted && IsZero(a.SecretSlot()));
    }
}

static void SourceTimeouts()
{
    const Timeouts t{ 100, 200, 300 };
    {
        SourceTransferActor a;
        a.Begin({ 5, 1, 100 }, kTls, 1000, t);
        CHECK(!a.Tick(1099) && a.state() == State::Requested);
        CHECK(a.Tick(1100) && a.state() == State::Failed && a.reason() == Reason::RequestTimeout);
        CHECK(!a.Tick(5000));
    }
    {
        SourceTransferActor a;
        a.Begin({ 5, 1, 100 }, kTls, 1000, t);
        a.StartIssue(42, 1050);  // the Issuing clock starts at StartIssue
        CHECK(!a.Tick(1249));
        CHECK(a.Tick(1250) && a.state() == State::Failed && a.reason() == Reason::IssueTimeout);
    }
    {
        SourceTransferActor a;
        a.Begin({ 5, 1, 100 }, kTls, 0, t);
        a.StartIssue(42, 0);
        Secret s = Filled(0xAB);
        a.OnIssueReply(42, persist::Error::Ok, Tid(1), s, 0, kDest, 0, 0, 500);
        CHECK(!a.Tick(799) && !IsZero(a.SecretSlot()));
        CHECK(a.Tick(800) && a.state() == State::Failed && a.reason() == Reason::HandoffTimeout);
        CHECK(IsZero(a.SecretSlot()));
    }
    {
        // A clock that goes backwards never times out early.
        SourceTransferActor a;
        a.Begin({ 5, 1, 100 }, kTls, 1000, t);
        CHECK(!a.Tick(10));
    }
}

static void SourceTable()
{
    SourceTransferTable tab(2);
    const ActorKey k{ 5, 1, 100 };
    CHECK(tab.Request(k, kTls, 0) == SourceTransferTable::Admit::Started);
    CHECK(tab.Request(k, kTls, 1) == SourceTransferTable::Admit::Duplicate);          // same key: ignored
    CHECK(tab.Request({ 5, 2, 100 }, kTls, 1) == SourceTransferTable::Admit::Busy);   // other attempt
    CHECK(tab.Request({ 5, 1, 101 }, kTls, 1) == SourceTransferTable::Admit::Busy);   // other socket generation
    CHECK(tab.Size() == 1 && tab.LiveCount() == 1);
    CHECK(tab.Find(5) && tab.Find(5)->key() == k && tab.Find(5)->state() == State::Requested);
    CHECK(tab.Request({ 6, 1, 200 }, net::IngressSecurity::Plaintext, 0) == SourceTransferTable::Admit::IngressRefused);
    CHECK(tab.Find(6) == nullptr);
    CHECK(tab.Request({ 6, 1, 200 }, kTls, 0) == SourceTransferTable::Admit::Started);
    CHECK(tab.Request({ 7, 1, 300 }, kTls, 0) == SourceTransferTable::Admit::Full);  // bounded
    tab.Find(6)->StartIssue(9, 0);
    CHECK(tab.FindByTicket(9) == tab.Find(6) && tab.FindByTicket(0) == nullptr && tab.FindByTicket(10) == nullptr);
    // A finished actor is replaced by a new request.
    tab.Find(5)->Abort(Reason::Disconnected);
    CHECK(tab.LiveCount() == 1);
    CHECK(tab.Request({ 5, 3, 102 }, kTls, 5) == SourceTransferTable::Admit::Started);
    CHECK(tab.Find(5)->key().attempt == 3 && tab.Find(5)->state() == State::Requested);
    tab.Erase(5);
    tab.Erase(6);
    CHECK(tab.Size() == 0);
}

static void Target()
{
    const ActorKey k{ 5, 1, 100 };
    // Happy path: claim -> finalize -> world entry exactly once.
    {
        TargetAdmission t;
        CHECK(!t.StartFinalize() && !t.TakeWorldEntry());
        CHECK(t.Begin(k, kTls, 0, 30000) && t.state() == AdmitState::Claiming);
        CHECK(!t.TakeWorldEntry());  // no entry before Claim + Finalize
        CHECK(t.OnClaimReply(persist::Error::Ok, false, Tid(3), 5, 8));
        CHECK(t.state() == AdmitState::Claimed && t.transferId() == Tid(3) && t.LeaseEpoch() == 8);
        CHECK(!t.TakeWorldEntry());
        // A duplicate claim reply (even alreadyClaimed) after the claim never creates a second session.
        CHECK(!t.OnClaimReply(persist::Error::Ok, true, Tid(3), 5, 8) && t.state() == AdmitState::Claimed);
        CHECK(t.StartFinalize() && t.state() == AdmitState::Finalizing);
        CHECK(!t.TakeWorldEntry());
        CHECK(t.OnFinalizeReply(persist::Error::Ok) && t.state() == AdmitState::Finalized);
        CHECK(!t.OnFinalizeReply(persist::Error::Ok));  // idempotent SQL finalize does not re-enter
        CHECK(t.TakeWorldEntry() && t.state() == AdmitState::Entered);
        CHECK(!t.TakeWorldEntry());
        CHECK(!t.Abort(Reason::Disconnected));  // in the world: normal logout path
        CHECK(!t.Tick(10000000));
    }
    // Plaintext ingress: aborted at Begin.
    {
        TargetAdmission t;
        CHECK(!t.Begin(k, net::IngressSecurity::Plaintext, 0, 30000) && t.state() == AdmitState::Aborted);
        CHECK(!t.OnClaimReply(persist::Error::Ok, false, Tid(3), 5, 8));
    }
    // A first reply saying alreadyClaimed: another admission owns that claim -> refused, normal re-auth.
    {
        TargetAdmission t;
        t.Begin(k, kTls, 0, 30000);
        CHECK(!t.OnClaimReply(persist::Error::Ok, true, Tid(3), 5, 8));
        CHECK(t.state() == AdmitState::Failed && t.outcome() == AdmitOutcome::NormalReauth);
        CHECK(!t.StartFinalize() && !t.TakeWorldEntry());
    }
    // alreadyClaimed as the replay of THIS admission's own claim (Io, then RepostClaim): accepted once.
    {
        TargetAdmission t;
        t.Begin(k, kTls, 0, 30000);
        CHECK(!t.OnClaimReply(persist::Error::Io, false, Tid(0), 0, 0));
        CHECK(t.state() == AdmitState::Claiming && t.outcome() == AdmitOutcome::RetryLater);
        CHECK(t.RepostClaim() && t.outcome() == AdmitOutcome::None);
        CHECK(t.OnClaimReply(persist::Error::Ok, true, Tid(3), 5, 8) && t.state() == AdmitState::Claimed);
        CHECK(!t.RepostClaim());
    }
    // Claim reply for another character: refused.
    {
        TargetAdmission t;
        t.Begin(k, kTls, 0, 30000);
        CHECK(!t.OnClaimReply(persist::Error::Ok, false, Tid(3), 6, 8) && t.outcome() == AdmitOutcome::NormalReauth);
    }
    // Ticket consumed / expired / invalid: normal re-authentication.
    for (persist::Error e : { persist::Error::TicketConsumed, persist::Error::TicketExpired, persist::Error::TicketInvalid }) {
        TargetAdmission t;
        t.Begin(k, kTls, 0, 30000);
        CHECK(!t.OnClaimReply(e, false, Tid(0), 0, 0));
        CHECK(t.state() == AdmitState::Failed && t.outcome() == AdmitOutcome::NormalReauth);
    }
    // Claimed, then the lease expired before Finalize: normal re-authentication, no world entry.
    for (persist::Error e : { persist::Error::NotOwner, persist::Error::LeaseExpired }) {
        TargetAdmission t;
        t.Begin(k, kTls, 0, 30000);
        t.OnClaimReply(persist::Error::Ok, false, Tid(3), 5, 8);
        t.StartFinalize();
        CHECK(!t.OnFinalizeReply(e));
        CHECK(t.state() == AdmitState::Failed && t.outcome() == AdmitOutcome::NormalReauth && t.reason() == Reason::LeaseLost);
        CHECK(!t.TakeWorldEntry());
    }
    // Pre-world deadline from Begin, never reset by replays; abort paths.
    {
        TargetAdmission t;
        t.Begin(k, kTls, 1000, 500);
        t.OnClaimReply(persist::Error::Io, false, Tid(0), 0, 0);
        t.RepostClaim();
        CHECK(!t.Tick(1499));
        CHECK(t.Tick(1500) && t.state() == AdmitState::Failed && t.reason() == Reason::RequestTimeout);
    }
    {
        TargetAdmission t;
        t.Begin(k, kTls, 0, 30000);
        t.OnClaimReply(persist::Error::Ok, false, Tid(3), 5, 8);
        CHECK(t.Abort(Reason::Disconnected) && t.state() == AdmitState::Aborted && t.outcome() == AdmitOutcome::NormalReauth);
        CHECK(!t.StartFinalize());
    }
}

int main()
{
    SourceHappyPath();
    SourceHandoffWipesOnDestroy();
    SourceFailures();
    SourceTimeouts();
    SourceTable();
    Target();
    std::printf("transfer_actor_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
