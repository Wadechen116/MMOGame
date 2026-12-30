# 城鎮與 NPC 服務設計（Town & NPC Services）— 草案 v0.1（2026-12-30）

> 狀態：設計草案，尚未實作。依專案規則「經典 PC 版 Dekaron 為玩法規則／流程／UI 佈局第一標準」（見 `dekaron-reference.md`），本文**只參考類型機制**（欄位佈局、NPC 服務種類、強化／打孔／坐騎機制、UI 流程）。所有名稱、數值、資料表皆為**原創提案（proposal, tunable）**，不沿用 Dekaron 的名稱、美術、劇情或數值表。
> 未經查證：本文對 Dekaron 機制的描述來自一般類型知識，未逐條對照官方來源，標示為「未查證（unverified）」者須在實作前確認或直接以本文原創規則為準。

## 1. 目標與原創命名表

目標：新增一張**無怪物、無 PvP（Player versus Player，玩家對戰）**的安全城鎮（safe town），集中提供 NPC（Non-Player Character，非玩家角色）服務：地圖傳送、武器／防具／飾品商店、藥品、裝備強化（enhancement）、裝備打孔（socketing）、坐騎（mount）。

城鎮名稱：**Lumenhold（光堡）**

| NPC id | 名稱 | 角色 / 服務 |
|---|---|---|
| 3001 | Armsmaster Kael | 武器商（全部武器類別） |
| 3002 | Quartermaster Ysolde | 防具商（手、腿、胸、鞋、頭、腰） |
| 3003 | Jeweler Brannoc | 飾品商（手環、耳飾、戒指、項鍊）與寶石（gem）販售 |
| 3004 | Apothecary Mirelle | 藥品商（HP/MP 藥水、回城卷軸） |
| 3005 | Forgemaster Dorran | 裝備強化（enhancement） |
| 3006 | Gemwright Talvi | 裝備打孔（socket drilling）、鑲嵌（insert）、拆除（extract） |
| 3007 | Stablekeeper Orrin | 坐騎販售與坐騎相關服務 |
| 3008 | Wayfarer Selene | 傳送師（teleporter）：付費傳送到已開放地圖 |
| 3009 | Featherwright Iona | 翅膀（wings）販售 |
| 3010 | Warden Hask | 倉庫（warehouse，P2 之後；本文先保留 id） |

## 2. 城鎮地圖

- **地圖 id：3**（世界 1，region 1；與現有 `kRegionId` 整張地圖一個 region 一致）。
- **大小：1000×1000**（沿用 `--map-size 1000`，避免多種地圖尺寸；城鎮可行走區以地形碰撞（terrain collision）限縮在中央約 400×400）。
- **安全區規則（safe-zone rule）**：
  - 地圖屬性 `safe=1`：伺服器拒絕在此地圖生成怪物（spawn table 若含 map 3 則啟動時報錯，fail-fast）；
  - 所有攻擊／技能傷害請求在伺服器端直接拒絕（回 `ActionRejected: SafeZone`），包含 PvP；
  - 只允許非戰鬥技能（例如自我增益 buff）— 是否允許列入開放決策。
- **NPC 擺位**（座標為提案）：

| NPC | x | y |
|---|---|---|
| Kael（武器） | 440 | 460 |
| Ysolde（防具） | 470 | 460 |
| Brannoc（飾品） | 500 | 460 |
| Mirelle（藥品） | 530 | 460 |
| Dorran（強化） | 440 | 540 |
| Talvi（打孔） | 470 | 540 |
| Orrin（坐騎） | 530 | 540 |
| Iona（翅膀） | 560 | 540 |
| Selene（傳送） | 500 | 500 |
| Hask（倉庫） | 560 | 460 |

- **出生／復活點（spawn/respawn）**：(500, 520)。地圖 1、2 的死亡復活點（respawn）可改為「回最近城鎮」，列入開放決策；P1 僅讓 map 3 本身的復活點為 (500,520)。
- **傳送門（portal）**，沿用 `Server/Data/portals_two_maps.txt` 語法，新檔 `Server/Data/portals_town.txt`：

