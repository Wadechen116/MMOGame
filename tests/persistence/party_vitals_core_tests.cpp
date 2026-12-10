// PartyVitalsCore: threshold and interval boundaries, death/revive/max change, no empty keepalive, full sync on join,
// leave frees state, deterministic order, a seeded 10k-op model test against a naive reference, and a rate bound.
#include "PartyVitalsCore.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <random>
#include <tuple>
#include <vector>

using namespace mmo::core::partyvitals;

static int g_pass = 0, g_fail = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static Vitals V(uint32_t hp, uint32_t hpMax = 1000) { return { hp, hpMax, false, 0, 0 }; }
static Vitals VS(uint32_t hp, uint32_t hpMax, uint32_t sh, uint32_t shMax) { return { hp, hpMax, true, sh, shMax }; }
static int Broadcasts(const std::vector<Update>& u, CharId s = 0)
{
    int n = 0;
    for (auto& x : u) if (x.kind == Kind::Broadcast && (s == 0 || x.subject == s)) ++n;
    return n;
}
static bool Same(const Update& a, const Update& b)
{
    return a.party == b.party && a.subject == b.subject && a.recipient == b.recipient && a.kind == b.kind && a.vitals == b.vitals;
}

// Naive reference: flat vector, linear scans, same rules written independently.
struct Ref {
    struct E { CharId id; PartyId p; Vitals cur, sent; bool ever; int64_t last; bool sync; };
    Config cfg;
    std::vector<E> es;
    E* get(CharId id) { for (auto& e : es) if (e.id == id) return &e; return nullptr; }
    void leave(CharId id) { es.erase(std::remove_if(es.begin(), es.end(), [&](const E& e) { return e.id == id; }), es.end()); }
    void join(CharId id, PartyId p, Vitals v) { leave(id); es.push_back({ id, p, norm(v), {}, false, 0, true }); }
    static Vitals norm(Vitals v) { if (!v.shieldAvailable) { v.shield = 0; v.shieldMax = 0; } return v; }
    void observe(CharId id, Vitals v) { if (E* e = get(id)) e->cur = norm(v); }
    static bool big(uint32_t a, uint32_t b, uint32_t mx, uint32_t pm)
    {
        if (a == b) return false;
        if (mx == 0) return true;
        double d = a > b ? double(a - b) : double(b - a);
        return d * 1000.0 >= double(pm) * double(mx);
    }
    std::vector<Update> collect(int64_t now)
    {
        std::vector<Update> out;
        for (auto& e : es) {
            bool due;
            if (!e.ever) due = true;
            else if (e.cur == e.sent) due = false;
            else {
                int64_t since = now - e.last;
                bool both = e.cur.shieldAvailable && e.sent.shieldAvailable;
                bool urgent = e.cur.hpMax != e.sent.hpMax || (e.cur.hp == 0) != (e.sent.hp == 0) ||
                              e.cur.shieldAvailable != e.sent.shieldAvailable ||
                              (both && (e.cur.shieldMax != e.sent.shieldMax || (e.cur.shield == 0) != (e.sent.shield == 0)));
                bool thr = big(e.cur.hp, e.sent.hp, e.cur.hpMax, cfg.hpDeltaPermille) ||
                           (both && big(e.cur.shield, e.sent.shield, e.cur.shieldMax, cfg.hpDeltaPermille));
                due = since >= cfg.minIntervalMs && (urgent || thr || since >= cfg.maxIntervalMs);
            }
            if (due) { out.push_back({ e.p, e.id, 0, Kind::Broadcast, e.cur }); e.sent = e.cur; e.ever = true; e.last = now; }
        }
        for (auto& r : es) {
            if (!r.sync) continue;
            for (auto& e : es) if (e.p == r.p && e.id != r.id) out.push_back({ r.p, e.id, r.id, Kind::FullSync, e.cur });
            r.sync = false;
        }
        std::sort(out.begin(), out.end(), [](const Update& a, const Update& b) {
            if (a.party != b.party) return a.party < b.party;
            if (a.subject != b.subject) return a.subject < b.subject;
            return a.recipient < b.recipient;
        });
        return out;
    }
};

