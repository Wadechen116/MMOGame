#pragma once

#include "DungeonLockoutWire.h"
#include <array>
#include <cstddef>
#include <cstdint>

namespace mmo::client {

// Dormant, bounded presentation cache. The caller establishes exact profile,
// feature Ready, socket/world identity, authenticated viewer and query matching.
// Body fields cannot establish that trust. This helper retains latest RECEIVED
// state per catalog key, not a globally current server snapshot. Countdown/time
// projection is deliberately a caller responsibility (periodEndsInMs is not a
// row-content invariant and may differ in equal-version deliveries).
class DungeonLockoutState {
public:
    static constexpr std::size_t MaxKeys = DungeonLockoutWire::kMaxRows;
    struct Context {
        std::uint64_t socketGeneration = 0;
        std::uint64_t worldEpisode = 0;
        std::uint64_t worldRef = 0;
        std::uint64_t viewerRef = 0;
        friend bool operator==(const Context& a, const Context& b) noexcept
        {
            return a.socketGeneration == b.socketGeneration && a.worldEpisode == b.worldEpisode &&
                a.worldRef == b.worldRef && a.viewerRef == b.viewerRef;
        }
        friend bool operator!=(const Context& a, const Context& b) noexcept { return !(a == b); }
    };
    struct Key {
        std::uint32_t templateMap = 0;
        std::uint8_t difficulty = 0;
        friend bool operator==(const Key& a, const Key& b) noexcept
        { return a.templateMap == b.templateMap && a.difficulty == b.difficulty; }
    };
    struct Catalog {
        std::uint8_t count = 0;
        std::array<Key, MaxKeys> keys{};
    };
    struct Entry {
        Key key{};
        bool known = false;
        std::uint32_t version = 0;
        std::uint8_t entriesLeft = 0;
        std::uint32_t boundSeq = 0;
    };
    enum class BindResult { Bound, Unchanged, InvalidContext, InvalidCatalog, RetiredContext, ContextMismatch };
    enum class Result { Applied, Unchanged, Stale, WrongLifecycle, Malformed, ErrorReply, InvariantConflict };

    static bool ValidContext(const Context& context) noexcept
    {
        return context.socketGeneration != 0 && context.worldEpisode != 0 && context.worldRef != 0 &&
            context.viewerRef != 0 && context.viewerRef <= 0x7fffffffffffffffULL;
    }
    static bool ValidCatalog(const Catalog& catalog) noexcept
    {
        if (catalog.count > MaxKeys) return false;
        for (std::size_t i = 0; i < catalog.count; ++i) {
            if (catalog.keys[i].templateMap == 0 || catalog.keys[i].difficulty > 3) return false;
            for (std::size_t j = 0; j < i; ++j)
                if (catalog.keys[i] == catalog.keys[j]) return false;
        }
        return true;
    }

    // A larger socket generation starts a fresh socket and may restart episode
    // numbering. Within one socket, only a larger episode starts a new lifecycle.
    // Active exact-token rebinding is idempotent; it never clears version floors.
    BindResult Bind(const Context& context, const Catalog& catalog) noexcept
    {
        if (!ValidContext(context)) return BindResult::InvalidContext;
        if (!ValidCatalog(catalog)) return BindResult::InvalidCatalog;
        if (haveLifecycle_) {
            if (context.socketGeneration < context_.socketGeneration ||
                (context.socketGeneration == context_.socketGeneration && context.worldEpisode < context_.worldEpisode))
                return BindResult::RetiredContext;
            if (context.socketGeneration == context_.socketGeneration && context.worldEpisode == context_.worldEpisode) {
                if (!bound_) return BindResult::RetiredContext;
                if (context != context_ || !SameCatalog(catalog)) return BindResult::ContextMismatch;
                return BindResult::Unchanged;
            }
        }
        DungeonLockoutState candidate{};
        candidate.context_ = context;
        candidate.haveLifecycle_ = candidate.bound_ = true;
        candidate.count_ = catalog.count;
        for (std::size_t i = 0; i < catalog.count; ++i) candidate.entries_[i].key = catalog.keys[i];
        *this = candidate;
        return BindResult::Bound;
    }