```
# Format: portal <id> <srcMap> <x0> <y0> <x1> <y1> -> <world> <map> <region> <tx> <ty> [minLevel]
# Town (map 3) west gate -> map 1 center-west
portal 301 3 300 496 308 504 -> 1 1 1 500 500
# Town (map 3) east gate -> map 2 west side
portal 302 3 692 496 700 504 -> 1 2 1 130 504
# Map 1 south gate -> town
portal 103 1 496 900 504 908 -> 1 3 1 320 500
# Map 2 south gate -> town
portal 203 2 496 900 504 908 -> 1 3 1 680 500
```
目標點皆位於所有傳送門矩形之外（避免來回彈跳）。Gateway 需加 `--allow-region 1:3:1`。地圖 1 的 (500,500) 若與現有怪物生成點重疊，實作時改為安全的空地座標。

## 3. 物品模型擴充

### 3.1 裝備欄位表（equipment slot table）

| Slot id | 欄位 | 數量 | 備註 |
|---|---|---|---|
| 0 | 主手（MainHand） | 1 | 單手或雙手武器 |
| 1 | 副手（OffHand） | 1 | 盾牌、副手單手武器、或被雙手武器鎖定 |
| 2 | 頭盔（Helmet） | 1 | |
| 3 | 胸甲（Chest） | 1 | |
| 4 | 手護甲（Gloves） | 1 | |
| 5 | 腿護甲（Legs） | 1 | |
| 6 | 鞋靴（Boots） | 1 | |
| 7 | 腰帶（Belt） | 1 | |
| 8 | 項鍊（Necklace） | 1 | 補足「…」，未查證 |
| 9–10 | 耳飾（Earring L/R） | 2 | |
| 11–12 | 手環（Bracelet L/R） | 2 | |
| 13–14 | 戒指（Ring L/R） | 2 | |
| 15 | 翅膀（Wings） | 1 | |
| 16 | 坐騎（Mount） | 1 | 見 §9；或改放獨立坐騎欄 |

合計 **17 欄**；`MAX_EQUIP_SLOTS` 由 6 提升為 **20**（保留 3 個未來欄位，如時裝 costume）。

**持握規則（hand rules）**：
- 雙手武器（two-hand）裝在 MainHand，同時**鎖定 OffHand**（OffHand 必須為空；裝備時若 OffHand 有盾牌，伺服器自動卸到背包，背包滿則拒絕）。
- 盾牌只能裝 OffHand，且 MainHand 不是雙手武器。
- 「雙槍（dual guns）」「雙刃」視為一件雙手類物品（佔 MainHand + 鎖 OffHand），符合使用者「佔 2 欄」的描述；不做真正左右手分開的雙持。
- 單手杖、單手弓、單槍可搭配盾牌或副手物品 — 依職業允許表。

### 3.2 武器類別（weapon class）與職業

使用者以「佔用欄數」描述武器：1 = 單手，2 = 雙手。

| 子類型 WeaponClass | 手 | 允許職業 |
|---|---|---|
| OneHandSword | 1 | Warrior, Assassin |
| TwoHandSword | 2 | Warrior |
| Shield（副手） | 1 | Warrior（Mage 可否用盾 → 開放決策） |
| OneHandStaff | 1 | Mage |
| TwoHandStaff | 2 | Mage |
| OneHandBow | 1 | Archer |
| TwoHandCrossbow | 2 | Archer |
| SingleGun | 1 | Archer（或未來新職業） |
| DualGuns | 2 | Archer（或未來新職業） |
| DualBlades | 2 | Assassin（補足「…」） |
| Claws | 2 | Assassin（補足「…」，未查證） |

現有 4 個職業（Warrior/Mage/Archer/Assassin）不等於 Dekaron 的職業組合；槍類是否給 Archer 或預留新職業列為開放決策。

### 3.3 ItemType / 子類型變更

`Shared/GameTypes.h`（Codex 擁有）：
- `ItemType` **只在尾端追加**（保留既有數值）：`Gloves, Legs, Boots, Belt, Necklace, Earring, Bracelet, Ring, Wings, MountItem, Gem, DrillTool, EnhanceStone, ProtectionCharm`。既有 `Armor` 定義為胸甲（Chest）。
- 新增 `enum class WeaponClass : uint8_t`（如上表）與 `enum class EquipSlotId : uint8_t`。
- 物品定義表加欄位：`weaponClass`、`hands`、`classMask`、`reqLevel`、`maxSockets`、`buyPrice`、`sellPrice`、`stackMax`。

### 3.4 物品實例（item instance）

強化與打孔需要每件物品的實例狀態，現有 `InventorySlot{itemId, quantity}` / `EquipSlot{itemId}` 不足。新增：

