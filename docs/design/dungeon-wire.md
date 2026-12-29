# 副本封包規格（Dungeon Wire Spec）V1 — Revision 4（修訂版 4），待 Codex 審

狀態：**設計稿，未實作、未加入 Protocol.h、未啟用**。2026-12-29，owner：Claude。Revision 2 以 HEAD d7cb489 為基準（含模型修正 628f08b、d7cb489），回應 Codex 審查 `msg:codex->claude:20261229-dungeon-root-disposition` 與 `coordination/dungeon-wire-review-0552.md`（審的是 a705517）。
依據：
- `docs/design/dungeon-instances.md` r2 §4.2（在 `.claude/worktrees/claude/exp16-rehearsal`，HEAD 17d9c0d）
- 純模型（pure model）`Server/World/DungeonInstance.h/.cpp`（同一 worktree，只讀）
- `Shared/ClientFeatureCapabilities.h`（C2S 55，bit0 = `DungeonV1`）
- `build-reports/resume-20261228/next-release-opcodes.md`（保留號碼表）
- `Shared/Protocol.h`（`PacketHeader` = `u16 type + u32 size`，`#pragma pack(1)`）
- `docs/design/r57-roster-projector.md`（提議 S2C 1067–1069、C2S 61–63）

## 0.R4 Revision 4 變更（Revision 4 changes）
回應 Codex `coordination/docrev3-review-0738.md`（審 1c9929b，含 `docrev3-review-0738-check.py` 的兩個條件式反例）。**所有 wire 版面不變**，golden 向量不變；只改語意與文字。

| # | 項目 | Revision 3 | Revision 4 | 位置 |
|---:|---|---|---|---|
| R4-1 | 1065 鍵集合 | 未明說鍵集合固定；Complete V20 只含 A、之後 filtered V10 含 B → B 被復活（resurrect） | 明定 V1 不變式（invariant）：同一 context 內 catalog／鍵集合固定，每個 Complete 列出全部鍵。另加防線：`completeVersion` 是所有列的版本下限（version floor），列只在 `V ≥ max(keyVersion, completeVersion)` 時套用 → 反例被拒 | §4.7 |
| R4-2 | 重複 ObserverExpired | 同 sourceRevision 的新封包只更新倒數，重送訊號可能被丟 | 每次觀察者登記最多一個 ObserverExpired；deliverySerial 永遠遞增；新 deliverySerial 的事件一律處理，與 sourceRevision 是否相同無關；client 視其為資訊性（informational） | §4.6.1、§4.6.3 |
| R4-3 | 過時句子 | §4.6.3 寫「觀察者只會收到 Opened 或 Failed」 | 刪除，改為完整列舉三種結果 | §4.6.3 |
| R4-4 | 恰好一個結果 | Open 但 Opened 尚未排入佇列時計時器觸發 → 未定義；排入失敗未定義 | 遊戲執行緒單一決策點（single game-thread decision point）：先發生的轉移退役觀察者；排入失敗 → context 退役 | §4.6.3 |
| R4-5 | DQ5 | 混合列缺陷在 dq6 修正中 | 混合列缺陷已在 1d62889 修正，Codex 原始碼審查通過；正式結案待 main Codex | §10 |
| R4-6 | caps55 閘門 | 只寫「中央共用衝突閂鎖」 | 引用 9d3e435 的中央 caps55 閂鎖：`FeatureCapsAllows(sid, DungeonV1)`、`FeatureCapsForbidden` | §2 |

## 0.R3 Revision 3 變更（Revision 3 changes）
回應 Codex `coordination/dungeon-wire-rev2-review-0724.md`（審 29c2c82）。**所有 wire 版面不變**，五個 golden 向量不變；只改語意與文字。

| # | 項目 | Revision 2 | Revision 3 | 位置 |
|---:|---|---|---|---|
| R3-1 | 1065 合併 | 全表單一版本，`==` 可略過 → 兩個同版本、鍵不相交的 filtered 回覆會遺失 B | **逐鍵版本（per-key version）**：每列繼承封包的 snapshotVersion；client 對每個鍵存版本，`封包版本 ≥ 該鍵已存版本` 才套用；**同版本一律套用，不略過**；Complete 是「截至版本 V 的整表」 | §4.7 |
| R3-2 | 新 context 第一個封包 | §4.6.1 說必為 Snapshot；§4.6.3 說 Pending 觀察者只收 Opened／Failed（矛盾） | 明定例外：Pending 觀察者的 Opened／Failed 帶完整狀態，可作為第一個封包（deliverySerial=1）初始化 | §4.6.1、§4.6.3 |
| R3-3 | 檢查順序 | AlreadyInside／重連與入口檢查順序未定 | 定義全序：wire → requestId 重放 → AlreadyInside → 入口 → catalog → 預期情境 → 解析實例 | §4.1 |
| R3-4 | Pending 期限到時仍 Allocating | 未定義 | 送一次 1064 event=ObserverExpired（新列舉值 8，state=Allocating）後移除觀察者 | §4.6.3 |
| R3-5 | DQ5 | 寫成 TableFull 已原子、像是已結案 | 只宣稱 TableFull 窄範圍；Codex 發現 d7cb489 的混合列（既有／新列）預檢缺陷，lane dq6 修正中，**DQ5 未結案** | §10 |

