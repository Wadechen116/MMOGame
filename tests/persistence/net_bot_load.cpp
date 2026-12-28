// Real-network bot load tool (owner: Claude). Manual benchmark: built only with -DMMO_ENABLE_BENCH=ON, NOT in ctest.
//
// Spawns a real MMOGameServer process (isolated SQLite DB in a scratch dir, free dynamic port, never 19001) and drives
// N headless bots over real TCP (loopback). Each bot registers, logs in, creates a character, opts into Motion v1
// (C2S 26 -> S2C 1030), then sends C2S_MoveInput every 33.3 ms toward random targets, C2S_ActionV1 every 500 ms at the
// nearest known monster, C2S_TimeSync every 1 s and a heartbeat every 4 s.
// Account secret: one password generated at run time from std::random_device, shared by all bots of the run, held in
// memory only (never printed, never on a command line, never written to disk; the server only stores its KDF hash).
//
// Measured during the window after warm-up (all on the bot's own steady clock, microseconds):
//  input->ack (MoveInput seq S written to the socket until SelfAck ackSeq >= S), ActionV1 -> ActionResult RTT,
//  TimeSync RTT, snapshot inter-arrival + jitter vs interval*33.3 ms, downstream bytes per bot per second by type,
//  remote-sync error (observer's dequantized view of bot B at serverTick T vs B's own SelfAck at T), server CPU%/RSS
//  sampled every second, bot-process CPU%, bot send-schedule lateness, connect failures and every disconnect.
// Loopback on a single machine: excludes WAN latency and the Gateway/TLS hop.
//
// WAN mode (--impair "rtt=MS,jitter=MS,loss=PCT[;...]" or "none"): APPLICATION-LEVEL TCP IMPAIRMENT MODEL, NOT
// packet-level netem. Each bot holds its outgoing encoded frames and its incoming parsed frames in timed FIFO queues:
// one-way delay = rtt/2 +- uniform(jitter); the release time never precedes the previous frame's (TCP in-order delivery,
// head-of-line blocking); "loss" = with probability PCT per frame a retransmit stall of max(200 ms, 2*rtt) is added,
// which (by the ordering rule) also delays every later frame of that direction. The real sockets stay on loopback.
// With impairment on, every bot also runs the Qt client's own ClientCore/Motion.h (read-only, unchanged):
//  SelfPrediction (inputs applied locally at send time, reconciled on each SelfAck by replaying the unacked inputs)
//  and RemoteTrack (remote entities rendered at estServerTime - interpDelay, estServerTime computed exactly like
//  ClientQt GameSession::presentedPosition). Two interpDelay policies run side by side: fixed 100 ms and adaptive
//  2*snapshot interval + p95 snapshot inter-arrival jitter. Recorded: correction distance per SelfAck, remote render
//  error vs the subject's own SelfAck position at the render time, extrapolation share, snapshot staleness,
//  input->authoritative confirm and the remote-observer delay (mover input -> observer renders that server tick).
//
// Usage: net_bot_load --server EXE --scratch DIR [--out FILE.json] [--platform NAME] [--bots 50,100,200,400]
//        [--intervals 1,2] [--modes spread,crowd] [--warmup 5] [--measure 30] [--monsters 200] [--map-size 1000]
//        [--spread-radius 30] [--crowd-radius 6] [--no-attack] [--impair "none;rtt=100,jitter=15,loss=0.5"]
//        [--bot-delay "rtt=MS|up=MS,down=MS[,jitter=MS][,seed=N][,cap=N]"]
//
// --bot-delay (design X1, default off): plain per-bot latency injection, BotDelayQueue.h. Each bot delays its
// outgoing encoded frames by up (+-jitter) and its incoming parsed frames by down (+-jitter); jitter comes from a
// splitmix64 RNG seeded with seed ^ bot index (deterministic); FIFO order preserved; at most cap frames queued per
// direction (overflow force-releases the oldest). rtt=MS sets up = down = MS/2. Unlike --impair it does not turn on
// the client prediction / interpolation model; it only shifts timing. Cannot be combined with --impair.

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>
#include <timeapi.h>
typedef SOCKET sock_t;
static const sock_t kBadSock = INVALID_SOCKET;
static int SockErr() { return WSAGetLastError(); }
static bool WouldBlock(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
static void CloseSock(sock_t s) { closesocket(s); }
static int PollFds(WSAPOLLFD* f, size_t n, int ms) { return WSAPoll(f, (ULONG)n, ms); }
typedef WSAPOLLFD pollfd_t;
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
typedef int sock_t;
static const sock_t kBadSock = -1;
static int SockErr() { return errno; }
static bool WouldBlock(int e) { return e == EAGAIN || e == EWOULDBLOCK || e == EINPROGRESS; }
static void CloseSock(sock_t s) { close(s); }
static int PollFds(pollfd* f, size_t n, int ms) { return poll(f, (nfds_t)n, ms); }
typedef pollfd pollfd_t;
#endif

#include <Protocol.h>
#include <ClientReleaseRules.h>
#include "../../ClientCore/ReleaseHandshake.h"
#include <MotionRules.h>
#include "../../ClientCore/PacketStream.h"
#include "../../ClientCore/Motion.h"

#include <algorithm>
#include "BotDelayQueue.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <unordered_set>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
static int64_t NowUs() { return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count(); }

static constexpr int kTickHz = 30;
static constexpr int64_t kTickUs = 1000000 / kTickHz;  // 33333
static constexpr int kTypeBase = 1001, kTypeCount = 40;
static constexpr int kBotsPerThread = 50;

// ------------------------------------------------------------------------------------------------ stats helpers

struct Dist
{
    std::vector<int64_t> v;
    void Add(int64_t x) { v.push_back(x); }
    void Merge(const Dist& o) { v.insert(v.end(), o.v.begin(), o.v.end()); }
    int64_t Pct(double p)
    {
        if (v.empty()) return -1;
        size_t k = (size_t)std::min<double>((double)v.size() - 1, std::ceil(p / 100.0 * (double)v.size()) - 1);
        std::nth_element(v.begin(), v.begin() + k, v.end());
        return v[k];
    }
    int64_t Max() const { return v.empty() ? -1 : *std::max_element(v.begin(), v.end()); }
    std::string Json()
    {
        std::ostringstream o;
        o << "{\"n\":" << v.size() << ",\"p50\":" << Pct(50) << ",\"p95\":" << Pct(95) << ",\"p99\":" << Pct(99) << ",\"max\":" << Max() << "}";
        return o.str();
    }
    std::string Row()
    {
        char b[128];
        snprintf(b, sizeof b, "%9lld %9lld %9lld %9lld %9zu", (long long)Pct(50), (long long)Pct(95), (long long)Pct(99), (long long)Max(), v.size());
        return b;
    }
};

// ------------------------------------------------------------------------------------------------ scenario config

// Application-level TCP impairment profile (see the header comment). All zero = no impairment (direct path).
struct Impair
{
    int rttMs = 0, jitterMs = 0;
    double lossPct = 0;
    bool On() const { return rttMs > 0 || jitterMs > 0 || lossPct > 0; }
    std::string Label() const
    {
        if (!On()) return "none";
        char b[96]; snprintf(b, sizeof b, "rtt=%d,jitter=%d,loss=%g", rttMs, jitterMs, lossPct); return b;
    }
};

// One direction of one bot's connection: FIFO release times with head-of-line blocking.
struct ImpairLane
{
    int64_t last = 0;
    uint64_t stalls = 0;
    int64_t Release(int64_t now, const Impair& p, std::mt19937& rng)
    {
        std::uniform_real_distribution<double> j(-(double)p.jitterMs, (double)p.jitterMs), u(0.0, 100.0);
        double d = p.rttMs * 0.5 + j(rng);
        if (d < 0) d = 0;
        int64_t t = now + (int64_t)std::llround(d * 1000.0);
        if (p.lossPct > 0 && u(rng) < p.lossPct) { t += (int64_t)std::max(200, 2 * p.rttMs) * 1000; stalls++; }
        t = std::max(t, last);
        last = t;
        return t;
    }
};

static constexpr int kPolicies = 2;  // 0: fixed 100 ms interpDelay, 1: adaptive 2*interval + jitter p95
static const char* kPolicyName[kPolicies] = {"fixed100", "adaptive"};

struct Config
{
    std::string server, scratch, out, platform;
    std::vector<int> bots{50, 100, 200, 400};
    std::vector<int> intervals{1, 2};
    std::vector<std::string> modes{"spread", "crowd"};
    int warmupS = 5, measureS = 30, monsters = 200, mapSize = 1000;
    float spreadRadius = 30.f, crowdRadius = 6.f;
    bool attack = true;
    std::vector<std::string> serverExtraArgs;  // --server-extra-args "A B ...": appended to the server command line
    std::vector<Impair> impairs{Impair{}};
    // --bot-delay (X1). Off unless the flag is given.
    mmo::bench::DelayProfile delayUp, delayDown;
    std::uint64_t delaySeed = 1;
    bool DelayOn() const { return delayUp.On() || delayDown.On(); }
    std::string DelayLabel() const
    {
        if (!DelayOn()) return "none";
        char b[128]; snprintf(b, sizeof b, "up=%lldus,down=%lldus,jitter=%lldus,seed=%llu,cap=%zu", (long long)delayUp.delayUs,
            (long long)delayDown.delayUs, (long long)delayUp.jitterUs, (unsigned long long)delaySeed, delayUp.maxItems); return b;
    }
};

struct Scenario { int n; int interval; std::string mode; Impair imp; };

// ------------------------------------------------------------------------------------------------ shared run state

enum Phase : int { PhSetup = 0, PhWarmup = 1, PhMeasure = 2, PhStop = 3 };

struct DisconnectEvent { int bot; int phase; std::string reason; double atS; };

struct RunShared
{
    const Config* cfg = nullptr;
    Scenario sc{};
    uint16_t port = 0;
    std::string password;  // never printed
    std::atomic<int> phase{PhSetup};
    std::atomic<int> ready{0}, failedSetup{0};
    std::vector<std::atomic<uint32_t>> ids;  // bot index -> player/session id
    int64_t runStartUs = 0;
    std::mutex evMu;
    std::vector<DisconnectEvent> events;
    explicit RunShared(int n) : ids(n) { for (auto& a : ids) a = 0; }
    void Event(int bot, const std::string& why)
    {
        std::lock_guard<std::mutex> g(evMu);
        events.push_back({bot, phase.load(), why, (NowUs() - runStartUs) / 1e6});
    }
};

struct ObsSample { uint32_t tick; uint32_t subject; float x, y; };
struct InterpSample { uint32_t subject; uint8_t policy; double renderMs; float x, y; };
struct RenderPoint { int64_t us; double renderMs; };  // observer's render clock (policy-specific)
struct MoverAck { uint32_t tick; int64_t inputUs; };   // SelfAck tick -> write time of the input it acknowledged
struct AckSample { uint32_t tick; float x, y; };

struct ThreadStats
{
    Dist inputAck, actionRtt, timeSyncRtt, snapGap, snapJitter, sendLate;
    uint64_t bytes[kTypeCount] = {}, packets[kTypeCount] = {}, otherBytes = 0, upBytes = 0;
    uint64_t movesSent = 0, ticksSkipped = 0, actionsSent = 0, actionResults = 0, actionsUnanswered = 0;
    uint64_t actionCodes[8] = {};
    uint64_t ackClamped = 0, ackRejected = 0, acks = 0, snapshots = 0, keyframes = 0, keyframePlayers = 0;
    uint64_t setupRetries = 0;
    // Rejected-SelfAck classification (the wire carries no reason; MovementRules::Move rejects only hp <= 0,
    // non-finite input or a backwards clock). Own HP is not on the wire for monster damage (no PlayerUpdate, and a
    // snapshot never carries the observer itself), so death is taken from ActionResult code Dead (5) and from
    // other bots' snapshots (player state 3). Per-bot attribution is done at merge time.
    uint64_t rejOutOfBounds = 0;
    std::unordered_set<uint32_t> seenDeadIds;  // player ids observed with state 3 (by any bot of this thread)
    // WAN / prediction / interpolation (measure window).
    Dist corrMilli, staleUs, extrapDepthMs[kPolicies], adaptiveDelayMs;
    uint64_t corr05 = 0, corr5 = 0, corrSkippedRejected = 0, ackRefused = 0, predRefused = 0;
    uint64_t renders[kPolicies] = {}, extrap[kPolicies] = {}, renderGone = 0, stallsUp = 0, stallsDown = 0;
};

// ------------------------------------------------------------------------------------------------ bot

enum class BotState { Connecting, HelloWait, Registering, LoggingIn, Creating, MotionWait, Active, Dead };

struct Bot
{
    int idx = 0;
    sock_t fd = kBadSock;
    BotState st = BotState::Connecting;
    mmo::client::PacketStream in;
    mmo::client::ReleaseHandshake releaseHello;
    std::string out;
    int64_t connectStartUs = 0, retryAtUs = 0;
    int retries = 0;
    uint32_t myId = 0;
    bool havePos = false;
    float x = 0, y = 0, homeX = 0, homeY = 0, tx = 0, ty = 0;
    uint32_t seq = 0, castSeq = 0;
    uint64_t rejects = 0, rejectsBeforeDeadSignal = 0;  // measure window
    bool deadSignal = false;  // ActionResult Dead or own PlayerUpdate hp <= 0 seen (any phase)
    std::deque<std::pair<uint32_t, int64_t>> pendingMoves;    // seq -> write time (measure window only)
    std::deque<std::pair<uint32_t, int64_t>> pendingActions;  // castSeq -> write time
    std::deque<std::pair<uint32_t, int64_t>> pendingSync;     // clientTimeMs -> write time
    int64_t nextTickUs = 0, nextActionUs = 0, nextSyncUs = 0, nextHbUs = 0, lastSnapUs = 0;
    std::unordered_map<uint32_t, std::pair<float, float>> monsters;
    std::vector<AckSample> acks;
    std::vector<ObsSample> obs;
    std::vector<uint32_t> subjects;  // up to 8 other bots observed for the remote-sync error
    std::mt19937 rng;
    // Impairment queues (only used when the scenario's Impair is on).
    struct OutItem { int64_t at; std::string bytes; };
    struct InItem { int64_t at; mmo::client::ServerFrame f; };
    const Impair* imp = nullptr;
    std::deque<OutItem> upQ;
    std::deque<InItem> downQ;
    ImpairLane upLane, downLane;
    std::mt19937 irng;
    // --bot-delay queues (only used when Config::DelayOn()).
    bool delayOn = false;
    mmo::bench::DelayQueue<std::string> delayUpQ;
    mmo::bench::DelayQueue<mmo::client::ServerFrame> delayDownQ;
    // Client prediction and remote interpolation (ClientCore/Motion.h, as the Qt client).
    mmo::client::SelfPrediction pred;
    struct Track { mmo::client::RemoteTrack tr; int64_t lastMs = 0, lastArrivalUs = 0; float lx = 0, ly = 0; };
    std::unordered_map<uint32_t, Track> tracks;  // subjects only
    mmo::client::SnapshotAssembler snaps;
    std::unordered_map<uint32_t, std::vector<std::pair<uint32_t, int64_t>>> received;  // subject -> (tick, arrival us), measure window
    bool haveSnap = false;
    uint32_t snapTick = 0;
    int64_t snapArrivalUs = 0, nextDelayUpdUs = 0;
    std::deque<int64_t> gapDev;  // |gap - expected| us, last 90 snapshots
    double adaptiveMs = 100.0;
    uint64_t renderTicks = 0;
    std::vector<InterpSample> interp;
    std::vector<RenderPoint> timeline[kPolicies];
    std::vector<MoverAck> moverAcks;
};

static bool Send(Bot& b, PacketType t, const void* p, size_t n)
{
    auto f = mmo::client::EncodeClientFrame(t, (const char*)p, n);
    if (!f) return false;
    if (b.delayOn)
    {
        b.delayUpQ.Push(NowUs(), std::string(f->data(), f->size()), [&](std::string&& s) { b.out += s; });
        return true;
    }
    if (b.imp && b.imp->On())
    {
        const int64_t now = NowUs();
        b.upQ.push_back({b.upLane.Release(now, *b.imp, b.irng), std::string(f->data(), f->size())});
        return true;
    }
    b.out.append(f->data(), f->size());
    return true;
}

template <size_t N> static void CopyStr(char (&dst)[N], const std::string& s)
{
    std::memset(dst, 0, N);
    std::memcpy(dst, s.data(), std::min(N - 1, s.size()));
}

static std::string BotName(int i) { return "bot" + std::to_string(i); }

class BotThread
{
public:
    BotThread(RunShared& rs, int first, int count) : rs_(rs)
    {
        for (int i = 0; i < count; i++)
        {
            bots_.emplace_back(new Bot());
            Bot& b = *bots_.back();
            b.idx = first + i;
            b.rng.seed(0x9e3779b9u * (uint32_t)(first + i + 1));
            b.irng.seed(0x85ebca6bu * (uint32_t)(first + i + 1));
            b.imp = &rs_.sc.imp;
            if (rs_.cfg && rs_.cfg->DelayOn())
            {
                b.delayOn = true;
                const std::uint64_t seed = rs_.cfg->delaySeed ^ (0x9E3779B97F4A7C15ull * (std::uint64_t)(first + i + 1));
                b.delayUpQ.Configure(rs_.cfg->delayUp, seed);
                b.delayDownQ.Configure(rs_.cfg->delayDown, seed ^ 0xD1B54A32D192ED03ull);
            }
        }
    }
    ThreadStats stats;
    std::vector<std::unique_ptr<Bot>> bots_;
    std::atomic<bool> quit{false};

    void Run()
    {
        // Stagger connects: one bot every 5 ms per thread.
        int64_t t0 = NowUs();
        for (size_t i = 0; i < bots_.size(); i++) bots_[i]->connectStartUs = t0 + (int64_t)i * 5000;
        std::vector<pollfd_t> fds;
        std::vector<Bot*> map;
        while (!quit.load())
        {
            int64_t now = NowUs();
            int64_t due = now + 5000;
            for (auto& bp : bots_) { Drive(*bp, now); due = std::min(due, NextDue(*bp)); }
            fds.clear(); map.clear();
            for (auto& bp : bots_)
            {
                Bot& b = *bp;
                if (b.fd == kBadSock || b.st == BotState::Dead) continue;
                pollfd_t p{}; p.fd = b.fd; p.events = POLLIN;
                if (!b.out.empty() || b.st == BotState::Connecting) p.events |= POLLOUT;
                fds.push_back(p); map.push_back(&b);
            }
            now = NowUs();
            int ms = (int)std::max<int64_t>(0, (due - now + 999) / 1000);
            if (fds.empty()) { std::this_thread::sleep_for(std::chrono::milliseconds(std::max(1, ms))); continue; }
            int r = PollFds(fds.data(), fds.size(), ms);
            if (r <= 0) continue;
            for (size_t i = 0; i < fds.size(); i++)
            {
                Bot& b = *map[i];
                if (b.st == BotState::Dead) continue;
                if (b.st == BotState::Connecting && (fds[i].revents & (POLLOUT | POLLERR | POLLHUP)))
                {
                    int err = 0; socklen_t len = sizeof err;
                    getsockopt(b.fd, SOL_SOCKET, SO_ERROR, (char*)&err, &len);
                    if (err || (fds[i].revents & (POLLERR | POLLHUP))) { Kill(b, "connect failed err=" + std::to_string(err)); continue; }
                    StartSetup(b);
                }
                if (fds[i].revents & (POLLIN | POLLERR | POLLHUP)) Read(b);
                if (b.st != BotState::Dead && (fds[i].revents & POLLOUT)) Flush(b);
            }
        }
        for (auto& bp : bots_) if (bp->fd != kBadSock) { CloseSock(bp->fd); bp->fd = kBadSock; }
    }

private:
    RunShared& rs_;

    int64_t NextDue(const Bot& b) const
    {
        if (b.st == BotState::Connecting && b.fd == kBadSock) return b.connectStartUs;
        int64_t q = INT64_MAX;
        if (!b.upQ.empty()) q = std::min(q, b.upQ.front().at);
        if (!b.downQ.empty()) q = std::min(q, b.downQ.front().at);
        if (b.delayOn) q = std::min({q, b.delayUpQ.FrontAt(), b.delayDownQ.FrontAt()});
        if ((b.st == BotState::Registering || b.st == BotState::LoggingIn) && b.retryAtUs) return std::min(q, b.retryAtUs);
        if (b.st != BotState::Active) return q;
        return std::min({q, b.nextTickUs, b.nextActionUs, b.nextSyncUs, b.nextHbUs});
    }

    // Release due impaired frames: outgoing into the socket buffer, incoming into the protocol handler.
    void Pump(Bot& b, int64_t now)
    {
        while (!b.upQ.empty() && b.upQ.front().at <= now) { b.out += b.upQ.front().bytes; b.upQ.pop_front(); }
        if (b.delayOn)
        {
            b.delayUpQ.PopDue(now, [&](std::string&& s) { b.out += s; });
            DrainDelayDown(b, now);
        }
        while (!b.downQ.empty() && b.downQ.front().at <= now && b.st != BotState::Dead)
        {
            Bot::InItem it = std::move(b.downQ.front());
            b.downQ.pop_front();
            OnFrame(b, it.f, NowUs());
        }
    }

    // Delivers due delayed incoming frames (stops if the bot dies while handling one).
    void DrainDelayDown(Bot& b, int64_t now)
    {
        while (b.st != BotState::Dead && b.delayDownQ.FrontAt() <= now)
            b.delayDownQ.PopDue(b.delayDownQ.FrontAt(), [&](mmo::client::ServerFrame&& f) { if (b.st != BotState::Dead) OnFrame(b, f, NowUs()); });
    }

    void Kill(Bot& b, const std::string& why)
    {
        if (b.st == BotState::Dead) return;
        const bool wasActive = b.st == BotState::Active;
        if (!wasActive) rs_.failedSetup++;
        b.st = BotState::Dead;
        if (b.fd != kBadSock) { CloseSock(b.fd); b.fd = kBadSock; }
        rs_.Event(b.idx, (wasActive ? "disconnect: " : "setup failure: ") + why);
    }

    void Connect(Bot& b)
    {
        sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == kBadSock) { Kill(b, "socket() failed"); return; }
        int one = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof one);
#ifdef _WIN32
        u_long nb = 1; ioctlsocket(s, FIONBIO, &nb);
#else
        fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(rs_.port);
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        b.fd = s;
        if (connect(s, (sockaddr*)&a, sizeof a) != 0 && !WouldBlock(SockErr())) { Kill(b, "connect() err=" + std::to_string(SockErr())); return; }
    }

    void SendRegister(Bot& b)
    {
        if (!b.releaseHello.CanAuthenticate()) { Kill(b, "Register before release Hello"); return; }
        C2S_Register r{}; CopyStr(r.username, BotName(b.idx)); CopyStr(r.password, rs_.password); CopyStr(r.email, "bot@load.invalid");
        Send(b, PacketType::C2S_Register, &r, sizeof r);
        b.st = BotState::Registering; b.retryAtUs = 0;
    }
    void SendLogin(Bot& b)
    {
        if (!b.releaseHello.CanAuthenticate()) { Kill(b, "Login before release Hello"); return; }
        C2S_Login l{}; CopyStr(l.username, BotName(b.idx)); CopyStr(l.password, rs_.password);
        Send(b, PacketType::C2S_Login, &l, sizeof l);
        b.st = BotState::LoggingIn; b.retryAtUs = 0;
    }
    void StartSetup(Bot& b)
    {
        b.releaseHello.Reset();
        ClientReleaseRules::HelloBytes bytes{};
        if (!b.releaseHello.Begin(uint64_t(NowUs()/1000),bytes)) { Kill(b, "cannot start release Hello"); return; }
        b.st = BotState::HelloWait;
        Send(b,PacketType::C2S_ClientHello,bytes.data(),bytes.size());
    }

    void Retry(Bot& b, int64_t now, const char* what)
    {
        stats.setupRetries++;
        if (++b.retries > 40) { Kill(b, std::string(what) + " refused 40 times"); return; }
        b.retryAtUs = now + 250000;
    }

    void PickTarget(Bot& b)
    {
        const float r = rs_.sc.mode == "crowd" ? rs_.cfg->crowdRadius : rs_.cfg->spreadRadius;
        std::uniform_real_distribution<float> d(-r, r);
        const float hi = (float)rs_.cfg->mapSize - 1.0f;
        b.tx = std::min(hi, std::max(1.0f, b.homeX + d(b.rng)));
        b.ty = std::min(hi, std::max(1.0f, b.homeY + d(b.rng)));
    }

    void Drive(Bot& b, int64_t now)
    {
        if (b.st != BotState::Connecting && b.st != BotState::Dead) Pump(b, now);
        switch (b.st)
        {
        case BotState::Connecting: if (b.fd == kBadSock && now >= b.connectStartUs) Connect(b); return;
        case BotState::HelloWait:
            if (b.releaseHello.Expire(uint64_t(now/1000))) Kill(b, "release Hello timed out");
            break;
        case BotState::Registering: if (b.retryAtUs && now >= b.retryAtUs) SendRegister(b); break;
        case BotState::LoggingIn: if (b.retryAtUs && now >= b.retryAtUs) SendLogin(b); break;
        case BotState::Active: Tick(b, now); break;
        default: break;
        }
        if (!b.out.empty()) Flush(b);
    }

    void Tick(Bot& b, int64_t now)
    {
        const bool measuring = rs_.phase.load() == PhMeasure;
        if (now >= b.nextTickUs)
        {
            int64_t late = now - b.nextTickUs;
            if (measuring) stats.sendLate.Add(late);
            if (late > kTickUs) { int64_t skip = late / kTickUs; if (measuring) stats.ticksSkipped += skip; b.nextTickUs += skip * kTickUs; }
            b.nextTickUs += kTickUs;
            if (b.havePos)
            {
                // b.x/b.y is the locally predicted position (SelfPrediction::Predicted).
                float dx = b.tx - b.x, dy = b.ty - b.y, len = std::hypot(dx, dy);
                if (len < 0.2f) { PickTarget(b); dx = b.tx - b.x; dy = b.ty - b.y; len = std::hypot(dx, dy); }
                const float step = std::min(len, 0.095f);  // < 3 tiles/s * 33.3 ms of server movement credit
                mmo::client::Point target{b.x, b.y};
                if (len > 0) { target.x += dx / len * step; target.y += dy / len * step; }
                const uint8_t dir = std::fabs(dx) > std::fabs(dy) ? (dx > 0 ? 3 : 2) : (dy > 0 ? 0 : 1);
                // Applied locally at send time (felt own-motion latency ~0), exactly as ClientQt GameSession::move.
                auto m = b.pred.Move(target, dir, (uint64_t)(now / 1000), 1);
                if (m)
                {
                    Send(b, PacketType::C2S_MoveInput, &*m, sizeof *m);
                    Flush(b);  // write now (or enqueue in the impaired uplink): the latency clock starts here
                    if (measuring) { b.pendingMoves.emplace_back(m->seq, NowUs()); stats.movesSent++; }
                }
                else if (measuring) stats.predRefused++;
                const auto p = b.pred.Predicted();
                b.x = p.x; b.y = p.y;
            }
            Render(b, now, measuring);
        }
        if (rs_.cfg->attack && now >= b.nextActionUs)
        {
            b.nextActionUs += 500000;
            if (b.havePos && !b.monsters.empty())
            {
                uint32_t best = 0; float bd = 1e30f;
                for (auto& kv : b.monsters) { float d = std::hypot(kv.second.first - b.x, kv.second.second - b.y); if (d < bd) { bd = d; best = kv.first; } }
                C2S_ActionV1 a{}; a.castSeq = ++b.castSeq; a.kind = 1; a.targetId = best; a.tx = b.monsters[best].first; a.ty = b.monsters[best].second;
                Send(b, PacketType::C2S_ActionV1, &a, sizeof a);
                Flush(b);
                if (measuring) { b.pendingActions.emplace_back(a.castSeq, NowUs()); stats.actionsSent++; }
            }
        }
        if (now >= b.nextSyncUs)
        {
            b.nextSyncUs += 1000000;
            C2S_TimeSync t{}; t.clientTimeMs = (uint32_t)(now / 1000);
            Send(b, PacketType::C2S_TimeSync, &t, sizeof t);
            Flush(b);
            if (measuring) b.pendingSync.emplace_back(t.clientTimeMs, NowUs());
        }
        if (now >= b.nextHbUs)
        {
            b.nextHbUs += 4000000;
            uint8_t hb = 1;
            Send(b, PacketType::C2S_Heartbeat, &hb, 1);
        }
    }

    // Remote interpolation sample (once per bot tick): the Qt client's estimated server time minus interpDelay.
    void Render(Bot& b, int64_t now, bool measuring)
    {
        if (!b.haveSnap) return;
        if (now >= b.nextDelayUpdUs && !b.gapDev.empty())
        {
            b.nextDelayUpdUs = now + 1000000;
            std::vector<int64_t> g(b.gapDev.begin(), b.gapDev.end());
            const size_t k = std::min(g.size() - 1, (size_t)std::ceil(0.95 * (double)g.size()) - 1);
            std::nth_element(g.begin(), g.begin() + k, g.end());
            b.adaptiveMs = 2.0 * rs_.sc.interval * kTickUs / 1000.0 + g[k] / 1000.0;
            if (measuring) stats.adaptiveDelayMs.Add((int64_t)std::llround(b.adaptiveMs));
        }
        if (!measuring) return;
        const int64_t since = now >= b.snapArrivalUs ? (now - b.snapArrivalUs) / 1000 : 0;
        const double est = (double)((uint64_t)b.snapTick * 1000 / kTickHz) + (double)std::min<int64_t>(200, since);
        const double delay[kPolicies] = {100.0, b.adaptiveMs};
        const bool sample = (b.renderTicks++ % 3) == 0;  // error/extrapolation samples at 10 Hz, render clock at 30 Hz
        for (int p = 0; p < kPolicies; p++)
        {
            const double r = std::max(0.0, est - delay[p]);
            b.timeline[p].push_back({now, r});
            if (!sample) continue;
            for (auto& kv : b.tracks)
            {
                Bot::Track& t = kv.second;
                if ((double)t.lastMs < est - 1500.0) { if (p == 0) stats.renderGone++; continue; }  // left AOI / not refreshed
                const auto pos = t.tr.At((uint64_t)r, {t.lx, t.ly});
                stats.renders[p]++;
                if (r > (double)t.lastMs) { stats.extrap[p]++; stats.extrapDepthMs[p].Add((int64_t)std::llround(r - (double)t.lastMs)); }
                if (p == 0) stats.staleUs.Add(now - t.lastArrivalUs);
                b.interp.push_back({kv.first, (uint8_t)p, r, pos.x, pos.y});
            }
        }
    }

    void Flush(Bot& b)
    {
        if (b.fd == kBadSock || b.st == BotState::Connecting) return;
        while (!b.out.empty())
        {
#ifdef _WIN32
            int n = send(b.fd, b.out.data(), (int)std::min<size_t>(b.out.size(), 1 << 20), 0);
#else
            ssize_t n = send(b.fd, b.out.data(), b.out.size(), MSG_NOSIGNAL);
#endif
            if (n > 0)
            {
                if (rs_.phase.load() == PhMeasure) stats.upBytes += (uint64_t)n;
                b.out.erase(0, (size_t)n);
                continue;
            }
            if (n < 0 && WouldBlock(SockErr())) return;
            Kill(b, "send err=" + std::to_string(SockErr()));
            return;
        }
    }

    void Read(Bot& b)
    {
        char buf[65536];
        for (;;)
        {
            if (b.fd == kBadSock) return;
#ifdef _WIN32
            int n = recv(b.fd, buf, sizeof buf, 0);
#else
            ssize_t n = recv(b.fd, buf, sizeof buf, 0);
#endif
            if (n == 0) { Kill(b, "peer closed (EOF)"); return; }
            if (n < 0) { if (WouldBlock(SockErr())) return; Kill(b, "recv err=" + std::to_string(SockErr())); return; }
            const int64_t now = NowUs();
            if (!b.in.Append(buf, (size_t)n)) { Kill(b, "invalid frame header from server"); return; }
            mmo::client::ServerFrame f;
            for (;;)
            {
                auto r = b.in.Next(f);
                if (r == mmo::client::PacketStream::Result::Pending) break;
                if (r == mmo::client::PacketStream::Result::Invalid) { Kill(b, "invalid frame from server"); return; }
                if (b.delayOn)
                {
                    b.delayDownQ.Push(now, std::move(f), [&](mmo::client::ServerFrame&& ff) { if (b.st != BotState::Dead) OnFrame(b, ff, NowUs()); });
                    f = {};
                    if (b.st == BotState::Dead) return;
                    continue;
                }
                if (b.imp && b.imp->On()) { b.downQ.push_back({b.downLane.Release(now, *b.imp, b.irng), std::move(f)}); f = {}; continue; }
                OnFrame(b, f, now);
                if (b.st == BotState::Dead) return;
            }
            if ((b.imp && b.imp->On()) || b.delayOn) { Pump(b, NowUs()); if (b.st == BotState::Dead) return; }
        }
    }

    template <class T> static bool As(const mmo::client::ServerFrame& f, T& out)
    {
        if (f.payload.size() != sizeof(T)) return false;
        std::memcpy(&out, f.payload.data(), sizeof(T));
        return true;
    }

    void OnFrame(Bot& b, const mmo::client::ServerFrame& f, int64_t now)
    {
        if (f.type==PacketType::S2C_HelloResult) {
            const auto result=b.releaseHello.Receive(f.payload.data(),f.payload.size(),uint64_t(now/1000));
            if (b.st!=BotState::HelloWait || result!=mmo::client::ReleaseHandshake::Reply::Accepted) {
                Kill(b, "release Hello refused or invalid"); return;
            }
            SendRegister(b); return;
        }
        if (!b.releaseHello.CanAuthenticate()) { Kill(b, "game packet before release Hello acceptance"); return; }
        const bool measuring = rs_.phase.load() == PhMeasure;
        const int t = (int)f.type;
        if (measuring)
        {
            const uint64_t sz = sizeof(PacketHeader) + f.payload.size();
            if (t >= kTypeBase && t < kTypeBase + kTypeCount) { stats.bytes[t - kTypeBase] += sz; stats.packets[t - kTypeBase]++; }
            else stats.otherBytes += sz;
        }
        switch (f.type)
        {
        case PacketType::S2C_RegisterResult:
        {
            S2C_LoginResult r{};
            if (!As(f, r)) { Kill(b, "bad RegisterResult"); return; }
            if (r.success) SendLogin(b); else Retry(b, now, "register");
            return;
        }
        case PacketType::S2C_LoginResult:
        {
            S2C_LoginResult r{};
            if (!As(f, r)) { Kill(b, "bad LoginResult"); return; }
            if (!r.success) { Retry(b, now, "login"); return; }
            C2S_CreateCharacter c{}; CopyStr(c.name, BotName(b.idx)); c.characterClass = (uint8_t)(b.idx % 3);
            Send(b, PacketType::C2S_CreateCharacter, &c, sizeof c);
            b.st = BotState::Creating;
            return;
        }
        case PacketType::S2C_CharacterCreated:
        {
            S2C_CharacterCreated c{};
            if (!As(f, c)) { Kill(b, "bad CharacterCreated"); return; }
            b.myId = c.playerId;
            rs_.ids[b.idx] = c.playerId;
            C2S_MotionCapabilities m{}; m.version = 1;
            Send(b, PacketType::C2S_MotionCapabilities, &m, sizeof m);
            b.st = BotState::MotionWait;
            return;
        }
        case PacketType::S2C_MotionReady:
        {
            S2C_MotionReady r{};
            if (!As(f, r) || r.version != 1) { Kill(b, "Motion v1 refused by server"); return; }
            b.st = BotState::Active;
            const int64_t phaseOff = (int64_t)((uint64_t)b.idx * 7919u % (uint64_t)kTickUs);
            b.nextTickUs = now + phaseOff;
            b.nextActionUs = now + (int64_t)(b.idx % 50) * 10000;
            b.nextSyncUs = now + (int64_t)(b.idx % 100) * 10000;
            b.nextHbUs = now + 4000000;
            rs_.ready++;
            return;
        }
        case PacketType::S2C_PlayerMove:
        {
            S2C_PlayerMove m{};
            if (As(f, m) && m.playerId == b.myId && b.myId && !b.havePos)
            {
                b.x = m.x; b.y = m.y; b.homeX = m.x; b.homeY = m.y; b.havePos = true;
                b.pred.Reset({m.x, m.y}, (uint64_t)(now / 1000), (float)rs_.cfg->mapSize, (float)rs_.cfg->mapSize);
                PickTarget(b);
            }
            return;
        }
        case PacketType::S2C_MonsterSpawn:
        {
            S2C_MonsterSpawn m{};
            if (As(f, m)) b.monsters[m.monsterId] = {m.x, m.y};
            return;
        }
        case PacketType::S2C_MonsterDie:
        {
            S2C_MonsterDie m{};
            if (As(f, m)) b.monsters.erase(m.monsterId);
            return;
        }
        case PacketType::S2C_PlayerUpdate:
        {
            S2C_PlayerUpdate u{};
            if (As(f, u) && b.myId && u.playerId == b.myId && u.hp <= 0) b.deadSignal = true;
            return;
        }
        case PacketType::S2C_PlayerRespawn:
        {
            S2C_PlayerRespawn r{};
            if (As(f, r) && b.myId && r.playerId == b.myId)
            {
                b.x = r.x; b.y = r.y; b.homeX = r.x; b.homeY = r.y;  // alive at the respawn point (deadSignal stays: per-bot reject attribution)
                b.pred.Reposition({r.x, r.y}, (uint64_t)(now / 1000), (float)rs_.cfg->mapSize, (float)rs_.cfg->mapSize);
                PickTarget(b);
            }
            return;
        }
        case PacketType::S2C_SelfAck:
        {
            S2C_SelfAck a{};
            if (!As(f, a)) { Kill(b, "bad SelfAck"); return; }
            if (a.flags & 2)
            {
                if (measuring)
                {
                    stats.ackRejected++;
                    b.rejects++;
                    if (!b.deadSignal) b.rejectsBeforeDeadSignal++;
                    const float hi = (float)rs_.cfg->mapSize - 0.5f;
                    if (a.x < 0.5f || a.y < 0.5f || a.x > hi || a.y > hi) stats.rejOutOfBounds++;
                }
            }
            else if (a.flags & 1) { if (measuring) stats.ackClamped++; }
            // Reconcile (ClientCore SelfPrediction): rebase on the acked authoritative position, replay unacked inputs.
            // Correction = predicted position just before the ack vs the reconciled position just after it.
            {
                const auto before = b.pred.Predicted();
                if (!b.pred.Acknowledge(a, (uint64_t)(now / 1000), 1) && measuring) stats.ackRefused++;
                const auto after = b.pred.Predicted();
                if (measuring)
                {
                    if (a.flags & 2) stats.corrSkippedRejected++;  // dead bot: server refuses moves, not a prediction error
                    else
                    {
                        const double c = std::hypot((double)before.x - after.x, (double)before.y - after.y);
                        stats.corrMilli.Add((int64_t)std::llround(c * 1000.0));
                        if (c > 0.05) stats.corr05++;
                        if (c > 0.5) stats.corr5++;
                    }
                }
                if (b.havePos) { b.x = after.x; b.y = after.y; }
            }
            if (measuring)
            {
                stats.acks++;
                b.acks.push_back({a.serverTick, a.x, a.y});
            }
            while (!b.pendingMoves.empty() && b.pendingMoves.front().first <= a.ackSeq)
            {
                stats.inputAck.Add(now - b.pendingMoves.front().second);
                if (b.pendingMoves.front().first == a.ackSeq) b.moverAcks.push_back({a.serverTick, b.pendingMoves.front().second});
                b.pendingMoves.pop_front();
            }
            return;
        }
        case PacketType::S2C_WorldSnapshot:
        {
            // As ClientQt GameSession: parts go through ClientCore SnapshotAssembler; nothing (tracks, render clock,
            // snapshot timing) is published until every part of a tick has arrived.
            const auto ar = b.snaps.Push(f.payload.data(), f.payload.size());
            if (ar == mmo::client::SnapshotAssembler::Result::Invalid) { Kill(b, "invalid WorldSnapshot"); return; }
            if (ar != mmo::client::SnapshotAssembler::Result::Complete) return;
            const uint32_t tick = b.snaps.Tick();
            const bool keyframe = b.snaps.Keyframe();
            if (measuring)
            {
                stats.snapshots++;
                if (b.lastSnapUs)
                {
                    const int64_t gap = now - b.lastSnapUs;
                    stats.snapGap.Add(gap);
                    stats.snapJitter.Add(std::llabs(gap - (int64_t)rs_.sc.interval * kTickUs));
                }
            }
            if (b.lastSnapUs)
            {
                b.gapDev.push_back(std::llabs(now - b.lastSnapUs - (int64_t)rs_.sc.interval * kTickUs));
                while (b.gapDev.size() > 90) b.gapDev.pop_front();
            }
            b.lastSnapUs = now;
            if (!b.haveSnap || mmo::client::Newer(tick, b.snapTick)) { b.snapTick = tick; b.snapArrivalUs = now; }
            b.haveSnap = true;
            if (keyframe && measuring) stats.keyframes++;
            const bool sample = measuring && tick % 3 == 0;
            for (const MotionEntity& e : b.snaps.Batch())
            {
                const float ex = (float)e.qx / 64.0f, ey = (float)e.qy / 64.0f;
                if (e.kind == 2)
                {
                    if (e.state == 3) b.monsters.erase(e.id); else b.monsters[e.id] = {ex, ey};
                    continue;
                }
                if (e.state == 3 && e.id != b.myId) stats.seenDeadIds.insert(e.id);
                if (measuring && keyframe && e.id != b.myId) stats.keyframePlayers++;
                if (e.id == b.myId) continue;
                auto s = std::find(b.subjects.begin(), b.subjects.end(), e.id);
                if (s == b.subjects.end())
                {
                    if (b.subjects.size() >= 8) continue;
                    b.subjects.push_back(e.id);
                }
                Bot::Track& tk = b.tracks[e.id];
                const int64_t ms = (int64_t)((uint64_t)tick * 1000 / kTickHz);  // as ClientQt
                tk.tr.Push({ex, ey}, (uint64_t)ms);
                tk.lastMs = std::max(tk.lastMs, ms); tk.lastArrivalUs = now; tk.lx = ex; tk.ly = ey;
                if (measuring) b.received[e.id].push_back({tick, now});  // observer really holds subject @ tick
                if (!sample) continue;
                b.obs.push_back({tick, e.id, ex, ey});
            }
            return;
        }
        case PacketType::S2C_PlayerLeave:
        {
            // As ClientQt GameSession: the entity leaves AOI, its track is dropped and the subject slot is freed.
            S2C_PlayerLeave l{};
            if (!As(f, l)) return;
            b.tracks.erase(l.playerId);
            b.subjects.erase(std::remove(b.subjects.begin(), b.subjects.end(), l.playerId), b.subjects.end());
            return;
        }
        case PacketType::S2C_ActionResult:
        {
            S2C_ActionResult r{};
            if (!As(f, r)) { Kill(b, "bad ActionResult"); return; }
            while (!b.pendingActions.empty() && b.pendingActions.front().first < r.castSeq) { stats.actionsUnanswered++; b.pendingActions.pop_front(); }
            if (!b.pendingActions.empty() && b.pendingActions.front().first == r.castSeq)
            {
                stats.actionRtt.Add(now - b.pendingActions.front().second);
                stats.actionResults++;
                stats.actionCodes[std::min<int>(r.result, 7)]++;
                if (r.result == 5) b.deadSignal = true;  // ActionResultCode::Dead: server says hp <= 0
                b.pendingActions.pop_front();
            }
            return;
        }
        case PacketType::S2C_TimeSync:
        {
            S2C_TimeSync r{};
            if (!As(f, r)) return;
            while (!b.pendingSync.empty() && b.pendingSync.front().first != r.clientTimeMs) b.pendingSync.pop_front();
            if (!b.pendingSync.empty()) { stats.timeSyncRtt.Add(now - b.pendingSync.front().second); b.pendingSync.pop_front(); }
            return;
        }
        case PacketType::S2C_Error:
        {
            S2C_Error e{};
            if (As(f, e) && b.st != BotState::Active) { e.message[sizeof e.message - 1] = 0; Kill(b, "S2C_Error " + std::to_string(e.errorCode) + " " + e.message); }
            return;
        }
        default: return;
        }
    }
};

