# 副本封包規格（Dungeon Wire Spec）V1 — 草稿，待 Codex 審

狀態：**設計稿，未實作、未加入 Protocol.h、未啟用**。2026-12-29，owner：Claude。
依據：
- `docs/design/dungeon-instances.md` r2 §4.2（在 `.claude/worktrees/claude/exp16-rehearsal`，HEAD 17d9c0d）
- 純模型（pure model）`Server/World/DungeonInstance.h/.cpp`（同一 worktree，只讀）
- `Shared/ClientFeatureCapabilities.h`（C2S 55，bit0 = `DungeonV1`）
- `build-reports/resume-20261228/next-release-opcodes.md`（保留號碼表）
- `Shared/Protocol.h`（`PacketHeader` = `u16 type + u32 size`，`#pragma pack(1)`）
- `docs/design/r57-roster-projector.md`（提議 S2C 1067–1069、C2S 61–63）

## 0. 名詞（Glossary）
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

## 1. 配號
| 方向 | ID | 名稱 | 大小 | 來源 |
|---|---:|---|---|---|
| C2S | 56 | DungeonEnterV1 | 固定 12 B | 保留表 |
| C2S | 57 | DungeonResetV1 | 固定 12 B | 保留表 |
| C2S | 58 | DungeonLeaveV1 | 固定 12 B | 保留表 |
| C2S | **64** | DungeonLockoutQueryV1 | 8–72 B | **新選**（見下） |
| S2C | 1063 | DungeonEnterResultV1（同時用於 Enter／Reset／Leave 的結果） | 固定 24 B | 保留表 |
| S2C | 1064 | DungeonStateV1（狀態／進度／離開／到期） | 固定 28 B | 保留表 |
| S2C | 1065 | DungeonLockoutsV1（每日次數回覆與推送） | 16–208 B | 保留表 |

選號理由：C2S 55（Capabilities）、59（ProbePong）、60（MotionResyncV2）已被占用；61–63 由 R57 提議；舊 `C2S_EnterDungeon` 是 11，不能重用。因此每日次數查詢取表尾之後第一個空號 **64**。S2C 只用 1063–1065，不碰 1060–1062、1066、1067–1069。
**需 Root 確認**：64 尚未寫進 `next-release-opcodes.md`，凍結前要加到該表（Q1）。

所有大小指的是**本體（body）**，不含 6 B 的 `PacketHeader`。framer 對每個 ID 驗證：固定長度訊息 `size == N`；變長訊息 `size == base + count*stride`，而且 `count <= max`。保留欄位（reserved）一律必須為 0，否則拒絕。這和 `ClientFeatureCapabilities::Decode` 的 exact-size 風格一致。

## 2. 閘門（Gating）
一個 dungeon 封包要被處理，以下條件**全部**要成立：
1. Server 設定 `dungeon.wire_v1_enabled`（新增），**預設 false**。
2. 該連線已收到有效的 C2S 55，並且 `KnownHasFeature(decl, DungeonV1)` 為真。
3. 連線的精確發佈版本設定檔（exact build profile）把 DungeonV1 列為允許。

處理方式：
- (1) 為 false 時：56/57/58/64 走「未知封包」拒絕路徑，與目前相同（沿用 `next-release-opcodes.md` 規則）。不回 1063，避免洩露功能存在。Server 也永不送出 1063–1065。
- (1) 為 true、(2) 或 (3) 不成立時：同樣走未知封包路徑（Q2：要不要改回 1063 `FeatureDisabled`？目前建議不回）。
- 舊 `C2S_EnterDungeon`（11）的行為不變。新 profile 連線送 11 → 拒絕（Q3）。

模型層也有閘門：`Config::enabledDifficultyMask`，預設只開 Normal。它與 wire 開關是兩層，互相獨立。