## 0. Revision 2 變更（Revision 2 changes）
| # | 項目 | a705517（Rev 1） | Revision 2 | 依據 |
|---:|---|---|---|---|
| 1 | C2S 64 | 新選，待確認 | 只保留**名稱與號碼**；由 Root 登錄 `next-release-opcodes.md`，不啟用 framer | Q1 裁決 |
| 2 | 閘門失敗 | 未知封包＋保留 `FeatureDisabled` | 只走既有未知封包拒絕；**刪除** `FeatureDisabled`（0x103 不再定義） | Q2 裁決 |
| 3 | 舊 C2S 11 | 待問 | 新 exact profile 一律拒絕，不轉譯；舊 profile 行為不變 | Q3 裁決 |
| 4 | Q4 DailyLimit 預寫 | 宣稱是缺陷 | 記錄為**不可達**；仍以結構修正（628f08b）讓拒絕路徑唯讀；另修 BossKilled TableFull 部分寫入（d7cb489，真缺陷） | §10 |
| 5 | Catalog 上限 | 16 筆，難度語意不一致 | 16 筆（catalog × **已啟用**難度）＋啟動拒絕；有限配額 ≤254；complete／filtered 取代語意 | Q5 裁決、§4.7 |
| 6 | C2S 56 | 12 B | **24 B**：加 `expectedPartyId u64`＋`expectedPartyGen u32`；加入口／範圍／catalog 授權與現有實例模板＋難度檢查 | 阻擋項 Enter |
| 7 | S2C 1064 | 28 B，單一 stateSerial | **32 B**：`deliverySerial`＋`sourceRevision`；context 生命週期；Pending 觀察者 | Q7 |
| 8 | 倒數 | 未定條件 | idle 只在實例無人時計；非 idle `FFFFFFFF`；有限值截 `FFFFFFFE`；負值→0；各 state 明定；實例關閉與個人返回分開 | Q8 |
| 9 | S2C 1065 | 16+12n，無版本 | **20+12n（≤212 B）**：`kind`、`flags.Complete`、`status`、`snapshotVersion`；只限本人；鍵唯一；filtered 合併不刪無關列 | 1065 阻擋項 |
| 10 | C2S 64 錯誤 | 只說 BadRequest，無關聯路徑 | 以 1065 `kind=QueryReply`＋`status` 關聯回覆（count=0）；query 也進 requestId 快取，可位元組重放 | Query 64 阻擋項 |
| 11 | AlreadyInside | 終局，client 等 1064 | 驗證目前 context 後**補送**新的 1064 Snapshot；同請求的快取 1063 位元組不變 | Q9 |
| 12 | requestId | 「單調遞增」＋8 筆快取 | 高水位、耗盡政策、最多 8 筆 in-flight、第 9 筆政策、位元組相同重放、晚到完成、context 退役；同 ID 不重做 Reset／Leave | 請求阻擋項 |
| 13 | 重試 | 部分非終局無條件 | Pending／NotEmpty／TicketInvalid 各有等待條件；TableFull 提示不是承諾；遺失 Create 回覆的重連冪等 | 重試阻擋項 |
| 14 | TicketInvalid | Q6 問是否斷線 | 不全面斷線；內部證實身分不符 → 拒絕＋有界日誌 | Q6 |
| 15 | C2S 55 衝突 | 未提 | 引用中央共用衝突閂鎖（central shared conflict latch）：軟停用、不斷線 | §2 |
| 16 | 開放問題 | Q1–Q9 | 只剩一題（§9） | — |

## 0.1 名詞（Glossary）
| 詞 | 說明 |
|---|---|
| LE（Little-Endian，小端序） | 所有多位元組整數低位在前 |
| C2S / S2C（Client-to-Server / Server-to-Client） | 封包方向 |
| CAS（Compare-And-Swap，比較並交換） | 模型的 assignmentGen 檢查 |
| Ledger（入場帳本） | `instance_admissions UNIQUE(ticket_id, attempt)` |
| Idempotency（冪等性） | 同一請求重送只產生一次效果 |
| Golden bytes（黃金位元組測試） | 固定輸入對應固定位元組輸出 |
| Fuzz（模糊測試） | 隨機或變異的輸入 |
| Mutant（變異體測試） | 故意植入錯誤，確認測試會失敗 |
| RTT（Round-Trip Time，往返時間） | — |
| Source revision（來源修訂號） | 權威實例狀態每次變更就加一的 `u32`，代表「資料多新」 |
| Delivery serial（遞送序號） | 每個（已驗證連線 × world × instance）訂閱各自遞增的 `u32`，代表「送出順序」 |
| Snapshot version（快照版本） | 每角色 lockout 表的單調版本，push 與 query 共用 |
| Context（連線情境） | 已驗證連線 id × world id；斷線即退役（retire） |
| High-water mark（高水位） | 該 context 已接受的最大 requestId |
| Soft-disable（軟停用） | 只關閉功能、不斷線 |

## 1. 配號
| 方向 | ID | 名稱 | 大小 | 來源 |
|---|---:|---|---|---|
| C2S | 56 | DungeonEnterV1 | 固定 **24 B** | 保留表 |
| C2S | 57 | DungeonResetV1 | 固定 12 B | 保留表 |
| C2S | 58 | DungeonLeaveV1 | 固定 12 B | 保留表 |
| C2S | 64 | DungeonLockoutQueryV1 | 8–72 B | Q1：只保留名稱與號碼，待 Root 登錄 |
| S2C | 1063 | DungeonEnterResultV1（Enter／Reset／Leave 的結果） | 固定 24 B | 保留表 |
| S2C | 1064 | DungeonStateV1 | 固定 **32 B** | 保留表 |
| S2C | 1065 | DungeonLockoutsV1（query 回覆、query 錯誤、推送） | **20–212 B** | 保留表 |

選號理由不變：55（Capabilities，5 B 宣告，維持原約定）、59、60 已占用；61–63 是 R57 的保留；舊 11 不能重用。Q1 裁決：64 只保留名稱與號碼，Root 加進 `next-release-opcodes.md`；**不**啟用 Root Protocol／framer。S2C 只用 1063–1065。

所有大小都是**本體（body）**，不含 6 B 的 `PacketHeader`。framer 驗證：固定長度 `size == N`；變長 `size == base + count*stride` 且 `count <= max`。保留欄位必須為 0。

## 2. 閘門（Gating）
以下條件**全部**成立，dungeon 封包才會被處理：
1. Server 設定 `dungeon.wire_v1_enabled`，**預設 false**。
2. 該連線已收到有效的 C2S 55，`KnownHasFeature(decl, DungeonV1)` 為真，而且中央共用衝突閂鎖（central shared conflict latch）沒有觸發。實作上（Revision 4）一律經 commit 9d3e435 的中央 caps55 閂鎖查詢：`FeatureCapsAllows(sid, DungeonV1)` 為真才處理；閂鎖進入 `FeatureCapsForbidden` 狀態後該連線的 DungeonV1 永久軟停用。dungeon handler 不自行解析或快取 55。
3. 連線的 exact build profile（精確發佈版本設定檔）允許 DungeonV1。不會隱性升級 profile。