    // Keep the accepted lifecycle floor, including after repeated retirement.
    // Constructing an entirely new helper requires the receiver's fresh trusted
    // lifecycle discipline; body data may never trigger that construction.
    void Retire() noexcept
    {
        bound_ = false;
        count_ = 0;
        completeVersion_ = 0;
        entries_ = {};
    }

    Result Apply(const DungeonLockoutWire::Message& message, const Context& context) noexcept
    {
        if (!bound_ || context != context_) return Result::WrongLifecycle;
        if (!DungeonLockoutWire::Valid(message)) return Result::Malformed;
        // Error results never change floors or cached rows. Complete errors are
        // malformed per the owner clarification and are rejected above as well.
        // Request correlation belongs to the outer receiver.
        if (message.status != 0) return Result::ErrorReply;
        if (message.complete && message.count != count_) return Result::Malformed;
        std::array<std::size_t, MaxKeys> indices{};
        for (std::size_t i = 0; i < message.count; ++i) {
            indices[i] = Index({message.rows[i].templateMap, message.rows[i].difficulty});
            if (indices[i] == MaxKeys) return Result::Malformed;
        }
        // Wire::Valid guarantees unique rows. Matching cardinality and catalog
        // membership therefore prove a Complete carries every bound key once.
        const auto version = message.snapshotVersion;
        if (message.complete && version < completeVersion_) return Result::Stale;
        // Validate all eligible equal-version content before changing any row.
        for (std::size_t i = 0; i < message.count; ++i) {
            const auto& old = entries_[indices[i]];
            if (version < completeVersion_ || version < old.version) continue;
            if (old.known && version == old.version &&
                (message.rows[i].entriesLeft != old.entriesLeft || message.rows[i].boundSeq != old.boundSeq))
                return Result::InvariantConflict;
        }
        auto candidate = *this;
        bool changed = false;
        bool skipped = false;
        for (std::size_t i = 0; i < message.count; ++i) {
            auto& entry = candidate.entries_[indices[i]];
            if (version < completeVersion_ || version < entry.version) { skipped = true; continue; }
            if (!entry.known || entry.version != version) {
                entry.known = true;
                entry.version = version;
                entry.entriesLeft = message.rows[i].entriesLeft;
                entry.boundSeq = message.rows[i].boundSeq;
                changed = true;
            }
        }
        if (message.complete && version > completeVersion_) {
            candidate.completeVersion_ = version;
            changed = true;
        }
        if (changed) { *this = candidate; return Result::Applied; }
        return skipped ? Result::Stale : Result::Unchanged;
    }

    bool Bound() const noexcept { return bound_; }
    const Context& Binding() const noexcept { return context_; }
    std::size_t CatalogSize() const noexcept { return count_; }
    std::uint32_t CompleteVersion() const noexcept { return completeVersion_; }
    const Entry* Find(Key key) const noexcept
    {
        if (!bound_) return nullptr;
        const auto i = Index(key);
        return i == MaxKeys ? nullptr : &entries_[i];
    }
    const Entry* At(std::size_t index) const noexcept
    { return bound_ && index < count_ ? &entries_[index] : nullptr; }

private:
    std::size_t Index(Key key) const noexcept
    {
        for (std::size_t i = 0; i < count_; ++i) if (entries_[i].key == key) return i;
        return MaxKeys;
    }
    bool SameCatalog(const Catalog& catalog) const noexcept
    {
        if (catalog.count != count_) return false;
        for (std::size_t i = 0; i < catalog.count; ++i) if (Index(catalog.keys[i]) == MaxKeys) return false;
        return true;
    }
    Context context_{};
    bool haveLifecycle_ = false;
    bool bound_ = false;
    std::uint8_t count_ = 0;
    std::uint32_t completeVersion_ = 0;
    std::array<Entry, MaxKeys> entries_{};
};
} // namespace mmo::client