```
struct ItemInstance { uint32_t itemId; uint32_t quantity; uint8_t enhance; uint8_t socketCount; uint32_t gems[4]; uint64_t instanceUid; uint32_t mountExpiresAt; };
```
可堆疊物品（藥水、材料）`enhance=0, socketCount=0`；可強化或打孔的物品 `stackMax=1`。

### 3.5 DB 結構遷移（schema migration）

- 新增 migration（下一個版本號）：
  - `character_items` 加欄位 `enhance INTEGER DEFAULT 0, sockets INTEGER DEFAULT 0, gem0..gem3 INTEGER DEFAULT 0, instance_uid INTEGER, expires_at INTEGER DEFAULT 0`；
  - 裝備表的 `slot` 值域擴至 0–19。
- SQLite 與 PG 兩套 schema 同步。
- 舊存檔的 6 欄對應（必須在實作前以實際程式碼確認現有 0–5 的語意）：
  - Weapon → MainHand(0)
  - Shield → OffHand(1)
  - Helmet → 2
  - Armor → Chest(3)
  - 其餘 → 依 ItemType 對應；無法對應的退回背包；背包滿則進郵件／溢出暫存（overflow）。
- 遷移只做一次，以 `data_version` 標記；附 round-trip 測試。

### 3.6 向後相容（backward compatibility）

- 舊存檔載入後，裝備欄以遷移表轉換；轉換後的新欄位預設值為 0。
- 協定（protocol）：舊客戶端若只認 6 欄，伺服器以 capability flag 決定送 6 欄或 20 欄（由 Codex 決定協定作法）。
- `MAX_EQUIP_SLOTS` 改變時，所有以它做陣列迴圈的程式碼都要經過稽核（例如 `GameData.h:202`）。

## 4. NPC 服務框架

- **NPC 實體（entity）**：
  - 伺服器端 `NpcEntity{npcId, mapId, x, y, serviceMask, shopTableId}`，從 `Server/Data/npcs_town.txt` 載入；
  - NPC 不可被攻擊、不移動，透過 AOI（Area of Interest，視野範圍）出現在客戶端。
- **互動距離**：3.0 單位（提案）；伺服器以玩家權威座標計算，含 0.5 容差。
- **伺服器權威的對話開關**：
  - 流程：C2S `NpcInteract(npcId)` → 伺服器驗證距離、地圖、存活、非交易中 → 寫入 `player.activeNpc = npcId` → S2C `NpcDialogOpen(npcId, serviceMask, shopTable)`；
  - 每個服務請求都要求 `activeNpc` 有效且仍在距離內；
  - 玩家移動超出 5.0、換地圖、死亡、斷線時，伺服器關閉對話並送 `NpcDialogClose`。
- **防作弊（anti-cheat）**：
  - 每個請求都重新檢查距離、服務權限（serviceMask）、貨幣（金幣用 64 位元檢查溢位與不足）、背包空格、欄位合法性、職業與等級需求；
  - 交易採原子性（atomic）：先驗證全部條件，再一次扣款與給物；
  - 服務請求限速（rate limit）10 次/秒；
  - 所有服務結果寫入審計日誌（audit log）。

- **NPC 種類 `Goddess = 10`（lane comp，2026-12-31）**：
  - 新增於 `NpcKind` 列舉最後，既有 1..9 不重新編號；
  - 資料 `npc 1011`（愛丁堡城廣場北側）暫存在 `Server/Data/town_npcs_goddess.txt`，等 TownWireService 接受這個種類後再併入 `town_npcs.txt`；
  - 祝福女神（Blessing Goddess）只恢復 HP（生命值，Hit Points）、MP（魔力值，Mana Points）與可解除的異常狀態（Status Ailment），不復活、不清除增益（Buff）；
  - 它不是商店表（Shop Table），也不是服務位元（Service Bit）；服務位元與 opcode 由 Codex 協調；
  - 詳見 `docs/design/companion-effects-server.md` §3。

## 5. 商店（shops）

- **購買**：`ShopBuy(npcId, itemIndex, qty)`。價格只來自伺服器表（`Server/Data/shop_*.txt`），客戶端送來的價格一律忽略。
- **販售**：`ShopSell(slot, qty)`。售價 = buyPrice × 25%（提案），強化、打孔過的物品不額外加價（避免洗錢）。
- **庫存（stock）**：NPC 庫存無限；不提供回購（buyback）（P2 以後可加）。
- **價格表（提案，tunable）**：武器 Lv1 款 200g、Lv10 款 1,500g、Lv20 款 6,000g；防具約為同級武器的 60%；飾品約 80%；翅膀 50,000g 起。
- **金幣回收（gold sink）**：商店買賣價差、強化費、打孔費、拆寶石費、坐騎租用、傳送費。每日監控總金幣增減。
- 新增 gold 相關審計計數器；之後評估 `gold` 是否改為 uint64（目前 uint32，上限約 42.9 億）。