任何一項不成立：56／57／58／64 走**既有的未知封包拒絕路徑**，server 永不送出 1063–1065（Q2 裁決）。`FeatureDisabled` 已刪除。宣告不等於許可。

**C2S 55 衝突**：同一連線送出互相矛盾的 55 宣告時，交給中央共用衝突閂鎖處理。閂鎖會**軟停用（soft-disable）** 該連線的 DungeonV1，之後的 dungeon 封包都走未知封包路徑。**不斷線**。這裡不另訂規則。

**舊 C2S 11**：新 exact profile 送 11 → 拒絕，不轉譯成 56。舊 profile 維持它自己的契約（Q3 裁決）。

模型層另有 `Config::enabledDifficultyMask`（預設只開 Normal），與 wire 開關是兩層，互相獨立。

## 3. 通用規則
- `version:u8` 一律為 1；其他值 → 丟棄，記錄 `Malformed`，不回應（防放大攻擊）。
- `requestId:u32` 的完整規則在 §6.1。
- 列舉越界（difficulty > 3、未定義的 flags 位元、非 0 reserved）→ requestId 合法時回錯誤（56／57／58 回 1063 `BadRequest`；64 回 1065 `QueryReply` + `BadRequest`），否則丟棄。
- 速率限制：每個 context 中 56／57／58 合計每秒最多 4 個，64 每秒最多 2 個。超過時丟棄並計數，**不推進高水位**。這和模型的「每帳號 10 分鐘最多建立 5 個」是不同層。

## 4. 訊息規格

### 4.1 C2S 56 DungeonEnterV1（固定 24 B）
| off | 型別 | 欄位 | 驗證 |
|---:|---|---|---|
| 0 | u8 | version = 1 | ≠1 丟棄 |
| 1 | u8 | flags：bit0 `CreateIfNone`，其他位元為 0 | 未知位元 → BadRequest |
| 2 | u8 | difficulty 0..3 | >3 → BadRequest |
| 3 | u8 | reserved = 0 | ≠0 → BadRequest |
| 4 | u32 | templateMap | 0 → BadRequest |
| 8 | u32 | requestId | §6.1 |
| 12 | u64 | expectedPartyId（client 最後看到的隊伍；單人 = 0） | — |
| 20 | u32 | expectedPartyGen（同一個隊伍的世代；單人 = 0） | — |

**預期情境（expected context）**：這是樂觀檢查（optimistic check）。Server 仍然從權威狀態推導 account、character、partyId、generation，**不信任**這兩個欄位作為身分。它們只用來比對：推導出的 (partyId, gen) ≠ (expectedPartyId, expectedPartyGen) → 1063 `ContextChanged`（終局，client 重新整理隊伍後以新 requestId 再送）。這可以避免隊伍變動之後，延遲到達的點擊替另一個隊伍進入或建立實例。

**檢查順序（Revision 3，全序）**：(a) wire 驗證（§3）；(b) requestId 快取：同 requestId 同本體 → 位元組相同重放（這就是遺失回覆後重連的冪等路徑，§6），不同本體 → `RequestIdReused`；(c) **AlreadyInside**：角色依權威成員資格已在某個 active 實例內 → 模板與難度相同 → `AlreadyInside`＋補送 1064 Snapshot（§4.6.3）；不同 → `PartyHasInstance`。這一步**不做**入口／範圍檢查，因為人在實例內不可能在入口；(d) 以下授權 1–6。新 requestId 的重連請求（角色不在實例內）不享有任何豁免，一律走完整的 1–6。

**授權**（依序檢查，任何一項失敗都不寫入任何東西）：
1. 入口：角色目前所在的 map 有一個副本入口，而且角色在入口的互動範圍內（server 用權威位置判斷）→ 否則 `NotAtEntrance`。
2. Catalog（副本目錄）：templateMap 屬於該入口的 catalog，而且 difficulty 在 `enabledDifficultyMask` 中 → 否則分別回 `BadRequest`／`DifficultyDisabled`。任意 templateMap 不能當作入口授權。
3. 預期情境比對（如上）。
4. 解析目標實例：隊伍有 active 實例 → 它的 **templateMap 與 difficulty 必須都等於請求值**，否則 `PartyHasInstance`（終局；1063 帶回現有實例的 seq／template／difficulty）。沒有實例、`CreateIfNone`、呼叫者是隊長或單人 → `Create(...)`；否則 `NoSuchInstance`。
5. 實例是 Allocating → 1063 `Pending`，並登記 Pending 觀察者（§4.6.3）。
6. 實例 Open → `IssueTicket` → transfer → 目的地 Finalize 時 `Enter(seq, ticketId, attempt, char)` → 1063。

### 4.2 C2S 57 DungeonResetV1（固定 12 B）
`version u8=1 | reserved u8[3]=0 | instanceSeq u32 (1..0x7FFFFFFF) | requestId u32`。seq 越界 → BadRequest。對應 `Reset(seq, requester=連線角色)`。

### 4.3 C2S 58 DungeonLeaveV1（固定 12 B）
版面同 57。對應 `Leave(seq, char)`，開始**個人返回**（personal return）。目的地完成後由 server 呼叫 `ReturnCompleted`。個人返回與實例關閉是兩件事：Leave 永遠不會關閉實例；實例關閉（Reset／Idle／Lifetime／Failed）會讓所有成員各自走個人返回。

### 4.4 C2S 64 DungeonLockoutQueryV1（8 + 8·n B，n ≤ 8）
| off | 型別 | 欄位 |
|---:|---|---|
| 0 | u8 | version = 1 |
| 1 | u8 | count n（0..8） |
| 2 | u16 | reserved = 0 |
| 4 | u32 | requestId（§6.1） |
| 8+8i | u32 | templateMap |
| 12+8i | u8 | difficulty 0..3 |
| 13+8i | u8[3] | reserved = 0 |

