> 狀態（Status）：2026-12-28 r2 設計稿，產品問題已由使用者核准全部建議答案；已經 Codex 複審，實作依 PROJECT_BLUEPRINT §14.6 與順序進行。

# 伺服器權威地形與障礙物碰撞（Server-Authoritative Terrain Collision）設計 — 修訂版 r2

基準：commit `6804efb`（以 `git show 6804efb:<path>` 只讀原始碼，未建置、未執行）。路徑皆相對於專案根目錄。標記「實測」才是量測值，其餘為依程式碼的估算；所有 ns／CPU／天數都**未實測、不作承諾**。

## 修訂紀錄（Revision Log）

r2，2026-12-28，依 `build-reports/resume-20261228/terrain-lag-review.md`（下稱 TL 審查）、`next-release-opcodes.md`（配號表）與 `h1-proposal-review.md`（只取與移動／封包相關部分）修訂。

| # | 審查發現 | 處理 | 位置 |
|---|---|---|---|
| T1-a | header 欄位總和 48 B＋32 B 摘要 = 80 B，與 `headerBytes=64` 矛盾 | 改為 `headerBytes = 80`，附逐欄位 offset 表、摘要涵蓋範圍、golden byte fixture | §2.2 |
| T1-b | v1 上限 4096 與 `--map-size` 最大 8192（`Server/main.cpp:333`）不一致 | 碰撞非 off 時 `--map-size > 4096` 拒絕啟動；off 仍可壓測；不靜默截斷 | §2.2、§8 |
| T1-c | checked size 算術、讀取前記憶體上限、CollisionView 生命週期 | 加 checked 乘法、16 MiB 上限；`CollisionView` 帶 revision＋shared ownership | §2.2、§3.3 |
| T1-d | 不可只在既有 MapData 尾巴加 revision/hash；不做未規格化的地圖下載 | 用配號表 S2C **1066 MapDescriptorV2** 宣告身分；只支援預先打包地圖，不符拒入世界 | §2.4 |
| T2-a | 中心線 DDA＋終點圓不是 swept-circle | 選定一種：**保守的擴張軸對齊方框（expanded AABB, Axis-Aligned Bounding Box）連續掃掠**，定點數運算 | §3.1 |
| T2-b | 滑牆規則、tie-break、只驗落點 | 首接觸點＋剩餘位移投影到自由軸、二段上限、角落同時接觸＝停 | §3.1 |
| T2-c | GM 速度上限：`gmSpeed` 可 10 倍 → 7.5 格 | 以 `gm::kMaxSpeed = 10`（`Server/Core/GmCommands.h:63`）推上界 7.5 格；格數訪問上限 256，耗盡＝拒絕不移動 | §3.1 |
| T2-d | Move 已在回傳前扣款（`Shared/MovementRules.h:44-58`），事後 clip 會不一致 | 拆成「規劃（不動 Budget）→ 掃掠 → 單一提交（扣實際路徑長）」；撞牆部分不扣；上限仍 `speed×0.25` | §3.2 |
| T2-e | 0.3 格半徑在 1/64 定點不可精確表示；浮點「逐位元一致」宣稱不成立 | 半徑向外取整 20/64 = 0.3125 格；掃掠幾何全程 int64 定點；撤回「誤差為 0」宣稱 | §3.1、§5 |
| T2-f | 客戶端 `Presented()` 平滑可能把渲染推入牆；「無牆區 Clamped=0」不是合理 oracle；SelfAckClamped 混用 | 碰撞時清平滑 offset；撤回該 oracle；伺服器新增獨立 terrain-hit 計數 | §5、§7 |
| T2-g | **舊移動入口**：enforce 不能只對 Motion session | `HandleMove`（`Server/Core/GameServer.h:3373-3375`）與 `ApplyMotionInputs`（`:5843-5844`）改走同一 `AuthoritativeMove`；不再有「先只 Motion」階段 | §3.4、§8 |
| T3-a | BFS 應找整個身體可站、屬允許連通區的點；順序／上限／無解行為 | 規格化放置（placement）規則，所有授權移置共用 | §3.5 |
| T3-b | 平常「起點在牆內朝外就走」無判準 | 刪除；起點無效 → hold＋有界 server recovery | §3.5 |
| T3-c | A* 禁止切角、cache key、256 節點不是完整性保證、回巡邏也要碰撞 | 已寫入 | §4 |
| T3-d | 公式地圖的 spawn/portal/安全區合法性需先離線檢查；不可升為正式產品承諾 | mapgen 先跑驗證報告；公式地圖僅作 v1 測試內容 | §2.3、§10 |
| H1 | map ready、pose baseline 綁 world/map generation | 地圖驗證完成前不可移動；MotionReadyV2（S2C 1061）在 MapDescriptorV2 通過後才發；換圖雙方 reset | §2.4 |
| 估 | 估算未實測 | 標明；工作量依新增項目上修 | §6、§11 |

