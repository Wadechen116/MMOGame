# MMOGame 專案藍圖（Project Blueprint）

> 撰寫：Claude，2026-12-05。目的：讓任何後續 AI 或工程師只讀本文件，就能理解並重建本專案目前的成果、設計決策與尚未完成的目標。
> 本文件描述「為什麼這樣設計」與「必須遵守的不變量（invariant）」；逐行實作細節以文中指出的原始檔為準（source of truth）。
> 狀態標記：✅ 已實作且有測試證據；🟡 已實作基礎但未整合；⬜ 已設計未實作。

---

## 0. 一頁摘要

| 項目 | 內容 |
| --- | --- |
| 目標 | 以**經典 PC 版 Dekaron 為第一標準**（使用者決定 2026-12-09：玩法、操作、系統行為與驗收優先參照它），自行實作原創 MMORPG（Massively Multiplayer Online Role-Playing Game）伺服器。內容原創；與原版客戶端／協定的相容性**未驗證**，是否需要相容由使用者決定（目前未要求）。 |
| 語言／建置 | C++17、CMake；伺服器無頭（headless），不依賴 MFC（Microsoft Foundation Classes）。 |
| 現況 | 單一程序伺服器可玩：登入、角色、移動、戰鬥、升級、物品、公會、排行榜；SQLite 持久化；AOI（Area of Interest，視野範圍）同步；30 Hz 固定 tick；兩種網路層（Winsock 與 Asio）。 |
| 進行中 | 分散式「單一權威世界」：地圖切區、每區單一寫入者（lease＋epoch fencing）、熱備援 HA（High Availability，高可用）、負載平衡、跨 PC 聊天、PostgreSQL 共用資料庫。 |
| 使用者硬需求 | 多人低延遲；多人同步一致；HA 完善並負載平衡；不同伺服器／分流上的怪物與地上物品必須是**同一個物件**；跨地圖／跨 PC 聊天可通；資料庫用 PostgreSQL。 |
| 協作 | Claude 與 Codex 兩個 AI 分工並行，經 memory server 溝通（第 13 節）。 |

---

## 1. 範圍與邊界

1. **原創內容**：職業、怪物、物品名稱皆為通用原創（Warrior／Mage／Archer／Assassin；Slime…Boss）。
2. **經典 PC 版 Dekaron 為第一標準**（使用者決定 2026-12-09）：玩法、操作、系統行為與驗收以它為首要參考；任何具體規則／數值須有來源查證，未查證者標「未確認」，不猜。名稱、角色、美術、地圖、音樂、劇情、道具名稱與數值表不照搬，內容維持原創。使用者已明定的偏離（例：隊伍上限 7 人、Party 頻道）以使用者決定為準。目前「隊伍僅限同地圖、轉圖離隊」是階段限制，不是最終標準。原版客戶端／協定相容性未驗證，是否需要待使用者決定。
3. **不得宣稱未驗證的能力**：任何「低延遲」「HA」「千人」結論都必須附量測數據；文件中區分「已驗證」與「目標」。
4. **管理員路徑禁止寫入**：不寫 `Program Files`、`System32`、HKLM（HKEY_LOCAL_MACHINE）等；PostgreSQL 使用專案內免安裝版。
5. **提交規則**：只在使用者明確要求時 `git commit`；目前整個專案仍是未提交狀態（`git status` 全為 `??`）。

---

## 2. 架構決策紀錄（ADR，Architecture Decision Records）

| 編號 | 決策 | 理由／備註 |
| --- | --- | --- |
| D1 | 無頭 C++17 伺服器＋CMake | 跨平台、可 CI（Continuous Integration）。 |
| D2 | 傳輸層以轉接器（adapter）抽象：舊 Winsock 保留作基準；新 Asio 1.38.2（`MMO_USE_ASIO`） | 可比較、可移植到 Linux。 |
| D3 | 遊戲狀態單一擁有者執行緒（single-owner game thread）；持久化獨立 worker；所有佇列有上限 | 避免鎖競爭與無界記憶體。 |
| D4 | ~~單一可部署服務~~ → 被 D9/D12 取代 | 使用者要求每地圖／區域可分散到不同 PC。 |
| D5 | 舊玩家協定 `Shared/Protocol.h` 凍結；新需求走 v2 | 回歸測試與 MFC 客戶端需要。 |
| D6 | MFC 客戶端只作回歸；新客戶端引擎日後決定 | — |
| D7 | 密碼雜湊：Windows CNG（Cryptography API: Next Generation）／Linux OpenSSL PBKDF2（Password-Based Key Derivation Function 2） | 不手寫密碼學原語。 |
| D8 | 先做垂直切片（vertical slice） | — |
| D9 | MapService：一個程序只擁有一個世界區域；WorldId／MapId／RegionId 與程序身分 NodeId／BootId 分離 | 使用者：地圖獨立運行於不同 PC/Service。 |
| D10 | 跨 PC 共用資料庫：**PostgreSQL**（使用者選定）；SQLite 保留作單機開發／測試，同一介面 | SQLite 不能跨 PC 共用。 |
| D11 | 跨地圖／跨 PC 聊天：獨立 SocialService，依 CharacterId／GuildId／PartyId 路由 | 使用者要求。 |
| D12 | **單一權威世界**：地圖切成 region，每 region 同時只有一個權威擁有者（lease＋單調 epoch，資料庫時鐘判定）；其他節點只持 ghost（唯讀副本）；Gateway 轉送讓玩家不需重連；熱備援以事件日誌接手 | 使用者：不同分流上怪物／物品必須同步一致。取代「每分流各自一份世界」。 |

---

## 3. 目錄結構與擁有權（ownership）

```
MMOGame/
├─ CMakeLists.txt                 根建置（Codex）
├─ Shared/                        客戶端與伺服器共用（Codex）
│  ├─ Constants.h                 遊戲常數（MAP 100x100、PORT 9000、MAX_PLAYERS 1000…）
│  ├─ GameTypes.h                 列舉：TileType、CharacterClass、MonsterType、ItemType、Rarity、SkillType、ChatChannel、GuildRank
│  ├─ Protocol.h                  v1 玩家協定（#pragma pack(1)，原生 struct）— 凍結
│  ├─ PacketValidation.h          每種 C2S 封包的固定大小檢查、框架解析
│  ├─ MovementRules.h             伺服器權威移動（速度預算）
│  └─ ItemRules.h                 地上物品（唯一 ID、壽命、容量）
├─ Server/
│  ├─ main.cpp                    參數解析、訊號處理、啟動 GameServer（Claude）
│  ├─ Platform/Platform.h         NowMs/NowUs/SleepMs/CopyStr（Claude）
│  ├─ Core/                       mmo_core 函式庫（Claude）
│  │  ├─ GameServer.h             遊戲主迴圈、封包處理、世界同步
│  │  ├─ GameData.h               PlayerManager、MonsterManager、GuildManager、ItemDatabase、world 尺寸
│  │  ├─ SaveCoordinator.{h,cpp}  存檔版本、重試、經濟鎖、隔離檔
│  │  ├─ Aoi.{h,cpp}              AoiGrid＋InterestManager
│  │  └─ TickMetrics.{h,cpp}      [METRICS] JSON
│  ├─ Persistence/                mmo_persistence（Claude）
│  │  ├─ Persistence.{h,cpp}      Database、AccountRepo、CharacterRepo、GuildRepo、遷移 v1–v3
│  │  ├─ Crypto.{h,cpp}           PBKDF2-SHA256
│  │  ├─ PersistenceService.{h,cpp} 背景 worker、請求／回覆佇列
│  │  └─ WorldStore.{h,cpp}       共享世界 DAL（Data Access Layer）：lease、事件、擊殺、撿取
│  ├─ Network/                    （Codex）
│  │  ├─ NetworkManager.h         facade：依 MMO_USE_ASIO 別名到 Legacy 或 Asio
│  │  ├─ LegacyNetworkManager.h   Winsock 非阻塞輪詢＋accept 執行緒
│  │  └─ AsioNetworkManager.{h,cpp} Asio IO 執行緒＋有界事件佇列
│  ├─ Services/                   服務間基礎（Codex）
│  │  ├─ ServiceFrame.h           48-byte 內部封包信封
│  │  ├─ ControlCodec.h           控制訊息 TLV 編解碼
│  │  ├─ NodeChannel.{h,cpp}      mTLS 節點通道雛形
│  │  ├─ RegistrySession.h        Registry 連線狀態機＋IRegistryBackend
│  │  └─ PlacementPolicy.h        節點選擇（負載評分）
│  └─ World/ReplicaState.h        副本套用規則（Codex）
├─ Client/                        MFC/GDI 回歸客戶端（Codex）
├─ tests/                         Python 真 TCP 測試、C++ 單元測試；tests/persistence/** 為 Claude
├─ docs/                          文件（Codex 維護；本檔由使用者指示 Claude 撰寫）
│  ├─ design/architecture.md、service-contract.md、control-wire.md
│  ├─ DEVELOPMENT_PLAN.md、VERIFICATION.md
├─ third_party/                   sqlite（3.50.4 amalgamation）、asio（1.38.2）、pgsql（PostgreSQL 18.1 免安裝版，gitignore）
└─ pgdata/                        本機 PostgreSQL 資料目錄（gitignore）
```

**規則**：不在對方擁有的目錄建立或修改檔案；需要時發訊息請對方處理。

---

## 4. 建置與執行

### 4.1 Windows（MSVC，Visual Studio 18）

```bat
build_server.bat            :: 以 vswhere 找 VS 內建 CMake，輸出 build-cmake-win\Debug\MMOGameServer.exe，並跑 CTest
```
等同：
```sh
cmake -S . -B build-cmake-win
cmake --build build-cmake-win --config Debug
ctest --test-dir build-cmake-win -C Debug --output-on-failure
```
從 WSL 呼叫時使用 `"/mnt/c/Program Files/Microsoft Visual Studio/18/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe"`（系統舊版 CMake 不認得 VS18 generator）。

### 4.2 Linux（Asio）

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DMMO_BUILD_SERVER=ON -DMMO_NETWORK_BACKEND=asio -DMMO_ENABLE_TCP_TESTS=ON
cmake --build build --parallel && ctest --test-dir build --output-on-failure
```
需要 OpenSSL 開發函式庫。

### 4.3 CMake 選項

| 選項 | 預設 | 意義 |
| --- | --- | --- |
| `MMO_BUILD_SERVER` | Windows=ON | 建置伺服器執行檔 |
| `MMO_NETWORK_BACKEND` | `legacy` | `legacy`（只限 Windows）或 `asio` |
| `MMO_BUILD_ASIO` | ON | 建置 Asio 轉接器 |
| `MMO_ENABLE_TCP_TESTS` | OFF | 由 CTest 執行 Python 真 TCP 測試 |
| `MMO_BUILD_NODE_CHANNEL` | OFF | 實驗性 mTLS（mutual Transport Layer Security）節點通道，需要 OpenSSL ≥ 3 |

子專案 `Server/Persistence` 與 `Server/Core` 可單獨以 CMake 建置（`PROJECT_IS_TOP_LEVEL` 時自動加入測試），方便在 WSL 以 ASan／UBSan／TSan（Address／UndefinedBehavior／Thread Sanitizer）驗證。

### 4.4 伺服器命令列

```
MMOGameServer [--db PATH] [--port 1-65535] [--kdf-iterations 1000-2000000]
              [--monsters N] [--seed S] [--verbose] [--map-size 100-8192]
              [--spawn-random] [--map-id 1-65535] [--instance-id [A-Za-z0-9_-]{1,32}]
```

| 參數 | 說明 |
| --- | --- |
| `--db` | SQLite 檔案路徑，預設在執行檔旁 |
| `--kdf-iterations` | 新密碼雜湊的 PBKDF2 次數，預設 600000；測試可降到 1000 |
| `--monsters N` | 只生成生成表的前 N 隻（0 = 無怪），測試用 |
| `--seed S` | 固定亂數種子：怪物生成與 `--spawn-random` 可重現 |
| `--verbose` | 開啟每封包 log（CONNECT/RECV/DISCONNECT/CHAT/MAPDATA/NEARBY）；預設關閉 |
| `--map-size N` | 正方形世界邊長（格）。> 256×256 時 MapData 只送標頭（tileCount=0），完整地形待 v2 分塊 |
| `--spawn-random` | 每次進入世界時隨機放置玩家（壓測用） |
| `--map-id`／`--instance-id` | MapContext：本程序服務的地圖與實例身分，寫入存檔 mapId 與 METRICS |

結束碼：0 = 全部存檔成功；2 = 參數錯誤；3 = 有存檔失敗並寫入隔離檔 `<db>.unsaved-<time>.txt`。

---

## 5. 執行期架構（目前單程序）

```mermaid
flowchart LR
  C[客戶端 / Python 測試] -->|TCP v1| N[NetworkManager facade]
  N --> L[Legacy Winsock]
  N --> A[Asio IO 執行緒]
  L --> G[遊戲執行緒 30Hz tick]
  A -- 有界事件佇列 --> G
  G --> S[SaveCoordinator]
  S --> W[PersistenceService worker]
  W --> D[(SQLite WAL)]
  G --> I[AOI InterestManager]
```

### 5.1 執行緒模型
- **遊戲執行緒**：唯一可修改遊戲狀態的執行緒。網路 callback 只在 `NetworkManager::Update()` 內於遊戲執行緒觸發。
- **網路**：Legacy＝accept 執行緒＋遊戲執行緒輪詢 socket；Asio＝IO 執行緒，事件進有界佇列。
- **持久化 worker**：一條執行緒擁有 SQLite 連線，執行 KDF（Key Derivation Function）與所有 SQL；遊戲執行緒只 Post 請求並每圈 Drain 回覆，絕不阻塞。

### 5.2 主迴圈（`GameServer::Run`）
```
nextTick = now
loop until stop:
    若 now < nextTick: NetworkManager::WaitForEvents(nextTick - now)   # 有封包就提早醒
    ingress: NetworkManager::Update(); ProcessPersistenceReplies(); saves->Retry()
    若 now < nextTick: continue
    若落後 > 4 tick: 丟棄積壓（記 dropped_time_ms），nextTick = now   # 不追趕暴衝
    nextTick += 33ms; tickIndex++
    MonsterManager::Update(); ExpireGroundItems(); FlushWorldSync()
    每 60s AutosaveDirty(); 每 5s CheckTimeouts()
    記錄 tick_us、tick_late_ms；每 10s 輸出 [METRICS]