## 3. 通用規則
- `version:u8` 一律為 1；其他值 → 整包丟棄並記錄 `Malformed`（不回應，防放大攻擊）。
- `requestId:u32`：由 client 產生，必須非 0，每個連線單調遞增。0 → `Malformed`。
- 列舉欄位越界（difficulty > 3、未定義的 flags 位元）→ 回 1063 `BadRequest`（requestId 合法時）或丟棄。
- 速率限制：每連線 C2S 56/57/58 合計每秒最多 4 個，64 每秒最多 2 個；超過的丟棄並計數。這和模型內「每帳號 10 分鐘最多建立 5 個」是不同層。

## 4. 訊息規格

### 4.1 C2S 56 DungeonEnterV1（固定 12 B）
| off | 型別 | 欄位 | 驗證 |
|---:|---|---|---|
| 0 | u8 | version = 1 | ≠1 丟棄 |
| 1 | u8 | flags：bit0 `CreateIfNone`，其餘 0 | 未知位元 → BadRequest |
| 2 | u8 | difficulty 0..3 | >3 → BadRequest |
| 3 | u8 | reserved = 0 | ≠0 → BadRequest |
| 4 | u32 | templateMap | 0 或不在副本模板表 → BadRequest |
| 8 | u32 | requestId | 0 → 丟棄 |

語意：client 不送 instance_seq、ticket 或 partyId。這些全由 server 從權威狀態推導（§4.2 第 5 步：不接受裸 partyId）。

對應模型的流程：
1. 解析目標實例：隊伍有 active 實例（同 partyId＋generation）→ 用它；沒有且 `CreateIfNone` 且呼叫者是隊長或單人 → `Create(CreateRequest{account, char, party, gen, templateMap, difficulty, assignmentGen})`；否則回 `NoSuchInstance`。
2. 實例是 Allocating → 回 1063 `Pending`（非終局）。client 等 1064 state=Open 再以**新** requestId 重送。
3. 實例 Open → `IssueTicket(seq, char, ticketId)`，再走既有傳送（transfer）流程，到目的地 Finalize 時呼叫 `Enter(seq, ticketId, attempt, char)`，然後回 1063。

### 4.2 C2S 57 DungeonResetV1（固定 12 B）
`version u8=1 | reserved u8[3]=0 | instanceSeq u32 (1..0x7FFFFFFF) | requestId u32`
seq 為 0 或 >0x7FFFFFFF → BadRequest。對應 `Reset(seq, requesterId=連線角色)`。

### 4.3 C2S 58 DungeonLeaveV1（固定 12 B）
版面與 57 相同。對應 `Leave(seq, char)`，return 進行中。目的地完成後由 server 內部呼叫 `ReturnCompleted`，不需要另一個封包。

### 4.4 C2S 64 DungeonLockoutQueryV1（8 + 8·n B，n ≤ 8）
| off | 型別 | 欄位 |
|---:|---|---|
| 0 | u8 | version = 1 |
| 1 | u8 | count n（0..8；0 = 「該角色所有已知的副本模板 × 已啟用難度」） |
| 2 | u16 | reserved = 0 |
| 4 | u32 | requestId |
| 8+8i | u32 | templateMap |
| 12+8i | u8 | difficulty 0..3 |
| 13+8i | u8[3] | reserved = 0 |

最大長度 = 8 + 8·8 = **72 B**。`size != 8+8n` 或 n > 8 → 丟棄。重複的 (templateMap, difficulty) → BadRequest。

### 4.5 S2C 1063 DungeonEnterResultV1（固定 24 B）
| off | 型別 | 欄位 |
|---:|---|---|
| 0 | u8 | version = 1 |
| 1 | u8 | op：1 Enter，2 Reset，3 Leave |
| 2 | u16 | status（wire 代碼，見 §5） |
| 4 | u32 | requestId（原值回填） |
| 8 | u32 | instanceSeq（未知時為 0） |
| 12 | u32 | templateMap |
| 16 | u8 | difficulty |
| 17 | u8 | entriesLeft（模型 `EntriesLeft`；255 = 無限） |
| 18 | u16 | reserved = 0 |
| 20 | u32 | retryAfterMs（0 = 不建議重試；只在非終局時非 0） |