// ------------------------------------------------------------------------------------------------ process control

struct ServerProc
{
#ifdef _WIN32
    PROCESS_INFORMATION pi{};
#else
    pid_t pid = -1;
#endif
    bool running = false;
};

static bool SpawnServer(ServerProc& sp, const std::string& exe, const std::vector<std::string>& args, const fs::path& log)
{
#ifdef _WIN32
    std::string cmd = "\"" + exe + "\"";
    for (auto& a : args) cmd += " \"" + a + "\"";
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE h = CreateFileW(log.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    STARTUPINFOA si{}; si.cb = sizeof si; si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = h; si.hStdError = h; si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    std::vector<char> buf(cmd.begin(), cmd.end()); buf.push_back(0);
    BOOL ok = CreateProcessA(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &sp.pi);
    CloseHandle(h);
    sp.running = ok != 0;
    return sp.running;
#else
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0)
    {
        FILE* f = fopen(log.string().c_str(), "w");
        if (f) { dup2(fileno(f), 1); dup2(fileno(f), 2); }
        std::vector<char*> av; av.push_back((char*)exe.c_str());
        for (auto& a : args) av.push_back((char*)a.c_str());
        av.push_back(nullptr);
        execv(exe.c_str(), av.data());
        _exit(127);
    }
    sp.pid = pid; sp.running = true;
    return true;
#endif
}

