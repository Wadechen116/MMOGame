# GM commands: implementation (Game Master, server side)

Spec: `gm-commands-plan.md`, plus the reviewer constraints (no runtime DDL, identity binding, System reply, /hide on
every observer path, lifecycle, rate limit). This file is the checkable record of the DDL, provisioning, identity
binding and the design choices.

## Files
- `Server/Core/GmCommands.h`: pure rules (command table and levels, tokenizer, number parsing, UTF-8 check, audit
  sanitizer, rate window, limits).
- `Server/Core/GameServer.h`: entry in `HandleChat`, `HandleGmCommand` / `GmExecute`, the hooks (god, speed, hide).
- `Server/Core/GameData.h`: `PlayerEntity` GM fields, `Targetable` excludes hidden GMs, `MonsterManager::SpawnExtra`.
- `Server/Core/Aoi.h/.cpp`: optional visibility filter of `InterestManager` (inactive by default).
- `Server/Persistence/GameStore.h`, `SqliteGameStore.*`, `PgGameStore.*`: GM extension accessors.
  `PersistenceService.*`: `Reply::gmLevel` read with the login and with a transfer claim.
- `Server/main.cpp`: `--gm-commands`.
- `tools/gmctl.cpp`: provisioning and grants (registered in `Server/Core/CMakeLists.txt`).
- Tests: `tests/persistence/gm_commands_tests.cpp`, `tests/persistence/pg_gm_store_tests.cpp`, `Server/Core/net_bind_tests.cpp`, `gmctl_cli_tests.cmake`, `gm_e2e_smoke.py` (`tcp_gm_commands`).

## DDL (extension version 1)
The accepted v15 schema and every existing table are unchanged. `Open`, the migrations and `ApplyPgSchema` never
create these tables. Only `gmctl provision` creates them, in one transaction.

SQLite (`BEGIN IMMEDIATE`):
```sql
CREATE TABLE gm_extension (id INTEGER PRIMARY KEY CHECK (id = 1), version INTEGER NOT NULL);
CREATE TABLE gm_accounts (
  account_id INTEGER PRIMARY KEY REFERENCES accounts(id) ON DELETE CASCADE,
  gm_level INTEGER NOT NULL CHECK (gm_level BETWEEN 1 AND 2));
INSERT INTO gm_extension (id, version) VALUES (1, 1);
```
PostgreSQL (one transaction, after `pg_advisory_xact_lock(7213001)` to serialize concurrent provisioning runs):
the same tables with `account_id BIGINT`.

Provisioning is idempotent. If both tables exist at version 1, the result is Ok and nothing changes. If the tables
are partial, or exist at another version, the result is InvalidInput and nothing is written.

## Reads and fail-closed behavior
`IGameStore::LoadGmLevel(account)` returns 0 (not a GM) in all of these cases:
- the extension is absent, partial, or at another version;
- there is no row for the account;
- the stored level is out of range.

A read error returns Io, and the caller also treats Io as 0. The server never writes these tables.

## Identity binding
`PersistenceService` handles `Reply::Kind::Login`. Right after `VerifyLogin` succeeds, it calls
`LoadGmLevel(rep.account)` on the worker, so the level is keyed by the authenticated permanent `accounts.id`.
`CompleteLogin` then copies the value into `PlayerEntity::gmLevel`.

The level is never keyed by the session id, the character name or any client input. The same read happens for an
admitted map transfer (`ClaimTransferTicket`, by `c.account`).

The level is read once per login, so a grant or revoke takes effect at the next login. This is tested.

## Writes: gmctl (offline only)
```
gmctl provision --db URL --offline
gmctl grant <account_id> <1|2> --db URL --offline
gmctl revoke <account_id> --db URL --offline
gmctl show <account_id> --db URL   (SQLite: the server must be stopped)
```
- **The URL** is the server's `--db` value. PostgreSQL takes its password from PGPASSWORD or PGPASSFILE, never from
  argv.
- **Account check:** a grant or revoke first checks that the account exists, and returns ForeignKey (exit 1) if it
  does not.
- **Extension check:** if the extension is absent, the result is NotFound (exit 1).
- **No new files:** a missing SQLite file is never created.
- **Offline barrier (SQLite: proven).** Every write first takes the EXCLUSIVE deployment lock of the C1 seam
  (`DeployLock.h`, `<db>.deploy.lock`) and holds it until exit. Every server started with `--gm-commands` on a
  SQLite database holds the SHARED lock for its whole lifetime (`Server/main.cpp`; Busy or Unsupported -> exit 2).
  So Busy means a GM-enabled server or another offline tool uses the database, and gmctl refuses (exit 1).
  Unsupported or Error also refuse (fail closed). `tcp_gm_commands` checks the refusal against a live server.
  Residual: a server started WITHOUT `--gm-commands` holds no lock on main (C3 wiring belongs to the v15 lane);
  such a server never honors GM levels, so a concurrent grant has no effect there until its next start.
  PostgreSQL: no server holds the PG deployment lock on main yet, so `--offline` stays the operator's statement;
  each write is one transaction under `pg_advisory_xact_lock(7213001)`.
