# 夥伴效果伺服器設計（Companion Effects, Server Side）

Lane comp，2026-12-31。範圍：只有伺服器端的純邏輯、資料與測試，**沒有網路協定（wire protocol）**，也**還沒有接進 GameServer**（GameServer.h 由另一條 lane 修改）。

## 1. 原則

- **伺服器權威（Server Authority）**：每個效果都只由伺服器判斷並套用；客戶端（Client）送來的數值一律不採信。
- 共用型別只用 `Shared/CompanionEffects.h`（Codex）定義的 `CatalogEntry`、`Effect`、`OwnedCompanion`、`Tenure`，不重新定義。
- 所有數值（效果大小、上限、冷卻、價格）都是**提案（Proposal），可調整（Tunable）**，不是已核准的平衡數值。

## 2. 模組

| 檔案 | 內容 |
|---|---|
| `Server/Town/GoddessService.{h,cpp}` | 祝福女神（Blessing Goddess）：恢復 HP（生命值，Hit Points）、MP（魔力值，Mana Points）與可解除的異常狀態（Status Ailment） |
| `Server/Items/Companions.{h,cpp}` | 夥伴目錄（Companion Catalog）解析、寵物（Pet）擁有權生命週期、持久化橋接（Persistence Bridge） |
| `Server/Combat/CompanionEffectResolver.{h,cpp}` | 效果快照（EffectSnapshot）、純解析器（Pure Resolver）、上限（Cap）、Tick 掛鉤（Tick Hook） |
| `Server/Data/companion_catalog.txt` | 坐騎物種（Mount Species）與寵物資料（數值皆為提案） |
| `Server/Persistence/TownItemStore.*` | 結構版本（Schema Version）v2：新增 `town_pets` 表，v1→v2 升級 |

## 3. 祝福女神

- NPC（非玩家角色，Non-Player Character）種類 `NpcKind::Goddess = 10`，加在列舉（Enumeration）**最後面**，既有數值不重新編號。資料 `npc 1011 3 50 44 90 Goddess 3 Blessing Goddess Aurelia`（愛丁堡城，廣場北側）**暫存**在 `Server/Data/town_npcs_goddess.txt`。原因是 `TownWireService::Configure`（lane twstore）會拒絕未知的 NPC 種類。等它能接受或略過 Goddess 種類之後，再把這一行併入 `town_npcs.txt`。
- 恢復：HP、MP 補滿到伺服器權威最大值；只清除 `kGoddessCleansableAilments` 內的異常狀態位元（毒、流血、燃燒、緩速、暈眩、沉默、虛弱）。詛咒（Curse）保留（提案）。
- **不復活（No Resurrection）、不清除增益（Buff）**：增益根本不是輸入，冷卻、戰鬥鎖定與坐騎狀態也都不會動到。
- 拒絕順序（Refusal Order）：NPC／距離 → 死亡（Dead）→ 戰鬥中（In Combat）→ 冷卻中（On Cooldown）→ 沒有可恢復的項目 → 金幣不足。
- 戰鬥中規則（提案）：被怪物鎖定（Aggro），或 `now < lastCombatMs + 5000 ms`（與坐騎的戰鬥鎖定 `MOUNT_COMBAT_LOCK_MS` 相同）。
- 費用與冷卻（提案）：免費，每個角色 30 秒冷卻。被拒絕時不會開始冷卻。冷卻表有上限（65536 筆），不會無限成長。

## 4. 夥伴目錄與擁有權

- 格式：`mount <id> <Name> skus=<坐騎商品 id 清單> [effect...]`、`pet <id> <Name> <gold|points> <7天價> <30天價> <永久價> [effect...]`，效果欄位寫成 `<EffectKind>=<value>/<chanceBasisPoints>/<skillId>`。整份目錄必須通過 `CompanionEffects::ValidCatalog`。
- 坐騎擁有權沿用既有模型（`MountState`、`town_mounts`，以商品 id 為鍵）。坐騎物種只是把效果掛在一組商品 id 上，**絕不替坐騎捏造實例 UID（Unique Identifier，唯一識別碼）**。
- 寵物擁有權用 `OwnedCompanion`，UID 來自 `TownItemStore::AllocateUid`。可租 7 天、30 天或永久購買：
  - 租用中再買租用：從 max(現在, 到期時間) 開始延長；
  - 租用中買永久：升級成永久，UID 不變；
  - 已經永久：拒絕（`AlreadyPermanent`），不扣款。
- 到期時間（Expiry）剛好等於 `expiresAtMs` 時就失效；`PetRoster::Tick` 會自動收回已到期且召喚中的寵物。同一時間最多召喚一隻。
- 購買是一個冪等操作（Idempotent Operation）：`BuildPetPurchaseOp` 把扣款、寵物授予與收據（Receipt）放進同一個交易（Transaction）。重送同一個 opId 不會重複扣款。