static bool ServerAlive(ServerProc& sp, int* exitCode)
{
    if (!sp.running) return false;
#ifdef _WIN32
    DWORD c = 0;
    if (GetExitCodeProcess(sp.pi.hProcess, &c) && c == STILL_ACTIVE) return true;
    if (exitCode) *exitCode = (int)c;
#else
    int st = 0;
    if (waitpid(sp.pid, &st, WNOHANG) == 0) return true;
    if (exitCode) *exitCode = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
#endif
    sp.running = false;
    return false;
}

static void StopServer(ServerProc& sp)
{
    if (!sp.running) return;
#ifdef _WIN32
    TerminateProcess(sp.pi.hProcess, 0);
    WaitForSingleObject(sp.pi.hProcess, 10000);
    CloseHandle(sp.pi.hProcess); CloseHandle(sp.pi.hThread);
#else
    kill(sp.pid, SIGTERM);
    for (int i = 0; i < 100; i++) { int st; if (waitpid(sp.pid, &st, WNOHANG) == sp.pid) { sp.running = false; return; } std::this_thread::sleep_for(std::chrono::milliseconds(100)); }
    kill(sp.pid, SIGKILL); waitpid(sp.pid, nullptr, 0);
#endif
    sp.running = false;
}

// CPU time (µs) and RSS (bytes) of the server process.
static bool ServerUsage(ServerProc& sp, int64_t& cpuUs, int64_t& rss)
{
#ifdef _WIN32
    FILETIME c, e, k, u;
    if (!GetProcessTimes(sp.pi.hProcess, &c, &e, &k, &u)) return false;
    auto ft = [](FILETIME f) { return ((int64_t)f.dwHighDateTime << 32 | f.dwLowDateTime) / 10; };
    cpuUs = ft(k) + ft(u);
    PROCESS_MEMORY_COUNTERS pmc{};
    if (!GetProcessMemoryInfo(sp.pi.hProcess, &pmc, sizeof pmc)) return false;
    rss = (int64_t)pmc.WorkingSetSize;
    return true;
#else
    std::ifstream st("/proc/" + std::to_string(sp.pid) + "/stat");
    std::string line; if (!std::getline(st, line)) return false;
    auto p = line.rfind(')'); if (p == std::string::npos) return false;
    std::istringstream is(line.substr(p + 2));
    std::string tok; long long ut = 0, stt = 0;
    for (int i = 3; i <= 15; i++) { is >> tok; if (i == 14) ut = atoll(tok.c_str()); if (i == 15) stt = atoll(tok.c_str()); }
    cpuUs = (ut + stt) * 1000000LL / sysconf(_SC_CLK_TCK);
    std::ifstream sm("/proc/" + std::to_string(sp.pid) + "/status");
    rss = 0;
    while (std::getline(sm, line)) if (line.rfind("VmRSS:", 0) == 0) { rss = atoll(line.c_str() + 6) * 1024; break; }
    return true;
#endif
}

