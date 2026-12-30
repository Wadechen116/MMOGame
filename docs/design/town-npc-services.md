# 城鎮與 NPC 服務設計（Town & NPC Services）— rev2（2026-12-31）

## 變更紀錄（changelog）

| 版本 | 日期 | 內容 |
|---|---|---|
| v0.1 | 2026-12-30 | 初版草案（commit 6225084）。城鎮暫名 Lumenhold、1000×1000、強化 +12、坐騎與貨幣待決。 |
| rev2 | 2026-12-31 | 對齊 `claude/exp16-rehearsal` HEAD 97c3191 的實作與使用者決定：城鎮改名「愛丁堡城」、200×200、`Shared/EdinburghCityLayout.h`；17+3 欄與版本化遷移；Sniper（id 4）；金幣＋點數；強化 +15 與損毀／保護；坐騎租用＋永久與到期編碼；凍結的 wire 文件 `town-services-wire-v1.md`（取代 v0.1 的估計大小）；新增祝福女神、寵物、坐騎能力（進行中）；逐條回應 Codex 審查 T1–T6（`build-reports/continuous-20261229/coordination/town-doc-review-20261230T1401Z.json`）；風險編號改為對齊 blueprint（v0.1 的 R-64..R-70 提案編號作廢）。 |

**標示規則**：本文每個數字標為「**已確認（confirmed）**」（使用者決定或已實作並有測試）或「**提案（proposal, tunable）**」（可調，未經使用者核准）。所有名稱皆為原創，不使用 Dekaron 的名稱、數值或美術。

相關文件：
- `docs/design/edinburgh-city.md`（Codex）：愛丁堡城地形契約、坐騎／寵物能力語意、女神服務與共同交易規則。
- `docs/design/town-services-wire-v1.md`：凍結的 DevelopmentTownV1 線路格式（wire format），**所有封包大小以該文件為準**。
- `docs/design/dungeon-instance-host.md`：副本實例主機（instance host）；坐騎「副本內禁騎」與跨節點換圖規則依此。
- `docs/PROJECT_BLUEPRINT.md` §14.6：風險 R-61..R-64（R-64 為城鎮交易崩潰窗口）。

## 0. 進度狀態表（status）

狀態定義：**完成**＝伺服器＋線路＋客戶端已接並有測試；**僅伺服器（server-only）**＝伺服器邏輯與測試完成，未上線路或未接 GameServer；**等 Codex**＝等待 Codex 的線路（wire）或使用者介面（UI, User Interface）；**未開始**；**進行中（in progress）**。