### 4.6 S2C 1064 DungeonStateV1（固定 28 B）
在以下時機推送：進入成功後、state 改變、BossKilled、成員數改變、離開／被驅逐倒數開始、到期（Closing／Destroyed）。
| off | 型別 | 欄位 |
|---:|---|---|
| 0 | u8 | version = 1 |
| 1 | u8 | state：0 Allocating，1 Open，2 Closing，3 Destroyed，4 Failed（= 模型 `State`，但用明確對照表，不直接轉型） |
| 2 | u8 | closeReason：0 None，1 Reset，2 Idle，3 Lifetime，4 Failed |
| 3 | u8 | event：0 Snapshot，1 Entered，2 Cleared，3 MemberChanged，4 EvictScheduled（§5 離隊 60 s），5 Returned（自己已離開），6 Expiring |
| 4 | u32 | instanceSeq |
| 8 | u32 | stateSerial（每個實例×每個觀察者單調遞增；client 丟棄 ≤ 上一個的值） |
| 12 | u32 | templateMap |
| 16 | u8 | difficulty |
| 17 | u8 | memberCount 0..7 |
| 18 | u8 | cleared 0/1（`clearedAt != 0`） |
| 19 | u8 | reserved = 0 |
| 20 | u32 | msUntilClose：min(hard cap 剩餘, idle 剩餘)；0xFFFFFFFF = 無 |
| 24 | u32 | msUntilEvict：自己的 `evictAt - now`；0xFFFFFFFF = 無 |

時間一律送相對毫秒，由 server 時鐘換算，不送 DB 絕對時間（避免時鐘洩露與偏移）。上限截在 0xFFFFFFFE。

### 4.7 S2C 1065 DungeonLockoutsV1（16 + 12·n B，n ≤ 16）
| off | 型別 | 欄位 |
|---:|---|---|
| 0 | u8 | version = 1 |
| 1 | u8 | count n ≤ 16 |
| 2 | u16 | reserved = 0 |
| 4 | u32 | requestId（0 = server 主動推送，例如扣次後） |
| 8 | u32 | periodEndsInMs（距離 `PeriodStart + lockoutPeriodMs` 還有多久） |
| 12 | u32 | reserved = 0 |
| 16+12i | u32 | templateMap |
| 20+12i | u8 | difficulty |
| 21+12i | u8 | entriesLeft（255 = 無限） |
| 22+12i | u16 | reserved = 0 |
| 24+12i | u32 | boundSeq（`BoundInstance`；0 = 無） |

最大長度 = 16 + 12·16 = **208 B**。**V1 不分頁**：查詢 n=0 時，副本模板 × 4 難度超過 16 時，server 啟動時檢查失敗（Q5）。

## 5. 狀態碼（wire `status:u16`）
用明確對照表，不是 `static_cast` 模型 enum。這樣模型 enum 重排時，wire 不會變。

| wire | 名稱 | 來源 | 終局？ | ledger？ |
|---:|---|---|---|---|
| 0 | Ok | Ok | 是 | 寫（Enter） |
| 1 | InstanceExhausted | InstanceExhausted | 是 | 否 |
| 2 | InstanceBusy | InstanceBusy | 否，retryAfter=5000 | 否 |
| 3 | NotLeader | NotLeader | 是 | 否 |
| 4 | PartyHasInstance | PartyHasInstance | 是（改走 Enter 現有實例） | 否 |
| 5 | RateLimited | RateLimited | 否，retryAfter=最早一筆滑出視窗的時間 | 否 |
| 6 | DifficultyDisabled | DifficultyDisabled | 是 | 否 |
| 7 | NoSuchInstance | NoSuchInstance | 是 | 否 |
| 8 | WrongState | WrongState | 否（Allocating）／是（Closing 以後） | 否 |
| 9 | Full | Full | 否，retryAfter=3000 | 否 |
| 10 | NotMember | NotMember | 是 | 否 |
| 11 | LockedToOtherInstance | LockedToOtherInstance | 是 | 否 |
| 12 | DailyLimit | DailyLimit | 是（到 periodEnds 為止） | 否 |
| 13 | NotEmpty | NotEmpty（Reset） | 否 | — |
| 14 | AlreadyInside | AlreadyInside | 是（視為成功的冪等結果，client 等 1064） | 否 |
| 15 | NotInside | NotInside（Leave） | 是 | — |
| 16 | TicketInvalid | WrongDestination／StaleAssignment／DeadlinePassed | 否（以新 requestId 重新取票） | 否 |
| 17 | ServerBusy | TableFull | 否，retryAfter=5000 | 否 |
| 0x100 | Pending | Allocating 中 | 否，等 1064 | 否 |
| 0x101 | BadRequest | wire 驗證 | 是 | 否 |
| 0x102 | RequestIdReused | 同 requestId 不同本體 | 是 | 否 |
| 0x103 | FeatureDisabled | 保留，V1 不送（見 Q2） | — | — |