static int64_t SelfCpuUs()
{
#ifdef _WIN32
    FILETIME c, e, k, u;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    auto ft = [](FILETIME f) { return ((int64_t)f.dwHighDateTime << 32 | f.dwLowDateTime) / 10; };
    return ft(k) + ft(u);
#else
    rusage r{}; getrusage(RUSAGE_SELF, &r);
    return (int64_t)r.ru_utime.tv_sec * 1000000 + r.ru_utime.tv_usec + (int64_t)r.ru_stime.tv_sec * 1000000 + r.ru_stime.tv_usec;
#endif
}

static uint16_t FreePort()
{
    for (int attempt = 0; attempt < 20; attempt++)
    {
        sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = 0; inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (bind(s, (sockaddr*)&a, sizeof a) != 0) { CloseSock(s); continue; }
        socklen_t len = sizeof a; getsockname(s, (sockaddr*)&a, &len);
        CloseSock(s);
        uint16_t p = ntohs(a.sin_port);
        if (p != 19001 && p > 1024) return p;
    }
    return 0;
}

static bool PortOpen(uint16_t port)
{
    sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(port); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    bool ok = connect(s, (sockaddr*)&a, sizeof a) == 0;
    CloseSock(s);
    return ok;
}

static std::string GenPassword()
{
    std::random_device rd;
    static const char al[] = "abcdefghijkmnopqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    std::string s;
    for (int i = 0; i < 20; i++) s += al[rd() % (sizeof al - 1)];
    return s;
}