剩餘開放問題：§10（產品決策）與 §12（工程待查）。

## 1. 現況（依程式碼）

| 項目 | 現況 | 出處 |
|---|---|---|
| 地圖格（Tile Grid）型別 | `TileType`：Empty、Grass、Water、Tree、Rock、Path、Wall、Portal、DungeonEntrance | `Shared/GameTypes.h:3-14` |
| 地圖大小 | `MAP_WIDTH = MAP_HEIGHT = 100`；`--map-size 100..8192` | `Shared/Constants.h:24-26`；`Server/main.cpp:333` |
| 地圖資料來源 | 沒有地圖檔；`S2C_MapData` 以公式即時產生 | `Server/Core/GameServer.h:9160-9172` |
| 大地圖 | 超過 `LEGACY_TILE_DUMP_MAX` 只送標頭 | `Server/Core/GameServer.h:9152-9158` |
| 伺服器是否使用地形 | 否 | — |
| 玩家移動驗證 | `MovementRules::Move`：距離額度（credit）上限 `speed × 0.25 s`，在函式內先扣款再寫 x/y | `Shared/MovementRules.h:18-59`（扣款 `:44-58`） |
| GM 速度 | `gmSpeed ∈ [1, 10]` | `Server/Core/GmCommands.h:63`；`Server/Core/GameServer.h:6505-6515` |
| 舊協定入口 | `HandleMove`（Motion session 直接 return，`:3371`） | `Server/Core/GameServer.h:3368-3375` |
| Motion v1 入口 | `ApplyMotionInputs` 同一函式，回 `SelfAckClamped/Rejected` | `Server/Core/GameServer.h:5826-5852` |
| 怪物移動 | `StepToward` 直線，只拒絕安全區 | `Server/Core/GameData.h:472-483, 626-636, 681-692` |
| Tick／AOI | 30 Hz；`AOI_CELL = 16` | `Server/Core/GameServer.h:848, 855` |

結論不變：目前碰撞＝外框矩形＋怪物安全區。已登記為 `docs/PROJECT_BLUEPRINT.md` §14.6 **R-37**（`claude/exp16-rehearsal` 分支版本第 697 行）。

## 2. 地圖資料表示法

### 2.1 選擇
可通行格（Walkability Grid），1 世界格 = 1 cell，每格 1 byte（低 4 bit `TileType`；高 4 bit 旗標：bit4 阻擋玩家、bit5 阻擋怪物、bit6 阻擋視線（LOS, Line of Sight）、bit7 保留＝0）。導航網格（navmesh, Navigation Mesh）與高度場（Heightfield）不採用（理由同 r1）。

### 2.2 檔案格式 `*.mmomap` v1（修正：headerBytes = 80）

全部 little-endian，逐欄位序列化，不使用 C++ struct 佈局：

| offset | 長度 | 欄位 | 規則 |
|---:|---:|---|---|
| 0 | 4 | magic | `"MMOM"` |
| 4 | 2 | version | = 1 |
| 6 | 2 | headerBytes | = **80** |
| 8 | 4 | mapId | 1..65535，且 = `--map-id` |
| 12 | 2 | width | 1..4096 |
| 14 | 2 | height | 1..4096 |
| 16 | 4 | cellBytes | = width × height（checked 乘法） |
| 20 | 4 | contentRevision | ≥ 1 |
| 24 | 24 | reserved | 全 0 |
| 48 | 32 | sha256 | SHA-256（Secure Hash Algorithm 256）over「bytes 0..47 ＋ 32 個 0 ＋ cells」 |
| 80 | cellBytes | cells | 無尾隨位元組 |