未列入的模型 Status 一律對應 `ServerBusy` 並記錄日誌（fail-closed，故障時關閉）。

## 6. 冪等性與重試（對齊 §4.2）
三層：
1. **連線層 requestId 快取**：每個連線保留最近 8 筆 `(requestId, op, body hash) → 1063 結果`。
   - 同 requestId、同本體、結果已出 → 原樣重送快取中的 1063，不再呼叫模型。
   - 同 requestId、結果還沒出 → 不回應（in-flight 合併）。
   - 同 requestId、不同本體 → `RequestIdReused`。
   - requestId ≤ 已淘汰的最小值 → 丟棄。
   - 重連（新連線）後快取清空；真正的保證在第 2 層。
2. **Ledger 層**：一個 Enter 請求在 server 內部只對應**一張票（ticketId）**。傳送層對同一張票的重送沿用同一個 `attempt`，所以 `Enter()` 走帳本重放分支，回原結果，**不重複扣次、不增 occupancy**。這要靠模型第 175–177 行。
3. **每日次數**：每個角色在同一個 `instance_seq` 只扣一次，跨日也不再扣，扣在首次成功入場那天。模型以 `admittedBefore`（同實例 ledger 中有這個角色）實作。所以：斷線回來、被 return 後再進同一個綁定實例 → 新 requestId、新票，但**不扣次**；1063 的 entriesLeft 不變。

**非終局失敗不寫 ledger**（Full、InstanceBusy、RateLimited、Pending、TicketInvalid、ServerBusy、WrongState@Allocating、NotEmpty）。client 依 retryAfterMs 以**新 requestId** 重送；server 發新票或新 attempt，結果可以從失敗變成功。終局失敗 client 不自動重試，交給 UI 處理。
Client 自動重試上限：每個使用者動作最多 3 次，間隔 ≥ retryAfterMs，並加 0–20% 抖動（jitter）。

Leave／Reset 的冪等：Leave 重複送 → 第二次回 `NotInside`（終局，client 視為已離開）。Reset 重複送 → 第二次回 `WrongState`（已 Closing），視為成功。

## 7. DungeonInstance API 對應總表
| Wire | 模型呼叫 | 回應 |
|---|---|---|
| 56（無實例＋CreateIfNone） | `Create` →（worker）`MarkReady` | 1063 Pending → 1064 Open |
| 56（實例 Open） | `IssueTicket` → transfer → `Enter` | 1063＋1064 Entered＋1065 推送（若有扣次） |
| 57 | `Reset` | 1063 op=2，之後 1064 Closing |
| 58 | `Leave` →（目的地）`ReturnCompleted` | 1063 op=3，1064 Returned |
| 64 | `EntriesLeft`＋`BoundInstance`（每組） | 1065 |
| （內部）斷線／重連 | `Disconnect` / `Reconnect` | 重連後 1064 Snapshot |
| （內部）離隊 | `PartyMemberLeft` | 1064 EvictScheduled |
| （內部）擊殺 Boss | `BossKilled` | 1064 Cleared＋1065 推送（boundSeq） |
| （內部）`Tick` 到期 | Closing／Destroyed／Failed | 1064 Expiring／closeReason |

