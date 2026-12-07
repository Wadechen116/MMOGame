# MMOGame

An MMORPG server under active development, with an MFC/GDI regression client. The server architecture is independent of MFC: headless C++17, CMake, and interchangeable SQLite/PostgreSQL account, character and guild storage. The agreed migration plan is in [docs/DEVELOPMENT_PLAN.md](docs/DEVELOPMENT_PLAN.md).

The consolidated [project blueprint](docs/PROJECT_BLUEPRINT.md) records the architecture, interfaces, implementation status and rebuild instructions for future contributors and agents.

For the next session, start with the [shutdown/resume checkpoint](docs/RESUME_CHECKPOINT.md), including unfinished work, saved WIP and the last verification results.

This is a working prototype, not a completed commercial MMO or a verified Dekaron client-compatible server. Existing gameplay includes character creation, movement, monster combat, leveling, items, basic guild operations, and online-player rankings. Party/whisper routing, dungeon entry, guild invites/kicks, terrain collision, and production-scale operation are incomplete. Client keys 1–4 currently have no skill-send implementation.

Latest server verification (2026-12-07): Windows Asio full CTest **34/34** and Linux Asio full CTest **25/25** pass, with no skipped tests. Windows includes real PostgreSQL wire, restart, guild and failure-recovery TCP tests; Linux uses SQLite. Both include actual mTLS Registry dispatch with persistent SQLite, replica rules, transaction fencing and guild reconciliation. The MFC client and 1024×1024 player AOI checks have earlier verification baselines. See [docs/VERIFICATION.md](docs/VERIFICATION.md) for evidence and limits.

The distributed target is one authoritative world shared by all connection channels: monsters, ground items and rewards cannot diverge between servers. Region ownership, fenced leases, durable idempotent operations and replica recovery are being designed in [the service contract](docs/design/service-contract.md). Cross-PC world synchronization, HA, load-balanced services and cross-PC chat are not yet deployed or verified.

## Prototype systems

- **Character System**: 4 generic classes (Warrior, Mage, Archer, Assassin), with server skill definitions
- **Combat System**: Real-time monster combat with critical hits and skill casting
- **Leveling System**: EXP-based progression up to level 100 with stat growth
- **Item System**: Weapons, armor, potions, scrolls with rarity tiers (Common to Legendary)
- **Guild System**: Create/join/leave and guild chat; invites/kicks are incomplete
- **Leaderboard**: Online-player ranking by level and EXP
- **Chat System**: Normal and dedicated guild chat; party/whisper routing is incomplete
- **Monster AI**: Aggro, patrol, chase, and attack behaviors
- **Drop System**: Random item drops from defeated monsters

## Project Structure

```
MMOGame/
├── Shared/                    # Shared code between client and server
│   ├── GameTypes.h           # Enums and game types
│   ├── Protocol.h            # Network packet definitions
│   └── Constants.h           # Game constants
├── Server/                    # Game server
│   ├── Network/
│   │   └── NetworkManager.h  # TCP networking with async I/O
│   ├── Core/
│   │   ├── GameData.h        # Player, Monster, Guild, Item managers
│   │   └── GameServer.h      # Main server logic and packet handlers
│   └── main.cpp              # Server entry point
├── Client/                    # MFC game client
│   ├── Network/
│   │   └── NetworkClient.h   # TCP client networking
│   ├── Core/
│   │   ├── GameState.h       # Client-side game state
│   │   └── MMOGameApp.h/cpp  # MFC application entry
│   ├── View/
│   │   └── GameView.h/cpp    # Main game rendering view
│   ├── UI/
│   │   ├── LoginDialog       # Login/register screen
│   │   ├── CharacterCreateDialog
│   │   ├── ChatDialog
│   │   ├── InventoryDialog
│   │   ├── GuildDialog
│   │   └── LeaderboardDialog
│   └── resource.h            # Resource IDs
├── MMOGame.sln               # Visual Studio solution
├── Server/MMOGameServer.vcxproj
└── Client/MMOGameClient.vcxproj
```

## Building

### Server and tests

