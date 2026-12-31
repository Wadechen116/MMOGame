#pragma once

#include "ServerProbeWire.h"
#include <cstddef>
#include <cstdint>

namespace mmo::client {

// Trusted caller state, captured when bytes enter the socket/world callback and
// never relabeled using a later active world. The 12-byte body has no episode;
// the caller must discard queued callbacks when their captured world retires.
// A successful Hello alone does not establish the paired feature profile or the
// declared RTT bit.
struct ServerProbeContext {
    std::uint64_t socketGeneration = 0;
    std::uint64_t worldEpisode = 0;
    bool pairedProfileAccepted = false;
    bool connected = false;
    bool enteredEligible = false;
    bool declaredProbe = false;
    bool featureConflict = false;
};

// Pure connection-local echo helper. It selects no release/build, activates no
// protocol, measures no RTT and grants no gameplay authority. The caller owns
// framing, declaration/Hello authorization and lifecycle notifications.
class ServerProbeResponder {
public:
    // Generations must increase for this object's lifetime; zero/wrap/reuse
    // fails closed. A stale callback cannot replace a newer active socket.
    bool BeginSocket(std::uint64_t generation) noexcept
    {
        if (!generation || generation <= highestGeneration_) return false;
        highestGeneration_ = generation;
        socketActive_ = true;
        highestEpisode_ = activeEpisode_ = 0;
        return true;
    }

    // Every new world episode increases within its socket, including re-entry
    // after a transfer that happens to retain the same connection.
    bool EnterWorld(std::uint64_t generation, std::uint64_t episode) noexcept
    {
        if (!CurrentSocket(generation) || !episode || episode <= highestEpisode_) return false;
        highestEpisode_ = activeEpisode_ = episode;
        return true;
    }

    void LeaveWorld(std::uint64_t generation, std::uint64_t episode) noexcept
    {
        if (CurrentSocket(generation) && episode == activeEpisode_) activeEpisode_ = 0;
    }

    // Conflict and socket end forbid recovery using the same generation, even
    // if an application mistakenly tries a newer world episode afterwards.
    void EndSocket(std::uint64_t generation) noexcept
    {
        if (!CurrentSocket(generation)) return;
        socketActive_ = false;
        activeEpisode_ = 0;
    }
    void Conflict(std::uint64_t generation) noexcept { EndSocket(generation); }

    // Returns a Pong body only. An admitted server challenge is copied exactly;
    // no timestamp, claimed latency, nonce generation or client sequence exists.
    // Failure leaves output untouched. The server owns pending/one-use checks.
    bool Respond(const ServerProbeContext& context, const void* body,
                 std::size_t size, ServerProbeWire::Bytes& output) noexcept
    {
        if (context.featureConflict) {
            Conflict(context.socketGeneration);
            return false;
        }
        if (!CurrentSocket(context.socketGeneration) || !activeEpisode_ ||
            context.worldEpisode != activeEpisode_ || !context.pairedProfileAccepted ||
            !context.connected || !context.enteredEligible || !context.declaredProbe) return false;
        ServerProbeWire::Ping ping{};
        if (!ServerProbeWire::DecodePing(body, size, ping)) return false;
        ServerProbeWire::Bytes candidate{};
        if (!ServerProbeWire::EncodePong({ping.nonce,ping.seq}, candidate)) return false;
        output = candidate;
        return true;
    }

private:
    bool CurrentSocket(std::uint64_t generation) const noexcept
    { return socketActive_ && generation != 0 && generation == highestGeneration_; }

    std::uint64_t highestGeneration_ = 0;
    std::uint64_t highestEpisode_ = 0;
    std::uint64_t activeEpisode_ = 0;
    bool socketActive_ = false;
};
} // namespace mmo::client