## 8. 測試計畫（只寫計畫；本 lane 不建置）
**黃金位元組（golden bytes）**，每個訊息至少一組，例如：
- 56：`ver=1, flags=1, diff=1, tmpl=0x00001001, req=7` → `01 01 01 00 01 10 00 00 07 00 00 00`
- 1063 Ok：`ver1 op1 st0 req7 seq5 tmpl0x1001 diff1 left2 retry0` → `01 01 00 00 07 00 00 00 05 00 00 00 01 10 00 00 01 02 00 00 00 00 00 00`
- 64 n=0（8 B）、n=8（72 B）；1065 n=0（16 B）、n=16（208 B）
- 編碼後解碼（round-trip）相等；static_assert 每個 struct 的大小。

**負面／模糊測試**：每個 ID 的長度 0、N−1、N+1、65535；變長訊息 count = max+1 以及 count 與 size 不一致；version 0/2/255；各個 reserved 位元組逐一設 1；difficulty 4、255；seq 0、0x80000000；requestId 0；flags 未知位元；功能關閉時 56/57/58/64 都走未知封包路徑，且 server 不送出 1063–1065；沒宣告 bit0 的連線同上。對 decoder 做 libFuzzer 加 ASan（AddressSanitizer，位址檢查器），至少跑 10^6 次，不得崩潰。

**語意測試**（用假時鐘配合純模型）：
- 同 requestId 重送 → 位元組相同的 1063，模型呼叫次數 = 1
- 同票同 attempt 重放 → 不扣次、memberCount 不變
- Full 之後以新 requestId 成功 → 只扣一次
- 斷線回來再入同一 seq → entriesLeft 不變；跨日再入同一 seq → 仍不扣
- DailyLimit 之後 entriesLeft=0；RequestIdReused；Allocating 時回 Pending

**變異體（mutants）**，每個都必須被至少一個測試擋下：
- `DUNGEON_MUTANT_REPLAY_READMITS`（模型已有）
- wire：requestId 快取停用
- 非終局失敗寫入 ledger
- 每日次數改成每次入場都扣
- status 改成直接 `static_cast`
- 漏檢 reserved
- 變長訊息的 count 上限 off-by-one（差一錯誤）
- 功能開關預設改成 true
- stateSerial 不遞增

## 9. 給 Codex 的開放問題
- Q1：C2S 64 是否同意，並由 Root 加進 `next-release-opcodes.md`？或者把查詢併進 55 之後的 server 主動推送，不設 C2S？
- Q2：功能關閉或沒宣告 bit0 時，要走未知封包（目前建議）還是回 1063 `FeatureDisabled`？
- Q3：新 profile 連線送舊 C2S 11，要拒絕還是轉成 56？
- Q4：模型的 `Enter` 在回 `DailyLimit` 前，已經透過 `GetOrAddLockout` 新增或重設 lockout 列（periodStart／entries=0）。這違反「被拒的嘗試什麼都不寫」。真正的 DB 交易會 rollback，但純模型不會。要修模型，還是在文件註明？
- Q5：1065 上限 16 筆夠不夠？模板 × 難度超過時要分頁（加 cursor），還是啟動時拒絕？
- Q6：ledger 中「同票同 attempt、不同角色」回 WrongDestination → 對應 wire `TicketInvalid`（非終局）。這種情況應當是攻擊，是否改成終局並斷線？
- Q7：1064 對每個觀察者的 stateSerial 由誰持有（實例或連線）？重連後從 0 重新開始可以嗎？
- Q8：`msUntilClose` 會洩露 idle 計時。Boss 戰的 hard cap 要不要顯示給玩家？
- Q9：AlreadyInside 視為終局成功（client 等 1064），還是 server 直接補送一次 1064 Snapshot？