| 功能 | 狀態 | 證據／缺口 |
|---|---|---|
| 安全城鎮 map 3（無怪、無 PvP（Player versus Player，玩家對戰）） | 僅伺服器 | p1town：`TownRules.h`、`wholeMapSafe`；live 零怪尚無 E2E（end-to-end，端到端）證據 |
| 愛丁堡城地形（護城河、橋、流水、砌石城牆） | 等 Codex／owner 採用 | edin：`EdinburghCityLayout.h` `TileAt` 與畫面已匯入；伺服器 `SendMapData`／碰撞格仍用通用公式，尚未採用 |
| 城鎮傳送門 | 僅伺服器 | `Server/Data/portals_town.txt`（102/202/301/302） |
| NPC 註冊表與互動距離 | 完成（開發 profile） | p1town `NpcRegistry` + twire 1100–1103 |
| 商店買賣（金幣／點數） | 完成（開發 profile） | twire 83/84、1104–1106；twstore 收據（receipt）與重啟測試，ctest 286/286 |
| 點數錢包持久化 | 僅伺服器（SQLite） | twstore `DbWalletStore`；PostgreSQL（PG）啟動時拒絕 |
| 17 欄裝備模型與舊存檔遷移 | 僅伺服器（未接 GameServer） | p2items `EquipLayout`、twpersist `MigrateLegacyEquipment`；1107 Equipment 已定義但登入流程未用新模型 |
| 強化 +15、保護道具 | 僅伺服器；等 Codex wire | p3enh `Enhancement`；尚無 C2S 強化 opcode |
| 打孔／鑲嵌／拆除 | 僅伺服器；等 Codex wire | p3enh `Socketing` |
| 坐騎購買／召喚／速度 | 僅伺服器；等 Codex wire | p4mount `Mounts`、`MountedMoveSpeed`；無 Mount 訊息 |
| 坐騎物種能力（防禦／格檔／閃避／爆擊率／掉寶／回血／組合技） | **進行中**（lane comp） | 共用契約 `Shared/CompanionEffects.h` 已匯入；伺服器套用未完成 |
| 寵物店與寵物能力 | **進行中**（lane comp） | 尚無寵物 catalog／NPC |
| 祝福女神（恢復 HP/MP/狀態） | **進行中**（lane comp） | 尚無 NPC 實體與服務 id |
| Sniper 職業（id 4） | 等 Codex（數值／技能）；伺服器驗證未開始 | `Shared/GameTypes.h` 已有 `Sniper = 4`；GameServer 建角與 `ApplyRecord` 仍以 Assassin 為上限（見 §3.3） |
| 藥品冷卻 | 僅伺服器 | p2items `PotionCooldown` |
| 倉庫、傳送師服務 | 未開始 | 只有 NPC 資料 |

## 1. 已確認決定 vs 提案（回應 T1）

| 項目 | 狀態 | 內容 |
|---|---|---|
| 城鎮名稱 | 已確認 | map 3 =「愛丁堡城」（Edinburgh Castle City），原創歐洲城堡風格：護城河、橋、流水、砌石城牆 |
| 貨幣 | 已確認 | 金幣（gold）＋點數（points） |
| 強化失敗 | 已確認 | 自 +5 起失敗降級；**+8 以上失敗可能損毀**；有保護道具 |
| 「+8」的意義 | 已實作（待使用者覆核） | 指**目前等級** ≥ +8（即嘗試 +9 以上）；`enhance_table.txt` 以目標等級列：level 6–8 降級、level 9–15 可損毀 |
| 損毀機率 30% | 提案（tunable） | `break_bp 3000` |
| 坐騎 | 已確認 | 租用 7 日、30 日，以及永久 |
| 槍類 | 已確認 | 單槍、雙槍屬於新職業 Sniper（class id 4） |
| 近戰／遠程分類 | 已確認（使用者 2026-12-30 指示「職業有區分遠程攻擊、近程」） | 近戰（melee）：Warrior、Assassin；遠程（ranged）：Archer、Mage、Sniper。Codex T3 曾將此列為提案，rev2 以使用者原話為準；權威 metadata 仍由 Codex 放在 Shared |
| 雙手武器鎖副手 | 已確認 | 雙手、雙槍、雙刃、爪佔 MainHand 並鎖 OffHand |
| 坐騎爆擊加成 | 已確認 | 為**爆擊率**（critical chance），不是爆擊傷害 |
| 要求的服務 | 已確認 | 坐騎、武器、裝備、強化材料、打孔、祝福女神、寵物 |
| 寶石拆除政策、損毀物品是否可修 | 待使用者決定 | 目前實作：拆除可用拔除器保留寶石；損毀物品標記 broken 由呼叫端刪除 |

## 2. 城鎮地圖：愛丁堡城