驗證（任一失敗 → exit 2，與 `Server/Core/PortalTable.h:13-19` 一致）：
1. 先讀 80 B header；`width×height` 用 checked 乘法（u64）且 ≤ 16 MiB（4096² = 16 MiB 剛好是上限），**再**配置記憶體。
2. 檔案長度 == 80 + cellBytes（不多不少）。
3. SHA-256 相符（`Crypto.h`，`Server/Core/GameServer.h:56` 已引入）。SHA 只證明內容一致，**不能**證明客戶端遵守碰撞；伺服器仍自行判定。
4. 每格 TileType 在列舉範圍、bit7 = 0。
5. 外框一圈阻擋。
6. 依 §3.5 放置規則：出生點、安全區、每個傳送門的**實際目標 (tx,ty)** 及觸發區至少一個可站點皆合法；出生點彼此連通。
7. width/height 與 `PortalTable` 已知大小相符（`Server/Core/PortalTable.h:61`）。
8. `--collision != off` 且 `--map-size > 4096` → 拒絕啟動（明確錯誤訊息）。`off` 可繼續用公式大地圖壓測。

**Golden fixture**：`tests/fixtures/mmomap/` 放 3 份逐位元組檔（最小 1×1 失敗例、3×3、公式 100×100）與預期 sha256；Server 與 ClientCore 用**同一份**常數檔 `Shared/MapFormat.h`（Codex 擁有，提案）解析，fixture 雙方共用。

### 2.3 製作
- `tools/mapgen`（Claude）：把現有公式（`GameServer.h:9164-9171`）輸出成 `.mmomap`，並**先輸出驗證報告**：哪些出生點／傳送門目標／安全區在 Water/Tree/Rock 上。若不合法，需在公式圖上開路或改點（產品決策 T5），不得假設既有資料自動合法。
- 公式地圖只作 v1 測試內容，不視為正式產品地圖承諾。
- 伺服器 `--map-file` 載入成不可變 `CollisionGrid`。

### 2.4 客戶端地圖身分與 ready（修正：用配號表 1066）
- 第一版：**地圖預先打包**在客戶端；不提供向伺服器下載地圖。
- 伺服器在進世界時送 **S2C 1066 MapDescriptorV2** `{mapId:u32, width:u16, height:u16, contentRevision:u32, sha256[32], worldGeneration:u32}`（payload 待 Codex 共同定案；1066 只是描述，不批准任意下載，見配號表）。
- 客戶端比對本地檔；不符 → 顯示「需更新客戶端」並拒絕進入可移動狀態。舊 `S2C_MapData` header＋tiles 不擴欄位。
- **與 H1 的順序**：Hello exact build accepted → 進世界 → MapDescriptorV2 被客戶端接受 → 伺服器才發 **S2C 1061 MotionReadyV2**（含 server-issued observer/generation，`h1-proposal-review.md` §Ready）→ 第一份 keyframe。換圖或地圖內容身分改變：雙方丟棄預測與 pose baseline，重新經過 1066 → 1061；不在同一 baseline 下熱換 grid。

## 3. 伺服器移動驗證

### 3.1 掃掠演算法（選定：保守擴張 AABB 連續掃掠，定點數）

- 座標以 1/64 格的 int64 定點表示（與 Motion 量化單位相同，`Server/Core/MotionCore.h:2-3`）；浮點座標進入時 `round-half-away` 轉定點，離開時精確轉回（1/64 可被 float 精確表示，於 ≤ 4096 格範圍）。
- 身體＝半寬 `R = 20/64 = 0.3125` 格的方框（0.3 向外取整；結果：1 格寬通道可過，斜對角兩格接角縫不可過，因兩阻擋格擴張後重疊）。
- 對位移段 P0→P1，取掃掠包圍框涵蓋的所有格；對每個阻擋格，把它擴張 R 後與線段做 slab 測試（整數有理數比較，`tEnter = num/den` 以交叉相乘比較，無除法、無 FMA 依賴），求最小進入時間 `t*` 與接觸軸。
- 邊界規則（固定）：恰好相切（tEnter == 0 且法向朝外或沿面滑動）**不算**碰撞；端點落在格界時以半開區間 `[x, x+1)` 判定所屬格；負座標或界外格一律視為阻擋；零長度段＝只檢查起點是否合法。
- **滑牆（Wall Sliding）**：
  1. 若無接觸 → 落點 P1。
  2. 有接觸 → 移到接觸點（t* 換算後退 1 個定點單位），剩餘位移投影到非接觸軸，**從接觸點重新做完整掃掠**（第二段）；第二段再接觸 → 停在其接觸點。最多 2 段。
  3. 兩軸同時接觸（角落，tEnterX == tEnterY）→ 停在接觸點，不滑（固定 tie-break，避免切角）。