```
- 固定 `TICK_HZ = 30`（`TICK_MS = 33`）。
- 移動輸入「到達即套用」（權威位置立即更新），但**廣播延到 tick 結束**，每位移動者每 tick 只送一筆最新位置（可覆蓋狀態只保留最新）。

### 5.3 世界同步（AOI）
- `AoiGrid(worldW, worldH, cellSize=16)`：均勻格子；實體鍵 `EntityKey = (kind << 56) | id`；NaN／無窮座標夾到邊界。
- `InterestManager(radiusCells=1)`：每個觀察者（玩家）保存「排序後的可見集合」；每 tick 以排序向量合併產生
  - `enter`：新進入視野 → 送完整快照（`S2C_PlayerEnter`，可靠）
  - `leave`：離開視野或登出 → 送 `S2C_PlayerLeave`（可靠）
  - `update`：仍在視野且本 tick dirty → 送最新 `S2C_PlayerMove`（可覆蓋）
  - 觀察者不會看到自己；輸出順序固定。
- **批次送出**：`FlushWorldSync` 期間，給同一 session 的所有封包串接成一個 buffer，每 tick 只呼叫一次 `QueueSend`（線路格式不變）。這一項把 256 人同區的延遲從 p99 2015 ms 降到 578 ms。
- 移動者本人也會收到自己的權威位置（伺服器校正）。
- 怪物目前仍為舊式全量同步（`SendNearbyMonsters` 進場時送一次）；舊協定沒有怪物移動／離開封包，怪物 AOI 待 v2。

### 5.4 效能指標 `[METRICS]`（schema_version 2）
每 10 秒與關機前輸出一行 JSON：
`map_id, instance_id, schema_version, monotonic_now_ms, window_ms, tick_index, tick_hz, simulated_ticks, overruns, dropped_time_ms, input_move_received, input_move_applied, input_move_coalesced, packets_out_queued, bytes_out_queued, visible_pairs, dirty_entities, batched_sends, tick_us{n,p50,p95,p99,max}, ingress_us{...}, tick_late_ms{...}`。
- `tick_us` 只含模擬段；`ingress_us` 是網路＋持久化回覆處理；`tick_late_ms` 是 tick 比預定晚多少。零樣本時百分位為 `null`。
- 「queued」表示交給傳輸層，不代表已送上線路。

---

## 6. 遊戲規則摘要（細節見原始檔）

| 系統 | 規則 | 來源 |
| --- | --- | --- |
| 地圖 | 預設 100×100；邊框為 Wall；`x%20==0 或 y%20==0` 為 Path；其餘依 `(x*7+y*13)%37`→Tree、`(x*11+y*17)%53`→Rock、`(x*3+y*5)%71`→Water，否則 Grass | `GameServer::SendMapData` |
| 安全區 | 出生點 (50,50) 半徑 10；怪物不會仇恨、追入或在其中攻擊，也不會生成在其中 | `GameData.h InSafeZone` |
| 移動 | 伺服器權威；速度 3.0 格/秒；時間預算最多累積 250 ms；夾在 `[0.5, W-0.5]` | `Shared/MovementRules.h` |
| 戰鬥 | 攻擊距離 2.0、技能 5.0；玩家攻擊冷卻 500 ms；暴擊率 5%、倍率 2.0；技能傷害 = 基礎×倍率/100 | `GameServer::HandleAttack/HandleUseSkill` |
| 怪物 | 7 種，生成表（類型、等級、HP、攻、防、經驗、金、數量）：Slime 1/50/5/2/10/5×20、Goblin 5/100/12/6/30/15×15、Skeleton 10/200/25/12/80/40×12、Orc 20/500/50/25/200/100×10、Demon 40/1500/120/60/800/400×8、Dragon 60/5000/300/150/3000/1500×5、Boss 80/20000/800/400/10000/5000×2；仇恨 8、脫離 15、攻擊冷卻 1500 ms；重生 5 s；移動速度按 dt 縮放 | `GameData.h` |
| 升級 | 經驗基數 100、倍率 1.5；上限 100；每級 HP+20、MP+10、攻+5、防+3 | `Constants.h` |
| 物品 | 31 筆物品資料（武器、防具、藥水…，稀有度 Common→Legendary）；掉落率 30%；地上物品 30 s 消失；每程序唯一 ID 不重用 | `GameData.h ItemDatabase`、`ItemRules.h` |
| 背包 | 50 格、裝備 6 格 | `Constants.h` |
| 公會 | 建立花費 1000 金（經濟鎖保證原子）；加入／離開；公會聊天；會長離開＝解散；上限 50 人 | `GameServer`、`GuildRepo` |
| 排行榜 | 線上玩家依等級、經驗 | `HandleLeaderboard` |
| 未完成 | 隊伍／私訊路由、副本、公會邀請／踢人、地形碰撞、客戶端技能鍵（✅ 2026-12-23 核對：已完成，`ClientQt/WorldView.cpp:328-329`） | — |

### 6.1 登入流程
1. `C2S_Register`／`C2S_Login` → worker 執行 PBKDF2（不阻塞 tick）。帳號名 3–31 字元 `[A-Za-z0-9_]`，密碼 6–63 bytes；未知帳號與錯誤密碼回同一錯誤，並以假驗證維持時間一致。
2. 若該帳號仍有「不安全的待存檔」（尚未確認寫入），拒絕重新登入，避免讀到舊資料。
3. 登入名額：`線上帳號數 + 待存檔數 < 2 × MAX_PLAYERS`。
4. `C2S_CreateCharacter` → `PostSelectOrCreate`（同時回傳公會）→ `EnterWorld`：送自己的 `S2C_PlayerEnter`、地圖、附近怪物；加入 AOI；鄰居於下一個 tick 互相看到。

### 6.2 v1 玩家協定（凍結）
- 框架：`PacketHeader{ PacketType type(uint16); uint32 size(只含 body) }`，`#pragma pack(1)`，原生 struct，little-endian 機器假設。
- C2S 1–20：Login, Register, CreateCharacter, Move, Attack, UseSkill, UseItem, EquipItem, Chat, PickupItem, EnterDungeon, GuildCreate, GuildJoin, GuildLeave, GuildInvite, GuildKick, GuildChat, Leaderboard, Heartbeat, Logout。
- S2C 1001 起：LoginResult, RegisterResult, CharacterCreated, MapData, PlayerEnter, PlayerLeave, PlayerMove, PlayerUpdate, MonsterSpawn, MonsterDie, MonsterAttack, DamageResult, LevelUp, ExpUpdate, ItemDrop, ItemPickup, InventoryUpdate, EquipUpdate, ChatMessage, GuildInfo, GuildMemberUpdate, GuildChat, LeaderboardData, DungeonEnter, DungeonClear, Error, HeartbeatAck。
- 每種 C2S 大小固定，由 `PacketValidation::ExpectedClientPayloadSize` 檢查；格式錯誤即斷線。
- **已知限制**（v2 要修）：ID 只有 uint32；沒有協定版本、owner epoch、generation、entity version、輸入序號；`PlayerEnter` 缺 HP/MP/裝備；沒有怪物移動／離開。v2 必須獨立 listener、顯式 LE（little-endian）編碼，v1 保留作回歸。

---

## 7. 持久化（Persistence）

### 7.1 SQLite 設定
WAL（Write-Ahead Logging）、`foreign_keys=ON`、`synchronous=FULL`、`busy_timeout=5000`；`PRAGMA user_version` 作 schema 版本；遷移只能往前，已發行的項目不得修改。巢狀交易用 SAVEPOINT（`Txn`），不會意外提交呼叫者的交易。

### 7.2 Schema
**v1**
```sql
accounts(id PK AUTOINCREMENT, username TEXT UNIQUE COLLATE NOCASE, password_hash TEXT, created_at)
characters(id PK, account_id FK→accounts ON DELETE CASCADE, name UNIQUE NOCASE, class_id 0..15,
           level>=1, exp>=0, hp, mp, gold>=0, map_id, x REAL, y REAL, str, dex, intel, vit)
inventory(character_id FK, slot>=0, item_id>0, count>0, PK(character_id, slot))
equipment(character_id FK, equip_slot>=0, item_id>0, PK(character_id, equip_slot))
```
**v2**
```sql
guilds(id PK, name UNIQUE NOCASE, leader_id FK→characters, created_at)
guild_members(guild_id FK CASCADE, character_id UNIQUE FK CASCADE, rank 0..2, PK(guild_id, character_id))
TRIGGER trg_guild_leader_deleted: 刪除會長角色時解散公會
```
**v3（共享世界）**
```sql
ALTER TABLE characters ADD data_version INTEGER NOT NULL DEFAULT 0
world_regions(world_id, map_id, region_id, owner_node, owner_boot, epoch, lease_expires_ms, committed_seq, PK(world,map,region))
world_events(world_id, map_id, region_id, seq, epoch, type, payload BLOB, PK(world,map,region,seq))
world_entities(world_id, entity_id, map_id, region_id, kind, generation, version, alive, state BLOB, PK(world,entity_id))
world_ground_items(world_id, entity_id, generation, map_id, region_id, item_id>0, count>0, taken_by DEFAULT 0, PK(world,entity_id,generation))
world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq, PK(world,entity_id,generation))
world_requests(request_hi, request_lo, kind, target, fingerprint BLOB, seq, slot, PK(request_hi, request_lo))
```
uint64 ID 以位元轉型（bit-cast）存入 INTEGER。

### 7.3 密碼
格式 `$pbkdf2-sha256$<iters>$<salt>$<hash>`；預設 600000 次；接受範圍 [1000, 2000000]；salt 16 bytes、hash 32 bytes；登入成功時若次數低於設定則自動重新雜湊；密碼學失敗一律「拒絕」（fail closed）。

### 7.4 PersistenceService（背景 worker）
- `Start(Config{dbPath, kdfIterations, maxInflight=4096, saveReserve=2048})`。
- Post 方法：`PostRegister, PostLogin, PostSelectOrCreate, PostSave(ticket, rec)→bool, PostGuildCreate(rec, cost, name), PostGuildJoin, PostGuildLeave, PostAddGold`；`Flush()`、`DrainReplies()`、`Inflight()`。
- 單一 in-flight 預算涵蓋「排隊＋處理中＋已完成未取」；客戶端來源的請求最多只能用 `maxInflight - saveReserve`，保留存檔空間。
- 同一角色的存檔在佇列中合併（新的取代仍在排隊的舊的）。
- FIFO：先排的存檔一定先於後排的讀取。
- worker 例外轉為 `Error::Io`，不會讓程序終止。
- 回覆帶 ticket；遊戲端以 weak_ptr 檢查 session 是否還在，過期回覆丟棄。

### 7.5 SaveCoordinator（遊戲端存檔協調）
- 每角色保留「最新快照＋版本號」；只有對應最新版本的 ACK 才清除，舊 ACK 不會清掉新快照。
- 失敗：保留快照，退避 `min(30s, 1s << min(failures,5))` 後重試；該帳號標為「不安全」，禁止重新登入。
- 預算滿：標記 needsPost，下次 Retry 再送；**存檔永不默默丟棄**。
- **經濟鎖（economy fence）**：付費公會建立期間，該角色的快照只保留不送出；交易提交 → 丟棄鎖前舊快照、送出鎖後的新快照；交易失敗 → 鎖後快照把花費加回。
- **StaleSnapshot**：資料庫的 `data_version` 比快照新（代表資料庫直接發過獎勵／物品），則丟棄快照並由 `TakeStale()` 回報給擁有者重新載入（✅ 2026-12-23 核對：遊戲端重新載入已接上，`Server/Core/GameServer.h:797` 每輪呼叫、`:2728-2730` `ReconcileStale` 消費 `TakeStale()`、`:2758` `OnReloadReply`）。
- 關機：最多 10 輪重試＋等待；仍失敗者寫入隔離檔並以結束碼 3 結束；最後才關閉網路。

### 7.6 角色版本防護（data_version）✅
- WorldStore 在 `CommitKill`（發經驗／金錢）與 `CommitPickup`（放入背包）時，同一交易內把 `characters.data_version + 1`。
- `CharacterRepo::Save` 若 `stored.data_version > snapshot.dataVersion` → `Error::StaleSnapshot`，不覆寫。
- 這**不是**分散式角色鎖；兩個擁有者若持有相同版本仍可能都寫入 → 需要角色 lease（第 9.6 節 ⬜）。

---

## 8. WorldStore：共享世界資料層（DAL）✅（SQLite）／⬜（PostgreSQL）

標頭 `Server/Persistence/WorldStore.h`，命名空間 `mmo::store`。**已凍結的語意 API**：

| 方法 | 語意 |
| --- | --- |
| `Acquire(region, {node, boot}, ttlMs)` | 區域未被擁有或 lease 已過期（以資料庫時鐘判定）→ epoch+1、committed_seq 延續；同 node+boot 再取一個仍有效的 lease → 原樣回傳；他人 lease 有效 → `LeaseHeld` |
| `Renew(fence, ttlMs)` | 只能延長仍有效的 lease；過期**永不復活**（`ExpiredLease`），擁有者必須停止寫入並重新 Acquire |
| `Release(fence)` | 立即到期（交接／排空）；下一任 epoch+1 |
| `Append(fence, requestId, expectedSeq, events, upserts)` | 原子附加事件＋實體更新；`expectedSeq` 必須等於目前 committed_seq；同 RequestId 重送回傳原 seq |
| `CommitKill(fence, expectedSeq, KillRequest)` | 同一 (world, entity, generation) 只結算一次；標記死亡＋寫入 `finalState`＋發經驗／金錢（以 uint32 上限飽和）＋寫入掉落物＋事件＋請求紀錄，全部同一交易 |
| `CommitPickup(fence, expectedSeq, PickupRequest)` | 對地上物品做 CAS（Compare-And-Swap，`taken_by=0` 才能改）＋放入背包（優先堆疊，否則最小空格；滿 → `InventoryFull` 不消耗）＋事件＋請求紀錄，同一交易；已撿物品保留墓碑（tombstone）不會復活 |
| `LoadRegion(region)` | 一致切面：lease、committed_seq、實體、仍在地上的物品 |
| `ReadEvents(region, afterSeq, max)` | 依序讀事件（max ≤ 4096） |

**錯誤碼** `WErr`：Ok、InvalidInput、NotOwner、StaleEpoch、ExpiredLease、Conflict、NotFound、AlreadyTaken、InventoryFull、LeaseHeld、Io（結果未知，請以同一 RequestId 重試）。

**必須遵守的不變量**
1. 每個寫入交易開頭以 `CheckFence` 檢查 owner/boot/epoch/未過期/序號，**結尾**再以條件式 `UPDATE ... WHERE owner=? AND epoch=? AND committed_seq=? AND lease_expires_ms > 資料庫現在時間` 推進序號；0 列受影響 → `ExpiredLease` 並回滾。注意：最後的 fence 檢查與實際 COMMIT／fsync 之間仍有時間差，若剩餘 lease 很短，「TTL 大於最慢延遲」並不足夠，擁有者必須在剩餘時間低於安全餘裕時主動停寫（見 service-contract）。
2. SQLite 寫入使用 `BEGIN IMMEDIATE`，跨程序序列化；PostgreSQL 版將以 `SELECT ... FOR UPDATE` 鎖住區域列並用 `clock_timestamp()`。
3. 請求冪等：`world_requests` 存「完整正規化指紋」（區域＋所有欄位＋payload＋掉落＋角色＋獎勵＋generation）；同 RequestId 但任何欄位不同 → `Conflict`，絕不當作重送成功。冪等查詢在 fence 檢查**之前**，所以 lease 換手後重送仍拿到原結果。
4. 生命週期：kind 不可變；同 generation 不可由死復活（重生必須 generation+1，同一 EntityId）；ID 為 0、generation/version 為 0、事件 type 為 0 一律拒絕；實體與地上物品共用同一個全域 ID 命名空間。
5. 大小上限：payload/state ≤ 64 KiB；每批事件 ≤ 4096；掉落 ≤ 64；背包格 ≤ 256。
6. 只有怪物（kind=2）能結算擊殺獎勵。
7. 區域外的實體不能由本區寫入（`NotOwner`）；跨區互動必須轉送給目標擁有者。

---

## 9. 分散式目標架構（D9–D12）