- n = 0 → **AllCatalog**：回傳「整個 catalog × 已啟用難度」的每一列，`Complete` 旗標為 1。V1 **不提供** AllKnown（只回角色曾有紀錄的列）。在 AllCatalog 下，沒有紀錄的列照樣送（entriesLeft = 配額，boundSeq = 0），所以 client 可以整表取代。
- n > 0 → **Filtered**：只回列出的鍵，`Complete` = 0。
- 錯誤以 1065 `kind=QueryReply`、`count=0`、`status≠0` 回覆，帶回原 requestId：重複的 (templateMap, difficulty) 或不在 catalog → `BadRequest`；難度未啟用 → `DifficultyDisabled`；速率超過 → 丟棄（不回）。
- `size != 8+8n` 或 n > 8 → 丟棄。最大 72 B。

### 4.5 S2C 1063 DungeonEnterResultV1（固定 24 B，版面不變）
| off | 型別 | 欄位 |
|---:|---|---|
| 0 | u8 | version = 1 |
| 1 | u8 | op：1 Enter，2 Reset，3 Leave（query 不用 1063，見 §4.7） |
| 2 | u16 | status（§5） |
| 4 | u32 | requestId |
| 8 | u32 | instanceSeq（未知時為 0） |
| 12 | u32 | templateMap |
| 16 | u8 | difficulty |
| 17 | u8 | entriesLeft（0..254；255 = 無限） |
| 18 | u16 | reserved = 0 |
| 20 | u32 | retryAfterMs（**提示**，不是承諾；0 = 沒有時間提示，等待條件見 §6.3） |

### 4.6 S2C 1064 DungeonStateV1（固定 32 B）
| off | 型別 | 欄位 |
|---:|---|---|
| 0 | u8 | version = 1 |
| 1 | u8 | state：0 Allocating，1 Open，2 Closing，3 Destroyed，4 Failed（明確對照表） |
| 2 | u8 | closeReason：0 None，1 Reset，2 Idle，3 Lifetime，4 Failed |
| 3 | u8 | event：0 Snapshot，1 Entered，2 Cleared，3 MemberChanged，4 EvictScheduled，5 Returned，6 Expiring，7 Opened（給 Pending 觀察者），8 ObserverExpired（Revision 3，給 Pending 觀察者） |
| 4 | u32 | instanceSeq |
| 8 | u32 | deliverySerial（§4.6.1） |
| 12 | u32 | sourceRevision（§4.6.1） |
| 16 | u32 | templateMap |
| 20 | u8 | difficulty |
| 21 | u8 | memberCount 0..7 |
| 22 | u8 | cleared 0/1 |
| 23 | u8 | reserved = 0 |
| 24 | u32 | msUntilClose（§4.6.2） |
| 28 | u32 | msUntilEvict（§4.6.2） |

#### 4.6.1 兩個序號與 context 生命週期
- **sourceRevision**：權威實例持有。實例每次變更（state、成員、cleared、deadline 重排）就加一，建立時為 1，**不重設**，不會回捲（wrap）。到 0xFFFFFFFF 時，實例以 `Failed` 關閉並記錄日誌。實際上 2 小時壽命內不可能到達。Projector（投影器）在送出前檢查：revision 小於該訂閱上次送出的值 → 丟棄（陳舊的非同步投影），不會因為給它一個新的 deliverySerial 就被當成新資料。
- **deliverySerial**：每個 (已驗證連線 × world × instanceSeq) 訂閱自己持有。第一個值是 1，不是 0。每送出一個 1064 就加一。同一個活著的 context 中**永不重設**，也不回捲；到 0xFFFFFFFF 時 server 結束該訂閱，記錄日誌，並要求 client 重連（軟處理，不送錯誤封包）。
- **Client 規則**：對同一個 instanceSeq，`deliverySerial <= 上次` → 丟棄（重複或亂序）；`sourceRevision < 上次已套用的值` → 丟棄；`sourceRevision ==` 時，狀態欄位視為未變、只更新倒數欄位，**但 event 照樣處理**（Revision 4）：觀察者／控制事件（Opened、ObserverExpired）不改變權威實例狀態，所以 sourceRevision 可能相同；只要 deliverySerial 是新的，client 就必須處理該 event，不得因狀態內容相同而丟棄。
- **Context 生命週期**：context = 已驗證連線 id × world id。連線關閉或換 world，context 就退役：它的訂閱、Pending 觀察者、requestId 快取、in-flight 擁有權全部作廢，之後完成的結果不再送到舊 socket。新 context 第一次收到的 1064 必定 deliverySerial=1，而且必定是**完整狀態**封包：一般是 event=Snapshot；**唯一例外**（Revision 3）是 Pending 觀察者（§4.6.3）的第一個 1064 可以是 event=Opened（state=Open）、state=Failed 或 event=ObserverExpired（state=Allocating）。每個 1064 的所有欄位都是當下完整狀態，不是差量，所以 client 可以從這三種事件直接初始化該 instanceSeq 的基準。Client 收到 deliverySerial=1 的封包後才清掉舊基準。Client 必須先丟掉舊 socket 的所有待處理資料，再接受新 context 的封包。
- assignmentGen（模型的 CAS 值）與上面兩個序號都無關，不互相代用。

#### 4.6.2 倒數（Q8）
計算方式：先算有號毫秒 `r`；r < 0 → 0；r > 0xFFFFFFFE → 0xFFFFFFFE；沒有適用的期限 → 0xFFFFFFFF。所以 0 = 已到期，0xFFFFFFFE = 有限但飽和，0xFFFFFFFF = 未排程。

| state | msUntilClose |
|---|---|
| Allocating | 0xFFFFFFFF（配置期限屬於伺服器內部；逾時會以 Failed 1064 告知） |
| Open，實例內**無人** | min(hard cap 剩餘, idle 剩餘) |
| Open，實例內有人 | hard cap 剩餘（idle 不適用） |
| Closing | 0（關閉中，所有成員各自走個人返回） |
| Destroyed／Failed | 0xFFFFFFFF（終局；不再推送該 seq） |

`msUntilEvict` 只描述**接收者自己**的個人返回期限（離隊 60 s 驅逐，或 Closing 後的返回），與實例關閉無關；沒有就是 0xFFFFFFFF。倒數只是顯示用，不是授權。