int main()
{
    // --- first push on join, threshold boundary (10 permille of 1000 = 10 hp), min boundary ---
    {
        PartyVitalsCore c;
        c.OnJoined(1, 7, V(1000), 0);
        auto u = c.Collect(0);
        CHECK(u.size() == 1 && u[0].kind == Kind::Broadcast && u[0].subject == 1 && u[0].vitals == V(1000));
        CHECK(c.Collect(0).empty());
        c.Observe(1, V(991), 300);  // delta 9 < 10
        CHECK(c.Collect(300).empty());
        c.Observe(1, V(990), 300);  // delta 10 == threshold
        u = c.Collect(300);
        CHECK(u.size() == 1 && u[0].vitals == V(990));
        c.Observe(1, V(500), 301);
        CHECK(c.Collect(549).empty());   // 249 < 250
        u = c.Collect(550);              // exactly 250
        CHECK(u.size() == 1 && u[0].vitals == V(500));
        c.Observe(1, VS(500, 1000, 100, 200), 900);  // shieldMax change -> urgent
        CHECK(Broadcasts(c.Collect(900)) == 1);
        c.Observe(1, VS(500, 1000, 99, 200), 1200);  // 1*1000 < 10*200
        CHECK(c.Collect(1200).empty());
        c.Observe(1, VS(500, 1000, 98, 200), 1200);  // 2*1000 >= 2000
        CHECK(Broadcasts(c.Collect(1200)) == 1);
    }
    // --- keepalive boundary; nothing changed -> nothing ---
    {
        PartyVitalsCore c;
        c.OnJoined(1, 1, V(1000), 0);
        c.Collect(0);
        c.Observe(1, V(999), 100);
        CHECK(c.Collect(1999).empty());
        auto u = c.Collect(2000);
        CHECK(u.size() == 1 && u[0].vitals == V(999));
        CHECK(c.Collect(14000).empty());
        CHECK(c.Collect(100000).empty());
        c.Observe(1, V(998), 100100);  // change and change back: nothing to send
        c.Observe(1, V(999), 100200);
        CHECK(c.Collect(109000).empty());
    }
    // --- death and revive: urgent but still subject to min ---
    {
        PartyVitalsCore c;
        c.OnJoined(1, 1, V(5, 100000), 0);
        c.Collect(0);
        c.Observe(1, V(0, 100000), 100);
        CHECK(c.Collect(249).empty());
        auto u = c.Collect(250);
        CHECK(u.size() == 1 && u[0].vitals.hp == 0);
        c.Observe(1, V(1, 100000), 260);
        CHECK(c.Collect(499).empty());
        u = c.Collect(500);
        CHECK(u.size() == 1 && u[0].vitals.hp == 1);
        PartyVitalsCore d;
        d.OnJoined(2, 1, VS(100, 100, 1, 100000), 0);
        d.Collect(0);
        d.Observe(2, VS(100, 100, 0, 100000), 10);  // shield broken
        CHECK(Broadcasts(d.Collect(250)) == 1);
    }
    // --- shield unavailable: never triggers a push, never reported ---
    {
        PartyVitalsCore c;
        Vitals junk{ 1000, 1000, false, 77, 500 };
        c.OnJoined(1, 1, junk, 0);
        auto u = c.Collect(0);
        CHECK(u.size() == 1 && !u[0].vitals.shieldAvailable && u[0].vitals.shield == 0 && u[0].vitals.shieldMax == 0);
        CHECK(c.Find(1)->cur.shield == 0);
        for (uint32_t s = 0; s < 600; s += 50) c.Observe(1, Vitals{ 1000, 1000, false, s, s * 2 }, 300);
        CHECK(c.Collect(300).empty());
        CHECK(c.Collect(50000).empty());  // nothing available changed: no keepalive either
        c.OnJoined(2, 1, Vitals{ 1000, 1000, false, 5, 9 }, 50000);
        u = c.Collect(50000);
        bool clean = !u.empty();
        for (auto& x : u) if (x.vitals.shieldAvailable || x.vitals.shield || x.vitals.shieldMax) clean = false;
        CHECK(clean);
        c.Observe(1, VS(1000, 1000, 0, 0), 50100);  // shield becomes available (even at 0): urgent
        CHECK(Broadcasts(c.Collect(50250), 1) == 1);
        c.Observe(1, Vitals{ 1000, 1000, false, 3, 3 }, 50300);  // and unavailable again: urgent
        u = c.Collect(50500);
        CHECK(u.size() == 1 && !u[0].vitals.shieldAvailable && u[0].vitals.shield == 0);
    }
    // --- max change ---
    {
        PartyVitalsCore c;
        c.OnJoined(1, 1, V(500, 1000), 0);
        c.Collect(0);
        c.Observe(1, V(500, 1001), 10);
        CHECK(c.Collect(249).empty());
        auto u = c.Collect(250);
        CHECK(u.size() == 1 && u[0].vitals.hpMax == 1001);
        c.Observe(1, VS(500, 1001, 0, 1), 300);  // shieldMax 0 -> 1
        CHECK(Broadcasts(c.Collect(500)) == 1);
    }
    // --- full sync on join + deterministic order ---
    {
        PartyVitalsCore c;
        c.OnJoined(30, 5, V(300), 0);
        c.OnJoined(10, 5, V(100), 0);
        c.OnJoined(20, 2, V(200), 0);
        c.Collect(0);
        c.OnJoined(15, 5, V(150), 1000);
        c.Observe(30, V(1), 1000);
        auto u = c.Collect(1000);
        CHECK(u.size() == 4);
        if (u.size() == 4) {
            CHECK(u[0].party == 5 && u[0].subject == 10 && u[0].recipient == 15 && u[0].kind == Kind::FullSync && u[0].vitals == V(100));
            CHECK(u[1].subject == 15 && u[1].kind == Kind::Broadcast && u[1].recipient == 0);
            CHECK(u[2].subject == 30 && u[2].kind == Kind::Broadcast && u[2].vitals == V(1));
            CHECK(u[3].subject == 30 && u[3].kind == Kind::FullSync && u[3].recipient == 15 && u[3].vitals == V(1));
        }
        CHECK(c.Collect(1000).empty());
        PartyVitalsCore d;
        d.OnJoined(9, 3, V(1), 0);
        d.OnJoined(8, 1, V(1), 0);
        d.OnJoined(7, 3, V(1), 0);
        u = d.Collect(0);
        bool sorted = true;
        for (size_t i = 1; i < u.size(); ++i)
            if (std::make_tuple(u[i - 1].party, u[i - 1].subject, u[i - 1].recipient) >= std::make_tuple(u[i].party, u[i].subject, u[i].recipient)) sorted = false;
        CHECK(sorted && u.size() == 5 && u[0].party == 1);
        // a full sync carries the current value but does not reset the subject's broadcast timer
        d.Observe(7, V(500), 100);
        d.OnJoined(6, 3, V(1), 100);
        u = d.Collect(100);
        CHECK(Broadcasts(u, 7) == 0);
        bool syncGotCur = false;
        for (auto& x : u) if (x.kind == Kind::FullSync && x.subject == 7 && x.recipient == 6 && x.vitals == V(500)) syncGotCur = true;
        CHECK(syncGotCur);
        CHECK(Broadcasts(d.Collect(250), 7) == 1);
    }
    // --- leave frees state, ignored ids, rejoin / move ---
    {
        PartyVitalsCore c;
        c.OnJoined(1, 1, V(1), 0);
        c.OnJoined(2, 1, V(1), 0);
        c.OnLeft(2);
        CHECK(c.TrackedCount() == 1 && c.PendingSyncCount() == 1 && !c.Find(2));
        auto u = c.Collect(0);
        CHECK(u.size() == 1 && u[0].subject == 1);
        c.Observe(2, V(9), 1);
        CHECK(c.TrackedCount() == 1);
        c.OnJoined(0, 1, V(1), 0);
        c.OnJoined(-3, 1, V(1), 0);
        c.OnJoined(4, 0, V(1), 0);
        CHECK(c.TrackedCount() == 1);
        c.OnLeft(1);
        c.OnLeft(1);
        CHECK(c.TrackedCount() == 0 && c.PendingSyncCount() == 0 && c.Collect(5000).empty());
        c.OnJoined(1, 1, V(1), 0);
        c.OnJoined(1, 2, V(2), 0);
        CHECK(c.TrackedCount() == 1 && c.Find(1)->party == 2 && c.PendingSyncCount() == 1);
        u = c.Collect(0);
        CHECK(u.size() == 1 && u[0].party == 2);
    }
    // --- seeded 10k-op model test + rate bound + memory bound ---
    {
        std::mt19937 rng(20261210);
        Config cfg;
        PartyVitalsCore c(cfg);
        Ref r;
        r.cfg = cfg;
        std::map<CharId, int64_t> lastBroadcast;  // per membership
        int64_t now = 0;
        bool allSame = true, rateOk = true, boundOk = true;
        size_t updates = 0;
        auto rv = [&]() -> Vitals {
            uint32_t mx = (rng() % 4 == 0) ? 0 : 1 + rng() % 2000;
            uint32_t hp = (rng() % 5 == 0) ? 0 : (mx ? rng() % (mx + 1) : 0);
            uint32_t smx = rng() % 3 == 0 ? 0 : 1 + rng() % 500;
            uint32_t sh = smx ? rng() % (smx + 1) : 0;
            bool av = rng() % 3 != 0;
            return { hp, mx, av, sh, smx };  // unavailable shields keep junk numbers: the core must drop them
        };
        for (int op = 0; op < 10000; ++op) {
            CharId id = 1 + CharId(rng() % 24);
            int k = int(rng() % 100);
            if (k < 8) {
                PartyId p = 1 + rng() % 4;
                Vitals v = rv();
                c.OnJoined(id, p, v, now); r.join(id, p, v); lastBroadcast.erase(id);
            } else if (k < 13) {
                c.OnLeft(id); r.leave(id); lastBroadcast.erase(id);
            } else if (k < 60) {
                Vitals v;
                Ref::E* e = r.get(id);
                if (e && rng() % 2) {
                    v = e->cur;
                    int64_t d = int64_t(rng() % 41) - 20;
                    v.hp = uint32_t(std::max<int64_t>(0, std::min<int64_t>(v.hpMax, int64_t(v.hp) + d)));
                } else {
                    v = rv();
                }
                c.Observe(id, v, now); r.observe(id, v);
            } else if (k < 85) {
                now += rng() % 400;
                auto a = c.Collect(now);
                auto b = r.collect(now);
                updates += a.size();
                if (a.size() != b.size()) allSame = false;
                else for (size_t i = 0; i < a.size(); ++i) if (!Same(a[i], b[i])) allSame = false;
                for (auto& x : a) {
                    if (!x.vitals.shieldAvailable && (x.vitals.shield || x.vitals.shieldMax)) rateOk = false;
                    if (x.kind != Kind::Broadcast) continue;
                    auto it = lastBroadcast.find(x.subject);
                    if (it != lastBroadcast.end() && now - it->second < cfg.minIntervalMs) rateOk = false;
                    lastBroadcast[x.subject] = now;
                }
            } else {
                now += rng() % 60;
            }
            if (c.TrackedCount() != r.es.size() || c.TrackedCount() > 24 || c.PendingSyncCount() > c.TrackedCount()) boundOk = false;
        }
        CHECK(allSame);
        CHECK(rateOk);
        CHECK(boundOk);
        CHECK(updates > 1000);
        std::printf("model: %zu updates compared\n", updates);
    }
    // Codex review 013: config sanitization + clock regression never bypasses the min interval.
    {
        const Config c = PartyVitalsCore::Sanitize(Config{ 0, -5, 0 });
        CHECK(c.minIntervalMs == 1 && c.maxIntervalMs == 1 && c.hpDeltaPermille == 1);
        CHECK(PartyVitalsCore::Sanitize(Config{ 250, 2000, 5000 }).hpDeltaPermille == 1000);
        PartyVitalsCore pv;
        Vitals v{}; v.hp = 100; v.hpMax = 100;
        pv.OnJoined(1, 7, v, 10000); pv.OnJoined(2, 7, v, 10000);
        (void)pv.Collect(10000);                  // initial broadcasts at t=10000
        v.hp = 0; pv.Observe(1, v, 10010);        // urgent (death)
        CHECK(pv.Collect(5000).empty());          // clock stepped back: clamped to 10000, min interval not met
        CHECK(pv.Collect(10249).empty());
        CHECK(pv.Collect(10250).size() == 1);     // exactly at min interval from the real last push
    }
    std::printf("party_vitals_core_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