## 6. 藥品（potions）

| 物品 | 回復 | 價格 | 需求等級 |
|---|---|---|---|
| Minor Tonic HP | 80 HP | 20g | 1 |
| Tonic HP | 250 HP | 70g | 10 |
| Grand Tonic HP | 700 HP | 220g | 25 |
| Minor Elixir MP | 60 MP | 25g | 1 |
| Elixir MP | 180 MP | 80g | 10 |
| Grand Elixir MP | 500 MP | 250g | 25 |
| Return Scroll | 傳送回 Lumenhold | 150g | 1 |

- HP 與 MP 各自一個共享冷卻（cooldown）群組，**1.5 秒**（提案）；伺服器記錄 `lastPotionMs[group]`，冷卻中的使用請求一律拒絕。
- 瞬間回復（經典風格）。
- 回城卷軸施放 3 秒，戰鬥中受擊會中斷。

## 7. 強化（enhancement）

- **等級**：+0 至 +12（提案）。
- **材料**：每次消耗 1 顆強化石 `EnhanceStone`（依裝備等級分 3 階）。
- **費用**：+1 至 +12 依序為 `200×(n²)` g。
- **成功率（提案，tunable）**：

| 目標 | +1–3 | +4 | +5 | +6 | +7 | +8 | +9 | +10 | +11 | +12 |
|---|---|---|---|---|---|---|---|---|---|---|
| 成功率 | 100% | 90% | 80% | 70% | 55% | 45% | 35% | 25% | 18% | 12% |

- **失敗規則（經典風格，數值原創）**：
  - +1 至 +4 失敗：等級不變；
  - +5 至 +7 失敗：降 1 級；
  - +8 以上失敗：降 1 級，並有 30% 機率**損毀（break）**，物品消失。是否啟用損毀見開放決策。
- **保護道具**：
  - `ProtectionCharm`（Warding Seal）：防止損毀，但仍會降級；
  - `Blessed Warding Seal`：防止降級與損毀。
  - 保護道具只在商城或稀有掉落取得 → 開放決策。
- **數值成長**：
  - 武器攻擊 = 基礎 × (1 + 0.06×n)，+10 以上每級額外 +3%；
  - 防具防禦 = 基礎 × (1 + 0.05×n)；
  - 飾品只加 +n 的固定屬性點。
- **伺服器端 RNG（random number generator，亂數產生器）**：
  - 每個程序一個以 `std::random_device` 為種子的 `std::mt19937_64`，結果只在伺服器端決定；
  - 每次擲骰記錄（玩家、物品 uid、前後等級、擲骰值）到審計日誌；
  - 測試以注入固定種子（injectable seed）進行決定性測試。
- **原子性**：
  - 扣材料、扣金幣、改等級，或刪除物品，在同一個持久化交易（transaction）內完成；
  - 結果在寫入成功之後才回給客戶端；
  - 斷線重連不可重擲。

## 8. 打孔與鑲嵌（socketing）

- **孔數上限**：

| 物品類型 | 上限 |
|---|---|
| 武器（單手） | 2 |
| 武器（雙手） | 3 |
| 胸甲、腿護甲 | 2 |
| 頭盔、手套、鞋、腰帶、盾 | 1 |
| 飾品、翅膀 | 0 |

- **打孔**：
  - 消耗 `DrillTool`（Auger Bit）1 個與 `1,000×(現有孔數+1)` g；
  - 成功率依序為 100% / 70% / 40%；
  - 失敗只消耗材料，不損毀物品。
- **寶石（gem）**：
  - 屬性寶石：攻擊、防禦、HP、MP、爆擊；
  - 3 個品級（Chipped/Clear/Radiant，原創名），從怪物掉落，也可在 Brannoc 處購買最低級；
  - 同一件物品可以鑲多顆同類寶石（是否限制 → 開放）。
- **鑲嵌**：100% 成功，消耗寶石。
- **拆除（extract）**：
  - 付 `500×品級` g，寶石有 50% 機率保留，否則銷毀；
  - 孔位保留；
  - 拆孔不可逆，不提供「封孔」。