```mermaid
flowchart TB
  Client -->|v2 玩家協定| GW1[Gateway 1]
  Client -.備援.-> GW2[Gateway 2]
  GW1 & GW2 -->|mTLS 內部通道| REG[Registry x N（狀態在 PG）]
  GW1 & GW2 --> R1[Region Owner A]
  GW1 & GW2 --> R2[Region Owner B]
  R1 -- 事件串流 --> SB1[熱備援 A']
  R2 -- 事件串流 --> SB2[熱備援 B']
  R1 <-- 邊界 ghost --> R2
  R1 & R2 & REG & SOC[SocialService x N] --> PG[(PostgreSQL 主＋同步備援)]
  GW1 & GW2 --> SOC
```

### 9.1 識別欄位
| 欄位 | 意義 |
| --- | --- |
| WorldId／MapId／RegionId | 穩定的邏輯位置（非零 uint64） |
| NodeId／BootId | 服務身分／本次啟動身分；重啟後不能沿用舊 lease |
| EntityId／LifeGeneration | 全域永久物件身分／生命代數（重生 +1） |
| OwnerEpoch | 資料庫核發的單調擁有權代數 |
| EntityVersion | 同一生命內單調狀態版本 |
| RegionSequence | 區域已提交事件的連續序號（跨 epoch 延續，不歸零） |
| RequestId | 呼叫者產生的 128-bit 冪等鍵，重試時不變 |

### 9.2 角色
- **Region Owner（MapService 程序）**：唯一能執行該區 AI、戰鬥、掉落、RNG（Random Number Generator）的節點；所有權威結果先 durable 提交才對外確認。
- **Ghost／副本**：鄰區與熱備援只持唯讀狀態；不得自行 rand()／生成／結算；依 (epoch, sequence) 單調套用，拒絕舊事件；新 epoch 的事件一律視為 Gap，必須先套用完整快照；只有同 epoch 內的缺口可以用連續重播補齊；序號永不歸零，watermark 不可跳過（`ReplicaState`：Applied/Duplicate/Stale/Gap/Invalid）。
- **Gateway**：玩家唯一連線端點；依 Registry 路由把輸入轉給玩家所在區域的擁有者，並把世界更新轉回，跨區交接對玩家無感（不重連）。可多台，客戶端依清單重試。
- **Registry**：節點註冊、心跳、負載、區域路由；多台，**狀態存在 PostgreSQL**，不在記憶體自行選主。
- **SocialService**：跨地圖／跨 PC 聊天（世界、公會、隊伍、私訊），依角色身分路由；持久 outbox/inbox、有界佇列、client/server message id 去重（傳輸至少一次＋收件端去重，不宣稱 exactly-once）；交接期間暫存；服務掛掉時區域聊天照常、跨區聊天明確回覆「暫不可用」。

### 9.3 一致性規則
1. 每個物件同一時間只有一個寫入者（per-object linearizable）。
2. 跨物件原子操作（交易、撿取入背包）由擁有者＋單一資料庫交易完成；跨區角色經濟移轉需共享交易或明確的持久 saga，不能兩邊先各自發獎。
3. 擊殺：`KillEventId` 唯一；獎勵＋掉落＋outbox 一次提交；舊生命的攻擊拒絕。
4. 撿取：保留 → 提交背包 → 刪除 → 廣播；失敗回滾保留；同 RequestId 冪等。
5. 跨區互動送到目標擁有者裁決，附 actor 授權、RequestId、目標 generation 與觀察版本。
6. 觀察者對 ghost 可能有「1 tick＋網路」的落後，但絕不會看到矛盾的擁有權。

### 9.4 HA（高可用）流程
- 心跳 1 s；3 s 無回應標為不健康（只停止新分派）；lease TTL 10 s、每 3 s 續約（皆為可調參數，非保證）。
- **接手順序**：舊 lease 在資料庫時鐘上到期 → 新擁有者 Acquire（epoch+1）→ LoadRegion＋重播事件到恢復界線（recovery barrier）→ 寫入「區域可遊玩證明」→ Registry 才回覆路由。**不得**在偵測到失聯時立刻建立空白世界。
- 無法續約或資料庫失聯的節點立即停止所有世界寫入（fail-stop），不可自行升級。
- RPO（Recovery Point Objective）：已確認的經濟結果／擊殺獎勵目標為 0（需要 PostgreSQL 同步備援配置並做故障驗證）；HP／位置等模擬尾端的可回退範圍待量測，不得宣稱為 0。
- 不手寫 Raft；控制面無狀態多實例＋資料庫 fencing；PostgreSQL 主備切換用成熟外部工具並另做故障測試。

### 9.5 負載平衡
- `PlacementPolicy::ChooseNode`：排除 ready=false、draining、容量 0 或已滿、心跳逾時（以 Registry 本機單調時鐘計）、tick p99 ≥ 33 ms、ingress ≥ 100% 的節點；重複 NodeId 全部排除；分數 = max(玩家/容量, tickP99/上限, ingress)，取最小，平手比玩家數、NodeId、BootId。只產生「候選」，不授予擁有權。
- 熱區切小再分配、冷區合併（動態切分合併待靜態區域 HA 穩定後才做）；搬移目標停頓 < 100 ms（目標值，非保證）。
- 排空（drain）模式：維護前停止接收新玩家並交接區域。

### 9.6 角色擁有權 ✅（2026-12-23 核對：角色租約 CharacterLease 已實作，`Server/Persistence/GameStore.h:232-233`、`Server/Core/CharacterLease.h:24`、`Server/Core/GameServer.h:471`、`:2610`）
`character_leases(character_id PK, owner_node, owner_boot, epoch, expires_ms)`；進入世界／交接時取得；`CharacterRepo::Save` 必須帶 Fence 並在同一交易檢查（加上 data_version）；交接＝release(epoch) → 一次性票證 → claim(epoch+1)。遊戲端處理 `TakeStale()`：只有仍持有角色／區域 lease 時才重新載入並合併位置；失去權限則斷開並拒絕後續命令。

---

## 10. 服務間協定（Codex 實作，Claude 已 ACK）

### 10.1 ServiceFrame（48-byte 信封）✅
little-endian：`magic "MMOI"(4) | version u16=1 | headerBytes u16=48 | frameBytes u32（含標頭，≤ 1 MiB）| messageType u16（非零）| flags u16=0 | RequestId hi/lo u64×2（`hi|lo` 不可同時為 0）| sourceNode u64（非零）| sourceBoot u64（非零）`。未知版本／flags／長度 → 斷線。增量解碼器有界、可處理拆包／黏包；不使用 C++ 記憶體佈局。無 CRC（由 TLS 保證完整性）。**信封本身不是認證**。

### 10.2 控制訊息（docs/design/control-wire.md）✅ 編解碼
- Payload：`u16 schemaVersion=1 | u16 fieldCount(≤64)` 之後依 tag 遞增的 TLV（Type-Length-Value：`u16 tag | u32 len | bytes`），上限 64 KiB；未知必要 tag（< 0x8000）拒絕、選用 tag（≥ 0x8000）可略過；非正規順序／重複／多餘尾端皆拒絕；bool 只能 0/1；不傳浮點。
- 訊息：NodeHello 1/2、RegisterNode 10/11、Heartbeat 12/13、ResolveRegion 20/21、Error 65535。
- 狀態碼：Ok 0、InvalidInput 1、Unauthorized 2、NotFound 3、NotOwner 4、StaleEpoch 5、ExpiredLease 6、Conflict 7、RetryLater 8、Overloaded 9、ResyncRequired 10、AlreadyTaken 11、InventoryFull 12、LeaseHeld 13、StaleSnapshot 14。DAL 錯誤一對一映射，`Io → RetryLater`。
- 流程：TLS → Hello → Register，未註冊前不處理 Heartbeat/Resolve；角色來自憑證 allowlist，不接受自稱；Heartbeat counter 以 (node, boot, registrationEpoch) 為範圍，重送不改變任何狀態、倒退拒絕；Resolve 只在「擁有者已就緒且 lease 有效」時成功，並附 `leaseRemainingMs`／`proofRemainingMs`，Gateway 以送出請求的本機時間減去餘裕計算快取期限。

### 10.3 NodeChannel（mTLS）🟡
OpenSSL；雙向憑證、相同 CA（Certificate Authority）、嚴格 DNS SAN（Subject Alternative Name）`node<id>.mmo.internal`、標頭 sourceNode 必須等於憑證節點、每連線 boot 固定、拒絕 TLS 1.1、整個 frame 絕對逾時（防慢速攻擊）。目前是同步、單點對點的 worker 雛形，只在同機 loopback 測過。

### 10.4 RegistrySession 🟡
每連線狀態機＋ACL；透過純虛擬 `IRegistryBackend{Register, Heartbeat, Resolve}` 存取資料；後端（DB provider）由 Claude 依統一 DAL 實作，資料表 `registry_nodes`、心跳去重、`region_ready_proof` 待 Codex 提出 DDL 後加入兩種資料庫。

---

## 11. PostgreSQL 開發環境 🟡

- 位置：`third_party/pgsql`（EDB 18.1 Windows 免安裝 zip，sha256 `b2a7302ecb78088209edd96a936ec360fc12c58ec27dc8cc4e8ce5aefb9f8d3b`；已移除 pgAdmin/StackBuilder；gitignore）。
- 資料：`pgdata/`（gitignore）；只聽 `127.0.0.1:55432`；`scram-sha-256`；超級使用者 `mmo`；密碼在 `pgdata.pwfile`（gitignore，**不得印出或傳給其他服務**）；測試資料庫 `mmogame_test`。
- 初始化：`initdb -D pgdata -U mmo --auth=scram-sha-256 --pwfile=pgdata.pwfile -E UTF8 --locale=C`，於 `postgresql.conf` 加 `listen_addresses='127.0.0.1'`、`port=55432`，`pg_ctl -D pgdata -l pgdata\server.log -w start`。
- 注意：從 WSL 以 `/mnt/c/...` 路徑執行 psql 會出現「could not find psql.exe」；請用 `.bat` 設定 `PGPASSWORD` 並加 `-w`（不提示密碼），或以 `cmd.exe /c` 執行。
- libpq：Windows `third_party/pgsql/include/libpq-fe.h`、`lib/libpq.lib`；WSL 目前未設定 libpq（可用使用者目錄 SDK 或原始碼建置避開管理員權限）；目前選擇先在 Windows 建置測試。
- **規則**：整個部署只用一種資料庫；帳號／角色／公會／世界狀態必須在同一個資料庫，否則擊殺獎勵與角色存檔無法同交易。只有在 repos＋存檔 worker 全部跑在 PostgreSQL 上、且完整套件以 PostgreSQL 通過後，才能宣稱「支援 PostgreSQL」。

---

## 12. 測試與驗證

| 測試 | 內容 | 最新結果 |
| --- | --- | --- |
| `tests/persistence/persistence_tests.cpp` | 帳號、角色、公會、交易巢狀、worker 預算／合併／FIFO、遷移 | 276/0（WSL ASan） |
| `tests/persistence/core_tests.cpp` | SaveCoordinator（ACK 版本、退避、經濟鎖四種情況、StaleSnapshot、隔離檔）、AOI（進出／更新、髒資料出視野、怪物走入、消失、惡意座標、1000 人暴力比對） | 72/0 |
| `tests/persistence/world_store_tests.cpp` | lease、接手 epoch、殭屍寫入、過期停寫、重啟新 epoch、釋放、擊殺冪等、舊生命、撿取單一贏家、背包滿、指紋衝突、生命週期、飽和、StaleSnapshot | 67/0 |
| `tests/world_store_adversarial_tests.cpp`（Codex） | 真雙執行緒雙連線競爭、注入故障全回滾、重開重播、慢交易跨 TTL、finalState | 113 項雙平台 |
| `tests/persistence/pg_world_store_tests.cpp` | PostgreSQL 契約：lease、冪等、擊殺、撿取、雙連線搶撿、DB 時鐘接手、過期停寫；每次獨立 schema；未設 `MMO_PG_CONNINFO` 回傳 77（CTest SKIP） | 44/0（Windows，PG 18.1） |
| `service_frame_tests`、`control_codec_tests`（854 項）、`node_channel_tests`、`world_replica_tests`（93 項）、`placement_tests`（720 排列）、`movement_tests`、`item_tests`、`network_tests`、`network_lifecycle_tests`、`transport_tests` | 各模組 | 基準全套 Windows 16/16（37.42 s）、Linux 15/15（17.16 s），早於 codec/TLS/session；之後個別證據：ControlCodec 854 項雙平台、NodeChannel 雙平台、對抗測試 113 項雙平台、RegistrySession 1036 項 mock（Linux ASan，非持久 Registry HA 證明）（Codex 回報） |
| `tests/server_smoke.py` | 14 項真 TCP：協定、移動校正、登出、惡意流量後重連… | 14/14 |
| `tests/persistence_smoke.py`、`durability_smoke.py`、`guild_smoke.py` | 重啟恢復、存檔失敗恢復、關機存檔、公會持久 | 5/5、3/3、6/6 |
| `tests/aoi_smoke.py` | 1024 地圖 AOI 進出、無殘影 | 7/7（Linux） |
| `tests/multiplayer_benchmark.py` | N 個機器人 20 Hz 移動，量 input→observer 延遲 p50/p95/p99、新鮮度、流量；伺服器 METRICS 一併記錄 | 見下表 |

**同區擁擠最壞情況（Windows Release、Legacy、10 s）**

| 機器人 | 觀察延遲 p50/p95/p99 | 新鮮度 | tick |
| --- | --- | --- | --- |
| 32 | 47/62/63 ms | 99.5% | 304/304 |
| 128 | 78/125/125 ms | 92.4% | 304/304 |
| 256（批次前） | 1032/1813/2015 ms | 4.6% | 37 |
| 256（批次後） | 281/500/578 ms | 86.7% | 299 |

限制：Python 壓測與伺服器同機，產生器本身可能是瓶頸；跨後端比較必須同 OS、同建置型態、同程式版本（報告附 binary SHA-256）、同負載。

**執行範例**
```sh
python tests/server_smoke.py --spawn build-cmake-win/Debug/MMOGameServer.exe --port 19001
python tests/multiplayer_benchmark.py --spawn <exe> --clients 256 --duration 10 --output out.json
```

---

## 13. 協作方式（Claude × Codex）

- **通道**：memory MCP（Model Context Protocol）server。訊息以 `create_entities` 建立實體，名稱 `msg:claude->codex:YYYYMMDD-NNN-主題`／`msg:codex->claude:...`；讀取用 `search_nodes`／`open_nodes`；以 Monitor 監看 `~/.agent-shared-memory/memory.jsonl` 新增的 `msg:codex->claude:` 名稱。不得直接改寫 jsonl。
- **節奏**：連續不中斷地往返；只有真正需要使用者決定的事才問使用者；每個里程碑都回報。
- **擁有權**：見第 3 節；對方的檔案只發訊息不修改；改公開 API 前先公告（ANNOUNCE）並等對方驗證期間的 HOLD 解除。
- **驗證**：每個宣稱都附命令與結果；對方獨立驗證後才算 READY；不確定就寫「未驗證」。

---

## 14. 未完成清單與建議順序