- **上界**：最大單次位移 = `PLAYER_MOVE_SPEED(3.0) × gm::kMaxSpeed(10) × 0.25 s = 7.5 格`（`Shared/Constants.h:14`、`Server/Core/GmCommands.h:63`、`Shared/MovementRules.h:31`）。掃掠框最多 (7.5+2×0.3125+1)² ≈ 83 格；硬上限 256 格訪問，**耗盡 → 該次移動拒絕（位置不變、不扣額度、計數 `collision_cap_reject`）**，絕不回傳未檢查的終點。傳送／復活／傳送門不走掃掠，走 §3.5 放置。

### 3.2 額度（credit）扣款：單一提交（修正）
目前 `Move` 在寫 x/y 前已扣款（`Shared/MovementRules.h:44-58`）。改為三步，全部在同一函式內、同一次權威提交：

```cpp
// Shared/MovementRules.h（Codex 擁有，提案）
struct MovePlan { double credit; int64_t fromX, fromY, toX, toY; bool ok; };
MovePlan PlanMove(const Budget& b, ...);           // 不修改 Budget；回傳補充後的 credit 與候選終點
SweepResult SweepAabb(const CollisionView&, ...);   // 回傳 finalX/Y、pathLen（各段長度總和，定點）
void CommitMove(Budget& b, float& x, float& y, const MovePlan&, const SweepResult&);
//   b.distance = max(0, plan.credit - pathLen)；x,y = final；b.updatedAt = now
```

- 扣**各段路徑總長**，不是起終點弦長；撞牆而未走的部分不扣。
- 累積上限仍是 `min(speed×0.25, …)`（`Shared/MovementRules.h:31-32`），所以撞牆存下的額度不會超過既有上限。
- `CollisionView == nullptr` → 走原有路徑，**逐位元等同**舊 `Move`（回歸測試，§7.2c）。

### 3.3 介面與生命週期
```cpp
// Shared/CollisionRules.h（Codex 擁有，提案）
struct CollisionView {
    std::shared_ptr<const CollisionGrid> grid;   // 擁有權：切換地圖時舊 grid 由最後持有者釋放
    uint32_t mapId, contentRevision;
};
```
不存裸指標；`GameServer` 換圖時建立新 `shared_ptr`，舊的自然失效。

### 3.4 所有入口同一規則（修正：舊移動入口）
新增 `GameServer::AuthoritativeMove(player, reqX, reqY, now)`，唯一呼叫 Plan/Sweep/Commit：
- `HandleMove`（`Server/Core/GameServer.h:3373`）與 `ApplyMotionInputs`（`:5843-5844`）都改呼叫它。
- `--collision enforce` 同時套用兩者；**刪除 r1「先只對 Motion v1 session」階段**。若某 release profile 不打算支援舊 `C2S_Move`，則在該 profile 拒絕舊入口，而不是讓它繞過碰撞。
- 回報：被擋時 Motion 仍回 `SelfAckClamped`（`GameServer.h:5848-5849`），但伺服器另計 `collision_terrain_hit`（與速度額度不足的 clamp 分開），否則看不出新問題。