- **原子性與審計**同 §7。

## 9. 坐騎（mounts）

- **召喚與下馬**：
  - 使用坐騎物品後施放 1.5 秒（移動或受擊中斷），之後進入騎乘狀態；
  - 再按一次、攻擊、施法、受擊、進副本或進入禁騎地圖時自動下馬。
- **速度倍率**：
  - 騎乘移動速度 = 跑步 3.0 × 1.6 = **4.8**（提案）；高階坐騎 ×1.8 = 5.4；
  - 騎乘時不可步行模式。
  - 伺服器的 `MovementRules::Budget` 必須依騎乘狀態提高速度上限，否則會誤判加速作弊；騎乘狀態由伺服器授權，客戶端不得自報。
- **與怪物追擊、仇恨（aggro）的互動**：
  - 怪物追擊速度 2.0 遠低於 4.8，騎乘可輕易甩怪；
  - 提案：騎乘中被怪物命中或進入仇恨後立即下馬，且下馬後 3 秒內不可再上馬；
  - 怪物脫離追擊（leash）規則不變。須以機器人負載（bot load）測試確認無「拉怪後騎走」造成的 leash 抖動。
- **坐騎物品與期限**：
  - 租用型：7 日（20,000g）／30 日（70,000g），以伺服器 epoch 秒 `expires_at` 記錄；
  - 永久型：從稀有來源取得；
  - 到期時自動下馬並標示過期，不刪除，可在 Orrin 處續期。
- **限制**：
  - 戰鬥中（最後一次攻擊或受擊後 5 秒內）不可上馬；
  - 副本地圖與城鎮室內區不可上馬；
  - 城鎮是否可騎 → 開放決策（提案：可以）。

## 10. 協定需求（Protocol needs，不指定 opcode；由 Codex 擁有 Shared/Protocol.h）

| 方向 | 名稱 | 用途 | 約略大小 |
|---|---|---|---|
| C2S | NpcInteract | 開啟 NPC 對話 | 4 B |
| S2C | NpcDialogOpen | NPC 服務清單與商店表 id | 12 B |
| C2S/S2C | NpcDialogClose | 關閉對話 | 4 B |
| S2C | NpcSpawn（或併入 EntitySpawn） | AOI 內的 NPC 出現 | 24 B |
| S2C | ShopList | 商品清單（id、價格） | 8 B × N（≤ 64 項） |
| C2S | ShopBuy / ShopSell | 買賣 | 12 B |
| S2C | ShopResult | 結果、金幣、變更欄位 | 16 B |
| C2S | EquipItem / UnequipItem（擴充欄位 id） | 穿脫 | 4 B |
| S2C | EquipmentFull | 20 欄完整裝備，含強化與孔資料 | 約 20 × 28 B |
| S2C | ItemInstanceUpdate | 單一物品實例變更 | 約 32 B |
| C2S | UsePotion（可沿用 UseItem） | 用藥 | 4 B |
| S2C | CooldownUpdate | 冷卻同步 | 8 B |
| C2S | EnhanceRequest | 物品欄、強化石、保護道具 | 8 B |
| S2C | EnhanceResult | 成功、降級、損毀，以及新等級 | 12 B |
| C2S | SocketDrill / SocketInsert / SocketExtract | 打孔、鑲嵌、拆除 | 8 B |
| S2C | SocketResult | 結果與孔資料 | 24 B |
| C2S | MountSummon / MountDismiss | 上馬、下馬 | 4 B |
| S2C | MountState | 廣播騎乘狀態與速度倍率（AOI） | 12 B |
| C2S | TeleportRequest | 向傳送師要求傳送 | 8 B |
| S2C | ServiceError | 統一錯誤碼（距離、金幣、欄位、冷卻等） | 8 B |

## 11. 分工（ownership split）

- **Claude**：
  - `Server/**`：NpcEntity、服務處理、安全區、RNG、遷移；
  - `tests/**`；
  - `Server/Data/*`：npcs、shops、portals_town、items；
  - 持久化（Persistence）：SQLite 與 PG schema migration。
- **Codex**：
  - `Shared/*`：ItemType、WeaponClass、EquipSlotId、MAX_EQUIP_SLOTS、Protocol；
  - `ClientCore/*`、`ClientQt/*`：NPC 對話框、商店、20 欄裝備介面、強化與打孔視窗、坐騎表現。