- **地圖 id 3**（已確認，已實作）；region 1；Gateway 需 `--allow-region 1:3:1`。
- **大小 200×200**（已確認，已實作；v0.1 的 1000×1000 作廢）。執行：`--map-id 3 --map-size 200 --portals Server/Data/portals_town.txt --enable-portals`。
- **出生廣場 (50,50)**（已實作）。
- **地形**：`Shared/EdinburghCityLayout.h` 的 `TileAt(x,y)`，細節見 `edinburgh-city.md`。護城河外框 `[22,78)×[24,78)`、城內島 `[27,73)×[29,71)`、四座橋、五格寬城門（皆為 Codex 契約數值）。**伺服器尚未採用**：`SendMapData` 與碰撞格必須同時改用 `TileAt`，否則只是畫面改變。
- **安全規則**（已實作）：`IsSafeMap(3)` → 0 隻怪物、`Targetable()` 一律為 false；`AllowPvp(3)=false` 是未來 PvP 路徑必須查的閘門。
- **NPC 表**（已實作，`Server/Data/town_npcs.txt`；座標屬提案）：

| id | 名稱 | 服務 | x,y |
|---|---|---|---|
| 1001 | Armsmaster Kael | 武器 | 40,38 |
| 1002 | Plate-Warden Odessa | 防具 | 50,38 |
| 1003 | Trinketeer Lyss | 飾品 | 60,38 |
| 1004 | Forgemaster Brannoch | 強化（含強化材料） | 66,46 |
| 1005 | Gemcutter Ilvane | 打孔 | 66,54 |
| 1006 | Herbalist Mirelle | 藥品 | 40,62 |
| 1007 | Vaultkeeper Dorran | 倉庫 | 50,62 |
| 1008 | Stablemaster Teodric | 坐騎 | 60,62 |
| 1009 / 1010 | Waygate Keeper Sefa / Ferryman Corvald | 傳送 | 32,46 / 32,54 |
| 待分配 | 祝福女神、寵物商 | 恢復 HP/MP/狀態；寵物 | 待 owner 分配 id 與服務位元（進行中） |

- **傳送門**（已實作）：102 map1 南門→城 (26,50)、202 map2 南門→城 (82,50)、301 城西門→map1 (504,880)、302 城東門→map2 (504,880)。
- 怪物不換圖：被追的玩家進傳送門後，怪物失去目標並在原地圖回歸（leash）。

## 3. 物品模型

### 3.1 裝備欄位（已確認，已實作於 `Server/Items/EquipLayout`）

17 個有效欄位＋3 個保留（容量 20）：0 MainHand、1 OffHand、2 Head、3 Chest、4 Hands、5 Legs、6 Feet、7 Belt、8 Necklace、9–10 Earring、11–12 Bracelet、13–14 Ring、15 Wings、**16 Mount**。17–19 保留，存檔中出現即視為損壞（Corrupt）拒絕。

持握規則：雙手類（TwoHandSword、TwoHandAxe、TwoHandStaff、TwoHandCrossbow、DualGuns、DualBlades、Claws）佔 MainHand 並鎖 OffHand；裝雙手武器時若副手有盾則自動卸到背包，背包滿回 `InventoryFullForAutoUnequip` 且狀態不變。成對飾品先填空位。

### 3.2 版本化欄位遷移（versioned slot migration，回應 T2）

- 舊模型 6 欄（`MAX_EQUIP_SLOTS`=6）。舊→新對應（已實作，`items::LegacySlotToNew`）：**舊 0→MainHand(0)、舊 1→Chest(3)、舊 2→Head(2)、舊 3→OffHand(1)**。
- **舊 4、5（及任何 ≥6）不猜測**：原樣存入 `town_legacy_equip_overflow`，數量保留（測試驗證 6 == 6）；由呼叫端日後決定送背包或郵件（待決，未實作）。
- 遷移版本：TownItemStore 使用自己的標記表 `mmo_town_items_meta`（schema v1），不讀寫 `PRAGMA user_version`，也**不借用既有 `dataVersion`**（它有並行控制語意）。每角色一列 `town_legacy_migrated` 標記確保只做一次；第二次回 `AlreadyMigrated`，舊表不被改動，既有新模型資料不被覆寫；UID 為部分唯一索引，同一 UID 不能裝兩次。
- 缺口：遷移尚未在登入流程呼叫；真實舊存檔驗證未做；PG 版未實作（DDL `town_items_pg.sql` 未執行）。