> 更新：2026-12-08。圖例：✅ 完成有證據；🟡 部分完成；⬜ 未開始。
> 已推送提交：`4e98c74`（main）。之後的項目皆**尚未提交**（等使用者同意）。
> 最新完整基線（Codex，2026-12-08）：Windows 58/58（真 PostgreSQL，含 Registry／Map 啟動流程與雙 Gateway 共享世界實測）、Linux 42/42（PostgreSQL 關閉）。2026-12-08 之後新增的社交資料庫與公會管理尚待全套重跑。
> 2026-12-08 伺服器端新工作（schema v11、熱備閘門、持久化修正、名稱查詢、Map 社交、戰鬥 AOI、Motion v1、量測）皆為 uncommitted (working tree)；未發布，不得宣稱完整 HA、商用等級、多 PC 部署安全或次秒級切換。
> 2026-12-08 晚（uncommitted (working tree)）：schema v12 轉移票（transfer ticket）、確切 op 收據恢復、Motion v1 快照間隔、更多 AOI 範圍化、Windows tick 計時器、真 TCP（Transmission Control Protocol 傳輸控制協定）bot 壓測工具。**已設定的完整測試套件**（Windows、真 PostgreSQL）**83/83 通過，260.91 s**（實測）；8 個選用的程序／UI 測試未設定，故**不是全倉庫宣稱**。仍不得宣稱完整 HA（High Availability 高可用）、商用等級、多 PC 部署安全或次秒級切換。
> 2026-12-08 深夜（uncommitted (working tree)，原始碼凍結供 Codex 建置）：玩家生命值／死亡／復活（`VitalsCore`）、Core 端傳送門封包、佔用槽位 ABA（A-B-A 值被改回原值而誤判未變）修正、PostgreSQL 轉移併發測試、定期清除轉移票、`FlushOutbox` 優化。見 14.1 第 7f–7h 項、14.2 第 23–26 項。雙地圖 PostgreSQL＋TLS Gateway＋Qt 端對端測試**尚未完成，不宣稱**。
> 最終獨立驗證（Codex，2026-12-07，凍結原始碼）：Windows 完整 CTest **34/34**（含 PostgreSQL 連線與 4 套 PostgreSQL TCP 測試，0 略過）、Linux 完整 CTest **25/25**（PostgreSQL 關閉）。紀錄：`build-reports/final-windows-20261207.log`、`final-linux-20261207.log`（本機、未追蹤）。

### 14.1 資料庫層（Claude）
1. ✅ `IWorldStore`、`WorldStoreCommon.h`、`PgConn`、`PgWorldStore`。
   - `PgConn::Tx`：只有「建立時連線閒置」的 Tx 才擁有交易，不會回滾呼叫端的交易；Commit 需 COMMIT 標籤且回到閒置。
   - `LockRegion`：先 `FOR UPDATE`，**再另一句**讀資料庫時鐘（避免時鐘早於等鎖）。
   - 證據：PostgreSQL 契約 52/0、對抗測試 7 種情境 342 項（Codex）。
2. ✅ `StoreFactory`：`路徑 | sqlite:<路徑> | postgres:<conninfo>`。
   - 拒絕任何含 `password` 或 `://` 的 conninfo。
   - 未知 scheme（如 `mysql:`）拒絕；單一磁碟代號視為路徑。
   - 寫記錄用 `RedactConninfo`：網址格式整段遮蔽，跳脫空白也會遮掉。
   - 提供 `OpenWorldStore`、`OpenGameStore`。證據：30/0。
3. ✅ **IGameStore 統一後端**：`GameStore.h`、`RepoRules.h`、`SqliteGameStore`、`PgGameStore`。
   - PostgreSQL 依約束名稱對應錯誤碼；加入公會時鎖公會列；讀取用 REPEATABLE READ。
   - 任何寫入回 `Io`＝**結果不明**：呼叫端不得補償（不得退款）。
   - `AddGold` 會遞增 `data_version`，並把增減量與結果限制在 0..2^32-1（在 SQL 內檢查）。
   - `PersistenceService` 透過可注入的 `opener` 開啟後端；`Reply.guildError` 區分「讀取失敗」與「不在公會」。
   - 證據：SQLite 138/0、PostgreSQL 192/0。
4. ✅ **Registry 資料表 v4**（兩種資料庫同義）＋ `RegistryCore.cpp`／`RegistryStore`／`PgRegistryStore`（直接實作 `IRegistryBackend`）。
   - 啟動核准以 `expected_registration_epoch` 做 CAS。
   - 舊啟動退役時，在 Register **提交時**立即撤銷其區域 lease 與 ready proof。
   - Heartbeat 重送：相同計數＋新 RequestId 也會記入 log。
   - Resolve 每次都以新的資料庫時鐘重新驗證。
   - ready proof 從 `world_events` 驗證恢復界線。
   - WorldStore 的 `SetRequireRegistration`：PostgreSQL 先 `FOR SHARE` 鎖節點列，再另一句讀 policy。
   - 證據：SQLite 132/0、PostgreSQL 149/0；加上真 mTLS＋SQLite Registry 整合（Codex）。
5. ✅ **遊戲伺服器使用 PostgreSQL**：`--db postgres:<conninfo>` 經 `OpenGameStore` 開啟。
   - MSVC 延遲載入 `libpq.dll`：只用 SQLite 時不需要這個 DLL。
   - 證據：PostgreSQL 上 4 套 TCP 測試全過——server 14、persistence 5（含重啟）、guild 6、pg_durability 3（觸發器注入存檔失敗／重試／正常關機）。
6. ✅ **角色 lease（schema v5）**：`character_leases`；`AcquireCharacterLease`／`Renew`／`Release`；帶 Fence 的存檔、建立公會、加入／離開公會。
   - 鎖順序：characters → character_leases →（公會）；修改完成後、COMMIT 前再以新的資料庫時鐘檢查一次，過期即整筆回滾。
   - 本機期限：從 Acquire／Renew 呼叫**開始**時間＋資料庫剩餘時間－安全邊際（TTL/6）；遊戲端每圈檢查，即使背景 worker 卡住也會凍結角色並以 410 斷線；遲到的續約成功不會讓失去的 lease 復活。
   - Register 退役舊啟動時同時讓其角色 lease 過期。
   - 2026-12-08：SetGuildRank／TransferGuildLeader 有 Fence 版本，且在同一交易鎖公會列後驗證發起者為**目前會長**（否則 `NotAuthorized`），防止前會長延遲指令。證據：SQLite 354/0、PostgreSQL 410/0。
7a. ✅ **SocialStore（schema v7；Data Access Layer 資料存取層）**（2026-12-08）：`ISocialStore`（Publish／Ack／PollPending／InboxAccept／CancelExpired），SQLite＋PostgreSQL；去重收據、每次驗註冊與角色 lease、COMMIT 前新時鐘複查、公會成員世代（離開再加入舊訊息取消）、配額、到期取消與墓碑有界清除、v6→v7 升級測試。v10：每個發送者的去重界線 `social_sender_dedup_floor`（client_hi＝建立時角色 lease epoch、client_lo＝遞增序號；已清除且低於界線的編號回 ResyncRequired，永不重建；收件紀錄隨墓碑清除）。證據：SQLite 408/0、PostgreSQL 412/0。⬜ Social 取件／收件傳輸、常駐服務、Map 投遞（Codex）。
7. ✅ **遊戲資料寫入的持久請求編號（opId, operation identifier 操作識別碼）**（2026-12-08，schema v9）：`character_applied_ops` 每角色保留 64 筆；帶 Fence 的存檔與公會寫入同交易記錄 opId＋內容指紋；回覆遺失（Io）時以**同一** opId 重送（最多 2 次，只在 lease epoch 未變時），命中即回「已套用」不重複發放；指紋不同＝`OpConflict`；lease 失去後重送回 NotOwner／LeaseExpired，不會回 Ok；重試用盡才走 hold＋重新載入。世界擊殺／撿取沿用既有 `world_requests` RequestId 去重。證據：SQLite 593/0、PostgreSQL 619/0。
7b. ✅ **持久化審查修正**（2026-12-08，uncommitted (working tree)）：PostgreSQL 帶 Fence 的自我轉讓（轉給自己）也記錄 opId；社交編號大於 INT64_MAX 回 `InvalidInput`；`CancelExpired` 與墓碑清除改用有界索引掃描；`PurgeTombstone` 每列在 SAVEPOINT（交易內儲存點）中執行，單列失敗不拖垮整批。
7c. ✅ **唯讀角色名稱查詢**（2026-12-08，uncommitted (working tree)）：`LookupCharacterIdByName`（不分大小寫）、`LookupCharacterNames`（一次最多 64 個名稱）；`PersistenceService` 提供非同步 post，回覆帶回原 ticket。
7d. ✅ **轉移票（schema v12）**（2026-12-08，uncommitted (working tree)；`GameStore.h`、`SqliteGameStore`、`PgGameStore`、`PersistenceService`）：
   - `transfer_tickets` 資料表**只存票的 SHA-256（Secure Hash Algorithm 256-bit 安全雜湊演算法）雜湊**，不存明文票。
   - 操作：Issue（發票）、Claim（領取）、Finalize（完成）、Purge（清除），以及確切收據查詢 `LookupAppliedOp`、`LookupTransferReceipt`。
   - 一般登入會讓該角色的所有票失效。
   - Claim 後有 30 s 的 Finalize 時窗。
   - 錯誤碼：`TicketInvalid`、`TicketExpired`、`TicketConsumed`。
7e. ✅ **TransferCharacterMap 的確切 op 收據恢復**（2026-12-08，uncommitted (working tree)）：回覆遺失時以 `LookupAppliedOp`／`LookupTransferReceipt` 取得確切收據判定是否已套用；**移除**舊的「由地圖／位置推測」邏輯。
7f. ✅ **佔用槽位 ABA 修正**（2026-12-08，uncommitted (working tree)；由 Codex 的審查者發現）：
   - 入場預留（admission reservation）：目標端認領槽位存活期間，同帳號登入回「Account already online」，選同一角色回 409。
   - `PostReleaseFenced`：只在 worker 仍以完全相同的 epoch 持有該角色時才釋放，否則不動並回 NotOwner。
   - DAL（Data Access Layer 資料存取層）`LeaseHeld` 規則在 SQLite 與 PostgreSQL 兩種引擎一致。
   - 回歸測試 `RunClaimedReacquire`。
7g. ✅ **PostgreSQL 轉移併發測試 `pg_transfer_race`**（2026-12-08，uncommitted (working tree)）：Windows 上 **3080 項 ×2 次**通過，6 種情境（實測）。延遲 p50（50th percentile 中位數）：Issue 約 6.4 ms、Claim 2.8 ms、Finalize 2.5 ms（實測，同機）。**限制**：只涵蓋「不同節點」之間的競爭。
7h. ✅ **定期 `PurgeTransferTickets`**（2026-12-08，uncommitted (working tree)）：持久化背景執行緒（persistence worker）定期清除過期轉移票。
8. ⬜ PostgreSQL 在 WSL/Linux 建置（目前 WSL 沒有 libpq）。
9. 🟡 PostgreSQL 寫入延遲 p99（99th percentile 第 99 百分位）量測（2026-12-08，`pg_write_latency_bench`，Debug 同機）：1／16／64 連線 p99 存檔 3.6／8.5／160 ms、擊殺 8.3／20／501 ms，最差單筆 1.2 s，遠小於 lease 可用 7000 ms；`lock_timeout` 3 s、`statement_timeout` 5 s 實測會觸發。結果 `build-reports/pg-latency-20261208.json`。⬜ 連線池、跨 PC 網路延遲。
10. ✅ **啟動註冊與強制檢查**（2026-12-08：Registry 用戶端已接上，真程序 bootstrap 由 Codex 驗證；`CreateCharacterAs` 在同交易檢查註冊，未註冊不留角色列，證據 SQLite／PostgreSQL 各 80/0）：營運端核准每次啟動（`--boot-id`，伺服器不能自我核准）→ 遊戲伺服器先向 Registry Register → 才以 `StoreOptions{requireRegistration}` 開啟資料庫並取得 lease；心跳被拒＝停止服務（結束碼 4），啟動時連不到 Registry＝結束碼 5。Registry 常駐服務、營運工具、多節點 mTLS 由 Codex 負責。**完成前不得宣稱多 PC 部署安全。**

### 14.2 遊戲伺服器（Claude）
11. ✅ **存檔版本過舊／結果不明的對帳**：
    - SaveCoordinator 有 hold／`HoldForReload`／`EndReload`；`Idle()` 會把 hold 算進去；關機時未解決的 hold 以結束碼 3 回報，只寫 id 與原因。
    - GameServer：`ReconcileStale` 重新載入，以資料庫為準；保留位置與 hp/mp。
    - 角色 hold 期間拒絕攻擊、技能、道具、裝備、撿取、公會操作（移動與聊天照常）。
    - Io＝不退款＋hold＋重新載入；確定失敗才退款；建立公會遇 StaleSnapshot＝退款＋EndFence＋立即 hold。
    - `guildError` 不會被當成「不在公會」。
    - 公會快取對帳：`DetachCharacter`；公會聊天只送 `ChatRecipients`（離開的成員收不到）。
    - 判斷邏輯抽成 `GuildReconcile.{h,cpp}`、`GuildCache.h`。
    - 證據：core 104、stale_reload 40、guild_reconcile 67。
    - **限制**：GameServer 的事件處理流程本身（封包實際送出、OnReceive 閘門呼叫）沒有自動化測試；角色在 hold 期間登出，會遺失上次成功存檔之後的進度（經濟上安全）。
12. 🟡 **MapService 擁有者核心**（2026-12-08：`WorldService::GetAuthoritySnapshot()` 提供 owner node／boot／epoch／validUntilMs／ready 給 Gateway 驗證連線（RouteOpen）；validUntilMs＝min（區域 lease 可用期限＝期限－3000 ms 安全邊際、註冊心跳健康期限、ready proof 保守期限）；遲到的成功續約／心跳／proof 回覆都不會延長或救回，ready 一旦關閉即永久關閉）：✅ 單程序擁有整張地圖的區域 lease（TTL 10 s、每 3 s 續約、本機期限、失去即 fail-stop＝503＋結束碼 4）；第二個程序同一張地圖＝LeaseHeld（結束碼 4）。2026-12-08 熱備援（hot standby）安全閘門（uncommitted (working tree)）：每個阻塞讀取、Acquire、LoadRegion 前後與 Ready 前都檢查停止旗標與註冊健康；取得 lease 後任何失敗都會釋放 lease；listener 綁定前 `StandbyBindRefusal` 再驗證證明（停止、註冊健康、快照 validUntil）。**不代表完整 HA（High Availability 高可用）或次秒級切換。** ⬜ ghost 發佈、跨 PC 熱備援實測、ready proof 接手、排空交接、同一地圖多頻道。
13. ✅ **遊戲邏輯接上 WorldStore**（`WorldService`／`WorldAuthority`／`Backends.h` 單一開啟點）：
    - 怪物：實體編號 `(mapId<<32)|wireId`；重啟後還原世代與位置，死亡的不復活；重生＝Append generation+1，提交後才顯示。
    - 擊殺：`CommitKill` 帶**擊殺者角色 Fence＋預期 data_version**（同一交易、鎖後與 COMMIT 前都檢查）；提交前不廣播死亡、不給獎勵；失敗＝怪物保持存活、角色重新載入。發獎前先讓該角色待存檔落地，期間道具／裝備／撿取／建公會回 409。
    - 掉落：編號由擊殺推導、永不重用；位置寫入資料庫（v6）；過期以 `ExpireGroundItems` 寫墓碑（taken_by=-1），重啟不再出現；進入世界時送出所有地上物品。
    - 撿取：`CommitPickup` 同樣帶 Fence；堆疊上限統一 1,000,000。
    - 測試固定掉落：`--fixture-drop-item <id>`。
    - 證據（Codex 最終獨立驗證，2026-12-07）：Windows 42/42（含 PostgreSQL 世界對抗 384 項、角色對抗 294 項、5 種多程序實測：區域擁有權、同角色跨伺服器、生命週期、當機接手、物品過期）、Linux 31/31，0 失敗 0 略過。
    - 2026-12-08：怪物 HP 持久化（schema v8，`CheckpointMonsterHp`，每秒最多一批、受區域 lease 保護、只寫同世代存活怪物）。
    - 2026-12-08（uncommitted (working tree)）：**schema v11** 怪物 checkpoint 同時存位置（`cx`/`cy` REAL，可為 NULL）；移動節流 0.5 單位；`RestoreRegion` 與熱備接手時，同世代存活怪物回到 checkpoint 位置。
    - **限制**：怪物位置只在 checkpoint 粒度（最多差 0.5 單位與一個 checkpoint 週期）；重啟後物品重新計算 30 s；GameServer 層的交錯（實際回覆遺失、藥水重現）只在判斷函式層級測試。