#### 4.6.3 推送對象與 Pending 觀察者
- 實例成員（ledger 中、目前在實例內或斷線保留中）：Entered、Cleared、MemberChanged、EvictScheduled、Returned、Expiring、Snapshot。
- **Pending 觀察者**（還在實例外）：Enter 回 `Pending` 時，server 把該 context 登記為這個 seq 的觀察者。上限：每個 context 1 個，每個實例 7 個；超過時回 `ServerBusy`，不登記。觀察者的結果只有三種，恰好一個：event=Opened（state=Open）、state=Failed、或 event=ObserverExpired（state=Allocating）。觀察者在送出結果、context 退役、或配置期限（10 s）＋1 s 寬限到期時移除。
  - **單一決策點（Revision 4）**：觀察者的完成只在遊戲執行緒（game thread）上、由同一個函式 `RetireObserver(seq, ctx, outcome)` 執行，它先檢查觀察者仍登記、再移除、最後排入結果；第二次呼叫看到觀察者已不在就什麼都不做。實例轉成 Open／Failed 與期限計時器觸發都是遊戲執行緒上的事件，**誰先執行誰退役觀察者**。因此「實例已 Open 但 Opened 尚未排入」不是可觀察的中間狀態：Open 轉移在同一個遊戲執行緒步驟內呼叫 `RetireObserver(…, Opened)`；計時器若先執行，看到的是 Allocating → ObserverExpired，之後的 Open 轉移找不到觀察者 → 不送。期限到時實例已 Failed 而觀察者仍在（Failed 轉移尚未處理）→ 送 state=Failed。
  - **排入失敗**：結果 1064 排入該 context 的送出佇列失敗（佇列滿或 socket 已關）→ 觀察者已移除，不重試；server 把該 context **退役**（關閉連線，§4.6.1），記錄日誌。所以結論仍是：恰好一個結果送達佇列，或 context 退役。
  - **ObserverExpired**：不是終局，也只是資訊性（informational）：client 可以用新 requestId 重送 Enter，若仍 Allocating 會再回 `Pending` 並重新登記。**每次觀察者登記最多一個 ObserverExpired**；重新登記後的第二個 ObserverExpired 會帶新的（更大的）deliverySerial，sourceRevision 可能不變，client 照 §4.6.1 處理 event，不依它改變任何權威狀態。之後實例變成 Open 或 Failed 時，已移除的觀察者不會收到推送。
- AlreadyInside（Q9）：驗證目前 context 的權威成員身分之後，**另外補送**一個新的 1064 Snapshot（用目前的 deliverySerial／sourceRevision）。同一請求快取中的 1063 位元組不變。

### 4.7 S2C 1065 DungeonLockoutsV1（20 + 12·n B，n ≤ 16）
| off | 型別 | 欄位 |
|---:|---|---|
| 0 | u8 | version = 1 |
| 1 | u8 | count n ≤ 16 |
| 2 | u8 | kind：0 Push，1 QueryReply |
| 3 | u8 | flags：bit0 `Complete`（整表取代），其他位元為 0 |
| 4 | u16 | status：0 Ok，否則為 §5 的代碼（只有 QueryReply 可以非 0，此時 n = 0） |
| 6 | u16 | reserved = 0 |
| 8 | u32 | requestId（Push 為 0；QueryReply 原值回填） |
| 12 | u32 | snapshotVersion（錯誤回覆為 0；其他情況 ≥ 1） |
| 16 | u32 | periodEndsInMs（§4.6.2 的截斷規則；錯誤回覆為 0） |
| 20+12i | u32 | templateMap |
| 24+12i | u8 | difficulty |
| 25+12i | u8 | entriesLeft（0..254；255 = 無限） |
| 26+12i | u16 | reserved = 0 |
| 28+12i | u32 | boundSeq（0 = 無） |

最大 20 + 12·16 = **212 B**。
- **範圍**：只回本人（連線已驗證的角色），只限目前 world。沒有查詢別人的欄位。
- **snapshotVersion**：每個角色的 lockout 表持有一個 u32，每次 lockout 變更（扣次、跨日重設、綁定、解除綁定）就加一。push 與 query **共用**同一個值。封包內每一列都**繼承**封包的 snapshotVersion，意思是「這個鍵在版本 V 時的完整狀態」（解除綁定或重設也以一列表示，例如 boundSeq=0、entriesLeft 回滿，不靠省略）。耗盡時的處理與 sourceRevision 相同（記錄日誌，實際上不可達）。
- **逐鍵合併（Revision 3，取代 Rev 2 的全表 `==` 可略過規則）**：client 對每個鍵存 `keyVersion`，另存 `completeVersion`（上次套用的 Complete 版本，初始 0）。
  - **V1 不變式（Revision 4）**：同一 context 內 catalog 與已啟用難度固定，所以鍵集合固定；每個 Complete 都列出全部鍵（含 boundSeq=0／entriesLeft 滿的列）。catalog 或難度設定只在 server 重啟時改變，重啟必定產生新 context（§4.6.1），client 在新 context 清空 keyVersion／completeVersion。
  - **版本下限（version floor，防線）**：`completeVersion` 是所有列的下限。任何列只有在 `V ≥ max(keyVersion[鍵], completeVersion)` 時才套用。
  - `Complete=0`（filtered query 回覆或 push），版本 V：對每一列，`V ≥ max(keyVersion[鍵], completeVersion)`（鍵不存在視為 0）→ 套用並設 `keyVersion=V`；否則略過該列。**同版本一律套用**（同版本同鍵的內容必定相同，所以冪等），不再有整包略過。
  - `Complete=1`，版本 V：`V < completeVersion` → 整包丟棄。否則它是「版本 V 時的整表」：列出的鍵依上一條逐鍵套用；未列出的鍵，若 `keyVersion ≤ V` 就刪除，若 `keyVersion > V`（之後的 push 已更新）就保留。設 `completeVersion=V`。當 V ≥ 所有 keyVersion 時，效果就是整表取代。
  - **Codex 反例（docrev3-review-0738）**：Complete V20 只含 A → completeVersion=20；之後 filtered V10 含 B：10 < max(0, 20) → 該列略過，B **不會**復活。B 曾在 V5 存在、被 Complete V20 刪除的情況同理。在不變式成立時，反例本身不可達（Complete 必列出 B）；下限是第二道防線。
  - 正確性：server 在版本 W 改了某鍵，之後任何版本 ≥ W 的封包都帶它的新狀態；版本 < W 的封包只能被逐鍵拒絕。所以 (1) 同版本、鍵不相交的兩個回覆 A、B 都會套用；(2) 較舊的不相交 query 在較新的 filtered push 之後到達時，只會套用 push 沒碰過的鍵；這些鍵可能暫時顯示較舊的內容（較新的 A-only push 並不證明 B 沒變），直到 B 的更新或下一個 Complete 抵達。保證是「每個鍵顯示已收到的最新版本」，不是「全表等於 server 目前快照」（Codex dwrev4-review-0758）；(3) 較舊的 Complete 不會刪掉或覆蓋較新 push 的鍵。版面不變，golden 位元組不變。