Windows: install Visual Studio C++ tools, Windows SDK, and the CMake tools component, then run `build_server.bat`. It discovers the installed Visual Studio and uses its bundled CMake; no MFC component is required for the server. Output: `build-cmake-win/Debug/MMOGameServer.exe`. This build also runs CTest.

Linux: build the full server with the portable Asio adapter and a C++17 compiler. OpenSSL development headers/libraries are required by the password backend. On Windows, select the same adapter with `-DMMO_NETWORK_BACKEND=asio`; the legacy Winsock adapter remains available for regression comparison.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DMMO_BUILD_SERVER=ON -DMMO_NETWORK_BACKEND=asio -DMMO_ENABLE_TCP_TESTS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

### PostgreSQL and isolated TCP tests

Configure with `-DMMO_WITH_POSTGRES=ON` and a native libpq SDK. The local Windows portable bundle is discovered under `third_party/pgsql`; it is not committed. The server accepts `--db game.db`, `--db sqlite:game.db`, or `--db "postgres:<keyword conninfo>"`. Supply passwords through libpq's environment or passfile. URI/password-bearing URLs are refused.

Enable `-DMMO_ENABLE_PG_TCP_TESTS=ON` to run `pg_tcp_server`, `pg_tcp_persistence`, `pg_tcp_guild` and `pg_tcp_durability`. Set `MMO_PG_CONNINFO` at test execution time, for example `host=127.0.0.1 port=55432 dbname=mmogame_test user=mmo`. Each Python test uses `psql` to create, verify and remove its own random schema. `--psql` or `MMO_PG_PSQL` can select the executable; Windows also discovers the portable bundle. No Python database package is required. Without connection configuration, PG tests report exit 77 / skipped.

The same scripts accept `--db-url postgres:` for manual PG runs. The dedicated `tests/pg_durability_smoke.py` exercises a real PG failure trigger, save retry and graceful shutdown with a live socket. The existing SQLite durability script remains available. CTest serializes both sets because they use port 19001.

The live server currently uses GameStore for account/character/guild data. WorldStore region authority and atomic rewards are independently tested foundations; they are still awaiting integration into live gameplay. Cross-PC world ownership and HA remain unfinished.

### MFC regression client

- Visual Studio with a compatible C++ toolset and Windows SDK
- MFC support installed

### Steps
1. Open `MMOGame.sln` in Visual Studio
2. Build Client project (the legacy solution defaults to v143; override the toolset if necessary)
3. Build the current server through CMake / `build_server.bat`
4. Run the CMake server executable
5. Run one or more Client executables

## Controls

| Key | Action |
|-----|--------|
| W/A/S/D or Arrow Keys | Move character |
| Left Click | Select target (monster/player) |
| Space | Attack selected target |
| 1-4 | Placeholder; skill-send input is not wired |

## Game Flow

1. **Login**: Enter server IP, username, password
2. **Create Character**: Choose name and class
3. **Explore**: Move around the map with WASD
4. **Combat**: Click monsters to target, press Space to attack
5. **Level Up**: Gain EXP from killing monsters
6. **Loot**: Server tracks unique dropped entities and validates pickup requests
7. **Equip**: Open inventory to equip gear
8. **Social**: Create/join guilds, chat with other players

## Network Architecture

- **Protocol**: Custom binary protocol with packet headers
- **Transport**: TCP sockets (Winsock2)
- **Server**: Game-thread nonblocking socket polling, separate accept thread; configured connection cap 1000, not a measured capacity claim
- **Client**: Background receive thread, main thread for rendering

## Server Details

- Port: 9000 (configurable in Constants.h)
- Configured connection cap: 1000; load testing pending
- Map size: 100x100 tiles
- Monster types: 7 (Slime, Goblin, Skeleton, Orc, Demon, Dragon, Boss)
- Respawn time: 5 seconds
- Item drop rate: 30%

## Client Details

- Framework: MFC (Microsoft Foundation Classes)
- Rendering: GDI (CDC)
- Viewport: 25x19 tiles
- Minimap: Real-time player/monster tracking
- UI: HP/MP bars, EXP bar, chat, inventory, guild, leaderboard