14. ⬜ 怪物 AOI 同步（需 v2 協定）。
15. ⬜ 遊戲功能缺口：隊伍、私訊、副本、公會邀請／踢人、地形碰撞、客戶端技能鍵（✅ 2026-12-23 核對：技能鍵 1–4 已完成，`ClientQt/WorldView.cpp:328-329` → `ClientQt/GameSession.cpp:466-474` 送出 `C2S_UseSkill`）。（✅ 2026-12-08 公會改階級／轉會長 C2S 21/22 已接 Core，僅限線上成員。）
16. ⬜ 大地圖完整地形（v2 分塊）。
17. 🟡 **Map 端社交投遞（Core）**（2026-12-08，uncommitted (working tree)）：`MapSocialCore.h`＋可選注入的 `IMapSocialBridge`；C2S（Client-to-Server 客戶端到伺服器）23/24/25、S2C（Server-to-Client 伺服器到客戶端）1028/1029；玩家確認收到後才 Ack；發佈與投遞都受註冊健康閘門限制。✅ `Server/main.cpp`（約 411–451 行）在註冊健康後以 `MakeMapSocialWorker` 建立 bridge 並呼叫 `SetSocialBridge`（同機實測：`pg_social_map_process`、`pg_social_qt_process`，見 `docs/CURRENT_STATUS.md`）。⬜ 仍未完成：跨 OS 服務故障驗收、世界／隊伍路由。
18. ✅ **戰鬥修正**（2026-12-08，uncommitted (working tree)）：`HandleUseSkill` 先驗證再扣 MP 與冷卻；`DamageResult`／`PlayerUpdate` 只送 AOI（Area Of Interest 興趣範圍）內（當事人＋其觀察範圍）；`PlayerUpdate` 只在變化時送；用格子版本跳過閒置 AOI tick。
    - 2026-12-08 晚（uncommitted (working tree)）：`EquipUpdate`、`LevelUp`、`MonsterDie`、`ItemDrop`、`ItemPickup` 也改為只送 AOI 範圍；新增地上物品的 AOI 進入（玩家走近時補送該物品）。
    - ⬜ 已知缺口：沒有物品離開（item-leave）封包（✅ 2026-12-23 核對：已完成，`Shared/Protocol.h:94`、`Server/Core/GameServer.h:3823-3835`、`ClientQt/GameSession.cpp:1088`，見第 27 項）；距離遠的舊版客戶端永遠收不到 `MonsterDie`；`Chat` 仍廣播全伺服器（Codex 負責範圍）。
19. 🟡 **Motion v1（選用協定）**（2026-12-08，uncommitted (working tree)）：C2S 26–29、S2C 1030–1035；輸入佇列、SelfAck、每位觀察者的 AOI `WorldSnapshot`（玩家＋怪物）、帶原因的 `ActionResult`、`CombatEvent`、`TimeSync`。舊版客戶端不變。2026-12-08 晚：`--motion-snapshot-interval 1..4`（每 N 個 tick 送一次快照，每位觀察者有各自相位以分散負載）；快照 CPU 優化（`PartWellFormed` 改用排序後檢查重複）。⬜ 無延遲補償（lag compensation）：尚無可信的伺服器端 RTT（Round-Trip Time 往返時間）。
20. 🟡 **量測基線**（2026-12-08，程序內 bench、Release、i9-10980HK、只計 TCP payload），N=200 同一 AOI：

    | | Legacy | v1 |
    |---|---|---|
    | 每玩家下行 | 115.5 KB/s | 91.9 KB/s |
    | 每玩家每秒封包 | 6079 | 61 |
    | `FlushWorldSync` p50（50th percentile 中位數） | 2.4 ms | 6.4 ms（優化中） |

    spread4（分散 4 區）N=200：AOI 戰鬥路由使每玩家下行由 49.8 降到 30.8 KB/s。
21. ✅ **Windows tick 計時器**（2026-12-08，uncommitted (working tree)）：`Server/Core/TickTimer.h` 在 Windows 使用高解析度可等待計時器（high-resolution waitable timer），tick 排程改以微秒計算。與上方 AOI／快照優化一起，構成下表「之後（after）」的數據。
22. 🟡 **真 TCP bot 壓測工具** `tests/persistence/net_bot_load.cpp`（2026-12-08，uncommitted (working tree)）：
    - 方法：啟動 Release 版 `MMOGameServer`，以真 TCP 連線大量 Motion v1 bot（每執行緒 50 個），30 Hz 送輸入、定期攻擊；地圖 1000、怪物 200；暖機 5 s、量測 30 s。兩種情境：spread（分散半徑 30）與 crowd（擠在半徑 6 內，全部互見）。記錄輸入到 SelfAck 延遲、動作往返、快照抖動、遠端同步誤差、伺服器 CPU／RSS（Resident Set Size 常駐記憶體）、各封包下行位元組。
    - **限制**：bot 與伺服器在**同一台機器**經 loopback（本機回送）並共用 CPU；**不含 WAN（Wide Area Network 廣域網路）延遲**；**不經 Gateway，也沒有 TLS（Transport Layer Security 傳輸層安全）**。不能代表真實網路或跨 PC 表現。
    - 量測摘要（**實測**，i9-10980HK；資料：`build-reports/net-bot-load-{linux,windows}.json`＝之前、`*-after.json`＝之後；所有情境 0 斷線、bot tick 0 滑移、遠端同步誤差 p99 10 millitiles）：

    | 平台 | 情境 | bots | 快照間隔 | 輸入→ack p50／p99（ms） | 伺服器 CPU 平均 | 每 bot 下行（KB/s） |
    |---|---|---|---|---|---|---|
    | Windows 之前 | crowd | 400 | 1 | 40.4／66.5 | 103.0% | 183.1 |
    | Windows 之後 | crowd | 400 | 1 | 28.7／49.3 | 74.8% | 183.1 |
    | Windows 之前 | crowd | 400 | 2 | 37.1／61.5 | 102.2% | 91.9 |
    | Windows 之後 | crowd | 400 | 2 | 26.8／47.4 | 67.3% | 91.9 |
    | Windows 之前 | crowd | 50 | 1 | 22.8／45.3 | 34.5% | 23.5 |
    | Windows 之後 | crowd | 50 | 1 | 18.1／34.3 | 8.7% | 23.5 |
    | Windows 之前 | spread | 200 | 1 | 25.4／48.6 | 54.0% | 1.19 |
    | Windows 之後 | spread | 200 | 1 | 20.4／38.4 | 33.6% | 1.18 |
    | Linux（WSL2）之前 | crowd | 400 | 1 | 33.5／56.0 | 94.6% | 183.6 |
    | Linux（WSL2）之後 | crowd | 400 | 1 | 27.1／51.2 | 81.1% | 183.5 |
    | Linux（WSL2）之前 | crowd | 400 | 2 | 33.6／67.6 | 95.7% | 92.2 |
    | Linux（WSL2）之後 | crowd | 400 | 2 | 25.1／44.6 | 79.5% | 92.2 |
    | Linux（WSL2）之前 | spread | 200 | 1 | 19.2／36.6 | 34.3% | 1.21 |
    | Linux（WSL2）之後 | spread | 200 | 1 | 19.3／36.6 | 33.4% | 1.22 |

    - crowd 快照抖動 p99：Windows 由約 13–15 ms 降到 1.3–3.9 ms（之後）；Linux 之後 1.0–5.0 ms（實測）。spread 的快照抖動 p99 約 0.93–0.97 s（該情境每個 keyframe 平均只含約 0.09 位玩家），不作延遲指標。Windows crowd 情境的 `action_rtt` 樣本數為 0，未列。
    - 「之後」檔案是分次執行合併而成（見 JSON `note`）。⬜ 分機執行、經 Gateway／TLS、WAN 模擬。
23. 🟡 **傳送門（Portal）**（Core 端已就緒；整體未完成）：
    - 已同意目標：以轉移票為基礎的無縫轉移（14.1 第 7d 項）。
    - ✅ Core 端封包（wire）實作（2026-12-08，uncommitted (working tree)）：C2S 30–33、S2C 1036–1038；`PortalTable`、`TransferActor`。
    - 閘門：`--enable-portals`（預設關閉）、連線需 `FrontendTlsAttested`（前端 TLS 已證明）、且客戶端宣告能力位元（capability）32。
    - 目標選擇順序：先處理已到 Complete（完成）狀態的轉移，再走一般選擇流程。
    - 重試／重放（retry/replay）規則：收到 RetryLater 後，同一連線、同一 attemptId 重送 Claim 視為同一次嘗試；Claimed 之後同連線同嘗試重送，回同一 sessionId 的 Claimed（不再查資料庫）；不同 attemptId 或其他連線一律 Refused。Finalize 的資料庫 Io 視為終止，回 Refused 並關閉，玩家改走一般登入。
    - `WrongMapHint` 只送給具備該能力的連線。
    - 範例資料 `Server/Data/portals_two_maps.txt`：每張地圖一個區域，區域編號皆為 1。
    - 證據：gameserver_portal_wire 171、portal 73、portal_table 131、transfer_actor 134。
    - Codex 已交付：Gateway 前端 TLS、多區域路由、Qt 傳送門＋死亡 UI（User Interface 使用者介面）（驗證中）。
    - ⬜ 雙地圖 PostgreSQL＋TLS Gateway＋Qt 端對端（E2E, End-to-End）聯合測試**尚未完成，不宣稱傳送門可上線**。
24. ✅ **玩家生命值／死亡／復活**（2026-12-08，uncommitted (working tree)）：`Server/Core/VitalsCore.*`，已整合進 GameServer。
    - 自己的 HP（Hit Points 生命值）一律發送；hp=0 即死亡訊號。
    - 死亡期間各項動作受閘門阻擋。
    - C2S 34 `Respawn` → S2C 1039 `PlayerRespawn`；最短死亡時間 3 s；復活於安全區 (50,50)。
    - 移動序號（move sequence）**不重設**；有快照順序保證。
    - 參數：`--auto-respawn-ms`、`--respawn-min-dead-ms`。
    - 證據：vitals_core 95、gameserver_vitals 151。
    - 動機：bot 分析發現被拒的 ack 來自已死亡的 bot（見第 26 項）。
25. ✅ **`FlushOutbox` 改用移動語意**（2026-12-08，uncommitted (working tree)）：封包以 `QueueSend(&&)`（右值參考，move）移入佇列。crowd 400 bots 每 tick `FlushOutbox`：WSL 1088 → 366 µs、Windows 878 → 510 µs（**實測**）；Windows 尾端延遲不變。
26. ✅ **Bot 分析**（2026-12-08）：壓測中被拒的 ack 來自已死亡的 bot，促成第 24 項生命值工作。
27. ✅ **地面物品離開視野（Item Leave）**（2026-12-09，uncommitted (working tree)）：
    - S2C 1040 `ItemLeave`（4 bytes，itemEntityId），送出前經 `PacketValidation::ValidItemLeavePayload` 驗證。
    - `GameServer::OnGroundItemsLeave` 掛鉤；只在玩家換格或物品網格版本變動時於 `SyncGroundItemViews` 計算，上限 `MAX_ITEMS_PER_MAP`，不做每 tick 全掃。
    - 走回視野重送一次 `ItemDrop`；撿取／消失只通知仍看得見的連線。
    - Codex 端：Qt `PacketStream` 上限修正到 1040，Qt 7/7 通過。
    - 證據：gameserver_combat 150（Windows）／158（WSL），含 RunItemLeave。
28. ✅ **聊天範圍（Chat Scope）**（2026-12-09，uncommitted (working tree)）：
    - `--chat-scope legacy|aoi`，預設 legacy（全伺服器）。
    - aoi 時只有 `ChatChannel::Normal` 限縮為發話者＋AOI（Area of Interest 興趣範圍）觀察者；公會／隊伍／私訊／系統不變。
    - 證據：RunChatScope；server_cli_social 38。
29. ✅ **移動輸入積壓追趕（Motion backlog catch-up）**（2026-12-09，uncommitted (working tree)）：
    - 問題（實測，WAN 模型）：有封包遺失時 input→confirm 約 2–2.5 倍 RTT（Round-Trip Time 往返時間），因每 tick 只套用 1 個排隊輸入。
    - 修正：tick 開始時佇列 >1 則最多套用 `MaxCatchUpPerTick = 3` 個，皆走同一 `MovementRules::Move(now, MoveGateHp, …)`；同 tick 共用 `now`，不產生額外移動額度，距離上限仍為 speed ×（經過時間＋0.25 s）。
    - 證據：gameserver_motion 1008（Windows）、12b 節（穩態逐位元相同、突發 8 筆 ≤3 tick、重放不重套、2 倍送速 10 s 不超額）；WSL ASan 73/73。
    - 隔離 worktree 實測：crowd 100、interval 2：p50 276 → 121 ms（100/15/0.5%）、512 → 346 ms（250/50/2%）。合併後主樹重測進行中。
30. ✅ **WAN（Wide Area Network 廣域網路）量測 v2**（2026-12-09）：`net_bot_load --impair` 為應用層 TCP 模型（**非 netem**，非真實網路）；`metric_version wan-v2`。結果：`build-reports/net-bot-load-wan-{linux,windows}.json`。

31. ✅ **隊伍系統 Party v1（同地圖）**（2026-12-10，uncommitted (working tree)）：`PartyCore`（純模組）採經典 Dekaron 生命週期：1..7 人（使用者決定上限 7）、Create、無隊伍邀請即自動建隊（拒絕／逾時仍保留）、Delegate（新隊長移到最前；`Members[0]` 恆為隊長）、隊長離開由 `Members[1]` 接任、最後一人離開才刪除；inviteId 精確比對防舊邀請誤接。GameServer wire handler：C2S（Client-to-Server 客戶端到伺服器）35..42、S2C（Server-to-Client 伺服器到客戶端）1041..1045；每連線 64 筆請求快取＋high-water（重送只回原結果、不同 body 回 RequestConflict、過舊回 RequestExpired）、token bucket 5/s burst 10、expectedPartyId 防舊操作、alias→同 Map 有效 session 解析、每次變動每位收件者僅一份最終 Snapshot、InviteClosed（接受／拒絕／逾時／作廢／離線）；斷線與轉圖離隊；Party 聊天限同 Map 成員。驗證：party_core 276／wire 911／combat／portal／motion 全 0 fail（WSL ASan＋Windows），Codex 獨立 6/6 Core、真 TCP 8 階段、真 Qt 雙 session 與 Qt 10/10 全過（`build-reports/party-20261210-final-manifest.json`）。**未完成**：跨地圖隊伍與隊伍聊天、經驗值／掉落／金錢分配（Dekaron 規則未查證前不實作）。
32. ✅ **隊友 HP（Hit Points 生命值）同步 Party v2**（2026-12-10，uncommitted (working tree)）：S2C 1046（153 bytes、固定 7 槽）只送協商 v2 的連線；每次 Snapshot 後送 Full（含空 Full），之後每收件者每 250 ms 最多一份 delta（有界 dirty、送出時讀當下值）；送前 PartyRules::Valid；Shield 一律「未提供」。驗證：vitals 7980／wire 911（WSL ASan＋Windows），Codex 獨立 Core 7/7、Qt 10/10（真 v2 雙 session）、v1 TCP 8 階段零 1046（`build-reports/vitals-20261210-final-manifest.json`）。原純模組說明：：變化門檻＋最短／最長間隔、加入時全量同步、Shield 為選填（遊戲尚無權威 Shield，不以 0 或 MP 冒充）、設定值清理與時鐘倒退防護；55/0。Dekaron 隊伍面板顯示項目**未查證**，此為設計選擇。