- **鍵唯一**：同一封包內 (templateMap, difficulty) 不重複，server 保證；client 收到重複 → 整包丟棄並記錄。
- **合併規則**：見上一條逐鍵合併。`Complete=0` **絕不刪除**未列出的鍵。Push 一律為 filtered。
- **Catalog 上限（Q5）**：啟動時檢查「catalog × 已啟用難度」的列數 ≤ 16，以及每個有限配額 ≤ 254（wire 的 255 保留給無限；模型以 `dailyEntries = 0` 表示無限）。任何一項不成立 → server 拒絕啟動，不會默默截斷。V1 不分頁。

## 5. 狀態碼（wire `status:u16`）
明確對照表，不使用 `static_cast`。

| wire | 名稱 | 來源 | 終局？ | 寫 ledger？ |
|---:|---|---|---|---|
| 0 | Ok | Ok | 是 | 寫（Enter） |
| 1 | InstanceExhausted | InstanceExhausted | 是 | 否 |
| 2 | InstanceBusy | InstanceBusy | 否，retryAfter=5000（提示） | 否 |
| 3 | NotLeader | NotLeader | 是 | 否 |
| 4 | PartyHasInstance | PartyHasInstance／現有實例模板或難度不符 | 是 | 否 |
| 5 | RateLimited | RateLimited | 否，retryAfter=最早一筆滑出視窗的時間 | 否 |
| 6 | DifficultyDisabled | DifficultyDisabled／catalog 未啟用 | 是 | 否 |
| 7 | NoSuchInstance | NoSuchInstance | 是 | 否 |
| 8 | WrongState | WrongState | 是（本請求）；**不代表** Reset 已成功，見 §6.4 | 否 |
| 9 | Full | Full | 否，retryAfter=3000（提示） | 否 |
| 10 | NotMember | NotMember | 是 | 否 |
| 11 | LockedToOtherInstance | LockedToOtherInstance | 是 | 否 |
| 12 | DailyLimit | DailyLimit | 是（到 periodEnds 為止） | 否 |
| 13 | NotEmpty | NotEmpty（Reset） | 否，見 §6.3 | — |
| 14 | AlreadyInside | AlreadyInside | 是（冪等成功；另補送 1064 Snapshot） | 否 |
| 15 | NotInside | NotInside（Leave） | 是 | — |
| 16 | TicketInvalid | WrongDestination／StaleAssignment／DeadlinePassed | 否，見 §6.3／§6.5 | 否 |
| 17 | ServerBusy | TableFull、觀察者已滿、in-flight 已滿 | 否，retryAfter 是提示，**不保證**之後有空位 | 否 |
| 0x100 | Pending | Allocating 中 | 否，見 §6.3 | 否 |
| 0x101 | BadRequest | wire／catalog 驗證 | 是 | 否 |
| 0x102 | RequestIdReused | 同 requestId 不同本體 | 是 | 否 |
| 0x103 | （刪除，不再定義；原 FeatureDisabled） | — | — | — |
| 0x104 | ContextChanged | expectedParty／Gen 不符 | 是 | 否 |
| 0x105 | NotAtEntrance | 入口／範圍檢查失敗 | 是 | 否 |

未列入的模型 Status → `ServerBusy` 並記錄日誌（fail-closed）。

## 6. 請求生命週期、冪等性與重試

### 6.1 requestId 與高水位
- 每個 context 有一個高水位 `H`（初始為 0）。requestId 必須非 0。
- 請求 `id > H` 且通過閘門與速率限制 → 接受，`H = id`，建立 in-flight 項目。
- `id <= H` 且在快取中 → 依 §6.2 處理；`id <= H` 但不在快取中（已淘汰或被跳過的值）→ 丟棄並計數，**不重做任何效果**。
- `id == 0` → 丟棄（`Malformed`）。
- **耗盡**：`H == 0xFFFFFFFF` 之後沒有合法的新 id。Client 必須重連，取得新 context（H 歸 0）。不回捲。
- **In-flight 上限 8**：同一 context 最多 8 個尚未完成的請求（56／57／58／64 合計）。第 9 個新 id → 立刻回 `ServerBusy`（1063，或 64 的 1065 QueryReply），retryAfter=1000。這筆**不推進 H、不進快取**，所以 client 之後可以用同一個 id 重送，屆時會被當成新請求。

### 6.2 快取與重放
- 快取保留最近 8 個**已接受** id 的 `(id, op, 本體雜湊, 狀態, 終局位元組)`。in-flight 項目不會被淘汰；空間不夠時只淘汰最舊的終局項目。因為 in-flight 上限也是 8，所以一定放得下。
- 同 id、同本體、已有終局結果 → 原樣重送快取中**位元組完全相同**的 1063／1065，不呼叫模型。Pending 也是終局位元組（對這個 id 而言）。
- 同 id、同本體、還在 in-flight → 不回應（合併）。
- 同 id、不同本體 → `RequestIdReused`。這個回覆本身不寫進快取，原本的項目不變。
- **晚到完成（late completion）**：transfer／worker 在 context 退役之後才完成 → 模型效果照樣保留（ledger 已寫），但不送 1063 到任何連線。新 context 由 1064 Snapshot 和 1065 得知結果。
- **同一個 id 永遠不會重做 Reset／Leave 的效果**；重做只會發生在新的 id 上，語意見 §6.4。
- 推送（1064、1065 Push）不屬於任何 id，不進快取。補送的 AlreadyInside Snapshot 也是。