// ------------------------------------------------------------------------------------------------ one scenario

struct Result
{
    Scenario sc; bool ok = false; std::string error;
    int ready = 0, setupFailures = 0, disconnects = 0; std::vector<DisconnectEvent> events;
    Dist inputAck, actionRtt, timeSyncRtt, snapGap, snapJitter, sendLate, syncErrMilli;
    std::vector<double> srvCpu, botCpu; std::vector<int64_t> srvRss;
    double measuredS = 0; uint64_t bytes[kTypeCount] = {}, packets[kTypeCount] = {}, otherBytes = 0, upBytes = 0;
    uint64_t movesSent = 0, ticksSkipped = 0, actionsSent = 0, actionResults = 0, actionsUnanswered = 0, actionCodes[8] = {};
    uint64_t acks = 0, ackClamped = 0, ackRejected = 0, snapshots = 0, keyframes = 0, keyframePlayers = 0, setupRetries = 0;
    uint64_t rejDead = 0, rejObservedDead = 0, rejNoDeathSignal = 0, rejBeforeDeadSignal = 0, rejOutOfBounds = 0;
    uint64_t botsRejected = 0, botsDead = 0;
    uint64_t syncPairs = 0, syncUnmatched = 0; int serverExit = -1; bool serverDied = false; double setupS = 0;
    // WAN / prediction / interpolation
    Dist corrMilli, staleUs, extrapDepthMs[kPolicies], adaptiveDelayMs, remoteErrMilli[kPolicies], observerDelayUs[kPolicies];
    uint64_t corr05 = 0, corr5 = 0, corrSkippedRejected = 0, ackRefused = 0, predRefused = 0, renderGone = 0;
    uint64_t renders[kPolicies] = {}, extrap[kPolicies] = {}, errUnmatched[kPolicies] = {}, observerUnmatched[kPolicies] = {}, stallsUp = 0, stallsDown = 0;
};