- **協作順序**：Codex 先合併 Shared 的列舉與訊息，Claude 再接伺服器處理器。

## 12. 分階段計畫與驗收測試

- **P1：城鎮地圖、傳送門、NPC 實體、安全區**
  - 測試：
    - map 3 啟動時若有怪物生成設定，啟動失敗；
    - 1↔3、2↔3 傳送 E2E（end-to-end，端到端）測試通過；
    - 在 map 3 對玩家或 NPC 攻擊，回 SafeZone 拒絕；
    - NpcInteract 超出距離回錯誤，距離內回 DialogOpen；
    - 走出 5.0 範圍後自動收到 DialogClose；
    - 在 map 3 死亡後於 (500,520) 復活。
- **P2：欄位模型、商店、藥品**
  - 測試：
    - 舊 6 欄存檔遷移的 round-trip 測試（含背包滿的溢出路徑）；
    - 雙手武器裝備時自動卸盾；背包滿時拒絕；
    - 職業與等級限制；
    - 竄改價格無效；金幣不足或溢位被拒；
    - 買賣後持久化重載結果一致；
    - 藥水冷卻內使用被拒；
    - 機器人負載下的商店請求延遲 p99（第 99 百分位）低於 50 ms。
- **P3：強化與打孔**
  - 測試：
    - 以固定種子做決定性測試，涵蓋成功、降級、損毀與兩種保護道具；
    - 寫入失敗時不扣材料、不改物品；
    - 斷線重連無重擲；
    - 孔數上限、打孔失敗、鑲嵌、拆除的保留與銷毀；
    - 審計日誌完整；
    - 10 萬次擲骰的成功率統計誤差小於 1%。
- **P4：坐騎**
  - 測試：
    - 騎乘速度 4.8 不觸發移動作弊，未騎乘時的 4.8 移動被拒；
    - 戰鬥中無法上馬，受擊會下馬；
    - 副本內上馬被拒；
    - 坐騎到期自動下馬；
    - AOI 觀察者收到 MountState；
    - 機器人負載下的拉怪甩脫測試：leash 正常，無同步抖動。

## 13. 待使用者決定（open decisions）

1. 強化 +8 以上失敗是否**損毀**物品（提案：30% 損毀，可用保護道具避免）。
2. 雙手武器是否鎖住副手（盾）欄（提案：是）；雙槍、雙刃是否也算雙手（提案：是）。
3. 貨幣：只用金幣，還是另加付費或點數貨幣（影響保護道具與坐騎的取得途徑）。
4. 槍類武器給 Archer，還是預留給新職業；Mage 是否可用盾。
5. 地圖 1、2 死亡後是否改為回城鎮復活。
6. 城鎮內是否可騎坐騎；城鎮內是否允許增益（buff）技能。
7. 坐騎採租用制（7/30 日），還是只有永久型。

## 14. 新風險（建議加入 §14.6；本文不修改 blueprint）

| 建議 ID | 等級 | 風險 | 擁有者 | 關閉條件 |
|---|---|---|---|---|
| R-64 | High | MAX_EQUIP_SLOTS 6→20 與裝備存檔遷移可能遺失或重複物品 | Claude/Codex | 遷移 round-trip 測試加上真實舊存檔驗證，含背包滿的溢出路徑 |
| R-65 | High | 強化與打孔的 RNG 結果若和持久化不同步（扣材料後寫入失敗，或斷線重擲）會造成複製或遺失 | Claude | 單一交易寫入、失敗注入測試、審計日誌 |
| R-66 | Medium | 坐騎提高移動速度上限後，加速作弊偵測的門檻放寬；騎乘狀態若被客戶端偽造即可加速 | Claude | 伺服器權威騎乘狀態加上移動預算測試 |
| R-67 | Medium | 騎乘速度 4.8 遠大於怪物追擊 2.0，造成拉怪甩脫與 leash 抖動，以及多人同步負擔 | Claude | 機器人負載量測 leash 與同步延遲 |
| R-68 | Medium | 金幣經濟：uint32 金幣上限與回收不足造成通膨或溢位 | Claude | 溢位測試加上金幣流量監控 |
| R-69 | Medium | 新協定（約 20 則訊息）與舊客戶端相容；EquipmentFull 封包變大 | Codex | capability flag 測試與封包大小量測 |
| R-70 | Medium | NPC 對話狀態沒有在換圖、死亡、斷線時清除，導致遠端使用服務 | Claude | P1 自動關閉測試 |