- **show (SQLite) requires the server to be stopped.** It opens the file with `mode=ro&immutable=1`, which disables
  SQLite locking and change detection, so the main file must not change during the read. A SHARED lock was not
  enough: a cooperating `--gm-commands` server also holds SHARED and could start, write, checkpoint and close
  entirely between show's pre- and post-read sidecar checks. show therefore takes the EXCLUSIVE deployment lock,
  non-blocking, exactly like provision/grant/revoke; any holder -> "Busy: a server is using this database; stop it
  first" (exit 1). Kept: it never creates, initializes or migrates; the immutable open happens only after confirming
  no -wal/-shm/-journal sidecar; missing / empty / not-provisioned files are refused; the database bytes and
  sidecars stay identical. With EX held no cooperating GM server can run concurrently. Residual (unverified until
  C3d): a non-GM server or an external writer does not take the lock, so "all writers stopped" remains the
  operator's offline precondition.
- **show (PostgreSQL)** is unchanged: one `BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY` transaction
  (`tools/GmctlPgShow.h`), i.e. one consistent snapshot for all its statements, so it needs no lock. The PG show
  helper is tested in-process only (`pg_gm_store_tests`); there is no gmctl subprocess show against PG.

## Entry, switch, permission, reply, audit, rate limit
- **Entry:** any `C2S_Chat` message whose first byte is `/` is a command attempt, on any channel. It is never relayed
  to anyone else. The message is copied with a forced NUL terminator.
- **Order of checks:** the per-session rate window is checked first (10 per second). Then the switch
  (`--gm-commands`, default OFF), then `gmLevel > 0`, then the command's own level:
  - level 1: help, god, money, stat, heal, level, item, goto, speed, spawn, kill, hide;
  - level 2: also summon, kick, announce.
- **Refusals:** a non-GM, or any sender while the switch is off, gets exactly "Unknown command". A level-1 GM gets
  "Permission denied" for level-2 commands.
- **Reply path:** the existing `S2C_ChatMessage`, with `channel = System (4)`, `senderId = 0` and
  `senderName = "[GM]"`. It goes to the sender only.
  - The text is printable ASCII only, sanitized and NUL-terminated.
  - The C2S validation (channel 3 or lower) is untouched, because System stays server-only.
  - There is no new opcode and no packet layout change.
- **/announce:** uses the same packet with `senderName = "[Announcement]"`, sent through `BroadcastPacket` to every
  Hello-accepted session.
  - The text is limited to 200 bytes.
  - It must be strict UTF-8, with no C0 or C1 controls.
