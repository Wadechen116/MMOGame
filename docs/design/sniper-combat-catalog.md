# 狙擊手與職業戰鬥資料契約

`Shared/CharacterCombatCatalog.h` 是可供伺服器採用的純資料目錄，不會自行開放狙擊手、改變 profile、替角色扣魔力、觸發技能或調整現有戰鬥判定。實際是否允許職業／技能、如何套用數值與資料持久化仍由伺服器決定。

## 既有四職業

`Records` 的前 16 筆逐欄對齊 owner `df6120c` 的 `Server/Core/GameData.h::InitializeSkills`：ID、名稱、類別、MP、冷卻、傷害百分比與技能 range 都保留。Warrior 使用 1–4、Mage 使用 5–8、Archer 使用 9–12、Assassin 使用 13–16，不重新編號。名稱也必須與 `CharacterClassMetadata::SkillName` 一致。

`rangeMilliTiles` 使用千分之一格；轉回舊 `SkillData.range` 時為 `float(rangeMilliTiles) / 1000.0f`。既有值 1.5、2、2.5、3、5、6、8、10 都可準確重建舊 float；測試會從凍結的 owner 原始碼解析全部四個陣列，再逐筆比對，並保留來源 SHA256。`damagePercent` 必須可表示為舊欄位的正 int32；120 表示 120%，不是浮點乘數 120.0。

## 狙擊手初始提案

下列全部是 **DEVELOPMENT PROPOSAL，可調整的初始數值，未經使用者核准為正式平衡**。以現有弓箭／刺客技能的 MP、冷卻與百分比尺度為參考。只有 `Policy::DevelopmentProposal` 才能取得 17–20；`Policy::Legacy` 會拒絕且不更改輸出。

| ID | 名稱 | 類型 | MP | 冷卻毫秒 | 傷害百分比 | range格 |
| --- | --- | --- | --- | --- | --- | --- |
| 17 | Precision Shot／精準射擊 | Attack | 8 | 1200 | 140 | 7 |
| 18 | Burst Fire／連發射擊 | Attack | 20 | 6000 | 220 | 7 |
| 19 | Steady Aim／穩定瞄準 | Buff | 15 | 15000 | 0 | 0 |
| 20 | Piercing Barrage／穿透彈幕 | Ultimate | 60 | 35000 | 380 | 10 |

這些是既有 `SkillData` 欄位的資料，不代表已實作多段命中、穿透或穩定瞄準的增益大小。名稱不會自行授予傷害型態或狀態效果。伺服器應先明確決定每招的目標／形狀／增益與命中次數，然後接入權威 MP、冷卻與一次性結算；禁止把 Burst Fire 名稱解讀成在 220% 之外再無條件乘三次。Buff 的零傷害／零 range 與既有 War Cry／Eagle Eye 資料形狀一致，仍需要實際效果政策。

## 基本攻擊與全域施法距離

這個表與每一招 `SkillData.range` 是不同欄位，不應互相覆寫。凍結的 owner `GameServer::CheckSkill` 對 Attack／Ultimate 直接以 `c.data.range` 檢查目標距離；該欄是技能的目標 reach，不是 AoE radius，而 `SKILL_CAST_RANGE` 目前並非這段檢查的額外全域上限。

因此，已註冊技能仍應使用其明確的 per-skill reach。class cast range 提案只能作沒有具體技能定義時的 fallback／UI 提示，或等待 owner 明確的新規則。不能直接把它額外 clamp 在現有技能上：Mage Meteor 的舊 range 是 8 格，已高於舊全域常數 5；提案 Sniper Piercing Barrage 是 10 格，高於 class cast 提案 7。若要改成二者較小值，便是另一項須明確測試的平衡與玩法變更，本批不作此變更。舊全域常數為 `ATTACK_RANGE=2.0`、`SKILL_CAST_RANGE=5.0`。`TryGetRanges(class, Policy::Legacy, out)` 對每個有效職業身分都回傳 2000／5000 milli-tiles，沒有修改正常 Build2 的範圍，也不表示 Legacy 可登入 Sniper。

`Policy::DevelopmentProposal` 對 ranged 職業採 owner `build-reports/sniper/RESULT.md` 的倍率提案：

| 職業 | 基本攻擊格 | 全域施法格 | 備註 |
| --- | --- | --- | --- |
| Warrior | 2 | 5 | 既有值 |
| Mage | 5 | 6 | 2.5R、1.2×施法；提案 |
| Archer | 6 | 6 | 3R、1.2×施法；提案 |
| Assassin | 2 | 5 | 既有值 |
| Sniper | 7 | 7 | 3.5R、1.4×施法；提案 |

只有伺服器明確選擇新開發政策後才應使用此表。不能只因 claimed build、職業數值 ≥4、或匯入 header 就更改判定。Legacy 的四職業維持舊範圍。計算以有界整數比例完成，拒絕不可整除或溢位，失敗保持輸出不變；舊 float 常數只在經有限／正值／精確千分格檢查後轉換。

## 夥伴效果引用

目前 `Server/Data/companion_catalog.txt` 的 `ComboSkill=15` 指向 **Poison Blade（Debuff）**，`MagicProc=3` 指向 **War Cry（Buff）**。兩個 ID 都存在，但不能因此宣稱是已核准的組合技或寵物魔法。這不禁止增益型 magic proc 或 debuff 型 combo：owner 若明確允許這些型態並定義其效果、目標及次序，便可以採用；不能只憑型態或 ID 存在自動授權。

目錄查得到 ID 僅代表資料存在。伺服器仍需分開定義 proc/combo allowlist、觸發條件、合法目標、傷害與狀態範圍、MP／冷卻、以及安全城鎮限制。這批不自動將 15 或 3 綁為戰鬥觸發，也不擅自改成另一個技能。沒有核准映射時應讓該觸發能力維持停用；其餘已核准能力可以獨立運作。

## API 與驗證

- `TryGetSkill(classId, slot, policy, out)`／`TryGetSkillById(id, policy, out)`：完整 checked lookup，失敗不改 out。
- `TryGetRanges(classId, policy, out)`：明確 Legacy 或 DevelopmentProposal 政策，失敗不改 out。
- `ValidRecord(record)`：檢查身分／名稱／欄位形狀，不替代伺服器授權與平衡政策。
- Qt-style `slots`／`signals`／`emit` 巨集保持啟用的純 C++ 測試；所有 class、policy byte 值及失敗輸出、整數比例邊界、非有限 float、legacy source oracle 與完整 20 筆唯一 ID 都驗證。

純測試執行參數必須是被 pin 的 owner `GameData.h` 路徑：`character_combat_catalog_tests <owner-source/GameData.h>`。Root 的 native/CMake 接線需要把此參數放入測試命令。這不是新伺服器或實際施法測試；來源 snapshot、strict/SAN 結果與清理記錄位於 `build-reports/rc8-town-20261231/sniper/`。