### 3.3 Sniper 全伺服器驗證（回應 T3）

`Shared/GameTypes.h` 已有 `Sniper = 4`，wire capability `Sniper=16`；p2items `ToSharedClass` 已映射。**以下伺服器路徑仍以 Assassin 為上限，必須逐一放寬並加測試**（未開始）：
1. 建角驗證 `GameServer.h`（`characterClass > Assassin` 拒絕）。
2. `ApplyRecord` 讀檔驗證（`classId > Assassin` 拒絕）。
3. SQLite／PG 角色列範圍檢查、預設屬性、技能表、職業可用武器表（`classMask`）。
4. 近戰／遠程 metadata 讀自 Shared，不在伺服器另立一份。
前置條件：Codex 提供已核准的 Sniper 基礎數值與技能。伺服器本地 id 不構成 wire 契約。

### 3.4 物品實例（item instance）

每件可強化物品有 64 位元 UID，持久化欄位（已實作，`town_item_instances`）：item_id、category 0..3、enhance、broken、socket_count 0..4、gem0..3、expires_at_ms。線路上的 ItemInstance 為 42 B，詳見 wire 文件；本文不再估算。

## 4. NPC 服務框架

- 互動距離由伺服器以權威座標 `CanInteract` 判定（已實作）。
- 對話 context：每 session 單調遞增 u64；在換 NPC、超出距離、死亡、換圖（傳送凍結）、斷線時以 1103 關閉（已實作）。
- NPC 只透過 AOI（Area of Interest，視野範圍）3×3 格出現／消失（1100/1101）。
- 服務位元（已確認於 wire）：Shop=1、Enhance=2、Socket=4、Mount=8、Teleport=16、Warehouse=32；女神、寵物需要新位元與新 profile，不能直接擴張 `0x3f`。
- **冪等性（idempotency）**：每筆 Buy/Sell 以 op 收據（op receipt）處理，opId = `tw1:<char>:<B|S>:<requestId>`；同指紋重送回放結果不重扣，不同指紋回 Conflict（已實作）。

## 5. 線路協定（回應 T4）

**不再估算大小。** 唯一來源：`docs/design/town-services-wire-v1.md`（凍結，含 golden bytes）。Profile **DevelopmentTownV1 = Hello (protocol 1, build 5)**；town 開啟時其他 build 回 UpdateRequired。

| 方向 | opcode | 訊息 |
|---|---|---|
| C2S | 81–84 | Interact、CloseRequest、Buy、Sell |
| S2C | 1100–1107 | NpcSpawn、NpcDespawn、DialogOpen、DialogClose、ShopList、ServiceResult、Wallet、Equipment |

C2S 80 是能力宣告（capabilities），不被 town framer 接受為服務請求；85–95 未開放。強化、打孔、坐騎、女神、寵物的訊息**尚未分配**，需 Codex 新 profile；舊 6 欄客戶端相容與點數可見性依 profile 決定。

## 6. 貨幣：金幣與點數（回應 T5）

| 項目 | 內容 | 狀態 |
|---|---|---|
| 線路寬度 | Wallet gold/points 皆 u64；餘額與價格上限 INT64_MAX | 已確認（wire） |
| 金幣權威 | 舊 `PlayerEntity::gold`（uint32，角色快照）仍是唯一權威；`town_wallets.gold` 恆為 0 | 已實作 |
| 點數權威 | TownItemStore `town_wallets.points`（int64 ≥ 0） | 已實作（SQLite） |
| 點數來源（source） | 目前只有開發／測試用 `SaveWallet`；正式來源（儲值、活動、GM 指令）未定 | 待使用者決定 |
| 點數用途（sink） | 保護道具（Warden Seal 70008、Anchor Seal 70009）、Gloamwing_Drake 坐騎、目錄中 currency=Points 的物品 | 已實作；價格為提案 |
| 原子重試 | 點數增減與收據同一交易提交；重送依收據回放 | 已實作 |
| 不重擲（no-reroll） | 強化／打孔結果必須寫入收據後才回覆，重連重送回放同一結果 | 設計已定；強化尚未上線路，未實作 |
| 殘餘風險 | 點數＋收據 與 金幣＋背包快照 是兩個交易；兩者之間崩潰會遺失一次交付，重試回 Conflict 不重扣 → **R-64**；修法為 outbox（寄件匣）在世界進入時補發 | 開放 |
| 用戶端契約 | requestId 必須跨 session 每角色唯一（例如時間種子 u64） | 等 Codex |

