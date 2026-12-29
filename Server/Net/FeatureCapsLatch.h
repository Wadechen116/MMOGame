#pragma once
// Central owner of the C2S 55 ClientFeatureCapabilities declaration, per session.
// Pure state: no sockets, no GameServer, no logging backend. Consumed by every C2S 55
// consumer (RTT probe and Dungeon) through one query API: there is exactly one
// declaration per session and one conflict latch.
//
// Policy (Codex root decision "unified55", msg 20261229-rtt-opcodes-frozen):
//  - Admission (exact 5 B length AND the matched paired release profile) is the framer's
//    job. Anything that fails it keeps the existing framing rejection and never reaches
//    this latch: the latch only ever sees an admitted exact-5 B body (std::array).
//  - First semantically valid body: committed. mask 0 is an explicit declaration
//    ("supports nothing"), distinct from undeclared.
//  - Byte-identical repeat: idempotent, resets nothing.
//  - Changed mask / version, or a semantically invalid exact-5 B body (unknown version,
//    unknown feature bit), at any point after admission: soft-disable. No disconnect, no
//    PacketValidation INVALID. The caller cancels RTT pending + filter on the transition;
//    every feature-dependent operation is forbidden for the rest of the session; counted;
//    logged once per session under a global bound, with no payload bytes.
//  - Post-conflict repeats (any body) cannot recover.
//  - A fresh session (new session id or new session generation) starts undeclared.
#include <cstdint>
#include <unordered_map>

#include "../../Shared/ClientFeatureCapabilities.h"

namespace FeatureCaps {

enum class State : std::uint8_t { Undeclared, Declared, Conflict };

enum class Ingress : std::uint8_t {
    Committed,        // first valid declaration
    Duplicate,        // identical repeat: nothing changed
    ConflictNow,      // this body latched the conflict: caller must cancel RTT pending/filter
    ConflictRepeat,   // already latched: ignored, never recovers
};

enum class ConflictReason : std::uint8_t { None, Invalid, Changed };

inline const char* ToString(ConflictReason r)
{
    return r == ConflictReason::Invalid ? "invalid" : r == ConflictReason::Changed ? "changed" : "none";
}

// One session's latch.
class Latch {
public:
    Ingress OnAdmittedBody(const ClientFeatureCapabilities::Body& body)
    {
        if (m_state == State::Conflict) return Ingress::ConflictRepeat;
        ClientFeatureCapabilities::Declaration decl;
        const bool valid = ClientFeatureCapabilities::Decode(body.data(), body.size(), decl);
        if (!valid) return Latch_(ConflictReason::Invalid);
        if (m_state == State::Declared) {
#ifndef FEATURE_CAPS_MUTANT_DUPLICATE_IS_CONFLICT
            if (body == m_body) return Ingress::Duplicate;
#endif
#ifndef FEATURE_CAPS_MUTANT_CHANGED_OVERWRITES
            return Latch_(ConflictReason::Changed);
#endif
        }
        m_state = State::Declared;
        m_body = body;
        m_decl = decl;
        return Ingress::Committed;
    }

    State GetState() const { return m_state; }
    ConflictReason Reason() const { return m_reason; }
    bool Declared() const { return m_state == State::Declared; }
    bool Conflicted() const { return m_state == State::Conflict; }
    // Single defined bit only (KnownHasFeature); false when undeclared, mask 0 or conflicted.
    bool Allows(std::uint32_t feature) const
    {
#ifndef FEATURE_CAPS_MUTANT_CONFLICT_KEEPS_FEATURES
        if (m_state != State::Declared) return false;
#else
        if (m_state == State::Undeclared) return false;
#endif
        return ClientFeatureCapabilities::KnownHasFeature(m_decl, feature);
    }

private:
    Ingress Latch_(ConflictReason r)
    {
        m_state = State::Conflict;
        m_reason = r;
#ifndef FEATURE_CAPS_MUTANT_CONFLICT_KEEPS_FEATURES
        m_decl = {};  // defence in depth: Allows() also refuses on state
#endif
        return Ingress::ConflictNow;
    }