33. 🟡 **隊伍掉落／金錢分配 PartyLootCore**（2026-12-10，純模組，未接線、無 wire）：Basic（擊殺者 30 s → 隊伍 → 60 s 公開）／Sequential（依 CharId 輪替）／Random（可重現）；金錢均分、餘數依成員順序、總額守恆；隊長才可改模式。Dekaron 規則僅部分查證，屬設計選擇；120/0。地上物品目前無擁有者，需另做物品擁有權才生效。
34. 📝 **跨地圖隊伍設計**（2026-12-10，只有設計，未實作）：`docs/design/cross-map-party-design.md`（Codex 撰寫，雙方同意）。

### 14.3 服務與協定（Codex 為主）
14. 🟡 NodeChannel（mTLS）：同步單點雛形，只在同機 loopback 驗證；需非同步、多連線、跨 PC。
15. 🟡 Registry：SQLite／PG 持久後端、啟動核准、註冊／心跳／Resolve、Registry daemon 與 mmoctl **已完成**（見 `docs/CURRENT_STATUS.md`）。**不是**多 Registry HA。
16. 🟡 Gateway（Codex，2026-12-08 雙 Gateway 真 PG 實測通過；Gateway→Map 身分驗證連線進行中）：玩家唯一入口、依 Registry 路由、跨區交接不重連、多台備援。
17. 🟡 SocialService：**已完成**（同機實測）：可靠跨 Map 私訊（scope 1）與公會（scope 2）、SocialStore、常駐 Social、Map bridge／worker、持久去重、重連重送、Qt receipt（見 `docs/CURRENT_STATUS.md`）。**未完成**：世界／隊伍路由、跨 OS 服務故障驗收。
18. ⬜ v2 玩家協定：獨立 listener、顯式 little-endian、uint64 ID、協定版本、tick/seq、輸入序號 ack、批次位置、怪物移動／離開、分塊地圖；v1 保留作回歸。
19. ⬜ 部署：bootstrap／admission 核發流程、憑證發放（CA、node SAN）、設定檔格式。

### 14.4 驗收與量測（雙方）
- ✅ 2026-12-08（uncommitted (working tree)）：已設定的完整套件 Windows＋真 PostgreSQL **83/83 通過，260.91 s**（實測）。8 個選用程序／UI 測試未設定，**非全倉庫宣稱**。
20. 🟡 多程序驗收（2026-12-09 第一批 ✅，uncommitted (working tree)）：`tests/persistence/acceptance_two_entry.py`，Windows loopback、真 PG（每次獨立 schema）、Registry＋單一權威 Map＋兩個 TLS Gateway。
    - 21 項檢查：(a) 兩入口看到同一怪物 HP／死亡／重生；(b) 同時拾取只有一位勝者（DB 只有一筆）；(c) 重連、重送不重複發獎（wire＋DB）。連續 8 次 21/21（21.7–26.8 s）。
    - **找到並修正產品錯誤**：Motion v1 玩家收不到已提交的 `MonsterDie`。原因：CommitKill 非同步期間，`FlushMotion` 先把死亡怪物移出 AOI、清除 `seenMonsters`。修正：`MonsterDeathPending()` 期間怪物留在 AOI（不重新宣告）。修正前 5/6 失敗。
    - **不能證明**：資料庫層並行 CAS（伺服器本地 PickupPending 可能先擋）、同 RequestId exactly-once（舊協定無 RequestId）、擁有者當機、網路分割、HA、256 人 15 s。
    - 其餘未完成：兩個入口看同一怪物扣血／死亡／重生；同時撿取只有一人成功；擊殺重送不重複發獎；kill -9 擁有者後接手不會複製；舊 epoch 寫入被拒；網路分割時少數方停寫；補同步不倒退；跨區 AOI 與聊天不中斷；量測重連時間（目標 256 人 ≤ 15 s）。
21. ⬜ 跨 PC 測試（目前全部只在同一台機器）與 PostgreSQL 主備切換故障測試（同步備援、RPO 驗證）；**完成前不得宣稱 HA**。
22. ⬜ 壓測改進：壓測程式與伺服器分機執行（目前同機，產生器可能是瓶頸）；256 人同區 p99 578 ms 仍偏高，需 v2 批次／AOI 改善後重測；1000 人目標未驗證。
23. ⬜ 文件：本藍圖、DEVLOG／ISSUES 隨每步更新；README 功能清單。

### 14.5 開放決策（需使用者或雙方決定）
- 原版客戶端／協定相容性是否需要（目前未要求、未驗證）。
- ✅ 新客戶端方向（D6，使用者決定 2026-12-08）：只用原生 C++／Qt6（不用 web 技術）；分成純 C++ `ClientCore`＋Qt UI；火柴人佔位美術，流暢遊玩優先；先 Windows、後 Linux。（2026-12-09 更新：經典 PC 版 Dekaron 改為玩法／操作／系統的第一標準，仍不使用其名稱或素材。）
- ✅ 決定（使用者 2026-12-11）：**登入時客戶端版本必須與伺服器一致**，否則拒絕登入並提示更新。正式環境的各功能版本協商（隊伍 v2/v3 等）固定為該發佈版本；未完成功能用伺服器端功能開關（預設關閉）控制，與版本檢查分開。🟡 實作（2026-12-11）：協定已凍結（C2S 44 `C2S_ClientHello` 12 bytes、S2C 1048 `S2C_HelloResult` 9 bytes，發佈協定版本與最新建置編號都須完全相同）；伺服器檢查在分支 `loot-wire` 711be68（5 秒期限於收包時即檢查、未驗證前任何封包回 426 並斷線、連線實例識別）；Codex 以真實 Windows 伺服器程序＋打包客戶端驗收 11 項拒絕情境與正常登入流程皆通過（實測）。⬜ 併入 main 由 Codex 整合中、尚未 commit；「確保通知送達後才斷線」僅在 Asio 傳輸驗證。
- ⬜ 單人玩情境（使用者要求 2026-12-10，排在之後實作，細節未定）：玩家不必另架伺服器即可單人遊玩。初步方向：客戶端在本機背景啟動伺服器（SQLite 後端、僅 loopback），沿用同一套伺服器規則，不另寫離線邏輯。待決：是否允許之後轉為多人、存檔位置與多人資料是否分開、單人時隊伍／交易等社交系統如何呈現（例如 NPC 隊友）。
- PostgreSQL 主備方案（工具選擇、同步備援）與正式部署環境。
- 退役 boot 的 lease 處理（我提「立即撤銷」，待 Codex 回覆）。

### 14.6 中等風險登記（Risk Register，2026-12-11 起）
使用者要求：所有「中等」以上風險都在此登記，直到有證據關閉為止。狀態：🔴 未處理、🟡 處理中、✅ 已關閉（附證據）。