## 7. 藥品

HP 與 MP 各一共享冷卻群組（已實作 `PotionCooldown`）；冷卻秒數、回復量與價格見 `item_catalog_town.txt`，全為提案（tunable）。

## 8. 強化（enhancement）

- 等級 +0..+15（已確認上限，已實作）。
- 失敗：+0..+4 不變；自 +5 降 1 級；目前 ≥ +8 時以 `break_bp` 機率損毀，否則降級（規則已確認；30% 為提案）。`allow_break 0` 可全域關閉損毀。
- 保護道具（已確認存在；價格為提案，以點數購買）：Warden Seal 70008（損毀→改降級）、Anchor Seal 70009（降級→不變）；兩者同用＝不變；每次已提交的嘗試都消耗。
- 成功率、費用、材料（70001–70003）、屬性加成見 `Server/Data/enhance_table.txt`，全部為提案。範例：目標 +1 100%、+6 60%、+9 32%、+15 5%（提案）。
- 原子性：先全部驗證再提交；成功與失敗皆扣一次費用。失敗分支固定擲兩次亂數（成功、損毀），使亂數用量與政策無關。
- 物品 id 700xx 為暫用，需 catalog owner 正式分配。

## 9. 打孔與鑲嵌（socketing）

- 孔數上限（已實作；數字為提案）：武器 3、防具 2、飾品 1、翅膀 0。
- 打孔失敗消耗鑽具與金幣；鑲嵌消耗寶石；拆除：銷毀或用拔除器（Gem Prier 70102 + 10000 金幣，提案）保留 → 政策待使用者決定。
- 費用與成功率見 `Server/Data/socket_table.txt`（提案）。

## 10. 坐騎（mounts）

- 目錄 `Server/Data/mount_catalog.txt`（已實作；名稱原創，數值為提案）：Dustmane_Pony ×1.30、Ashhorn_Stag ×1.45（金幣）、Gloamwing_Drake ×1.60（點數）；每種有 7 日／30 日／永久。速度倍率合法範圍 (1,2]。
- 狀態機（已實作）：None → Casting 1.5 s（移動 >0.05 格或受擊取消）→ Mounted。手動、受擊、攻擊、技能、進副本、死亡、換圖、到期時下馬；換圖不自動重新召喚。仇恨中或最後攻防 5 s 內不可召喚（數值為提案）。
- 移動驗證：`MountedMoveSpeed(base, mount)` 只在 Mounted 時乘倍率，否則恰為 base；`MovementRules` 0.25 s 容差不變。坐騎在仇恨中無法上，故不是戰鬥逃生手段。
- 允許區域：安全城鎮與野外可騎；副本一律拒絕（含 instance host 節點，見 `dungeon-instance-host.md`）。
- **物種能力**（已確認清單，數值待 catalog）：跑速、防禦、格檔、閃避、**爆擊率**、掉寶率、每秒回血、組合技。語意與單位（機率以 basis points，10000=100%）見 `edinburgh-city.md` 與 `Shared/CompanionEffects.h`。伺服器套用為 lane comp **進行中**。

### 10.1 到期編碼與時鐘（回應 T6）

