#pragma once
// Guild kick authorization (GAPS #3a). Pure rule shared by SqliteGameStore and PgGameStore; both evaluate it INSIDE
// the fenced write transaction after locking the guild row, so a delayed kick from a demoted officer or a former
// leader is refused against the durable ranks, not the cached ones.
//
// Ranks use GuildRank values (Member 0, Officer 1, Leader 2); -1 means "not a member of this guild".
//   - the actor must be a member with rank Officer or Leader       (else NotAuthorized)
//   - the actor may not kick itself (leave via GuildLeave instead)  (NotAuthorized)
//   - the target must be a member                                   (NotInGuild)
//   - the Leader can never be kicked                                (NotAuthorized)
//   - an Officer may kick only Members; the Leader may kick Officers and Members (else NotAuthorized)
#include "Persistence.h"

namespace mmo::persist {

inline Error GuildKickDecision(int actorRank, int targetRank, bool self)
{
    if (actorRank != int(GuildRank::Officer) && actorRank != int(GuildRank::Leader)) return Error::NotAuthorized;
    if (self) return Error::NotAuthorized;
    if (targetRank < 0) return Error::NotInGuild;
    if (targetRank == int(GuildRank::Leader)) return Error::NotAuthorized;
    if (targetRank >= actorRank) return Error::NotAuthorized;  // officer vs officer; nobody outranks the leader
    return Error::Ok;
}

} // namespace mmo::persist