- **Audit:** one line per attempt, including every refusal and rate-limited ones. It is printed and kept in a
  1024-line ring.
  - Format: `[GM-AUDIT] time_ms= account= character= name= session= level= cmd="..." result=... detail="..."`.
  - The command text is sanitized: non-printable bytes, `"` and `\` become `?`.
  - Commands carry no passwords. The e2e test checks that the password is not in the log.

## Commands
| Command | Behavior |
|---|---|
| /god on\|off | `ChangeVitals` clamps negative deltas to 0. `OnMonsterHitPlayer` ignores the hit. A skill's MP cost is skipped. There is no stamina in this codebase. |
| /money N | Digits only. A negative value is refused. Values above `UINT32_MAX` (the gold type) are clamped and the result is reported as `ok:clamped`. |
| /stat | `hp` (1..max), `mp` (0..max), `exp` (0..required-1): saved. `attack`, `defense` (0..1000000): session only, reset by the next `RecalculateStats` (level or equipment change). The player has no str/dex/int/vit in memory; the record's columns are unused by the server. |
| /heal | Full hp and mp. Refused while dead. |
| /level N | 1..100 (`MAX_LEVEL`). Stats are recalculated and hp/mp restored as in a level-up; LevelUp and ExpUpdate are sent. |
| /item id [n] | The id must exist in `ItemDatabase`. n is 1..50. One unit per free slot, as a pickup does. All or nothing: refused if the free slots are fewer than n. |
| /goto map x y | map 1..65535. Another map: only through the normal portal transfer (`StartPortal`: ticket, lease handoff, portal capability, attested TLS ingress, busy gates, minLevel), via the lowest-id CONFIGURED portal of this map whose destination is that map; the GM arrives at the portal's configured exit (x/y are not used, the source cannot validate another map's geometry). No such portal, or portals disabled: `refused:other-map`. Same map: x and y must be finite and within 0.5..size-0.5. Same-map teleport like a respawn jump: AOI upsert, PlayerMove, a Motion keyframe and a movement budget reset. |
| /speed m | Finite and above 0; clamped to 1..10. `MovementRules::Move` is called with `PLAYER_MOVE_SPEED * gmSpeed` on the legacy and Motion v1 input paths. This raises only the SERVER movement-validation allowance: the Qt client predicts at a fixed `PLAYER_MOVE_SPEED` (ClientQt `WorldView.cpp`, ClientCore `Motion.h`), so normal controls do not move faster. The reply and `/help` say "server movement allowance x<N> (client speed unchanged)"; no wire, client or protocol change. Tests prove the validator only. |
| /spawn type [n] | Type 0..6 (`MonsterType`). n is 1..50 (a larger count is clamped). At most 500 GM monsters per run. The monsters are not in the world ledger and are not persisted. Legacy sessions get `S2C_MonsterSpawn`; v1 sessions see them through the monster AOI. Killing one grants nothing, and it never respawns. |
| /kill | The server has no per-player target state; the client sends a target only with an attack. So /kill kills the **nearest alive monster within 10 tiles** (ties go to the lowest id). It uses the normal kill path (`OnMonsterKilled`): rewards and drops are committed by the world store as for any kill. A GM-spawned monster dies with no reward. |
| /summon name | Level 2. Case-insensitive name of an in-world character on this map. Refused on oneself, on a dead target, or on a target with a higher GM level. The target is teleported to the GM. |
| /kick name | Level 2. Same lookup. Uses the normal `HandleLogout` (final save, lease release, disconnect). |
| /announce text | Level 2. See above. |
| /hide on\|off | See below. |

**Busy guard and saves:** money, stat (hp/mp/exp), level and item first pass the same busy guard as gameplay
mutations. The guard covers a world grant in flight, held/fenced/lease-lost saves, a reload, an unknown outcome, a
guild admin action and a portal freeze. If it passes, the change is saved through the existing `SaveCharacter`
path; the test verifies this by reloading the row.

**Memory-only state:** god, speed and hide live in memory only. They are fields of `PlayerEntity`, and the hide set
and rate state are cleared by `GmForgetSession`. Both are cleared:
- on logout or disconnect (`HandleLogout`);
- on any `CompleteLogin` or transfer entry for a session id, since `CreatePlayer` assigns a fresh entity.

## /hide
Hide controls world visibility for strangers. A hidden GM is visible to itself, to any GM (`gmLevel > 0`) and to
members of its own party. Hook points:

1. **Legacy ENTER/LEAVE/MOVE and Motion v1 snapshots.**
   - `InterestManager` takes an optional filter `visible(observer, subject)`. It is applied only while at least one
     GM is hidden. Otherwise no call is made and views are built exactly as before.
   - Every toggle, and every party change while someone is hidden, calls `InvalidateViews()`. The next tick then
     rebuilds the views, which sends a real `S2C_PlayerLeave` on hide ON and a real `S2C_PlayerEnter` on hide OFF.
     Motion observers get the leave and a keyframe.
   - Both transitions are tested.
2. **Observer fan-out (`SendToSubjectAndObservers`).** This path covers damage, level-up, public PlayerUpdate,
   respawn and AOI chat. The views are asymmetric now, so recipients that cannot see the subject are skipped, and a
   hidden GM that sees the subject but is missing from the subject's view still gets the event.
3. **Identifiers in other packets.** `S2C_MonsterDie.killerId` and `S2C_ItemPickup.playerId` are sent as 0 to
   strangers when the actor is hidden. Other entities' bytes are unchanged.
4. **Party.**
   - Rosters, vitals and leadership are untouched: a hidden leader stays leader, and members still see it.
   - A stranger's invite to a hidden GM gets `InvalidTarget`, the same answer as for an unknown alias.
   - When a member leaves the party, they become a stranger and get a `PlayerLeave`.
5. **Monster aggro.** `MonsterManager::Targetable` is false for a hidden GM, so a monster that was hit by one drops
   it on its next AI step.

**Tests:** for 1 to 4 there is a triplet test: a normal observer excludes the GM, a GM observer includes it, and
Gina's PlayerMove bytes and snapshot entry bytes are compared with `memcmp` against a run with no hide. Aggro is
tested directly.

**Presence (fixed):** to non-GMs a hidden GM is offline: guild roster upserts (action 0) are dropped, a /hide ON
sends "left" (action 1) and a /hide OFF sends "online" to non-GM guildmates, `GuildInfo.masterId` is 0 when the
master is hidden, and the leaderboard a non-GM requests omits it. Tested in `RunPresence`.

**/hide is NOT full secrecy.** It removes the GM from world visibility and online presence for non-GMs, but the
identity and online status stay observable through the channels below.

**Not covered (hidden GM still detectable):**
- normal (non-`/`) chat from a hidden GM: the sender id and name reach the chat scope (legacy: whole map);
- whisper: the social service (Services/, not editable here) delivers to the hidden GM and its directory lookup
  is DB-based; the map server has no whisper "online" reply to change. A whisper FROM the GM reveals it;
- guild chat from the GM; guild join/leave notifications it triggers;
- party invites by name succeed only for members (strangers get InvalidTarget), but party members see it (by design);
- name lookups by `/summon` or `/kick` from other GMs (intended).

## --bind (player listener)
`MMOGameServer --bind a.b.c.d`: numeric IPv4 only (hostnames and IPv6 are refused, exit 2, before the listener
opens). The default (no flag) stays 0.0.0.0. `AsioNetworkManager::Initialize(port, bindAddress)` parses with
`make_address_v4` before the acceptor opens; `BoundAddress()` reports `local_endpoint()`. Legacy (WinSock):
`InetPtonA`. `GameServer::InitializeListener`: a transport or test fake without the two-arg Initialize REFUSES a
non-empty bind (checked in `gm_commands_tests`). `--gm-commands` without a loopback bind prints a loud WARNING.
Tests: `net_bind_tests` (real acceptor: local_endpoint 127.0.0.1, connect accepted as a session, default 0.0.0.0,
bad addresses refused) and `tcp_gm_commands` (runs the GM server with `--bind 127.0.0.1`; `--bind localhost` -> 2).

## Tests
- `gm_commands_tests` covers:
  - the gm_accounts store API on SQLite;
  - parsing;
  - permission and switch, with nothing relayed;
  - level 2 refused for level-1 GMs;
  - every command with edge cases (negative, overflow, unknown item/map/monster/name, announce over 200 bytes,
    invalid UTF-8);
  - god on and off;
  - persistence through save and reload;
  - the /hide triplets;
  - rate limiting;
  - one audit line per attempt;
  - lifecycle: cleared on logout and session reuse, revoke effective at the next login.
- `gmctl_cli_tests` covers exit codes and the `--offline` gate.
- `tcp_gm_commands` also checks that show is refused with Busy while a real `--gm-commands` server runs, while a
  separate process holds EX, and while a separate process holds SHARED (what a GM server holds); files unchanged.
- `gm_abort_startup_lock_order`: at the lock-release point both an in-process lock object and a SEPARATE
  `gmctl provision --offline` process (launched synchronously from the release hook) are refused with Busy; after
  AbortStartup the separate gmctl process succeeds.
- `tcp_gm_commands` runs end to end over loopback TCP: real server process, gmctl offline grant, `/money 1000`
  typed in chat, nothing relayed, gold persisted, audit present.

- **Network file systems (WSL /mnt/c is 9p/drvfs):** the deployment lock refuses them by design
  ("Unsupported: database on a network or cross-OS file system"); this stays, and there is no test bypass.
  `gmctl_cli_tests` and `tcp_gm_commands` first probe the lock with one real `gmctl show` on a scratch file in their
  work dir. Only when that prints the lock's network refusal do the lock-dependent cases print
  `NOT TESTED: <case> (network filesystem)` (gmctl provision/grant/revoke/show on a real file, the GM server phase,
  the EX/SHARED holder cases). The non-lock cases still run and must pass: argument errors and the `--offline` gate, a
  missing file never created, `--bind` refusals, the non-loopback WARNING. The test exits 0 only when those ran, and prints a
  summary line with the counts. Any other failure still fails. Windows (NTFS) is the authority for the lock cases:
  there both tests run every case, and nothing is NOT TESTED.

## Status (2026-12-12, final)
Rebased onto main e8ac13e and squashed into one commit. WSL Debug ASan/UBSan asio: full ctest -j1 114/114.
`gm_commands_tests` 275 checks, `net_bind_tests` 19, `gmctl_cli_tests` and `tcp_gm_commands` passed. The Windows
results (MSVC Debug, the full suite plus `pg_gm_store_tests` in an own `mmo_test_gm_*` schema) are in the commit
report.

## Not done
- **Cross-map /goto to an arbitrary point:** only via a configured portal's exit (see the table). The Started path
  needs portal capability and attested TLS ingress, so it is not exercised by `gm_commands_tests` (refusal only).
- **PostgreSQL accessors:** written, but not compiled or run in this WSL lane (no libpq here). The PG test status
  is in the report.
- **gmctl offline barrier for PostgreSQL:** see Writes.
- **Hidden-GM detection paths:** the ones listed above.