## 5. 效果套用順序（關鍵設計）

既有坐騎政策：攻擊、使用技能或受到傷害都會下坐騎。可是坐騎的防禦、格擋、閃避、爆擊與連擊效果正好在戰鬥中才會用到，所以必須定出明確的順序：

1. 每個戰鬥動作（Combat Action）**開始時**，先對攻擊者與防禦者各拍一張 `EffectSnapshot`（效果快照）。
2. 攻擊者的**爆擊機率（Critical Chance）**取自這張快照，也就是**這個動作造成下坐騎之前**的狀態。所以「下坐騎的那一擊」仍然吃得到坐騎的爆擊加成。
3. 防禦者的**防禦（Defense）、格擋（Block）、閃避（Dodge）**取自防禦者在命中結算（Hit Resolution）時的快照。**命中結算完之後**才執行被打而下坐騎。所以「把人打下坐騎的那一擊」仍會被坐騎的格擋擋下。
4. 下坐騎之後，下一個動作的快照沒有任何坐騎加成。
5. 寵物效果與是否騎乘無關。

`ResolveAttackAction` 依序執行：拍兩張快照 → `ComputeModifiers` 與 `ResolveHit` → `attacker.OnAttack`（下坐騎）→ 沒被閃避時執行 `defender.OnDamaged`（下坐騎）。被格擋的攻擊仍算被命中，所以會下坐騎；被閃避的攻擊不會讓人下坐騎（提案）。

擲骰順序固定為：閃避 → 格擋 → 爆擊 → 魔法觸發（Magic Proc）。被閃避就停止；被格擋就不會爆擊（提案）。機率是 0 時不擲骰；機率 ≥ 100% 時也不擲骰，直接成立。亂數產生器（RNG，Random Number Generator）可注入（Injectable），方便測試。

## 6. 上限（全部為提案）

| 項目 | 上限 |
|---|---|
| 總格擋率、總閃避率 | 40% |
| 總爆擊率 | 50% |
| 寵物魔法觸發 | 20% |
| 坐騎防禦加成、寵物護甲穿透（Armor Penetration） | 5000 單位；有效防禦最低為 0 |
| 跑速加成 | +100%；總移動倍率 ≤ 2.0 |
| 掉寶率、經驗值（XP，Experience Points）加成 | +100%；掉落機率 ≤ 100% |
| 每秒回血（HP/s） | 500；一次停頓的 Tick 最多只算 5 秒 |
| 自動拾取（Auto-Loot）半徑 | 8 格；每個 Tick 最多 4 件 |
| 寵物協助攻擊／治療 | 5000；每 2 秒一次；血量低於 50% 才治療 |

## 7. Tick 掛鉤（給 GameServer lane 接線）

- `RegenTick`：只在騎乘中、活著時回血；以整秒計算，`carryMs` 保留不足一秒的餘數。
- `ApplyExperienceBonus`：計算時不會溢位（Overflow），結果飽和（Saturate）在上限。`ApplyLootBonus`：只在騎乘中生效。
- `SelectAutoLoot`：需要有召喚中的寵物；只撿 `eligible` 的掉落物，由呼叫端依隊伍拾取規則（30 秒獨占）、擁有者與背包空間判斷；近的先撿。
- `PetAssistTick`：協助攻擊與治療。
- `CompanionMoveSpeed`：給移動驗證使用的速度上限。

## 8. 持久化（Persistence）v2

`mmo_town_items_meta` 的版本從 1 升到 2。新增 `town_pets(uid, character_id, catalog_id, tenure, expires_at_ms, summoned)`，並加上部分唯一索引（Partial Unique Index），保證每個角色最多只有一隻召喚中的寵物。

- 升級時，v0→v2 與 v1→v2 都在同一個 `BEGIN IMMEDIATE` 交易內完成。
- 以下情況視為 Corrupt：v1 標記卻有 `town_pets` 表、v2 標記卻少了這張表、資料列不合法、UID 不在計數器之後。
- 主結構的 `PRAGMA user_version` 不會被讀取或寫入。

## 9. 測試與變異測試（Mutant）

`tests/comp/companion_server_tests.cpp` 涵蓋：

- 女神：恢復、拒絕、冷卻；
- 目錄：接受與拒絕；
- 租期到期；
- 快照順序；
- 上限；
- 回血；
- 自動拾取；
- 持久化來回（Round Trip）與 v1→v2 升級。

變異測試（必須失敗）：

- `COMP_MUTANT_BONUS_AFTER_DISMOUNT`：下坐騎後仍沿用坐騎加成；
- `COMP_MUTANT_NO_CAP`：不套用上限。