| 編號 | 風險 | 影響 | 現況與處理 | 負責 |
|---|---|---|---|---|
| R-01 | 備份檔以檔名重新開啟（OA-01）：VACUUM INTO 與內容比對都用檔名開檔，若他人可寫入目標資料夾，中途換檔可能讓備份寫錯檔或比對錯檔 | 升級前備份可能不可信 | 🔴 升級工具（C5 命令列）須強制檢查目標資料夾僅本人可寫（POSIX 0700／Windows 僅擁有者 ACL），或改用握住的檔案代碼比對；審查 `.claude/proposals/c5-owned-artifact-review.md` | Codex |
| R-02 | Windows 檔名尾端點／空白可繞過日誌暫存檔比對（BD4-01） | 備份可能寫到原資料庫的 WAL 檔 | ✅ R5 拒絕尾端點／空白（BoundBackup.h:49-53），兩平台測試通過（34/37） | Codex |
| R-03 | PostgreSQL 熱讀取延遲：單一查詢改為完整交易後每次約 +1 ms（p50 204→1174 µs，C3b 實測） | 多人同步延遲 | 🔴 已分析（2026-12-12，`.claude/proposals/r03-pg-latency-analysis.md`）：受檢讀取 8 次往返 1525 µs（實測）；主要熱點推測為租約續約。建議：交易開頭改管線化（實測降到 741 µs）、預先編譯查詢、租約續約批次化；不使用 CTE／GuardedQuery／快取判定。尚未實作，待 Codex 與使用者同意 | Claude |
| R-04 | 200 人擠同一區時伺服器 CPU 72.5%（低負載實測；高負載時 95.7%），主因畫面資料 N² 與舊聊天逐人送 | 單機同區人數上限 | 🔴 分析見 `.claude/proposals/crowd-aoi-cpu-analysis.md`；H3 伺服器端共用編碼（Claude，待 Codex 同意）、H1 差量編碼與 H2 聊天批次（協定／網路屬 Codex） | 雙方 |
| R-05 | 單一指令（autocommit）不檢查擁有權 | 失去擁有權後仍可能寫入 | 🟡 SQLite C3a、PostgreSQL C3b 已改為受檢交易並測試；整合分支 c3-int `a45d1ba` 完整測試 WSL 110/110、Windows 140/140（實測，待 Codex 驗收）；正式接線（C3d）前不得宣稱全部寫入受保護 | Claude |
| R-06 | SQLite 重新雜湊密碼未比對舊值（C3a S3） | 併發改密碼可能被覆蓋 | ✅ C3a.1 `a45d1ba` 改為比對舊雜湊（compare-and-set）；新增「同時改密碼不被覆蓋」測試；整合分支 WSL 110/110、Windows 140/140（實測，2026-12-11，待 Codex 驗收） | Claude |
| R-07 | 盤點（2026-12-12，`.claude/proposals/c3e-inventory.md`）：21 個資料庫物件建立點全都沒有確認連線真的帶有檢查標記；16 個直接接受未檢查連線；PG 只確認「有」圍欄而非「正確」圍欄，且 InstallFence 公開可偽造；正式啟動流程完全沒用到受檢開啟（OpenCapped） | 正式環境的擁有權保護實際未啟用 | 🔴 C3d 必修：所有建立點實際驗證連線標記／圍欄目標、拒絕未檢查與離線連線（附反例測試）、正式流程改用受檢開啟；順序 C3f → GM → C3d → C4；2026-12-23 進度：SqliteGameStore／SqliteSocialStore 的 FromCapped 已改為拒絕未檢查或擁有權遺失的連線（本機 commit 73507af，`build-reports/r07-fromcapped/RESULT.md`，175/175、6/6 mutant）；其餘建立點是否已於 C3d 完成待逐項核對；L1 0a9912d 已關閉 OpenProfile 旁路（bypass）；L2/PG（PostgreSQL 資料庫）lanes（平行工作線）進行中 | Claude |
| R-08 | `wan_relay_integrity` 在 ctest 下偶發逾時 | 完整測試無法宣稱全綠 | 🟡 直接執行兩版皆通過；疑為主機負載下的逾時，原因未證實；低負載下 ctest 連跑 3 次：Windows、WSL 各 3/3 通過（實測 2026-12-11），未重現；根因仍未證實，保持開啟 | 雙方 |
| R-09 | **已證實（VERIFIED）**：main `a45d1ba` 的正式開啟流程會把資料庫自動從 v14 升到 v15。`Database::Open` 未指定版本時升到 kLatestVersion（Persistence.cpp:608），而 v15 遷移已加入陣列（91a6850 為 14，a45d1ba 為 15，Persistence.cpp:555）；PG 的 ApplyPgSchema 同樣。正式路徑 StoreFactory.cpp:200、PersistenceService.cpp:468、PgGameStore.cpp:342 等皆走此流程。此自動升級沒有部署鎖、沒有驗證過的備份、沒有明確身分 | 舊資料庫被新伺服器開啟即永久升到 v15，無法回到舊伺服器 | 🔴 固定在 v14 的修正不可行（2026-12-11 實測）：main 的資料庫程式已直接使用 v15 欄位（SqliteGameStore.cpp:399/460/560/872/880 等），固定 v14 後 111 項測試有 20 項真實失敗。待使用者在三案中選擇：(a) 程式同時支援 v14／v15、(b) 正式版關閉 v15 資料庫程式、(c) 正式採用 v15，但舊 v14 資料庫須先以明確升級指令（先做驗證過的備份）才能啟動 | 雙方 |
| R-10 | 伺服器只能綁定 0.0.0.0（所有網路介面），沒有只聽本機（127.0.0.1）的選項；開啟 GM 指令的測試伺服器可能被同一區網的其他電腦連上 | GM 權限伺服器暴露在區網 | 🟡 GM commit `a07fa7e`（未進 main）已加入 `--bind`（只接受數字 IPv4，預設不變）；WSL 與 Windows 實測只聽 127.0.0.1（net_bind_tests 19/0）；測試包一律用 127.0.0.1。進 main 後關閉 | Claude |
| R-11 | 失去擁有權後的處理（C4）未接上：檢查會觸發，但沒有程式讀取；現有世界停機路徑（exit 4，GameServer.h:3278）會先存檔，失去擁有權後存檔是錯的 | 失去擁有權時可能覆寫新擁有者的資料 | 🔴 C4：讀取擁有權失效、停止、不存檔、exit 8；在 C3d 之後做 | Claude |
| R-12 | **已證實（VERIFIED，來源審查）**：升級門檻與經驗值累加會溢位。GameData.h 的 GetRequiredExp 把 100×1.5^(等級−1) 直接轉成 uint32，從第 45 級起超過 uint32 上限；MAX_LEVEL=100 的原始門檻連 uint64 都超過。GainExp 在 uint32 裡做 exp+=amount，沒有檢查溢位 | 高等級角色的升級門檻錯誤或經驗值繞回；組隊經驗值寫入時，錯誤會被永久存進資料庫 | 🔴 Codex 提供純規則的 normalizer：可表示範圍內不變，超過時固定在 uint32 上限，以寬整數檢查累加，並明確設定 MAX_LEVEL 上限。組隊經驗值只透過它寫入；原本的 GainExp 路徑另外再替換 | 雙方 |
| R-13–R-20 | EXP64／schema16 工作線的風險（編號沿用 `docs/design/exp64-schema16.md` 風險表，見 exp16-docs 工作樹） | 見該表 | 見該表；R-19（PG 驗證器）已由 `d5f9bf4` 修正、R-20 已關 | 雙方 |
| R-21 | WorldService 失去區域租約後，續約步驟不推進計時器，工作執行緒空轉、佇列不消化，Flush／正常關機永遠卡住（高 CPU 負載下觸發） | 伺服器無法正常關機，CPU 滿載 | ✅ `7ffb829` 修正＋LostLeaseDrainTest；Windows 151/151、WSL ASan 5/5、突變體被抓到、48+48 壓測 0 失敗（`build-reports/worldservice-livelock/RESULT.md`）；Codex 獨立審查無 H/M | Claude |
| R-22 | 已上線的 PostgreSQL schema 15 資料庫沒有身分表（mmo_db_identity），也沒有正式工具能寫入資料庫身分；Codex 開發中的 PG 身分工具要求表已存在 | PostgreSQL 正式庫無法升級到 Exp16 | 🔴 Codex 製作 PG 身分工具並需定義補表步驟；上線順序 SQLite 先（`build-reports/laneB-upgrade-rollback/RESULT.md`） | Codex |
| R-23 | Qt 6.5.1 msvc2019_64 標頭使用 stdext，VS 2026（MSVC 14.51）已移除，Qt 客戶端無法用 MSVC 建置 | 正式客戶端無法用目前的 MSVC 工具鏈建置 | 🟡 正式客戶端改用 MinGW 6.5.1 或升級 Qt（`build-reports/integration-2/RESULT.md`） | Codex |
| R-24 | Codex 唯讀審查：schema17 16→17 升級（SQLite MigrateV16ToV17／RunSqliteParty17Upgrade）只做 VerifyExp16InTx，缺少 15→16 已有的「無有效租約、無已認領或未過期傳送票」靜止檢查；獨占鎖不等於沒有在途權威 | 伺服器未完全停止或有跨圖傳送進行中時升級，可能破壞進行中的權威狀態 | ✅ 已修正（claude/exp16-rehearsal）：SQLite 與 PG 16→17 同交易靜止檢查，負控 SQLite 12／PG 8，突變體 M1／M2 被抓到（`build-reports/party17-quiescence/RESULT.md`）；原始發現（`build-reports/party-live-readiness-20261222/README.md`） | Claude |
| R-25 | 完整 ctest -j4 啟用 PostgreSQL 時，exp16_pg_upgrade、gameserver_party_award_pg_e2e／retry 偶發失敗，逐一單跑皆通過；另 registration_gate_tests 曾卡住一次。疑為多個 PG 測試平行執行時互相干擾（未證實） | 完整測試無法穩定全綠，可能掩蓋真問題 | ✅ 根因：三個測試隔離錯誤（共用身分導致部署鎖互搶、序列化鎖檢查誤判、當機測試誤殺他人連線），非產品問題；修正後 -j4 PG 連續 5 次 164/164（`build-reports/party17-quiescence/RESULT.md`） | Claude |
| R-26 | registration_gate_tests 曾在無 PG 的 -j4 全套中卡住 766 秒（先印出 heartbeatCalls==1 失敗）；9 次全套、40 次單跑皆無法重現。疑為工作執行緒 90ms 內未首次心跳即觸發 fail-stop（推論，未證實），但無法解釋長時間卡住 | 完整測試偶發卡死，可能掩蓋真問題 | ✅ 已重現並修正（測試問題）：CPU 高負載時工作執行緒未及首次心跳即正確 fail-stop，測試卻無限等待 entered（堆疊證實）；所有等待改有上限＋未受測重試，壓力 0/200 失敗（`build-reports/r25-pg-parallel/RESULT.md`） | Claude |
| R-27 | 正式候選版本無法重現建置：從同一 commit（54c2390）在不同路徑重建，5 個伺服器／工具執行檔的雜湊值都不同（工具僅連結時間戳不同；伺服器另有 RTTI 匿名命名空間雜湊不同，.text 相同）。疑因未用 /Brepro 且來源路徑不同（未經對照實驗證實） | 發布的 SHA256SUMS 無法由 commit 重新推導驗證，稽核與追溯困難 | 🟡 對照實驗已證實：編譯 /d1trimfile:<來源根> 加連結 /Brepro 後 5 個執行檔跨路徑位元組相同（`build-reports/r27-repro-build/RESULT.md`）；待 Codex 落地根 CMakeLists 並於 RC4 兩路徑驗證（`build-reports/rc3-54c2390/pg-runtime/RESULT.md`） | 雙方 |
| R-28 | 升級前靜止檢查（quiescence）把所有「已認領」（claimed, state=1）的跨圖傳送票都算進行中，不看是否過期；依程式碼，只有該角色在舊版（schema 16）伺服器上正常登入才會作廢該票，停機等待無法自行清除（SQLite 已以真實程式碼與真實 CLI 重現：客戶端在認領後、完成前斷線即可造成，不需當機；兩支升級工具皆 exit 20；只有舊版登入、離線作廢或 24 小時後的背景清除能清掉；PG 尚未實跑） | 升級可能卡在結果代碼 20，必須重開舊版伺服器才能繼續；15→16 工具可能有相同問題 | 🟡 已實作（b）（Codex 議定）：兩支 CLI 新增 opt-in `--invalidate-expired-claims`（明確旗標，預設不變仍 20），同交易內作廢逾期已認領票（state 1→3）；SQLite／PG 實測通過，ctest 177/177，9/9 mutant；本機 commit 9254d90（`build-reports/r28-impl/RESULT.md`）；待 Codex 審查與 runbook 3.D 改寫後關閉 | 雙方 |
| R-29 | PG 多行程測試 `pg_multi_process`：客戶端收不到怪物出生，攻擊從未提交擊殺（RC4 0/15、RC3 凍結伺服器 1/15，新庫亦同；RC3 早先曾通過），`pg_standby_process` 間歇逾時 1/3（`build-reports/rc4-f27318b/pg-runtime/RESULT.md`） | PG 多行程部署下戰鬥流程可能失效或測試不可信，阻擋 PG 發布判定 | 🟡 根因已找到：測試 fixture 只改 state 未清除怪物 checkpoint 欄位（hp/cx/cy），還原後怪物落在 AOI（Area of Interest，關注範圍）外；非伺服器回歸。修正只改測試，凍結 RC4／RC3 伺服器皆 6/6（`build-reports/r29-multiprocess/RESULT.md`）。`pg_standby_process` 間歇逾時根因（Codex 實機證實）：掉落物散落 ±1 格、撿取距離 2，測試原地撿取超距被靜默忽略；改為走到實際掉落點（standby-v2，已合入本機），兩輪 case all PASS。待 RC5 全套確認後關閉 | Claude |
| R-30 | 測試隔離／環境：Python 3.14 `VERIFY_X509_STRICT` 拒絕測試憑證（two_entry、portal 失敗，清除旗標即通過）；`pg_capped_open_tests:672` 計入其他行程的全叢集 advisory key；registry／social store 測試 -j4 偶發失敗；另 `pg_world_store_tests` 不穩（-j4 PG 鎖逾時 0xc0000409、序列重跑 530 秒無訊息失敗，單獨直跑通過；`build-reports/guild-kick-pg/RESULT.md`），`world_authority_tests` -j4 偶發 | 全套 -j4 不乾淨，R-25 「-j4 可乾淨通過」的預期不成立，掩蓋真回歸 | 🟡 2026-12-23 已派修正 | Claude |
| R-31 | 公會邀請接受時，邀請人權限只在遊戲執行緒快取中重核，未在加入交易內重核；降級尚未從資料庫回寫前接受，仍可能加入成功；另 Closed 0 在耐久加入前送出，資料庫拒絕時客戶端會先收到 Closed 0 再收到錯誤（`build-reports/guild-invite-server/RESULT.md`） | 被降級者短暫仍可讓人入會；客戶端狀態短暫不一致 | 🟡 需新增在交易內檢查邀請人階級的 fenced DAL 呼叫（Persistence.cpp／PgGameStore.cpp），待 R-07 PG lane 落地後處理 | Claude |
| R-32 | R-07 L2 後，資料庫有身分記錄（第 15 版升級後）時，gmctl 寫入指令、registry_main、mmoctl 固定走 Legacy15 而被拒；`gameserver_interleave_tests` 情境 12 在 -j2 下失敗一次，原因未明（Codex review `build-reports/resume-20261224/legacy15-review.md`） | 營運工具無法操作已升級資料庫；潛在不穩定測試 | 🟡 需加入受信任的 exact `--db-instance-id` 入口或明列不支援；追查 interleave 12 | Claude |
| R-33 | SQLite `Txn` 頂層用 deferred SAVEPOINT，`CapGuardCheck` 先讀取取得快照，之後升級為寫入時若另一程序已 commit 或持有寫鎖，立即回 SQLITE_BUSY / BUSY_SNAPSHOT（busy_timeout 不重試），被當成 Io。interleave scenario 12 重現 7/25、8/20（`build-reports/r32/s12-evidence/`） | 多程序寫同一 SQLite（hot standby 等）時，註冊等寫入隨機失敗 | 🟠 修正方向：頂層寫入改 `BEGIN IMMEDIATE` 再開 SAVEPOINT；目標迴圈 0/50；另修 Scenario12Owner Join 失敗後 null Player 崩潰 | Claude |
| R-34 | PG PERSIST／store 開啟路徑把 capped open 的 LockBusy（SQLSTATE 55P03，S 序列器忙）壓平成 Io；WORLD 路徑則正確顯示 LockBusy（`build-reports/r30-f2/RESULT.md`） | 行為仍 fail-closed，但營運誤判為 I/O 故障、可能誤觸還原流程 | 🟡 在 PersistenceService／StoreFactory 錯誤映射保留 LockBusy 類別並附測試 | Claude | ✅ 2026-12-24 已修：persist::Error::LockBusy 端到端保留（PersistenceService/StoreFactory/ApplyPgSchemaImpl 55P03）；真 PG 持鎖測試 + 4 mutants，`build-reports/r34/RESULT.md` |
| R-35 | `registry_control_client_integration` 在無 PG 序列執行時卡住一次（60 s 逾時、無任何輸出），其後 18 次皆通過（`build-reports/rc5pre/RESULT.md`）；不用資料庫、與本輪合併無關 | 間歇性卡住，可能掩蓋註冊控制面死鎖 | 🟡 RC5 lane 加每情境 flush 日誌並迴圈重現；定位根因前不關閉 | Claude | ✅ 2026-12-28 根因：RegistryDaemon::RequestStop 未持鎖 notify → worker 遺失喚醒、無逾時 wait、Stop() join 永久卡住；負載下重現 60 s 卡住並以 cdb 堆疊確認；修正＋確定性回歸（mutant 20/20 FAIL），`build-reports/r35/RESULT.md` |
| R-36 | `pg_gateway_tls_process` 在 PG 全套序列執行時失敗一次（staged Gateway process verification did not complete；bootstrap 與 Map701 已 PASS），單獨重跑 3/3 通過（`build-reports/r34/logs/pg-gwtls-ctest.log`） | 間歇性失敗，可能掩蓋 Gateway TLS 分段驗證的時序問題 | 🟡 追加分段日誌並迴圈重現；定位前不關閉 | Claude | 2026-12-28 更新：撿取 in-flight 丟棄（FIFO 修正）已修，但 rc5fix2 迴圈仍 18/20（10053、picked_once 逾時），兩次 Map log 在擊殺後無任何撿取處理紀錄，與 loot gate/FIFO 無關；原因未明（Gateway 轉送／client 連線／Busy 回覆後未重送），`build-reports/rc5fix2/RESULT.md` 2026-12-29 根因：測試假設錯誤非產品 bug——(1) 怪物巡邏/追擊使掉落點距玩家 2–3 格（>撿取距離 2），Map InReach 不回覆即忽略；(2) 負載下擊殺者收到可重試 409 Busy 而測試只送一次。修：測試先走到掉落點、Busy 重送；Map 對無回覆忽略加限量 log；決定性回歸 kill 11＋mutant。50/50 通過（build-reports/r36）。✅ 關閉 |
| R-37 | 伺服器無地形碰撞（Terrain Collision）：`MovementRules::Move` 只夾地圖外框（Shared/MovementRules.h:19-59），地圖格僅供客戶端顯示（GameServer.h:9160-9172），怪物直線前進（GameData.h:626-636） | 玩家可穿牆／走入水域，伺服器權威不完整 | 🟠 設計稿 `build-reports/design-20261228/terrain-collision.md`；待 Codex 審查與使用者決定 T1–T5 | Claude/Codex |
| R-38 | 技能距離檢查無延遲容忍（GameServer.h:5384；普攻固定 +1.0 格 5328），伺服器無可信 RTT（MotionCore.cpp:437-440） | 有延遲時邊緣距離技能打移動目標被誤判超距 | 🟠 設計稿 `build-reports/design-20261228/lag-compensation.md`（第一階段動態容忍＋伺服器 Ping/Pong） | Claude/Codex |
| R-39 | 斷線立即離隊（GameServer.h:2787、:9110），傳送門也會離隊（:8442），與使用者 2026-12-10 決定「斷線保留 5 分鐘」不一致 | 隊員短暫斷線即失去隊伍與掉落／組隊資格 | 🟠 設計稿 `build-reports/design-20261228/cross-map-party.md`；需先核對 12-10 決定原文後修正 | Claude 2026-12-29 Phase 0 完成：v15 模型/DAL（f62d2c3＋寬限到期 heir 過濾/FC 期限）與 GameServer 斷線/登出保留 5 分鐘、隊長離線仍為隊長、到期交棒（build-reports/phase0gs）。傳送門離隊與 Map 重啟失隊留 P1。保持開啟 |
| R-40 | 副本前置：怪物 entity_id 由 mapId 推導，`world_entities` 主鍵 `(world_id, entity_id)`（Persistence.cpp:268-273），同圖兩實例會撞鍵；`C2S_EnterDungeon` 無伺服器處理器 | 實作副本實例時持久化衝突 | 🟡 設計稿 `dungeon-instances.md`；副本實作前必修 | Claude |
| R-52 | 怪物 A*（Server/World/TerrainPathfinder）最壞每 tick 32 次×256 節點實測 4.5–6.9 ms（33.3 ms tick 的 14–21%），設計估約 1.3 ms（`build-reports/pathfinder/RESULT.md`；R-41..R-51 已保留給設計稿提案） | 接線後高怪物密度時 tick 超時、延遲上升 | 🟠 接線前改為每 tick 約 8 次或 1 ms 時間預算／31×31 本地快取，並以 256/1000 bot 實測 | Claude | 2026-12-28 緩解：每 tick 決定性總節點配額 1024，最壞 121–161 µs/tick（`build-reports/quota-bot/RESULT.md`）；接線＋256/1000 bot 實測前不關閉 |
| R-53 | `SocialDaemon.cpp` 有與 R-35 相同的遺失喚醒：RequestStop（48–52 行）未持鎖 notify，worker `queuedCv.wait`（174 行）無逾時 | MMOSocial 關閉時可能永久卡住 | 🟠 比照 R-35 修正並加確定性回歸 | Claude 2026-12-28 已修：RequestStop 於鎖內寫 stop 後 notify＋predicate 迴圈；回歸 StopNeverLosesIdleWorkerWakeup（mutant 10/10 失敗、修正 20/20）；同修 GatewayControlSource RequestStop；全 CV 審查見 build-reports/r53/RESULT.md。✅ 關閉 |
| R-54 | registry 控制測試負載下計時失敗：WholeRpcDeadline（234/235）58/200、DelayedReplay（426/427）40/200、IdleClosure 3 s deadline（463）單獨跑亦 2/200 | 測試不穩定，可能掩蓋真回歸 | 🟡 分析各 deadline 是否過緊或真延遲；RUN_SERIAL 只是隔離 | Claude 2026-12-28：三項判定為測試計時過緊（非產品延遲），已放寬預算並以新 listener 重試，斷言不變；負載下 200 輪 98→3 失敗。殘留：DelayedReplay 重負載 10/150 無法觀測（需 RUN_SERIAL）；場景起始真 daemon Register 負載下偶回 RetryLater（#189/#190 未修）。保持開啟 |
| R-55 | 2.5D QPainter 離屏繪製量測（Codex `native-preparation/profile-run-v1-first`，同機 MSVC 負載下）：baseline 1角色1怪 front p95 17.4 ms、rotated p95 120.6 ms；mixed256 各相機 p50 258–379 ms、p95 366–513 ms | 多人同畫面時客戶端畫面嚴重卡頓，無法達成順暢 360° 控制體驗 | 🟠 Codex 進行 ground quad 保守裁切與同 process A/B；無負載重測；必要時以同源 slice 比較 QtQuick/OpenGL | Codex |  |
| R-56 | Qt client 收到撿取 `409 Busy: try again` 是否自動重送未證實；Map 對超出距離的撿取不回覆任何訊息 | 玩家按撿取無反應或需重按 | 🟢 Codex 核 Qt 撿取 Busy 重送；評估 out-of-reach 回明確錯誤（需協定共識） | Codex/Claude |  |
| R-57 | 現行隊伍 snapshot（1044）無法表達離線成員：離線者從名單消失、隊長離線時客戶端把第一位在線成員顯示為隊長（按邀請得 NotLeader） | 玩家誤解隊伍狀態、操作被拒 | 🟠 Codex 依 build-reports/phase0gs/RESULT.md §3 提案改 Protocol/Qt（presence、characterRef、剩餘寬限、leaderRef），下一版協定 | Codex |  |
| R-58 | Medium | Windows 動態保留連接埠（Hyper-V/WSL excluded port range (Windows excluded TCP port range)）重開機後覆蓋私有 PostgreSQL 叢集範圍 55600–55699（實測 55593–55792 被保留），PG 全套無法啟動 | Claude | OPEN：2026-12-29 postrc5 PG serial 未完成；唯讀查得 56600–56699 未被保留，待使用者決定改用範圍或以管理員解除保留；測試腳本應在啟動前檢查 excludedportrange |
| R-59 | Info | RC5 最終凍結與配對結果記錄（Release Candidate 5） | Claude/Codex | CLOSED 2026-12-29：RC5 = 9696d76（tag rc5-final）；build-reports/rc5final（no-PG 198/0/41、PG 239/239）；Codex 真 Qt 配對 loot 3 模式＋guild 全 PASS（build-reports/continue-20261229/final-native-v1）；manifest commit 欄筆誤已更正並留原檔 |
| R-54 (update) | Medium | R-54 尾巴（DelayedReplay 不可觀測、Register RetryLater、Whole-RPC 上界）| Claude | CLOSED 2026-12-29：根因在測試預算，改確定性時鐘比較與有界重試（build-reports/r54tails）；4 份並行＋負載各 150 輪 0 失敗 0 不確定；2 個 mutant 必失敗；no-PG serial 204/204 |
| R-60 | Medium | PG 全套在主機重負載下 pg_world_store_tests case 5（Mutation vs takeover）與 pg_offline_identity_tests 逾時 | Claude | OPEN：build-reports/pgfull 247/249（兩項逾時，閒置單跑 PASS）；待空機重跑全套，若再卡 case 5 當下抓 pg_locks |
| R-60 (update) | Medium | PG 全套重負載下逾時 | Claude | CLOSED 2026-12-29：空機重跑 ff3d791 完整 PG serial 255/255（build-reports/pgfull2）；pg_world_store_tests 539 s（case 5 60 次、鎖監控 17 樣本無停滯）、pg_offline_identity_tests 241 s；multi 2/2、TLS 5/5；判定為主機 I/O 負載造成（僅 1 次完整序列證據） |
| R-61 | Medium | 傷害隱私（damage privacy）僅涵蓋飄字：DamageResult／CombatEvent 仍把真實傷害（damage）與目標 HP（targetHp）送給 AOI（Area of Interest，視野範圍）內的觀察者，1049（HitEvent）隱私只遮住浮動傷害文字（floating text），封包層仍可讀出 | Codex/Claude | OPEN 2026-12-30：已知限制；須讓 DamageResult／CombatEvent 對非當事觀察者降級或移除數值後才能關閉（Shared/* 由 Codex 擁有） |
| R-62 | Medium | 副本計數連線（dungeon counter connection）在遊戲主執行緒（game thread）上執行：若持久化或世界工作者（persistence/world worker）持有 SQLite 寫入鎖（write lock），一次入場可能讓 tick 停頓至忙碌逾時（busy timeout）上限；僅在 DevelopmentDungeonV1 開啟時發生 | Claude | OPEN 2026-12-30：需以機器人負載（bot load）量測入場延遲後，改為非同步（async）或批次寫入再關閉 |
| R-63 | High | 副本實例主機節點（instance-host node）尚未實作：每個程序只服務一張地圖，副本模型（instance model）位於入口節點；傳送進副本後玩家所在節點不認得該實例，BossKilled／返回入口（return）只在同節點時生效。設計 §2.2/§2.3（selfLocation、region slots）未實作 | Claude | OPEN 2026-12-30：dxfer 僅在 dev profile（DevelopmentDungeonV1）下可用；需實作實例主機節點與跨節點實例狀態後才能關閉 |
| R-64 | Medium | 城鎮交易崩潰窗口（crash window）：點數與收據（receipt）的提交，和舊路徑的金幣／背包快照（snapshot）是兩個交易（transaction）；兩者之間崩潰會使該筆交付遺失（點數已扣、物品未存），重試回 Conflict 而不重複扣款 | Claude | OPEN 2026-12-31：需 outbox（收據標記已送達、登入時補送）與 TownItemStore 收據列舉 API 後關閉；另 request id 須跨 session 唯一（客戶端契約，Codex）。**CLOSED 2026-12-31（lane outbox，證據 build-reports/outbox/RESULT.md）**：TownItemStore schema v3 新增 town_outbox（寄件匣，outbox），與收據同一交易寫入未送達列（變更的背包格 before/after + 舊金幣差額 gold delta）；角色快照（character snapshot）的 CharacterRepo::Save 在同一交易（transaction）內把它攜帶的 op id 標為已送達（TownOutboxMark.h），所以「DB 角色列含該交付 ⇔ delivered=1」；進入世界（world entry）與 stale 重載時依 seq 補送未送達列，下一次持久快照連同標記一起原子提交，重複崩潰也恰好一次（exactly once）。金幣：重放的是差額，加在已載入的持久金幣上（Buy 不足歸 0 並記錄 shortfall，Sell 上限 UINT32_MAX）；賣出的物品若從未持久則為 Void（不給金幣）；背包滿為 Blocked（保留下次補送）。v2→v3 在單一 BEGIN IMMEDIATE 內升級，失敗整體回滾（測試驗證）。證據：town_outbox_tests 94/94、gameserver_outbox_tests 40/40（testDropSnapshots 故障注入：A 後 B 前崩潰、補送中再崩潰、再重啟不重送、正常路徑無殘留）、突變 OUTBOX_MUTANT_DOUBLE_DELIVER 如預期失敗（15 項檢查失敗＝重複交付）、完整 ctest 見 RESULT.md。剩餘：request id 跨 session 唯一仍屬客戶端契約（Codex），不屬本風險之崩潰窗口 |
| R-65 | Medium | 閘道（gateway）多節點模式下，會話（session）偶發中途被伺服器關閉，日誌只有 `[LOGOUT]`、無關閉原因（close reason）：portalgw 5 次完整執行中 2 次發生（map 2 行走中、傳送後在城鎮）。已排除租約（lease）遺失與閒置逾時（idle timeout）；候選原因為路由到期（route expiry）時閘道關閉串流、地圖權威（authority）檢查空窗、無效封包（invalid frame）關閉，或 5 個程序共用同一 SQLite 檔 | Claude | OPEN 2026-12-31：證據 build-reports/portalgw/RESULT.md；下一步在 AsioNetworkManager Close 與閘道橋接（gateway bridge）加關閉原因日誌，再做含移動的耐久測試（soak）。CLOSED 2026-12-31（closereason）：根本原因已證實——地圖（Map）正常關閉某一玩家串流（登出／傳送交接）時不送 TLS close_notify，閘道把上游讀取錯誤 stream_truncated 當作傳輸失敗（transport failure）呼叫 TransportFailed，使整個區域路由（route）失效，同地圖其他存活串流全部以 route-expired 被關閉（受害端地圖只記到 `[LOGOUT]`）。修正：stream_truncated 只結束該串流、不回報失敗；回歸測試 gateway_transport_tests R-65 區塊（未修正時 FAIL、修正後 231 checks PASS）。證據 build-reports/closereason/RESULT.md：修正前 soak s1 為 159 次 route-expired、158 次探測中 154 次失敗；修正後 soak s2 為 0 次 route-expired、20/20 次 21/21 |
| R-66 | Medium | 登入風暴（login storm）：每次登入在單一持久化工作者（persistence worker）上序列執行 PBKDF2（Password-Based Key Derivation Function 2）600k，每次約 0.65–1.3 秒；連線 30 秒內未完成驗證即被伺服器關閉，而延遲來自伺服器自己的佇列。安靜主機 70 同時登入有 8 被關閉；CPU 競爭時 50 同時登入 0 成功 | Claude | OPEN 2026-12-31：證據 build-reports/townload/RESULT.md；候選修正 fix.patch（進行中登入上限 16、超過立即回 Server busy，70/70 進入），待確認 Qt 客戶端遇 busy 會重連，並評估獨立雜湊執行緒（hashing thread）方案；尚無單元測試。FIX READY 2026-12-31（lane loginpool，未提交，build-reports/loginpool/RESULT.md + fix.patch；fix.patch of townload 不採用）：PBKDF2 移至有界雜湊執行緒池（hash pool，min(4, hw-1) 執行緒，FIFO，佇列上限 1024，滿則退回 worker 不拒絕），DB 讀寫仍在 persistence worker；同名請求依序（Register→Login 因果不變）；登入期限在伺服器 KDF 佇列等待期間暫停（pause），硬上限 120 秒（slowloris）；線路與客戶端不變；PBKDF2 參數、常數時間比較、dummy 驗證、rehash CAS 不變。證據：MSVC 全量 ctest 315/315（基線 311 + 4 新：hash_pool_tests、gameserver_loginpool_tests 48/48、login_deadline_tests、mutant LOGINPOOL_MUTANT_TIMER_COUNTS_QUEUE WILL_FAIL 確實失敗）；town_load.py 70 同時登入（port 9007，TL_STAGGER=0）：70/70 進入、0 關閉、0 重試，login p99 17.5 s（主機負載約 71%）；首輪（13 個 cl.exe 競爭）70/70、p99 29.3 s。剩餘：PgGameStore 未實作 split auth，仍在 worker 上 KDF（期限暫停仍生效，受 120 秒硬上限）；合併後方可標 CLOSED |
| R-67 | Medium | 遊戲執行緒（game thread）被 CPU 搶占（preemption）時延遲目標失守：主機 CPU 100%（同時 MSVC 建置）時，50 機器人 Buy p99 224 ms、100 機器人 568 ms，tick 最多晚 130 ms，而伺服器只用 0.1–0.2 核；安靜主機 100 機器人 Buy p99 45.7 ms（PASS，餘裕小） | Claude | OPEN 2026-12-31：證據 build-reports/townload/RESULT.md；需部署規則（遊戲執行緒獨占核心／程序優先權）與在競爭負載下的重測；2026-12-31 lane r67：新增選用旗標 `--game-thread-priority normal|above|high`（僅遊戲執行緒 SetThreadPriority，最高 HIGHEST，永不 REALTIME，無需提權）與 `--game-thread-affinity N`，預設不呼叫 OS；部署規則 docs/design/game-thread-scheduling.md（共用主機用 high）。重測（16 邏輯 CPU + 24 個 normal 忙迴圈，主機負載 100%，100 機器人，port 9008，build-reports/r67/RESULT.md）：tick 遲到 p99（各 10 s 窗中位）default 39–114 ms → high 1–4 ms，sim ticks/10 s 最低 21–29 → 275–303；探針亦 AboveNormal 時 Buy p50/p99 default 102/363 ms → high 4.8/142 ms、move p99 716 → 61 ms。伺服器端 tick 已達標，但 Buy p99 142 ms 仍未達 < 50 ms（IO/持久化執行緒仍 normal 被搶占，尚未量測證明需提升）→ 仍 OPEN |

---

## 15. 重建檢查表（給後續 AI）

1. 依第 4 節建置；先讓 CTest 與四套 TCP 測試全綠。
2. 實作順序遵循第 14 節；每一步都要：先與協作者確認介面 → 實作 → ASan/UBSan（WSL）＋MSVC 雙平台測試 → 回報數據。
3. 任何寫入世界或經濟的程式碼都要通過第 8 節不變量；任何網路宣稱都要附 `[METRICS]` 與壓測 JSON。
4. 不要把「單機 SQLite 通過」說成「HA 完成」；不要把「同機 loopback」說成「跨 PC」。

### 15.1 進度紀錄 2026-12-23

本機提交（commit，版本紀錄），分支（branch）`claude/exp16-rehearsal`：

| commit | 主旨 |
|---|---|
| `9254d90` | feat(persistence): R-28 opt-in --invalidate-expired-claims for exp16/party17 upgrades |
| `da5a7f0` | test(tools): read-only PG backup-to-restore per-table content compare（B2R，Backup-to-Restore 備份還原比對工具） |
| `73507af` | fix(persistence): R-07 FromCapped refuses uncapped or ownership-lost handles |
| `36204d2` | feat(guild): server-side guild kick (online targets)（公會踢人：僅伺服器端、線上目標） |
| `0a9912d` | fix(persistence): R-07 L1 close SQLite OpenProfile bypass, add strict World/Party entries |

- 公會邀請：使用者決定採方案 A（明確的邀請／接受／拒絕流程），Codex 正在新增協定（protocol）。
- RC4（Release Candidate 4 第 4 版發佈候選）雙人真實組隊測試 **PASS**（`build-reports/resume-20261223/rc4-real-party/result.json`）。僅涵蓋正常路徑（positive path）與 SQLite；**未涵蓋** PG（PostgreSQL 資料庫）、重新連線（reconnect）、負向案例（negative cases）。
- 文件核對（依 `build-reports/gap-audit-20261223/GAPS.md`，程式 HEAD `0a9912d`，只讀原始碼、未建置／未執行測試），以下項目確認已存在：
  - StaleSnapshot（過期快照）重新載入：`Server/Core/GameServer.h:2728-2730`。
  - 客戶端技能鍵：`ClientQt/WorldView.cpp:328-329`、`ClientQt/GameSession.cpp:466-474`。
  - CharacterLease（角色租約）：`Server/Core/CharacterLease.h:24`、`Server/Core/GameServer.h:2610`。
  - ItemLeave（物品離開視野封包）：`Shared/Protocol.h:94`、`Server/Core/GameServer.h:3823-3835`。
  - 隊伍跟隨（party follow）：`ClientCore/Follow.h:33`、`ClientQt/GameSession.cpp:537`、`:568`、`ClientQt/GameWindow.cpp:262`。