static Result RunScenario(const Config& cfg, const Scenario& sc, const std::string& password)
{
    Result res; res.sc = sc;
    RunShared rs(sc.n);
    rs.cfg = &cfg; rs.sc = sc; rs.password = password; rs.runStartUs = NowUs();
    char tag[96]; snprintf(tag, sizeof tag, "%s_n%d_iv%d_rtt%d_j%d_l%d", sc.mode.c_str(), sc.n, sc.interval, sc.imp.rttMs, sc.imp.jitterMs, (int)std::lround(sc.imp.lossPct * 10));
    fs::path dir = fs::path(cfg.scratch) / tag;
    std::error_code ec; fs::remove_all(dir, ec); fs::create_directories(dir, ec);
    rs.port = FreePort();
    if (!rs.port) { res.error = "no free port"; return res; }
    std::vector<std::string> args = {"--db", (dir / "load.db").string(), "--port", std::to_string(rs.port),
        "--kdf-iterations", "1000", "--map-size", std::to_string(cfg.mapSize), "--monsters", std::to_string(cfg.monsters),
        "--seed", "12345", "--motion-snapshot-interval", std::to_string(sc.interval)};
    if (sc.mode == "spread") args.push_back("--spawn-random");
    for (const auto& a : cfg.serverExtraArgs) args.push_back(a);
    ServerProc sp;
    if (!SpawnServer(sp, cfg.server, args, dir / "server.log")) { res.error = "spawn failed"; return res; }
    int64_t t0 = NowUs();
    while (!PortOpen(rs.port))
    {
        if (!ServerAlive(sp, &res.serverExit)) { res.error = "server exited at startup (see " + (dir / "server.log").string() + ")"; return res; }
        if (NowUs() - t0 > 60000000) { StopServer(sp); res.error = "server did not listen in 60 s"; return res; }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::vector<std::unique_ptr<BotThread>> bt;
    std::vector<std::thread> th;
    for (int first = 0; first < sc.n; first += kBotsPerThread)
        bt.emplace_back(new BotThread(rs, first, std::min(kBotsPerThread, sc.n - first)));
    for (auto& b : bt) { BotThread* p = b.get(); th.emplace_back([p] { p->Run(); }); }
    const int64_t setupStart = NowUs();
    while (rs.ready.load() + rs.failedSetup.load() < sc.n && NowUs() - setupStart < 180000000)
    {
        if (!ServerAlive(sp, &res.serverExit)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    res.setupS = (NowUs() - setupStart) / 1e6;
    rs.phase = PhWarmup;
    std::this_thread::sleep_for(std::chrono::seconds(cfg.warmupS));
    int64_t sCpu0 = 0, rss = 0; ServerUsage(sp, sCpu0, rss);
    int64_t bCpu0 = SelfCpuUs();
    const int64_t m0 = NowUs();
    rs.phase = PhMeasure;
    int64_t prevS = sCpu0, prevB = bCpu0, prevT = m0;
    for (int s = 0; s < cfg.measureS; s++)
    {
        const int64_t next = m0 + (int64_t)(s + 1) * 1000000;
        std::this_thread::sleep_until(Clock::time_point(std::chrono::microseconds(next)));
        int64_t sc1 = 0, r1 = 0, now = NowUs(), b1 = SelfCpuUs();
        if (ServerUsage(sp, sc1, r1))
        {
            res.srvCpu.push_back(100.0 * (double)(sc1 - prevS) / (double)(now - prevT));
            res.srvRss.push_back(r1);
            prevS = sc1;
        }
        res.botCpu.push_back(100.0 * (double)(b1 - prevB) / (double)(now - prevT));
        prevB = b1; prevT = now;
    }
    rs.phase = PhStop;
    res.measuredS = (NowUs() - m0) / 1e6;
    res.serverDied = !ServerAlive(sp, &res.serverExit);
    for (auto& b : bt) b->quit = true;
    for (auto& t : th) t.join();
    StopServer(sp);

    // Merge.
    std::unordered_map<uint32_t, int> idToBot;
    for (int i = 0; i < sc.n; i++) if (rs.ids[i]) idToBot[rs.ids[i]] = i;
    std::vector<std::unordered_map<uint32_t, std::pair<float, float>>> ackByTick(sc.n);
    for (auto& b : bt) for (auto& bp : b->bots_) for (auto& a : bp->acks) ackByTick[bp->idx][a.tick] = {a.x, a.y};
    {
        std::unordered_set<uint32_t> seenDead;
        for (auto& b : bt) seenDead.insert(b->stats.seenDeadIds.begin(), b->stats.seenDeadIds.end());
        for (auto& b : bt) for (auto& bp : b->bots_)
        {
            const bool observedDead = bp->myId && seenDead.count(bp->myId);
            if (bp->deadSignal || observedDead) res.botsDead++;
            if (!bp->rejects) continue;
            res.botsRejected++;
            if (bp->deadSignal) { res.rejDead += bp->rejects; res.rejBeforeDeadSignal += bp->rejectsBeforeDeadSignal; }
            else if (observedDead) res.rejObservedDead += bp->rejects;
            else res.rejNoDeathSignal += bp->rejects;
            fprintf(stderr, "  [reject] bot %d id %u: rejects %llu (before dead signal %llu) deadSignal %d observedDead %d\n",
                bp->idx, bp->myId, (unsigned long long)bp->rejects, (unsigned long long)bp->rejectsBeforeDeadSignal,
                (int)bp->deadSignal, (int)observedDead);
        }
    }
    for (auto& b : bt)
    {
        ThreadStats& s = b->stats;
        res.inputAck.Merge(s.inputAck); res.actionRtt.Merge(s.actionRtt); res.timeSyncRtt.Merge(s.timeSyncRtt);
        res.snapGap.Merge(s.snapGap); res.snapJitter.Merge(s.snapJitter); res.sendLate.Merge(s.sendLate);
        for (int i = 0; i < kTypeCount; i++) { res.bytes[i] += s.bytes[i]; res.packets[i] += s.packets[i]; }
        res.otherBytes += s.otherBytes; res.upBytes += s.upBytes;
        res.movesSent += s.movesSent; res.ticksSkipped += s.ticksSkipped; res.actionsSent += s.actionsSent;
        res.actionResults += s.actionResults; res.actionsUnanswered += s.actionsUnanswered;
        for (int i = 0; i < 8; i++) res.actionCodes[i] += s.actionCodes[i];
        res.acks += s.acks; res.ackClamped += s.ackClamped; res.ackRejected += s.ackRejected;
        res.rejOutOfBounds += s.rejOutOfBounds;
        res.snapshots += s.snapshots; res.keyframes += s.keyframes; res.keyframePlayers += s.keyframePlayers;
        res.setupRetries += s.setupRetries;
        for (auto& bp : b->bots_)
            for (auto& o : bp->obs)
            {
                auto bi = idToBot.find(o.subject);
                if (bi == idToBot.end()) continue;
                auto a = ackByTick[bi->second].find(o.tick);
                if (a == ackByTick[bi->second].end()) { res.syncUnmatched++; continue; }
                res.syncPairs++;
                res.syncErrMilli.Add((int64_t)std::llround(1000.0 * std::hypot(o.x - a->second.first, o.y - a->second.second)));
            }
    }
    // WAN merge. Truth for a subject at render time R (ms of server time): its own SelfAck positions; between acks the
    // server position does not change (an ack is sent for every applied input), so pos(tick) = last ack at <= tick,
    // linearly interpolated between tick floor(R) and floor(R)+1 (the same tick->ms mapping the client uses).
    {
        std::vector<std::map<uint32_t, std::pair<float, float>>> truth(sc.n);
        std::vector<uint32_t> firstTick(sc.n, 0), lastTick(sc.n, 0);
        for (auto& b : bt) for (auto& bp : b->bots_)
        {
            for (auto& a : bp->acks) truth[bp->idx][a.tick] = {a.x, a.y};
            if (!truth[bp->idx].empty()) { firstTick[bp->idx] = truth[bp->idx].begin()->first; lastTick[bp->idx] = truth[bp->idx].rbegin()->first; }
        }
        auto at = [&](int i, uint32_t tick, std::pair<float, float>& out) {
            auto& m = truth[i];
            auto it = m.upper_bound(tick);
            if (it == m.begin()) return false;
            --it; out = it->second; return true;
        };
        for (auto& b : bt)
        {
            ThreadStats& s = b->stats;
            res.corrMilli.Merge(s.corrMilli); res.staleUs.Merge(s.staleUs); res.adaptiveDelayMs.Merge(s.adaptiveDelayMs);
            res.corr05 += s.corr05; res.corr5 += s.corr5; res.corrSkippedRejected += s.corrSkippedRejected;
            res.ackRefused += s.ackRefused; res.predRefused += s.predRefused; res.renderGone += s.renderGone;
            for (int p = 0; p < kPolicies; p++) { res.extrapDepthMs[p].Merge(s.extrapDepthMs[p]); res.renders[p] += s.renders[p]; res.extrap[p] += s.extrap[p]; }
            for (auto& bp : b->bots_)
            {
                res.stallsUp += bp->upLane.stalls; res.stallsDown += bp->downLane.stalls;
                for (auto& o : bp->interp)
                {
                    auto bi = idToBot.find(o.subject);
                    if (bi == idToBot.end()) { res.errUnmatched[o.policy]++; continue; }
                    const double ft = o.renderMs * kTickHz / 1000.0;
                    const uint32_t t0 = (uint32_t)std::floor(ft);
                    std::pair<float, float> p0, p1;
                    if (t0 < firstTick[bi->second] || t0 + 1 > lastTick[bi->second] || !at(bi->second, t0, p0) || !at(bi->second, t0 + 1, p1)) { res.errUnmatched[o.policy]++; continue; }
                    const double w = ft - t0;
                    const double tx = p0.first + (p1.first - p0.first) * w, ty = p0.second + (p1.second - p0.second) * w;
                    res.remoteErrMilli[o.policy].Add((int64_t)std::llround(1000.0 * std::hypot(o.x - tx, o.y - ty)));
                }
            }
        }
        // Remote-observer delay (real, v2): mover input write time -> the later of (a) the observer's first complete
        // snapshot containing the subject at a tick >= the applying server tick T and (b) the first observer
        // render-clock sample whose render time reaches T. Counted only when the subject was continuously in the
        // observer's view across T: a received tick < T exists and the first received tick >= T is within one
        // snapshot interval of T (otherwise the subject was out of AOI / not delivered -> observerUnmatched).
        std::vector<const Bot*> byIdx(sc.n, nullptr);
        for (auto& b : bt) for (auto& bp : b->bots_) byIdx[bp->idx] = bp.get();
        const uint32_t maxGapTicks = (uint32_t)sc.interval;
        for (int o = 0; o < sc.n; o++)
        {
            const Bot* ob = byIdx[o];
            if (!ob) continue;
            for (int p = 0; p < kPolicies; p++)
            {
                std::vector<RenderPoint> tl = ob->timeline[p];
                for (size_t i = 1; i < tl.size(); i++) tl[i].renderMs = std::max(tl[i].renderMs, tl[i - 1].renderMs);
                if (tl.empty()) continue;
                for (const auto& kv : ob->received)
                {
                    auto bi = idToBot.find(kv.first);
                    if (bi == idToBot.end() || !byIdx[bi->second]) continue;
                    std::vector<std::pair<uint32_t, int64_t>> rv = kv.second;  // (tick, arrival): sort by tick
                    std::sort(rv.begin(), rv.end());
                    if (rv.empty()) continue;
                    for (const MoverAck& ma : byIdx[bi->second]->moverAcks)
                    {
                        auto r = std::lower_bound(rv.begin(), rv.end(), std::make_pair(ma.tick, INT64_MIN));
                        if (r == rv.begin() || r == rv.end() || r->first - ma.tick > maxGapTicks) { res.observerUnmatched[p]++; continue; }
                        const double target = (double)((uint64_t)ma.tick * 1000 / kTickHz);
                        auto it = std::lower_bound(tl.begin(), tl.end(), target, [](const RenderPoint& x, double v) { return x.renderMs < v; });
                        if (it == tl.end()) { res.observerUnmatched[p]++; continue; }
                        const int64_t seenUs = std::max(it->us, r->second);
                        if (seenUs < ma.inputUs) { res.observerUnmatched[p]++; continue; }
                        res.observerDelayUs[p].Add(seenUs - ma.inputUs);
                    }
                }
            }
        }
    }
    res.ready = rs.ready.load();
    res.setupFailures = rs.failedSetup.load();
    res.events = rs.events;
    for (auto& e : res.events) if (e.reason.rfind("disconnect", 0) == 0) res.disconnects++;
    // A run is valid only with every bot ready and enough measured samples.
    res.ok = true;
    if (res.ready < sc.n) { res.ok = false; res.error = "only " + std::to_string(res.ready) + "/" + std::to_string(sc.n) + " bots ready after setup"; }
    else if (res.inputAck.v.size() < (size_t)sc.n * 10 || res.snapshots < (uint64_t)sc.n * 10) { res.ok = false; res.error = "too few samples (input acks " + std::to_string(res.inputAck.v.size()) + ", snapshots " + std::to_string(res.snapshots) + ")"; }
    else if (sc.imp.On() && (res.corrMilli.v.empty() || res.remoteErrMilli[0].v.empty() || res.observerDelayUs[0].v.empty())) { res.ok = false; res.error = "WAN metrics empty"; }
    return res;
}

// ------------------------------------------------------------------------------------------------ report

static const char* TypeName(int t)
{
    switch (t)
    {
    case 1004: return "MapData"; case 1005: return "PlayerEnter"; case 1006: return "PlayerLeave"; case 1007: return "PlayerMove";
    case 1008: return "PlayerUpdate"; case 1009: return "MonsterSpawn"; case 1010: return "MonsterDie"; case 1011: return "MonsterAttack";
    case 1012: return "DamageResult"; case 1013: return "LevelUp"; case 1014: return "ExpUpdate"; case 1015: return "ItemDrop";
    case 1016: return "ItemPickup"; case 1017: return "InventoryUpdate"; case 1018: return "EquipUpdate"; case 1019: return "ChatMessage";
    case 1026: return "Error"; case 1027: return "HeartbeatAck"; case 1030: return "MotionReady"; case 1031: return "SelfAck";
    case 1032: return "WorldSnapshot"; case 1033: return "ActionResult"; case 1034: return "CombatEvent"; case 1035: return "TimeSync";
    default: return nullptr;
    }
}

static double Avg(const std::vector<double>& v) { double s = 0; for (double x : v) s += x; return v.empty() ? -1 : s / v.size(); }
static double MaxD(const std::vector<double>& v) { return v.empty() ? -1 : *std::max_element(v.begin(), v.end()); }

static std::string JsonEscape(const std::string& s)
{
    std::string o;
    for (char c : s) { if (c == '"' || c == '\\') o += '\\'; if ((unsigned char)c < 0x20) { o += ' '; continue; } o += c; }
    return o;
}

static void Print(Result& r)
{
    const double perBotS = r.ready > 0 && r.measuredS > 0 ? 1.0 / (r.ready * r.measuredS) : 0;
    printf("\n=== %s N=%d interval=%d impair=%s === ready %d/%d (setup %.1fs, retries %llu), setup failures %d, disconnects %d%s\n",
        r.sc.mode.c_str(), r.sc.n, r.sc.interval, r.sc.imp.Label().c_str(), r.ready, r.sc.n, r.setupS, (unsigned long long)r.setupRetries, r.setupFailures, r.disconnects,
        r.serverDied ? "  SERVER DIED" : "");
    if (!r.ok) { printf("  ERROR: %s\n", r.error.c_str()); return; }
    printf("  %-28s %9s %9s %9s %9s %9s\n", "metric (us)", "p50", "p95", "p99", "max", "n");
    printf("  %-28s %s\n", "input->SelfAck", r.inputAck.Row().c_str());
    printf("  %-28s %s\n", "ActionV1->ActionResult", r.actionRtt.Row().c_str());
    printf("  %-28s %s\n", "TimeSync RTT", r.timeSyncRtt.Row().c_str());
    printf("  %-28s %s\n", "snapshot inter-arrival", r.snapGap.Row().c_str());
    printf("  %-28s %s\n", "snapshot jitter |gap-exp|", r.snapJitter.Row().c_str());
    printf("  %-28s %s\n", "bot send lateness", r.sendLate.Row().c_str());
    printf("  %-28s %s\n", "remote-sync err (mtiles)", r.syncErrMilli.Row().c_str());
    printf("  %-28s %s  (>0.05 tile %llu, >0.5 tile %llu, rejected-ack skipped %llu, ack refused %llu, input refused %llu)\n",
        "self correction (mtiles)", r.corrMilli.Row().c_str(), (unsigned long long)r.corr05, (unsigned long long)r.corr5,
        (unsigned long long)r.corrSkippedRejected, (unsigned long long)r.ackRefused, (unsigned long long)r.predRefused);
    printf("  %-28s %s\n", "snapshot staleness (us)", r.staleUs.Row().c_str());
    printf("  %-28s %s\n", "adaptive interpDelay (ms)", r.adaptiveDelayMs.Row().c_str());
    for (int p = 0; p < kPolicies; p++)
    {
        printf("  [%s] %-19s %s\n", kPolicyName[p], "remote err (mtiles)", r.remoteErrMilli[p].Row().c_str());
        printf("  [%s] %-19s %s  (unmatched %llu)\n", kPolicyName[p], "observer delay (us)", r.observerDelayUs[p].Row().c_str(), (unsigned long long)r.observerUnmatched[p]);
        printf("  [%s] %-19s %s  extrapolating %.2f%% of %llu renders, unmatched %llu\n", kPolicyName[p], "extrap depth (ms)",
            r.extrapDepthMs[p].Row().c_str(), r.renders[p] ? 100.0 * r.extrap[p] / r.renders[p] : 0.0, (unsigned long long)r.renders[p],
            (unsigned long long)r.errUnmatched[p]);
    }
    printf("  retransmit stalls up %llu down %llu; renders skipped (subject not refreshed 1.5 s) %llu\n",
        (unsigned long long)r.stallsUp, (unsigned long long)r.stallsDown, (unsigned long long)r.renderGone);
    printf("  expected snapshot interval %lld us; sync pairs %llu (unmatched %llu); avg players per keyframe %.1f\n",
        (long long)(r.sc.interval * kTickUs), (unsigned long long)r.syncPairs, (unsigned long long)r.syncUnmatched,
        r.keyframes ? (double)r.keyframePlayers / r.keyframes : 0.0);
    printf("  server CPU%% avg %.1f max %.1f | RSS max %.1f MB | bot-process CPU%% avg %.1f max %.1f\n",
        Avg(r.srvCpu), MaxD(r.srvCpu), r.srvRss.empty() ? -1.0 : *std::max_element(r.srvRss.begin(), r.srvRss.end()) / 1048576.0,
        Avg(r.botCpu), MaxD(r.botCpu));
    printf("  moves sent %llu, acks %llu (clamped %llu rejected %llu), tick slips %llu; actions %llu results %llu unanswered %llu codes ok=%llu cd=%llu range=%llu target=%llu\n",
        (unsigned long long)r.movesSent, (unsigned long long)r.acks, (unsigned long long)r.ackClamped, (unsigned long long)r.ackRejected,
        (unsigned long long)r.ticksSkipped, (unsigned long long)r.actionsSent, (unsigned long long)r.actionResults, (unsigned long long)r.actionsUnanswered,
        (unsigned long long)r.actionCodes[0], (unsigned long long)r.actionCodes[1], (unsigned long long)r.actionCodes[2], (unsigned long long)r.actionCodes[4]);
    printf("  rejected acks: bot told Dead %llu (of which before the signal %llu), bot seen dead by others %llu, no death signal %llu; out of bounds %llu; bots with rejects %llu, dead bots %llu; ActionResult Dead %llu\n",
        (unsigned long long)r.rejDead, (unsigned long long)r.rejBeforeDeadSignal, (unsigned long long)r.rejObservedDead,
        (unsigned long long)r.rejNoDeathSignal, (unsigned long long)r.rejOutOfBounds, (unsigned long long)r.botsRejected,
        (unsigned long long)r.botsDead, (unsigned long long)r.actionCodes[5]);
    uint64_t tot = r.otherBytes; for (int i = 0; i < kTypeCount; i++) tot += r.bytes[i];
    printf("  downstream %.0f B/bot/s total (upstream %.0f B/bot/s):", tot * perBotS, r.upBytes * perBotS);
    for (int i = 0; i < kTypeCount; i++) if (r.bytes[i]) { const char* n = TypeName(kTypeBase + i); printf(" %s=%.0f", n ? n : std::to_string(kTypeBase + i).c_str(), r.bytes[i] * perBotS); }
    printf("\n");
    for (size_t i = 0; i < r.events.size() && i < 10; i++)
        printf("  event: bot %d phase %d t=%.2fs %s\n", r.events[i].bot, r.events[i].phase, r.events[i].atS, r.events[i].reason.c_str());
    if (r.events.size() > 10) printf("  ... %zu more events (see JSON)\n", r.events.size() - 10);
}

static std::string ToJson(Result& r)
{
    std::ostringstream o;
    const double perBotS = r.ready > 0 && r.measuredS > 0 ? 1.0 / (r.ready * r.measuredS) : 0;
    o << "{\"mode\":\"" << r.sc.mode << "\",\"bots\":" << r.sc.n << ",\"snapshot_interval\":" << r.sc.interval
      << ",\"impair\":{\"label\":\"" << r.sc.imp.Label() << "\",\"rtt_ms\":" << r.sc.imp.rttMs << ",\"jitter_ms\":" << r.sc.imp.jitterMs
      << ",\"loss_pct\":" << r.sc.imp.lossPct << "}"
      << ",\"ok\":" << (r.ok ? "true" : "false") << ",\"error\":\"" << JsonEscape(r.error) << "\""
      << ",\"ready\":" << r.ready << ",\"setup_s\":" << r.setupS << ",\"setup_retries\":" << r.setupRetries
      << ",\"setup_failures\":" << r.setupFailures << ",\"disconnects\":" << r.disconnects
      << ",\"server_died\":" << (r.serverDied ? "true" : "false") << ",\"measured_s\":" << r.measuredS;
    if (r.ok)
    {
        o << ",\"input_to_ack_us\":" << r.inputAck.Json() << ",\"action_rtt_us\":" << r.actionRtt.Json()
          << ",\"timesync_rtt_us\":" << r.timeSyncRtt.Json() << ",\"snapshot_interarrival_us\":" << r.snapGap.Json()
          << ",\"snapshot_jitter_us\":" << r.snapJitter.Json() << ",\"expected_snapshot_interval_us\":" << r.sc.interval * kTickUs
          << ",\"bot_send_lateness_us\":" << r.sendLate.Json() << ",\"remote_sync_error_millitiles\":" << r.syncErrMilli.Json()
          << ",\"remote_sync_pairs\":" << r.syncPairs << ",\"remote_sync_unmatched\":" << r.syncUnmatched
          << ",\"avg_players_per_keyframe\":" << (r.keyframes ? (double)r.keyframePlayers / r.keyframes : 0.0)
          << ",\"server_cpu_pct\":{\"avg\":" << Avg(r.srvCpu) << ",\"max\":" << MaxD(r.srvCpu) << ",\"samples\":[";
        for (size_t i = 0; i < r.srvCpu.size(); i++) o << (i ? "," : "") << r.srvCpu[i];
        o << "]},\"server_rss_bytes\":[";
        for (size_t i = 0; i < r.srvRss.size(); i++) o << (i ? "," : "") << r.srvRss[i];
        o << "],\"bot_process_cpu_pct\":{\"avg\":" << Avg(r.botCpu) << ",\"max\":" << MaxD(r.botCpu) << "}"
          << ",\"moves_sent\":" << r.movesSent << ",\"acks\":" << r.acks << ",\"acks_clamped\":" << r.ackClamped << ",\"acks_rejected\":" << r.ackRejected
          << ",\"acks_rejected_dead\":" << r.rejDead << ",\"acks_rejected_before_dead_signal\":" << r.rejBeforeDeadSignal
          << ",\"acks_rejected_observed_dead\":" << r.rejObservedDead << ",\"acks_rejected_no_death_signal\":" << r.rejNoDeathSignal
          << ",\"acks_rejected_out_of_bounds\":" << r.rejOutOfBounds << ",\"bots_with_rejects\":" << r.botsRejected
          << ",\"dead_bots\":" << r.botsDead
          << ",\"bot_tick_slips\":" << r.ticksSkipped << ",\"actions_sent\":" << r.actionsSent << ",\"action_results\":" << r.actionResults
          << ",\"actions_unanswered\":" << r.actionsUnanswered << ",\"action_result_codes\":[";
        for (int i = 0; i < 8; i++) o << (i ? "," : "") << r.actionCodes[i];
        uint64_t tot = r.otherBytes; for (int i = 0; i < kTypeCount; i++) tot += r.bytes[i];
        o << "],\"downstream_bytes_per_bot_per_s\":{\"total\":" << tot * perBotS << ",\"other\":" << r.otherBytes * perBotS;
        for (int i = 0; i < kTypeCount; i++)
            if (r.bytes[i]) { const char* n = TypeName(kTypeBase + i); o << ",\"" << (n ? n : std::to_string(kTypeBase + i)) << "\":" << r.bytes[i] * perBotS; }
        o << "},\"upstream_bytes_per_bot_per_s\":" << r.upBytes * perBotS;
        o << ",\"wan\":{\"self_correction_millitiles\":" << r.corrMilli.Json() << ",\"corrections_over_0_05\":" << r.corr05
          << ",\"corrections_over_0_5\":" << r.corr5 << ",\"corrections_skipped_rejected_ack\":" << r.corrSkippedRejected
          << ",\"ack_refused_by_prediction\":" << r.ackRefused << ",\"inputs_refused_by_prediction\":" << r.predRefused
          << ",\"input_to_confirm_us\":" << r.inputAck.Json() << ",\"snapshot_staleness_us\":" << r.staleUs.Json()
          << ",\"adaptive_interp_delay_ms\":" << r.adaptiveDelayMs.Json() << ",\"retransmit_stalls_up\":" << r.stallsUp
          << ",\"retransmit_stalls_down\":" << r.stallsDown << ",\"renders_skipped_not_refreshed\":" << r.renderGone << ",\"policies\":{";
        for (int p = 0; p < kPolicies; p++)
            o << (p ? "," : "") << "\"" << kPolicyName[p] << "\":{\"remote_error_millitiles\":" << r.remoteErrMilli[p].Json()
              << ",\"observer_delay_us\":" << r.observerDelayUs[p].Json() << ",\"extrapolation_depth_ms\":" << r.extrapDepthMs[p].Json()
              << ",\"renders\":" << r.renders[p] << ",\"extrapolated\":" << r.extrap[p]
              << ",\"extrapolation_pct\":" << (r.renders[p] ? 100.0 * r.extrap[p] / r.renders[p] : 0.0)
              << ",\"truth_unmatched\":" << r.errUnmatched[p] << ",\"observer_unmatched\":" << r.observerUnmatched[p] << "}";
        o << "}}";
    }
    o << ",\"events\":[";
    for (size_t i = 0; i < r.events.size(); i++)
        o << (i ? "," : "") << "{\"bot\":" << r.events[i].bot << ",\"phase\":" << r.events[i].phase << ",\"t_s\":" << r.events[i].atS
          << ",\"reason\":\"" << JsonEscape(r.events[i].reason) << "\"}";
    o << "]}";
    return o.str();
}

static std::vector<int> ParseList(const char* s)
{
    std::vector<int> v; std::stringstream ss(s); std::string t;
    while (std::getline(ss, t, ',')) if (!t.empty()) v.push_back(atoi(t.c_str()));
    return v;
}

int main(int argc, char** argv)
{
#ifdef _WIN32
    WSADATA wd; WSAStartup(MAKEWORD(2, 2), &wd);
    timeBeginPeriod(1);
#else
    signal(SIGPIPE, SIG_IGN);
#endif
    Config cfg;
#ifdef _WIN32
    cfg.platform = "windows";
#else
    cfg.platform = "linux";
#endif
    for (int i = 1; i < argc; i++)
    {
        std::string a = argv[i];
        const bool hv = i + 1 < argc;
        if (a == "--server" && hv) cfg.server = argv[++i];
        else if (a == "--scratch" && hv) cfg.scratch = argv[++i];
        else if (a == "--out" && hv) cfg.out = argv[++i];
        else if (a == "--platform" && hv) cfg.platform = argv[++i];
        else if (a == "--bots" && hv) cfg.bots = ParseList(argv[++i]);
        else if (a == "--intervals" && hv) cfg.intervals = ParseList(argv[++i]);
        else if (a == "--modes" && hv) { cfg.modes.clear(); std::stringstream ss(argv[++i]); std::string t; while (std::getline(ss, t, ',')) cfg.modes.push_back(t); }
        else if (a == "--warmup" && hv) cfg.warmupS = atoi(argv[++i]);
        else if (a == "--measure" && hv) cfg.measureS = atoi(argv[++i]);
        else if (a == "--monsters" && hv) cfg.monsters = atoi(argv[++i]);
        else if (a == "--map-size" && hv) cfg.mapSize = atoi(argv[++i]);
        else if (a == "--spread-radius" && hv) cfg.spreadRadius = (float)atof(argv[++i]);
        else if (a == "--crowd-radius" && hv) cfg.crowdRadius = (float)atof(argv[++i]);
        else if (a == "--no-attack") cfg.attack = false;
        else if (a == "--impair" && hv)
        {
            cfg.impairs.clear();
            std::stringstream ss(argv[++i]); std::string prof;
            while (std::getline(ss, prof, ';'))
            {
                Impair im; bool bad = false;
                if (prof != "none")
                {
                    std::stringstream ps(prof); std::string kv;
                    while (std::getline(ps, kv, ','))
                    {
                        auto eq = kv.find('=');
                        if (eq == std::string::npos) { bad = true; break; }
                        const std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
                        if (k == "rtt") im.rttMs = atoi(v.c_str());
                        else if (k == "jitter") im.jitterMs = atoi(v.c_str());
                        else if (k == "loss") im.lossPct = atof(v.c_str());
                        else bad = true;
                    }
                }
                if (bad || im.rttMs < 0 || im.jitterMs < 0 || im.lossPct < 0 || im.lossPct > 100) { fprintf(stderr, "bad --impair profile: %s\n", prof.c_str()); return 2; }
                cfg.impairs.push_back(im);
            }
            if (cfg.impairs.empty()) cfg.impairs.push_back(Impair{});
        }
        else if (a == "--bot-delay" && hv)
        {
            std::stringstream ps(argv[++i]); std::string kv; bool bad = false;
            long long up = -1, down = -1, rtt = -1, jit = 0, cap = 4096; unsigned long long seed = 1;
            while (std::getline(ps, kv, ','))
            {
                auto eq = kv.find('=');
                if (eq == std::string::npos) { bad = true; break; }
                const std::string k = kv.substr(0, eq), v = kv.substr(eq + 1);
                if (k == "rtt") rtt = atoll(v.c_str());
                else if (k == "up") up = atoll(v.c_str());
                else if (k == "down") down = atoll(v.c_str());
                else if (k == "jitter") jit = atoll(v.c_str());
                else if (k == "seed") seed = strtoull(v.c_str(), nullptr, 10);
                else if (k == "cap") cap = atoll(v.c_str());
                else bad = true;
            }
            if (rtt >= 0) { if (up >= 0 || down >= 0) bad = true; up = rtt / 2; down = rtt - rtt / 2; }
            if (up < 0) up = 0;
            if (down < 0) down = 0;
            if (bad || jit < 0 || cap < 1 || up > 10000 || down > 10000 || jit > 10000) { fprintf(stderr, "bad --bot-delay profile\n"); return 2; }
            cfg.delayUp.delayUs = up * 1000; cfg.delayDown.delayUs = down * 1000;
            cfg.delayUp.jitterUs = cfg.delayDown.jitterUs = jit * 1000;
            cfg.delayUp.maxItems = cfg.delayDown.maxItems = (size_t)cap;
            cfg.delaySeed = seed;
        }
        else if (a == "--server-extra-args" && hv)
        {
            std::stringstream ss(argv[++i]); std::string t;
            while (ss >> t) cfg.serverExtraArgs.push_back(t);  // whitespace-separated, no quoting
        }
        else { fprintf(stderr, "unknown/invalid argument: %s\n", a.c_str()); return 2; }
    }
    if (cfg.server.empty() || cfg.scratch.empty())
    {
        fprintf(stderr, "usage: net_bot_load --server EXE --scratch DIR [--out FILE.json] [--platform NAME] [--bots 50,100,200,400] [--intervals 1,2] [--modes spread,crowd] [--warmup 5] [--measure 30] [--monsters 200] [--map-size 1000] [--spread-radius 30] [--crowd-radius 6] [--no-attack] [--server-extra-args \"ARGS\"] [--impair \"none;rtt=MS,jitter=MS,loss=PCT;...\"]\n");
        return 2;
    }
    if (cfg.DelayOn())
    {
        for (auto& im : cfg.impairs) if (im.On()) { fprintf(stderr, "--bot-delay cannot be combined with --impair\n"); return 2; }
        printf("bot-delay: %s\n", cfg.DelayLabel().c_str());
    }
    for (auto& m : cfg.modes) if (m != "spread" && m != "crowd") { fprintf(stderr, "mode must be spread or crowd\n"); return 2; }
    const std::string password = GenPassword();  // shared by all bots of this run; never printed or written
    printf("net_bot_load: LOOPBACK on a single machine (bots and server share CPUs). Excludes real WAN latency and the Gateway/TLS hop.\n");
    printf("platform=%s server=%s map=%d monsters=%d warmup=%ds measure=%ds attack=%d bots/thread=%d\n", cfg.platform.c_str(), cfg.server.c_str(),
        cfg.mapSize, cfg.monsters, cfg.warmupS, cfg.measureS, (int)cfg.attack, kBotsPerThread);
    std::vector<std::string> js;
    bool anyBad = false;
    for (auto& imp : cfg.impairs)
    for (auto& mode : cfg.modes)
        for (int iv : cfg.intervals)
            for (int n : cfg.bots)
            {
                Result r = RunScenario(cfg, {n, iv, mode, imp}, password);
                Print(r);
                fflush(stdout);
                js.push_back(ToJson(r));
                if (!r.ok || r.disconnects || r.setupFailures || r.serverDied) anyBad = true;
            }
    if (!cfg.out.empty())
    {
        std::ofstream f(cfg.out, std::ios::trunc);
        f << "{\"tool\":\"net_bot_load\",\"metric_version\":\"wan-v2 (assembled snapshots, PlayerLeave track drop, truth bounded by last ack, observer delay = AOI-verified receipt+render, ok=false on ready<N or few samples)\",\"platform\":\"" << JsonEscape(cfg.platform) << "\",\"note\":\"loopback on a single machine; "
          << "bots and server share the CPU; excludes real WAN latency and the Gateway/TLS hop; impair profiles are an application-level "
          << "TCP model inside each bot (timed FIFO queues, rtt/2 +- jitter one-way, HOL ordering, loss = retransmit stall max(200ms,2*rtt)), "
          << "not packet-level netem; prediction/interpolation = ClientCore/Motion.h SelfPrediction + RemoteTrack\",\"server\":\"" << JsonEscape(cfg.server)
          << "\",\"map_size\":" << cfg.mapSize << ",\"monsters\":" << cfg.monsters << ",\"warmup_s\":" << cfg.warmupS << ",\"measure_s\":" << cfg.measureS
          << ",\"spread_radius\":" << cfg.spreadRadius << ",\"crowd_radius\":" << cfg.crowdRadius << ",\"attack\":" << (cfg.attack ? "true" : "false")
          << ",\"bot_delay\":\"" << cfg.DelayLabel() << "\"" << ",\"bots_per_thread\":" << kBotsPerThread << ",\"tick_hz\":" << kTickHz << ",\"scenarios\":[";
        for (size_t i = 0; i < js.size(); i++) f << (i ? "," : "") << js[i];
        f << "]}\n";
        printf("\nJSON written to %s\n", cfg.out.c_str());
    }
    return anyBad ? 1 : 0;
}