### 6.3 非終局狀態的重試條件
所有重試都使用**新 requestId**，每個使用者動作最多 3 次，間隔 ≥ retryAfterMs，並加 0–20% jitter（抖動）。

| 狀態 | 何時可以重試 |
|---|---|
| Pending | 收到 1064 Opened → 以新 id 重送 Enter。收到 Failed → 不重試，回 UI。15 s 內都沒有收到（觀察者在 context 退役時遺失）→ 送一次 Enter（不帶 CreateIfNone）重新查詢。 |
| NotEmpty | 只有在收到該 seq 的 1064 MemberChanged 且 memberCount=0 之後才重試 Reset；不定時輪詢。 |
| TicketInvalid | 先等該 seq 的 1064 Snapshot（或 15 s）確認 state=Open 而且自己仍是成員，再以新 id 送 Enter（會取得新票）。內部已證實是身分不符的情況不在這裡處理，見 §6.5。 |
| Full／InstanceBusy／RateLimited／ServerBusy | 依 retryAfterMs。這只是提示；重試仍可能得到同樣結果。 |

### 6.4 Ledger、每日次數與 Create 冪等
1. **Ledger**：一個 Enter id 只對應一張票。transfer 對同一張票重送時沿用同一個 `attempt` → `Enter()` 走重放分支，回原結果，不重複扣次。
2. **每日次數**：每角色在同一個 instance_seq 只扣一次（`admittedBefore`），跨日也不再扣。
3. **遺失 Create 回覆後重連**：ticket ledger 不能去重 Create；去重的是**實例本身**。模型的 Create 以 (partyId, generation) 為鍵，同一個隊伍世代最多只有一個 active 實例；單人視為以角色為鍵的單人隊伍。重連後，client 以新 id 送 Enter（`CreateIfNone`），§4.1 第 4 步會找到已存在的實例並使用它（Allocating → Pending；Open → 發票），**不會建立第二個**。
4. **Reset／Leave 以新 id 再送**（不是重放）：第二次 Leave → `NotInside`，client 視為已離開。第二次 Reset → 實例 Closing 以後回 `WrongState`。這**不證明**是自己那次 Reset 造成的關閉；client 以 1064 的 state／closeReason 為準。

非終局失敗不寫 ledger；終局失敗 client 不自動重試。

### 6.5 TicketInvalid 與身分不符（Q6）
TicketInvalid 包含良性的到期（DeadlinePassed）與陳舊指派（StaleAssignment），所以**不會**因為 TicketInvalid 斷線。如果 server 內部證實是身分不符（同票同 attempt、不同角色，`WrongDestination` 的那個分支）→ 拒絕變更，回 TicketInvalid，並寫入**有界**日誌（每個 context 每分鐘最多 1 筆完整紀錄，其餘只計數）。是否斷線不由 wire 規格決定。

## 7. DungeonInstance API 對應總表
| Wire | 模型呼叫 | 回應 |
|---|---|---|
| 56（無實例＋CreateIfNone） | 授權 → `Create` →（worker）`MarkReady` | 1063 Pending → 1064 Opened（觀察者） |
| 56（實例 Open） | 授權 → `IssueTicket` → transfer → `Enter` | 1063＋1064 Entered＋1065 Push（若有扣次） |
| 56（已在實例內） | — | 1063 AlreadyInside＋補送 1064 Snapshot |
| 57 | `Reset` | 1063 op=2，之後 1064 Closing |
| 58 | `Leave` →（目的地）`ReturnCompleted` | 1063 op=3，1064 Returned |
| 64 | `EntriesLeft`＋`BoundInstance`（每組） | 1065 QueryReply |
| （內部）重連 | `Reconnect` | 新 context：1064 Snapshot（deliverySerial=1） |
| （內部）離隊 | `PartyMemberLeft` | 1064 EvictScheduled |
| （內部）擊殺 Boss | `BossKilled` | 1064 Cleared＋1065 Push |
| （內部）`Tick` 到期 | Closing／Destroyed／Failed | 1064 Expiring／closeReason；觀察者收到 Failed |

## 8. 測試計畫（只寫計畫；本 lane 不建置）
**Golden bytes**（以 Python `struct` 的 LE 打包重新計算）：
- 56（24 B）：`ver1 flags1 diff1 tmpl0x1001 req7 party9 gen3` → `01 01 01 00 01 10 00 00 07 00 00 00 09 00 00 00 00 00 00 00 03 00 00 00`
- 1063 Ok（24 B，不變）：`ver1 op1 st0 req7 seq5 tmpl0x1001 diff1 left2 retry0` → `01 01 00 00 07 00 00 00 05 00 00 00 01 10 00 00 01 02 00 00 00 00 00 00`
- 1064（32 B）：`ver1 Open None Snapshot seq5 serial1 rev12 tmpl0x1001 diff1 members2 cleared0 close=FFFFFFFF evict=FFFFFFFF` → `01 01 00 00 05 00 00 00 01 00 00 00 0c 00 00 00 01 10 00 00 01 02 00 00 ff ff ff ff ff ff ff ff`
- 1065 query 錯誤（20 B）：`ver1 n0 QueryReply flags0 BadRequest req9 snap0 period0` → `01 00 01 00 01 01 00 00 09 00 00 00 00 00 00 00 00 00 00 00`
- 1065 Push n=1（32 B）：`ver1 n1 Push flags0 st0 req0 snap42 period3600000 | tmpl0x1001 diff1 left2 bound5` → `01 01 00 00 00 00 00 00 00 00 00 00 2a 00 00 00 80 ee 36 00 01 10 00 00 01 02 00 00 05 00 00 00`
- 64 n=0（8 B）、n=8（72 B）；1065 n=16（212 B）；round-trip；每個 struct 都加 static_assert 大小。