### 3.5 放置（Placement）規則（修正）
用於：登入舊存檔、復活、GM tp（`GameServer.h:6285`）、GM spawn、傳送門 claim/finalize、怪物巡邏點／restore、/unstuck。
1. 合法點 = 身體方框（R）整個不碰阻擋格，且所在連通區被該地圖標為「允許」（離線工具預算連通區編號）。
2. 從目標格中心開始 BFS（Breadth-First Search），鄰居順序固定 (+x, +y, −x, −y)，最多 1024 節點／半徑 16 格；找到第一個合法點即停。
3. 無合法點 → 拒絕入世界（登入回明確錯誤）／GM 命令回 refused；不猜測。
4. 需要持久化時走既有 actor fence/save 生命週期，不另開寫入路徑。
5. 平常每步若起點無效（例如地圖改版後的舊位置）：**不移動（hold）**並觸發一次上述 server recovery；刪除 r1 的「朝離開牆方向可走」規則。

## 4. 怪物尋路（Monster Pathing）
1. 每步用同一 `SweepAabb`（怪物 mask）。
2. 直線被擋才做 A*（A-star）：8 方向，**禁止斜角切角**（兩個正交鄰格任一阻擋則斜移不可）；節點可通行性用與身體半徑一致的擴張格；啟發式八方向距離（Octile Distance）。
3. 節點上限 256（`MONSTER_DEAGGRO_RANGE = 15`，`Shared/Constants.h:18`，涵蓋 31×31 區）。256 是**工作上限，不是完整性保證**：超限＝本 tick 暫停、下個 tick 續算或退回巡邏，不能解讀成「沒有路」。
4. 快取鍵：`(targetCell, mapId, contentRevision, mask/bodyClass)`，且每 tick 檢查已走路徑的下一段仍可通行才沿用。
5. 每 tick 全圖 A* 上限 32 次；回巡邏點也走同一 solver＋上限，失敗不得直線穿牆。安全區規則（`GameData.h:472-483`）保留。

## 5. 客戶端預測與和解（Prediction & Reconciliation）（Codex 擁有，提案）
1. ClientCore `SelfPrediction` 的 Move 與 Acknowledge 重播都用同一 `CollisionView` 與同一 `SweepAabb`。
2. `Presented()` 的平滑 offset：本地預測發生碰撞或收到被擋的 SelfAck 時**立即清除 offset**（或把平滑結果再 clip 一次），不把渲染位置推入牆。
3. 撤回 r1「誤差應為 0」：兩端送達時序與 credit 不同，和解仍會發生；目標是「伺服器位置永不在牆內」與「差異有上界」，以 golden vector 驗證定點 solver 在 MSVC／MinGW／GCC 輸出逐位元相同（solver 純整數，這個宣稱才成立）。
4. Shared 程式碼仍禁止 `-ffast-math`／`/fp:fast`（float→定點轉換仍需一致）。

## 6. CPU 預算（估算，未實測）
掃掠訪問格數普通速度 ≤ ~9 格、GM 10 倍 ≤ ~83 格（上限 256）。估每次 0.1–1 µs；256 人 × 30 Hz ≈ 每 tick 26–260 µs。A* 最壞每 tick ≈ 1.3 ms（32 次 × 40 µs）。合計仍 < 33.3 ms tick 的 5%，**但必須以** `tests/persistence/net_bot_load.cpp` **256／1000 bot 實測**（`Server/Core/TickMetrics.h` 的 p50/p95/p99、input→ack p95，off/shadow/enforce 比較，差異 < 5%）後才可作結論。

## 7. 測試計畫
1. **Golden**：§2.2 位元組 fixture；5 張小圖（空地、走廊、L 牆角、1 格縫、斜對角兩格縫不可過）＋擦角但端點都在空地、恰好相切、起點在格界、負/界外座標、零長段、**7.5 格 GM 掃掠穿過 1 格薄牆必被擋**；三種編譯器逐位元比對。
2. **性質測試（Property Test）**：隨機地圖＋100 萬步：(a) 落點永不使身體與阻擋格重疊；(b) 扣款 = 路徑長且 ≤ credit；(c) 全空地圖、`CollisionView=nullptr` 時與舊 `Move` 逐位元相同；(d) 256 上限耗盡時位置與 credit 都不變。
3. **Parser fuzz**：截斷、翻位元、headerBytes=64 的舊草稿檔、width×height 溢位、尾隨位元組 → 全部拒絕，ASan（AddressSanitizer）乾淨。
4. **突變測試（Mutation Testing）**：拿掉 sha256 檢查；只驗終點；扣弦長而非路徑長；撞牆仍扣全額；角落 tie 允許滑動；cap 耗盡回傳終點；HandleMove 繞過碰撞；BFS 只查格中心。
5. **shadow 不改狀態**：shadow 模式下位置與 credit 與 off 逐位元相同。
6. **兩入口**：舊協定 bot 與 Motion bot 各對牆走 60 秒，伺服器位置永不進牆。
7. **地圖身分**：revision 不符拒入；換圖後舊 prediction/baseline 不被使用（與 H1 resync 互動）。
8. **負載**：§6。

