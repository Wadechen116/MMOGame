// R-67 (docs/design/design-20261231-game-thread-priority.md): opt-in OS scheduling controls for the game/tick thread only.
// Defaults are a strict no-op: no OS call is made unless a flag was given. REALTIME priority is never used.
#pragma once
#include <string>

namespace mmo::core {

enum class GameThreadPriority { Normal, Above, High };

struct GameThreadSchedOptions
{
    GameThreadPriority priority = GameThreadPriority::Normal;
    bool priorityGiven = false;  // --game-thread-priority seen
    int affinityCpu = -1;        // --game-thread-affinity N; -1 = untouched
};

// "normal" | "above" | "high" (exact, lowercase). Anything else -> false, out untouched.
bool ParseGameThreadPriority(const char* text, GameThreadPriority& out);
// Decimal 0..63 (one Windows processor group). Anything else -> false, out untouched.
bool ParseGameThreadAffinity(const char* text, int& out);

const char* ToString(GameThreadPriority p);

// True when the options ask for no change (the default): ApplyGameThreadSched then makes no OS call.
inline bool IsNoop(const GameThreadSchedOptions& o) { return !o.priorityGiven && o.affinityCpu < 0; }

// Applies to the CALLING thread. Returns false if an OS call failed; `log` gets one human-readable line either way.
bool ApplyGameThreadSched(const GameThreadSchedOptions& o, std::string& log);

}  // namespace mmo::core