- 儲存：`town_mounts.expires_at_ms`，**int64 Unix 毫秒**（伺服器牆鐘），取代 v0.1 的 uint32 秒。
- 永久：目前實作以 `expires_at_ms = 0` 表示永久。Codex 要求「不要從 0 推論永久，除非核准」→ **rev2 提案**：新增明確 `kind` 欄（Rental=1／Permanent=2），0 只作為 Permanent 的附屬值；待 Codex 與使用者核准後遷移（未實作）。
- 續租：從 max(now, 現有到期) 延長；購買永久覆蓋租用；到期值溢位拒絕（已實作）。
- 離線：到期以牆鐘計算，離線期間照樣流逝；登入時與每次召喚、每 tick 騎乘時檢查，已過期即下馬並拒絕召喚，物品不刪除可續租（已實作判定；登入檢查待接線）。
- 時鐘回撥：伺服器不信任客戶端時間；牆鐘倒退時不延長租期——提案以「已記錄的最大 now」做單調保護（未實作）。

## 11. 寵物與祝福女神（進行中，lane comp）

- 寵物能力（已確認清單）：自動撿物、經驗值 %、協助攻擊／回血、防禦穿透（armor penetration）、機率施放魔法。語意見 `edinburgh-city.md`；數值、疊加與上限尚無。
- 祝福女神：恢復 HP、MP 與可解除的負面狀態；不復活死亡角色；收費與限速待定。
- 兩者都需要：NPC id、服務位元、新 wire profile、伺服器交易與收據。**未完成，不得宣稱已上線。**

### 11.1 實作進度補充（lane comp，d337b87）

- **NPC 種類 `Goddess = 10`（lane comp，2026-12-31）**：
  - 新增於 `NpcKind` 列舉最後，既有 1..9 不重新編號；
  - 資料 `npc 1011`（愛丁堡城廣場北側）暫存在 `Server/Data/town_npcs_goddess.txt`，等 TownWireService 接受這個種類後再併入 `town_npcs.txt`；
  - 祝福女神（Blessing Goddess）只恢復 HP（生命值，Hit Points）、MP（魔力值，Mana Points）與可解除的異常狀態（Status Ailment），不復活、不清除增益（Buff）；
  - 它不是商店表（Shop Table），也不是服務位元（Service Bit）；服務位元與 opcode 由 Codex 協調；
  - 詳見 `docs/design/companion-effects-server.md` §3。
- 寵物、坐騎物種效果與快照順序見 `docs/design/companion-effects-server.md`（伺服器純邏輯已完成，未接線路）。

## 12. 分工

- Claude：`Server/**`、`tests/**`、`Server/Data/*`、持久化。
- Codex：`Shared/*`（Protocol、GameTypes、TownItemRules、EdinburghCityLayout、CompanionEffects）、`ClientCore/*`、`ClientQt/*`、新 profile。

## 13. 待決事項

1. 點數正式來源（儲值／活動／GM）。
2. 寶石拆除：銷毀或拔除器保留。
3. 損毀物品：刪除或可修理。
4. 舊欄 4/5 溢出物品送背包或郵件。
5. 永久坐騎明確 kind 欄（§10.1）。
6. 「+8」解讀為目前等級（已實作）是否符合使用者原意。
7. Sniper 數值與技能（Codex）。
8. 女神與寵物 NPC 位置與 id。

## 14. 風險

已登錄於 `PROJECT_BLUEPRINT.md` §14.6：**R-64**（城鎮交易崩潰窗口，Medium）。R-61..R-63 為戰鬥隱私與副本風險，與本文相關處為副本禁騎（R-63）。
v0.1 的 R-64..R-70 提案編號與 blueprint 衝突，**作廢**；其中仍開放者改列為待登錄提案：裝備遷移遺失／重複（以 §3.2 測試部分緩解，真實舊存檔未驗）、強化 RNG 與持久化不同步（待強化上線路）、坐騎速度預算偽造（伺服器權威騎乘已測）、uint32 金幣上限（金幣仍為 uint32）。