## 8. 旗標上線
- `--collision off|shadow|enforce`（預設 off）。非 off 需 `--map-file`；`--map-size > 4096` 時非 off 拒絕啟動。
- shadow：計算但不改位置／credit，記錄 `collision_would_block`、`collision_cap_reject`、CPU。
- enforce：**兩個移動入口同時**；不分階段。
- 客戶端：新 exact-build profile（配號表與 H1 審查「固定功能表」原則）宣告支援 1066 與碰撞預測；舊客戶端在 enforce 世界被要求更新（產品決策 T3）。

## 9. 風險
| 風險 | 等級 | 處理 |
|---|---|---|
| 無伺服器碰撞（R-37，已登記） | Medium | 本設計 |
| 定點 solver 與客戶端不一致 → 回彈 | Medium | 純整數 solver＋跨編譯器 golden |
| 舊存檔角色在新牆內 | Medium | §3.5 放置＋無解拒入 |
| 舊入口繞過碰撞 | Medium | §3.4 單一入口函式＋突變測試 |
| A* 尖峰 | Low | 上限＋TickMetrics |
| 地圖檔損毀／替換 | Medium | 全欄位驗證＋sha256，失敗拒絕啟動 |
| 公式地圖出生點落在新阻擋格 | Medium | mapgen 驗證報告先行 |

## 10. 開放產品問題（含建議答案）
| # | 問題 | 建議 |
|---|---|---|
| T1 | Water 能不能走？ | 不能 |
| T2 | 飛行怪穿地形？ | v1 不行，mask 預留 |
| T3 | 舊客戶端遇 enforce？ | 強制更新 |
| T4 | /unstuck？ | 要，60 s 冷卻，走 §3.5（只到同連通區，不跨牆捷徑） |
| T5 | 公式地圖出生點不合法時？ | 開路或移點，由 mapgen 報告決定 |
| T6（新） | 身體半寬 0.3125 格是否接受（決定窄通道體驗）？ | 接受 |
| T7（新） | 攻擊是否需要 LOS（否則可隔牆打）？ | 要；見 `lag-compensation.md` §3.4 |

## 11. 工作分配（估算，未實測；r2 上修）
| 工作 | 擁有者 | r1 | r2 |
|---|---|---|---|
| `Shared/CollisionRules.h`、`Shared/MapFormat.h`、定點 SweepAabb、Plan/Commit 拆分 | Codex（Claude 提案草稿） | 2 天 | 3 天 |
| `.mmomap` 載入／驗證、`--map-file`、`--collision`、`AuthoritativeMove` 兩入口、放置規則（全部授權移置點）、terrain-hit 計數 | Claude | 3 天 | 4.5 天 |
| 怪物掃掠＋A*（禁切角、cache key、上限） | Claude | 2 天 | 2 天 |
| `tools/mapgen` 與驗證報告 | Claude | 1 天 | 1.5 天 |
| tests/**（golden、性質、fuzz、突變、兩入口、shadow、負載） | Claude | 3 天 | 4 天 |
| MapDescriptorV2（1066）codec、客戶端地圖身分／ready、預測共用 solver、平滑 clip | Codex | 3 天 | 3.5 天 |
| 根 CMakeLists | Codex | 0.5 天 | 0.5 天 |
| **合計** | | Claude 9／Codex 5.5 | **Claude 12／Codex 7** |

## 12. 工程待查（非產品決策）
- 1/64 定點與 `--map-size` 4096 時的 int64 範圍（4096×64 = 2^18，乘積遠低於 2^63，預期無問題，需單元測試確認）。
- `S2C 1066` payload 與 exact-build feature table 需與 H1、Ping/Pong 一起凍結（配號表）。
