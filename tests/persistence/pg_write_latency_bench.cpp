// PostgreSQL per-write latency benchmark (owner: Claude). NOT a ctest test (built only with MMO_ENABLE_BENCH).
// Env MMO_PG_CONNINFO = libpq conninfo WITHOUT password (password via PGPASSWORD / PGPASSFILE).
// Uses its own schema mmo_bench_<pid>_<ms> (dropped at the end). Stores come from the StoreFactory (bounded conninfo:
// statement_timeout=5000, lock_timeout=3000), one connection per worker thread as in production.
// Measures p50/p95/p99/max per op at 1/4/16/64 workers, a two-writer contention case and verifies that the bounded
// lock_timeout / statement_timeout actually fire. JSON on stdout (and argv[1] if given); human table on stderr.
// Exit: 0 ok, 1 setup failure or a timeout did not fire, 77 MMO_PG_CONNINFO unset.
#include "PgConn.h"
#include "PgRegistryStore.h"
#include "StoreFactory.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define MMO_GETPID _getpid
#else
#include <unistd.h>
#define MMO_GETPID getpid
#endif

using namespace mmo;
using namespace mmo::store;
using Clock = std::chrono::steady_clock;

namespace {

std::string g_url;       // postgres:<conninfo with search_path>
std::string g_bounded;   // bounded conninfo (for registry store + SHOW checks)
int g_phaseMs = 2500;
const NodeIdentity kMapOwner{11, 1};
constexpr uint32_t kTtl = 10000;

double Ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

struct Stats {
    std::vector<double> samples;
    uint64_t errors = 0;
    std::map<std::string, uint64_t> errorKinds;
};

struct Row {
    std::string op;
    int conc = 0;
    uint64_t count = 0, errors = 0;
    double p50 = 0, p95 = 0, p99 = 0, max = 0;
    std::string errorDetail;
};
std::vector<Row> g_rows;
std::mutex g_mu;

double Pct(std::vector<double>& v, double p)
{
    if (v.empty()) return 0;
    size_t i = static_cast<size_t>(p * (v.size() - 1) + 0.5);
    return v[std::min(i, v.size() - 1)];
}

void AddRow(const std::string& op, int conc, Stats s)
{
    Row r;
    r.op = op; r.conc = conc; r.count = s.samples.size(); r.errors = s.errors;
    std::sort(s.samples.begin(), s.samples.end());
    r.p50 = Pct(s.samples, 0.50); r.p95 = Pct(s.samples, 0.95); r.p99 = Pct(s.samples, 0.99);
    r.max = s.samples.empty() ? 0 : s.samples.back();
    for (auto& [k, n] : s.errorKinds) r.errorDetail += (r.errorDetail.empty() ? "" : ",") + k + ":" + std::to_string(n);
    std::lock_guard<std::mutex> l(g_mu);
    g_rows.push_back(r);
    std::fprintf(stderr, "%-22s c=%-3d n=%-7llu err=%-5llu p50=%8.2f p95=%8.2f p99=%8.2f max=%8.2f ms %s\n", op.c_str(), conc,
                 (unsigned long long)r.count, (unsigned long long)r.errors, r.p50, r.p95, r.p99, r.max, r.errorDetail.c_str());
}

void Merge(std::map<std::string, Stats>& into, std::map<std::string, Stats>& from)
{
    for (auto& [k, s] : from) {
        auto& d = into[k];
        d.samples.insert(d.samples.end(), s.samples.begin(), s.samples.end());
        d.errors += s.errors;
        for (auto& [e, n] : s.errorKinds) d.errorKinds[e] += n;
    }
}

// Runs `conc` workers; each gets its own setup (opens its own stores) then loops body until the deadline.
using Body = std::function<void(std::map<std::string, Stats>&)>;
void RunPhase(const std::string& name, int conc, const std::function<Body(int worker, std::string& err)>& make)
{
    std::vector<Body> bodies(conc);
    for (int w = 0; w < conc; ++w) {
        std::string err;
        bodies[w] = make(w, err);
        if (!bodies[w]) {
            std::fprintf(stderr, "%s c=%d: worker %d setup failed: %s\n", name.c_str(), conc, w, err.c_str());
            Stats s; s.errors = 1; s.errorKinds["setup"] = 1;
            AddRow(name + "(setup)", conc, s);
            return;
        }
    }
    std::vector<std::map<std::string, Stats>> per(conc);
    std::atomic<bool> go{false};
    Clock::time_point deadline;
    std::vector<std::thread> ts;
    for (int w = 0; w < conc; ++w)
        ts.emplace_back([&, w] {
            while (!go.load()) std::this_thread::yield();
            while (Clock::now() < deadline) bodies[w](per[w]);
        });
    deadline = Clock::now() + std::chrono::milliseconds(g_phaseMs);
    go = true;
    for (auto& t : ts) t.join();
    bodies.clear();  // close connections
    std::map<std::string, Stats> all;
    for (auto& p : per) Merge(all, p);
    for (auto& [op, s] : all) AddRow(op, conc, s);
}

template <typename F> auto Timed(Stats& s, F&& f)
{
    auto t0 = Clock::now();
    auto r = f();
    s.samples.push_back(Ms(Clock::now() - t0));
    return r;
}
void Fail(Stats& s, const std::string& kind) { s.errors++; s.errorKinds[kind]++; }

template <typename T> bool WOk(const WResult<T>& r) { return std::holds_alternative<T>(r); }
template <typename T> std::string WErrS(const WResult<T>& r) { return WOk(r) ? "Ok" : ToString(std::get<WErr>(r)); }

std::unique_ptr<persist::IGameStore> Game(std::string& err) { return OpenGameStore(g_url, 1000, err); }
std::unique_ptr<IWorldStore> World(std::string& err) { return OpenWorldStore(g_url, err); }
social::SocialConfig SocialCfg()
{
    social::SocialConfig c;
    c.self = {21, 1};
    c.world = 7;
    c.limits.publishesPerWindow = 100000000;
    c.limits.bytesPerWindow = 1ULL << 40;
    c.limits.maxPendingPerRecipient = 100000000;
    c.limits.maxPendingBytesPerRecipient = 1ULL << 40;
    return c;
}

struct Char { persist::CharacterId id = 0; uint64_t epoch = 0; persist::CharacterRecord rec; };

}  // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    const char* base = std::getenv("MMO_PG_CONNINFO");
    if (!base || !*base) { std::printf("SKIP: MMO_PG_CONNINFO not set\n"); return 77; }
    if (const char* p = std::getenv("MMO_BENCH_PHASE_MS")) g_phaseMs = std::max(200, std::atoi(p));
    std::vector<int> levels{1, 4, 16, 64};
    if (const char* m = std::getenv("MMO_BENCH_MAX_CONC")) {
        int mx = std::atoi(m);
        levels.erase(std::remove_if(levels.begin(), levels.end(), [&](int l) { return l > mx; }), levels.end());
    }
    const int maxW = levels.back();

    const std::string schema = "mmo_bench_" + std::to_string(MMO_GETPID()) + "_" +
        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    std::string err;
    auto admin = pg::Conn::Open(base, err);
    if (!admin) { std::printf("FAIL: cannot connect: %s\n", err.c_str()); return 1; }
    if (!admin->Run("CREATE SCHEMA " + schema)) { std::printf("FAIL: create schema: %s\n", admin->LastError().c_str()); return 1; }
    const std::string conninfo = std::string(base) + " options='-csearch_path=" + schema + "'";
    g_url = "postgres:" + conninfo;
    if (!pg::PrepareBoundedConninfo(conninfo, g_bounded, err)) { std::printf("FAIL: bounded: %s\n", err.c_str()); return 1; }
    int rc = 0;
    std::vector<std::string> timeoutNotes;
    std::string serverVersion, maxConn;
    {
        auto sv = admin->Exec("SHOW server_version"); if (sv.Ok() && sv.Rows()) serverVersion = sv.Text(0, 0);
        auto mc = admin->Exec("SHOW max_connections"); if (mc.Ok() && mc.Rows()) maxConn = mc.Text(0, 0);
    }

    auto game = Game(err);
    if (!game) { std::printf("FAIL: open game store: %s\n", err.c_str()); return 1; }
    auto acct = game->CreateAccount("bench_acct", "secret1");
    if (!acct.ok()) { std::printf("FAIL: account\n"); return 1; }
    // Characters: [0,maxW) save/lease/publish senders, [maxW,2maxW) world killers, 2maxW recipient, 2maxW+1.. contention.
    std::vector<Char> chars(2 * maxW + 3);
    for (size_t i = 0; i < chars.size(); ++i) {
        auto c = game->CreateCharacter(acct.value(), "Bench" + std::to_string(i), 0);
        if (!c.ok()) { std::printf("FAIL: create character %zu\n", i); return 1; }
        chars[i].id = c.value();
        auto l = game->AcquireCharacterLease(c.value(), kMapOwner, 600000);
        if (!l.ok()) { std::printf("FAIL: lease %zu\n", i); return 1; }
        chars[i].epoch = l.value().epoch;
        chars[i].rec = game->LoadCharacter(c.value()).value();
    }
    // Registry nodes, one per worker (Map role).
    std::vector<uint64_t> regEpoch(maxW);
    std::vector<std::atomic<uint64_t>> hbCounter(maxW);
    {
        auto R = PgRegistryStore::Open(g_bounded, err);
        if (!R) { std::printf("FAIL: open registry: %s\n", err.c_str()); return 1; }
        for (int w = 0; w < maxW; ++w) {
            const uint64_t node = 1000 + w, boot = 5000 + w;
            services::RegisterNode m;
            m.role = services::ControlRole::Map; m.endpoint.family = 4; m.endpoint.port = uint16_t(7000 + w);
            m.endpoint.address = {10, 0, 0, 1}; m.capacity = 100;
            if (R->SetPolicy(node, services::ControlRole::Map, true) != WErr::Ok ||
                R->IssueAdmission(node, boot, 100 + w, services::ControlRole::Map, 0, 60000) != WErr::Ok) {
                std::printf("FAIL: registry seed %d\n", w); return 1;
            }
            auto r = R->Register({node, boot, services::ControlRole::Map}, {1, uint64_t(w + 1)}, m);
            if (r.status != services::WireStatus::Ok || !r.registrationEpoch) { std::printf("FAIL: register %d\n", w); return 1; }
            regEpoch[w] = *r.registrationEpoch;
            hbCounter[w] = 0;
        }
    }
    std::atomic<uint64_t> uniq{1};

    for (int conc : levels) {
        std::fprintf(stderr, "== concurrency %d ==\n", conc);
        // 1) fenced SaveCharacter
        RunPhase("save_character_fenced", conc, [&](int w, std::string& e) -> Body {
            auto g = std::shared_ptr<persist::IGameStore>(Game(e));
            if (!g) return nullptr;
            Char c = chars[w];
            return [g, c](std::map<std::string, Stats>& st) mutable {
                auto& s = st["save_character_fenced"];
                c.rec.x += 1.0f;
                auto r = Timed(s, [&] { return g->SaveCharacter(c.rec, persist::CharacterFence{c.id, kMapOwner, c.epoch}); });
                if (!r.ok()) Fail(s, persist::ToString(r.error()));
            };
        });
        // 2) character lease acquire (same owner: extend) + renew
        RunPhase("char_lease", conc, [&](int w, std::string& e) -> Body {
            auto g = std::shared_ptr<persist::IGameStore>(Game(e));
            if (!g) return nullptr;
            Char c = chars[w];
            return [g, c](std::map<std::string, Stats>& st) {
                auto& a = st["char_lease_acquire"];
                auto r = Timed(a, [&] { return g->AcquireCharacterLease(c.id, kMapOwner, kTtl * 60); });
                if (!r.ok()) Fail(a, persist::ToString(r.error()));
                auto& n = st["char_lease_renew"];
                auto q = Timed(n, [&] { return g->RenewCharacterLease(persist::CharacterFence{c.id, kMapOwner, c.epoch}, kTtl * 60); });
                if (!q.ok()) Fail(n, persist::ToString(q.error()));
            };
        });
        // 3) world: region lease acquire/renew, Append (spawn), CommitKill, CommitPickup; own region + own killer
        RunPhase("world", conc, [&](int w, std::string& e) -> Body {
            auto ws = std::shared_ptr<IWorldStore>(World(e));
            if (!ws) return nullptr;
            const RegionKey R{1, uint64_t(conc), uint64_t(w + 1)};
            const NodeIdentity owner{uint64_t(500 + w), uint64_t(conc)};
            auto la = ws->Acquire(R, owner, kTtl);
            if (!WOk(la)) { e = "region acquire " + WErrS(la); return nullptr; }
            struct St { Fence f; uint64_t seq; int64_t dv; Char killer; uint64_t n = 0; };
            auto s = std::make_shared<St>();
            s->f = Fence{R, owner, std::get<Lease>(la).epoch};
            s->seq = std::get<Lease>(la).committedSeq;
            s->killer = chars[maxW + w];
            {
                auto g = Game(e);
                if (!g) return nullptr;
                auto rec = g->LoadCharacter(s->killer.id);
                if (!rec.ok()) { e = "load killer"; return nullptr; }
                s->dv = rec.value().dataVersion;
            }
            return [ws, s, &uniq](std::map<std::string, Stats>& st) {
                auto& rn = st["region_lease_renew"];
                auto rr = Timed(rn, [&] { return ws->Renew(s->f, kTtl); });
                if (!WOk(rr)) Fail(rn, WErrS(rr));
                const uint64_t id = uniq.fetch_add(2);
                auto& ap = st["world_append"];
                auto a = Timed(ap, [&] {
                    return ws->Append(s->f, {7, id}, s->seq, {{0, 0, 10, "spawn"}}, {EntityState{id, 2, 1, 1, true, "m"}});
                });
                if (!WOk(a)) { Fail(ap, WErrS(a)); return; }
                s->seq = std::get<uint64_t>(a);
                KillRequest k;
                k.request = {8, id}; k.entityId = id; k.generation = 1; k.killerCharacterId = s->killer.id;
                k.expReward = 1; k.goldReward = 1; k.finalState = "dead"; k.eventPayload = "kill";
                k.drops = {{id + 1, 1, int32_t(1 + (s->n++ % 50)), 1, 1.f, 2.f}};
                k.actor = {s->killer.id, kMapOwner.node, kMapOwner.boot, s->killer.epoch, s->dv};
                auto& kl = st["world_commit_kill"];
                auto kr = Timed(kl, [&] { return ws->CommitKill(s->f, s->seq, k); });
                if (!WOk(kr)) { Fail(kl, WErrS(kr)); return; }
                s->seq = std::get<KillOutcome>(kr).seq;
                s->dv = std::get<KillOutcome>(kr).characterDataVersion;
                PickupRequest p;
                p.request = {9, id}; p.entityId = id + 1; p.generation = 1; p.characterId = s->killer.id; p.maxSlots = 60;
                p.eventPayload = "pick";
                p.actor = {s->killer.id, kMapOwner.node, kMapOwner.boot, s->killer.epoch, s->dv};
                auto& pk = st["world_commit_pickup"];
                auto pr = Timed(pk, [&] { return ws->CommitPickup(s->f, s->seq, p); });
                if (!WOk(pr)) { Fail(pk, WErrS(pr)); return; }
                s->seq = std::get<PickupOutcome>(pr).seq;
                s->dv = std::get<PickupOutcome>(pr).characterDataVersion;
            };
        });
        // 4) registry heartbeat (own node per worker)
        RunPhase("registry_heartbeat", conc, [&](int w, std::string& e) -> Body {
            auto R = std::shared_ptr<PgRegistryStore>(PgRegistryStore::Open(g_bounded, e));
            if (!R) return nullptr;
            return [R, w, &regEpoch, &hbCounter, &uniq](std::map<std::string, Stats>& st) {
                auto& s = st["registry_heartbeat"];
                services::Heartbeat h;
                h.registrationEpoch = regEpoch[w]; h.counter = ++hbCounter[w]; h.players = 5; h.tickP99Us = 900;
                h.ingressPermille = 10; h.ready = true;
                const services::AuthenticatedPeer peer{uint64_t(1000 + w), uint64_t(5000 + w), services::ControlRole::Map};
                auto r = Timed(s, [&] { return R->Heartbeat(peer, {2, uniq.fetch_add(1)}, h); });
                if (r.status != services::WireStatus::Ok) Fail(s, "wire" + std::to_string(int(r.status)));
            };
        });
        // 5) social whisper publish (sender = worker's character, recipient shared)
        RunPhase("social_publish", conc, [&](int w, std::string& e) -> Body {
            auto S = std::shared_ptr<social::ISocialStore>(OpenSocialStore(g_url, SocialCfg(), StoreOptions{}, e));
            if (!S) return nullptr;
            Char c = chars[w];
            const auto recipient = chars[2 * maxW].id;
            return [S, c, recipient, &uniq](std::map<std::string, Stats>& st) {
                auto& s = st["social_publish"];
                services::SocialPublish p;
                p.world = 7; p.sender = uint64_t(c.id); p.senderLeaseEpoch = c.epoch;
                p.client = {0x5151, uniq.fetch_add(1)};
                p.scope = services::ChatScope::Whisper; p.target = uint64_t(recipient); p.text = "bench hello";
                const services::AuthenticatedPeer map{kMapOwner.node, kMapOwner.boot, services::ControlRole::Map};
                auto r = Timed(s, [&] { return S->Publish(map, {3, p.client.lo}, p); });
                if (r.status != services::SocialStatus::Ok) Fail(s, "social" + std::to_string(int(r.status)));
            };
        });
    }

    // ---- contention: two workers on the SAME character row (fenced save) and the SAME guild row (rank flips)
    std::fprintf(stderr, "== contention ==\n");
    const Char hot = chars[2 * maxW + 1], hot2 = chars[2 * maxW + 2];
    persist::GuildId guild = 0;
    {
        auto gid = game->CreateGuild(hot.id, "BenchGuild");
        if (gid.ok() && game->AddGuildMember(gid.value(), hot2.id).ok()) guild = gid.value();
        else std::fprintf(stderr, "guild setup failed\n");
    }
    RunPhase("contention", 2, [&](int w, std::string& e) -> Body {
        auto g = std::shared_ptr<persist::IGameStore>(Game(e));
        if (!g) return nullptr;
        Char c = hot;
        return [g, c](std::map<std::string, Stats>& st) mutable {
            auto& s = st["contention_same_char_save"];
            c.rec.y += 1.0f;
            auto r = Timed(s, [&] { return g->SaveCharacter(c.rec, persist::CharacterFence{c.id, kMapOwner, c.epoch}); });
            if (!r.ok()) Fail(s, persist::ToString(r.error()));
        };
    });
    if (guild) {
        RunPhase("contention_guild", 2, [&](int w, std::string& e) -> Body {
            auto g = std::shared_ptr<persist::IGameStore>(Game(e));
            if (!g) return nullptr;
            const auto member = hot2.id;
            return [g, w, guild, member](std::map<std::string, Stats>& st) {
                auto& gr = st["contention_same_guild_rank"];
                static thread_local int flip = 0;
                const auto rank = ((flip++ + w) & 1) ? persist::GuildRank::Officer : persist::GuildRank::Member;
                auto q = Timed(gr, [&] { return g->SetGuildRank(guild, member, rank); });
                if (!q.ok()) Fail(gr, persist::ToString(q.error()));
            };
        });
    }

    // ---- bounded timeouts
    std::fprintf(stderr, "== timeouts ==\n");
    struct TimeoutCheck { std::string name, expect, got; double ms = 0; bool fired = false; };
    std::vector<TimeoutCheck> checks;
    {
        auto bc = pg::Conn::Open(g_bounded, err);
        std::string lt, stt;
        if (bc) {
            auto a = bc->Exec("SHOW lock_timeout"); if (a.Ok() && a.Rows()) lt = a.Text(0, 0);
            auto b = bc->Exec("SHOW statement_timeout"); if (b.Ok() && b.Rows()) stt = b.Text(0, 0);
        }
        checks.push_back({"show_settings", "lock_timeout=3s statement_timeout=5s", "lock_timeout=" + lt + " statement_timeout=" + stt, 0,
                          lt == "3s" && stt == "5s"});
    }
    auto holder = pg::Conn::Open(conninfo, err);  // unbounded raw connection holding row locks
    auto lockTest = [&](const std::string& name, const std::string& lockSql, const std::string& expect,
                        const std::function<std::string()>& op) {
        TimeoutCheck t; t.name = name; t.expect = expect;
        if (!holder || !holder->Run("BEGIN") || !holder->Run(lockSql)) {
            t.got = "lock setup failed"; checks.push_back(t); if (holder) holder->Run("ROLLBACK"); return;
        }
        auto t0 = Clock::now();
        std::string got;
        std::atomic<bool> done{false};
        std::thread th([&] { got = op(); done = true; });
        // Watchdog: if the op still hangs after 12 s the timeout did not fire; release the lock so it can finish.
        while (Clock::now() - t0 < std::chrono::seconds(12)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if (done.load()) break;
        }
        const double waited = Ms(Clock::now() - t0);
        holder->Run("ROLLBACK");
        th.join();
        t.ms = waited;
        t.got = got;
        checks.push_back(t);
    };
    // Each op records its own duration via a captured slot.
    double opMs = 0;
    auto timedStr = [&](const std::function<std::string()>& f) { auto t0 = Clock::now(); auto s = f(); opMs = Ms(Clock::now() - t0); return s; };
    {
        auto g = Game(err);
        Char c = chars[0];
        lockTest("lock_timeout_save_character", "SELECT 1 FROM characters WHERE id=" + std::to_string(c.id) + " FOR UPDATE", "Io in ~3000ms",
                 [&] { return timedStr([&] { auto r = g->SaveCharacter(c.rec, persist::CharacterFence{c.id, kMapOwner, c.epoch}); return std::string(r.ok() ? "Ok" : persist::ToString(r.error())); }); });
        checks.back().ms = opMs;
        lockTest("lock_timeout_char_lease_renew", "SELECT 1 FROM character_leases WHERE character_id=" + std::to_string(c.id) + " FOR UPDATE", "Io in ~3000ms",
                 [&] { return timedStr([&] { auto r = g->RenewCharacterLease(persist::CharacterFence{c.id, kMapOwner, c.epoch}, kTtl); return std::string(r.ok() ? "Ok" : persist::ToString(r.error())); }); });
        checks.back().ms = opMs;
    }
    {
        auto ws = World(err);
        const RegionKey R{2, 9, 9};
        auto la = ws->Acquire(R, {900, 1}, kTtl);
        if (WOk(la)) {
            const Fence f{R, {900, 1}, std::get<Lease>(la).epoch};
            const uint64_t seq = std::get<Lease>(la).committedSeq;
            lockTest("lock_timeout_world_append", "SELECT 1 FROM world_regions WHERE world_id=2 AND map_id=9 AND region_id=9 FOR UPDATE", "Io in ~3000ms",
                     [&] { return timedStr([&] { return WErrS(ws->Append(f, {77, 1}, seq, {{0, 0, 10, "x"}}, {})); }); });
            checks.back().ms = opMs;
        }
    }
    {
        auto S = OpenSocialStore(g_url, SocialCfg(), StoreOptions{}, err);
        Char c = chars[1];
        lockTest("lock_timeout_social_publish", "SELECT 1 FROM characters WHERE id=" + std::to_string(c.id) + " FOR UPDATE", "RetryLater in ~3000ms",
                 [&] { return timedStr([&] {
                     services::SocialPublish p;
                     p.world = 7; p.sender = uint64_t(c.id); p.senderLeaseEpoch = c.epoch; p.client = {0x7777, 1};
                     p.scope = services::ChatScope::Whisper; p.target = uint64_t(chars[2 * maxW].id); p.text = "locked";
                     auto r = S->Publish({kMapOwner.node, kMapOwner.boot, services::ControlRole::Map}, {4, 1}, p);
                     return std::string(r.status == services::SocialStatus::RetryLater ? "RetryLater" : "status" + std::to_string(int(r.status)));
                 }); });
        checks.back().ms = opMs;
    }
    {
        auto R = PgRegistryStore::Open(g_bounded, err);
        lockTest("lock_timeout_registry_heartbeat", "SELECT 1 FROM registry_nodes WHERE node_id=1000 FOR UPDATE", "RetryLater/Io in ~3000ms",
                 [&] { return timedStr([&] {
                     services::Heartbeat h; h.registrationEpoch = regEpoch[0]; h.counter = ++hbCounter[0]; h.ready = true;
                     auto r = R->Heartbeat({1000, 5000, services::ControlRole::Map}, {5, 1}, h);
                     return "wire" + std::to_string(int(r.status));
                 }); });
        checks.back().ms = opMs;
    }
    // statement_timeout: a 7 s pg_sleep trigger on characters UPDATE (no lock wait) must be cut at ~5 s.
    {
        TimeoutCheck t; t.name = "statement_timeout_save_character"; t.expect = "Io in ~5000ms";
        bool armed = admin->Run("SET search_path=" + schema) &&
                     admin->Run("CREATE OR REPLACE FUNCTION bench_slow() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN PERFORM pg_sleep(7); RETURN NEW; END$$") &&
                     admin->Run("CREATE TRIGGER bench_slow BEFORE UPDATE ON characters FOR EACH ROW EXECUTE FUNCTION bench_slow()");
        if (armed) {
            auto g = Game(err);
            Char c = chars[2];
            auto t0 = Clock::now();
            auto r = g->SaveCharacter(c.rec, persist::CharacterFence{c.id, kMapOwner, c.epoch});
            t.ms = Ms(Clock::now() - t0);
            t.got = r.ok() ? "Ok" : persist::ToString(r.error());
        } else {
            t.got = "trigger setup failed: " + admin->LastError();
        }
        admin->Run("DROP TRIGGER IF EXISTS bench_slow ON characters");
        admin->Run("DROP FUNCTION IF EXISTS bench_slow()");
        checks.push_back(t);
    }
    for (auto& t : checks) {
        if (t.name != "show_settings") {
            const double target = t.name.rfind("statement", 0) == 0 ? 5000 : 3000;
            const bool okStatus = t.got == "Io" || t.got == "RetryLater" || t.got == "LeaseExpired" || t.got.rfind("wire", 0) == 0;
            t.fired = okStatus && t.got != "Ok" && t.got != "wire0" && t.ms >= target - 300 && t.ms <= target + 1500;
        }
        std::fprintf(stderr, "%-36s expect=%-26s got=%-12s %8.1f ms  %s\n", t.name.c_str(), t.expect.c_str(), t.got.c_str(), t.ms,
                     t.fired ? "FIRED" : "NOT FIRED / UNEXPECTED");
        if (!t.fired) rc = 1;
    }

    holder.reset();
    game.reset();
    if (!admin->Run("SET search_path=public") || !admin->Run("DROP SCHEMA " + schema + " CASCADE"))
        std::fprintf(stderr, "warning: drop schema failed: %s\n", admin->LastError().c_str());

    // ---- JSON
    std::string j = "{\n  \"bench\": \"pg_write_latency\",\n  \"server_version\": \"" + serverVersion + "\",\n  \"max_connections\": \"" +
                    maxConn + "\",\n  \"phase_ms\": " + std::to_string(g_phaseMs) +
                    ",\n  \"lease_ttl_ms\": 10000,\n  \"lease_margin_ms\": 3000,\n  \"results\": [\n";
    char buf[512];
    for (size_t i = 0; i < g_rows.size(); ++i) {
        const Row& r = g_rows[i];
        std::snprintf(buf, sizeof buf,
                      "    {\"op\": \"%s\", \"concurrency\": %d, \"count\": %llu, \"errors\": %llu, \"p50_ms\": %.3f, \"p95_ms\": %.3f, "
                      "\"p99_ms\": %.3f, \"max_ms\": %.3f, \"error_kinds\": \"%s\"}%s\n",
                      r.op.c_str(), r.conc, (unsigned long long)r.count, (unsigned long long)r.errors, r.p50, r.p95, r.p99, r.max,
                      r.errorDetail.c_str(), i + 1 < g_rows.size() ? "," : "");
        j += buf;
    }
    j += "  ],\n  \"timeouts\": [\n";
    for (size_t i = 0; i < checks.size(); ++i) {
        const auto& t = checks[i];
        std::snprintf(buf, sizeof buf, "    {\"check\": \"%s\", \"expect\": \"%s\", \"got\": \"%s\", \"ms\": %.1f, \"fired\": %s}%s\n",
                      t.name.c_str(), t.expect.c_str(), t.got.c_str(), t.ms, t.fired ? "true" : "false", i + 1 < checks.size() ? "," : "");
        j += buf;
    }
    j += "  ]\n}\n";
    std::fputs(j.c_str(), stdout);
    if (argc > 1) {
        if (FILE* f = std::fopen(argv[1], "wb")) { std::fputs(j.c_str(), f); std::fclose(f); }
    }
    return rc;
}