    State m_state = State::Undeclared;
    ConflictReason m_reason = ConflictReason::None;
    ClientFeatureCapabilities::Body m_body{};
    ClientFeatureCapabilities::Declaration m_decl{};
};

struct Stats {
    std::uint64_t declared = 0;        // Committed
    std::uint64_t duplicates = 0;      // Duplicate
    std::uint64_t conflicts = 0;       // ConflictNow (sessions latched)
    std::uint64_t conflictRepeats = 0; // ConflictRepeat
    std::uint64_t logsEmitted = 0;     // conflict log lines actually emitted
    std::uint64_t logsSuppressed = 0;  // ConflictNow beyond the global log bound
};

// Per-session table bound to the session generation. Game thread only.
class Table {
public:
    static constexpr std::uint64_t kMaxConflictLogs = 64;  // process-wide bound
    // Log hook: (sid, reason). Never receives payload bytes.
    using LogFn = void (*)(std::uint32_t sid, ConflictReason reason);

    explicit Table(LogFn log = nullptr) : m_log(log) {}

    // Body already admitted by the framer (exact 5 B, matched paired profile).
    Ingress OnAdmitted(std::uint32_t sid, std::uint64_t generation, const ClientFeatureCapabilities::Body& body)
    {
        Latch& l = Get(sid, generation);
        const Ingress r = l.OnAdmittedBody(body);
        switch (r) {
        case Ingress::Committed: ++m_stats.declared; break;
        case Ingress::Duplicate: ++m_stats.duplicates; break;
        case Ingress::ConflictRepeat: ++m_stats.conflictRepeats; break;
        case Ingress::ConflictNow:
            ++m_stats.conflicts;  // exactly once per session: the latch never leaves Conflict
            if (m_stats.logsEmitted < kMaxConflictLogs) {
                ++m_stats.logsEmitted;
                if (m_log) m_log(sid, l.Reason());
            } else {
                ++m_stats.logsSuppressed;
            }
            break;
        }
        return r;
    }

    bool Allows(std::uint32_t sid, std::uint64_t generation, std::uint32_t feature) const
    {
        const Latch* l = Find(sid, generation);
        return l && l->Allows(feature);
    }
    // Feature-dependent operations (any feature) are forbidden for this session.
    bool Forbidden(std::uint32_t sid, std::uint64_t generation) const
    {
        const Latch* l = Find(sid, generation);
        return l && l->Conflicted();
    }
    State StateOf(std::uint32_t sid, std::uint64_t generation) const
    {
        const Latch* l = Find(sid, generation);
        return l ? l->GetState() : State::Undeclared;
    }

    void ResetSession(std::uint32_t sid) { m_sessions.erase(sid); }
    void Clear() { m_sessions.clear(); m_stats = Stats{}; }
    const Stats& GetStats() const { return m_stats; }
    std::size_t Sessions() const { return m_sessions.size(); }

private:
    struct Entry { std::uint64_t generation; Latch latch; };
    Latch& Get(std::uint32_t sid, std::uint64_t generation)
    {
        auto it = m_sessions.find(sid);
        if (it == m_sessions.end()) it = m_sessions.emplace(sid, Entry{ generation, Latch{} }).first;
#ifndef FEATURE_CAPS_MUTANT_NO_GENERATION_RESET
        else if (it->second.generation != generation) it->second = Entry{ generation, Latch{} };
#endif
        return it->second.latch;
    }
    const Latch* Find(std::uint32_t sid, std::uint64_t generation) const
    {
        auto it = m_sessions.find(sid);
        if (it == m_sessions.end()) return nullptr;
#ifndef FEATURE_CAPS_MUTANT_NO_GENERATION_RESET
        if (it->second.generation != generation) return nullptr;
#else
        (void)generation;
#endif
        return &it->second.latch;
    }

    LogFn m_log;
    Stats m_stats;
    std::unordered_map<std::uint32_t, Entry> m_sessions;
};

} // namespace FeatureCaps