**負面／模糊測試**：Rev 1 的全部項目（長度 0／N−1／N+1／65535、count = max+1、version 0／2／255、reserved 逐位、difficulty 4／255、seq 0／0x80000000、requestId 0、未知 flags、閘門失敗走未知封包），再加上：1065 kind ≥2、flags 未知位元、status≠0 但 n>0；55 衝突閂鎖觸發後走未知封包，而且不斷線。libFuzzer＋ASan 至少 10^6 次。

**語意測試**（假時鐘＋純模型）：
- 同 id 重送 → 位元組相同，模型呼叫 1 次；同 id 的 Reset／Leave 不重做效果
- id ≤ H 但已淘汰 → 丟棄；第 9 個 in-flight → ServerBusy，H 不變，之後同一個 id 可以接受
- H = 0xFFFFFFFF 之後新請求被丟棄
- 晚到完成在 context 退役後不送 1063；新 context 的 Snapshot 反映結果
- expectedParty／Gen 不符 → ContextChanged，沒有任何寫入；現有實例模板或難度不同 → PartyHasInstance
- 不在入口範圍 → NotAtEntrance
- Pending 觀察者收到 Opened 或 Failed，期限後被移除；第 8 個觀察者 → ServerBusy
- 舊的 query 回覆（version 較小）不覆蓋較新的 push；filtered 回覆不刪除其他鍵
- idle 倒數只在無人時出現；負值 → 0；超大值 → FFFFFFFE
- 遺失 Create 回覆後重連 → 沿用同一個實例，seq 不增加
- AlreadyInside → 快取 1063 不變＋1 個新的 Snapshot
- 啟動檢查：17 列或配額 255（有限）→ 拒絕啟動

**變異體（mutants）**，每個都必須被至少一個測試擋下：Rev 1 的全部項目（stateSerial 改成 deliverySerial 不遞增），再加上：
- 模型已有的 `PRE_REJECT_WRITE`（628f08b）與 `BOSS_PARTIAL_WRITE`（d7cb489）
- sourceRevision 陳舊仍然送出
- filtered 合併刪除未列出的鍵
- 不檢查 expected context
- 不推進高水位／被淘汰的 id 重做效果
- idle 在有人時仍然計入倒數
- 第 9 個 in-flight 推進了 H

## 9. 開放問題（只有一題）
- **給 main Codex**：Revision 2 有三個版面變更：C2S 56 從 12 B 改成 24 B（expectedPartyId u64＋expectedPartyGen u32）、S2C 1064 從 28 B 改成 32 B（deliverySerial＋sourceRevision）、S2C 1065 從 16+12n 改成 20+12n（≤212 B，kind／Complete／status／snapshotVersion）。另外新增兩個 wire 狀態碼：0x104 ContextChanged、0x105 NotAtEntrance。請對這五項逐項回覆「同意」或「不同意＋原因」。
- **Revision 4（給 main Codex，有界問題）**：§4.7 的 V1 不變式（context 內鍵集合固定、每個 Complete 列全部鍵）加上 `completeVersion` 版本下限，是否足以讓逐鍵合併**無條件接受**、作為 1065 凍結條件？請回「接受」或「不接受＋反例」。
- **Revision 3 追加（已由 docrev3-review-0738 條件式接受，保留紀錄）**：§4.7 的逐鍵合併規則（列繼承封包 snapshotVersion、`≥` 逐鍵套用、同版本一律套用、Complete 只刪 `keyVersion ≤ V` 的鍵）是否可接受，作為 1065 凍結條件？請回「接受」或「不接受＋反例」。全部同意後，版面就凍結，Root 登錄 C2S 64，進入 codec 實作；wire 開關仍為 OFF。

## 10. Q4 紀錄：DailyLimit 預寫不可達，仍做結構修正
- **結論**：在 c026b4c 上，`Enter` 回 `DailyLimit` 之前的 lockout 預寫**不可達**。新增的列或跨日重設的列 entries=0，在配額 > 0 時不會滿足 `entries >= limit`；配額 = 0 在模型中代表無限（`dailyEntries` 為 0 → 不檢查，wire 送 255），也不會走到 DailyLimit。Rev 1 的 Q4 描述是推論，不是重現結果，在此撤回。
- **結構修正**（628f08b）：`Enter` 改成以唯讀方式算出 lockout 的「預期狀態」，只在接受時才寫入。所以「被拒的嘗試什麼都不寫」不再依賴可達性分析。新增 `PRE_REJECT_WRITE` 變異體，以及跨日拒絕、所有拒絕碼的位元組快照測試。ASan/UBSan 134258/0；4 個變異體全部失敗；MSVC ctest dungeon_instance 5/5。
- **真正的缺陷**（d7cb489）：`BossKilled` 的第一輪可能先插入 lockout 列、設定 clearedAt，之後才回 `TableFull`（部分寫入）。現在先做唯讀的空位模擬，所有成員都放得下才寫入；本修正只宣稱 **TableFull 拒絕路徑**沒有部分寫入。新增測試（表 254／256 的拒絕快照、7 人通關）與 `BOSS_PARTIAL_WRITE` 變異體。ASan/UBSan 134849/0；5 個變異體全部失敗；MSVC ctest 6/6。
- 不假設 DB rollback；純模型本身保證拒絕沒有副作用。
- **DQ5（Revision 4 更新）**：混合列預檢缺陷已在 commit **1d62889** 修正，Codex 原始碼審查通過；**正式結案待 main Codex**。在此之前本文件仍不宣稱 DQ5 結案。以下為 Revision 3 原文：Revision 3 時 DQ5 未結案：Codex 在 `dq5-review-0720.md` 發現 d7cb489 的**混合列預檢缺陷**（既有的陳舊列與新列混在一起時，預檢可能回 Ok 但漏了某成員的綁定）。目前在 lane dq6 修正中，透過 C2S 公開 API 的可達性與修正都由 Claude 負責、尚未驗證。在 dq6 有證據之前，本文件**不宣稱** BossKilled 整體正確，也不宣稱 DQ5 結案。
