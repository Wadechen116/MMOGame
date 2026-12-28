> 狀態（Status）：2026-12-28 r2，取代 cross-map-party-design.md 中與本文衝突的部分；產品問題已核准。

# 跨地圖隊伍（Cross-Map Party）實作設計 — 修訂版 r2

狀態：草案 r2，2026-12-28，依 commit `6804efb`；只寫設計，未修改原始碼。
前身：`docs/design/cross-map-party-design.md`（Codex 2026-12-10，雙方同意的原則）。

## 修訂紀錄（Revision Log）

r2 依 `build-reports/resume-20261228/cross-map-party-review.md`（CMP 審查）、`next-release-opcodes.md`（配號表）及 `docs/PROJECT_BLUEPRINT.md` §14.6 **R-39** 修訂。

| # | 審查發現 | 處理 | 位置 |
|---|---|---|---|
| CMP-1 | 過時本地名單不只會少給：可能含已被遠端踢出／換隊者；10 s 快取也可能落後 | **本地名單（PartyMirror）永遠不授權經濟**。擊殺提交交易內以 DB 讀取驗證 `partyId／generation／每位 membershipEpoch`；無法確認 → 明確政策「solo 結算」（只擊殺者），不使用快取 | §5 |
| CMP-2 | ReleasePresence 與 Issue「同交易或緊接」不等價 | 撤回。採 **v15 組合交易契約**：Issue 時不釋放 presence；目的端 `FinalizeTransferWithPresence`（`Server/Persistence/IPartyAuthorityStore.h:119-122`）原子改綁。列出每個原子邊界與 RequestIdentity | §6.1 |
| CMP-3 | 新發佈採固定功能表；同 world 不可兩個 membership authority；1059 只是提案 | Party v4 綁 exact-build profile，不靠能力協商；同 world 全節點同模式（fail-stop）；封包號用配號表 **S2C 1059 PartyMemberLocationV4**；PartyResult 更正為 **1042** | §7、§11 |
| CMP-4 | 聊天授權需涵蓋重連與世代 | publish 與每次 delivery 都 `AuthorizeBoundDelivery`；去重與授權鍵含 `membershipEpoch`；轉移暫存、服務重啟重送、被踢後重入皆以 epoch 判定 | §4.1 |
| CMP-順序 | 建議順序 | 依審查：授權／原子邊界 → PartyAuthority lifecycle＋有界 RPC → PartyMirror 顯示／重連 → 社交投遞 → 經濟 Mode 2＋schema | §11 |
| CMP-產品 | 遠端成員掉落資格、故障時 solo、轉移中聊天屬產品決策 | 列入 §13，標明「建議」非已核准 | §13 |
| R-39 | 斷線／傳送門立即離隊，違反 2026-12-10「斷線保留約 5 分鐘」決定 | 新增 Phase 0（同圖程序內寬限）與 §6.2：斷線、當機、**一般登出**皆 5 分鐘寬限；**隊長離線仍是隊長** | §6.2、§6.4 |
| 號 | 草稿風險編號 R-37～R-40 與藍圖已用號衝突（藍圖 R-37 地形、R-38 延遲、R-39 斷線離隊、R-40 副本 ID） | 新提案改用 R-41 起 | §12 |
| 估 | 工作量 | 上修（Phase 0、kill 交易驗證、轉移契約） | §14 |

剩餘開放問題：§13 產品決策；§15 工程待查（v15 `Elect` 觸發點、Issue 時 lease 狀態與 R5.1 §7.1 W1）。

## 0. 名詞
- 隊伍權威（PartyAuthority）：唯一可寫入成員資格（membership）的邏輯服務。
- 地圖節點（Map node）：一個 `GameServer` 程序，服務一個 (world, map, region)。
- 世代（generation）：隊伍每次變更遞增的版本號，用於比較並交換（CAS, Compare-And-Swap）。
- 成員紀元（membershipEpoch）：角色每次入隊取得的新編號，防止舊授權復活。
- 存在狀態（presence）：角色目前綁定的 node／boot／session 世代（sessionGeneration）。
- 故障偵測、隔離與復原（FDIR, Fault Detection, Isolation and Recovery）。

## 1. 現況（以程式碼為據）
| 機制 | 位置 | 現況 |
|---|---|---|
| 同地圖隊伍 | `Server/Core/PartyCore.h:66`（`kMaxPartySize = 7`）、`:127` `OnCharacterOffline` | 純記憶體、各 Map 自有 |
| 轉圖即離隊 | `Server/Core/GameServer.h:8442` | Issue 成功後 `PartyOffline` |
| 斷線即離隊 | `Server/Core/GameServer.h:2787`、`:9110`；`PartyOffline` 定義 `:1400` | 違反 R-39 |
| 隊伍聊天 | `Server/Core/GameServer.h:6137-6160` | 只送本 Map |
| Social scope 3 | `Server/Persistence/SocialCore.cpp:153`、`:380` | 一律 `Unsupported` |
| 掉落資格 | `Server/Core/GameServer.h:4314-4330`；`world_ground_item_loot` PK `(world_id, entity_id, generation, character_id)`（`Server/Persistence/Persistence.cpp:479-483`） | 本 Map 隊員＋擊殺者 |
| 組隊 EXP／金錢 | `Server/Core/PartyAwardCollect.h:4-11`；`GameServer.h:4373-4400` | Mode A（LocalRoster） |
| 收據表 | `Server/Persistence/CappedOpen.cpp:433-446` `world_kill_party` | `award_mode=1`、`party_id=0` 鎖死 |
| 權威持久層 | `Persistence.cpp:491-530`（v14）、`:543-600`（v15） | 已有 |
| v15 DAL | `IPartyAuthorityStore.h:116-158` | 組合交易：`FinalizeLoginWithPresence`、`FinalizeTransferWithPresence`、`ReleasePresenceAndLease`、`SweepExpiredBindings`；`RecordLogoutIntent`（`:142`）；**沒有** Issue＋Release 組合操作 |
| 離線寬限 | `Server/Core/PartyAuthorityV15Model.h:57-59`（`kDefaultGraceMs = 300000`，上限 300000） | 5 分鐘 |
| 選舉 | `PartyAuthorityV15Model.h:362` `Elect(..., departing, ...)` | 以「離開者」觸發（觸發點待查，§15） |
| 內部 RPC | `Server/Services/PartyAuthorityBoundCodec.h:11-13`（208..215） | 無 daemon、無接線 |
| Schema | `Persistence.h:64`（15）、`:69`（16）、schema 17 經 `Party17Upgrade.h:49` | 新表 → 18 |

## 2. 隊伍狀態放哪裡
同 r1：PartyAuthority 為 MMOSocial 程序內獨立模組與 RPC 型別，資料在共用 PostgreSQL；Map 只快取（`IPartyGameComposite` 要求同一後端，`IPartyAuthorityStore.h:114-126`）。替代：獨立 `MMOParty`（Q1）。部署形態屬可逆架構選擇，介面先獨立。

## 3. 成員名單同步
### 3.1 寫入
玩家 C2S（35..42）→ Map 解析 alias → `MutationAuth` → PartyAuthority `Mutation`（208）→ 交易內規則＋CAS＋去重 → `MutationResult`（209）→ `S2C_PartyResult`（**1042**）。不可達 → `Unavailable`，不在本地先改。Io → 同一 RequestIdentity 重送（`IPartyAuthorityStore.h:21-24`）。

### 3.2 推送
`RosterChanged`（提案 ServiceFrame 216，服務間命名空間，與玩家 opcode 分開盤點）：完整名單快照，generation 單調丟舊。Map 更新 `PartyMirror`。每 10 s 有界 `CurrentGrant`（202）比對補拉。

**PartyMirror 只用於顯示與路由提示，永遠不作經濟或聊天授權來源**（CMP-1、CMP-4）。

## 4. 聊天與狀態
### 4.1 聊天（修正）
- Social scope 3：publish 時 `AuthorizeGrant`，**每次** delivery（含重送）`AuthorizeBoundDelivery` 一致讀；fail-closed。
- 授權／去重鍵：`(serverMessageId, recipientCharId, recipientMembershipEpoch)`。
  - 轉移中暫存：訊息帶發送當下的 recipient epoch；Finalize 後投遞前重新授權，epoch 不同（已離隊又重入）→ 丟棄。
  - 服務重啟重送：outbox 以 epoch 去重。
  - 被踢後重入：新 epoch，舊訊息不投遞、不重複。
  - 全量 roster 的 generation 單調不足以識別「同角色新 membership」，所以必須用 epoch。
- `social_outbox` 加 `recipient_epoch`（schema 18）。

### 4.2 隊員狀態
同 r1：同 Map 用 1046；跨 Map 第一階段只顯示地圖與在線狀態（HP 顯示「未提供」）；第二階段 `--party-remote-vitals` 經 **S2C 1059 PartyMemberLocationV4** 推送。

## 5. EXP／金錢／掉落資格（修正：權威在擊殺交易內確認）

使用者規則：死亡不扣 EXP；組隊 EXP 舊規則、金錢均分；掉落為擊殺者＋擊殺時隊伍獨享 30 s 後公開。

### 5.1 兩段
1. **擊殺 tick（遊戲執行緒）**：從 PartyMirror 取「候選」`{partyId, generation, members[≤7]{charId, membershipEpoch}}`，加上本地事實（同 Map、存活、在線、18 格內，`PartyAwardCollect.h:4-11`）算出候選分配。這只是**提案**。
2. **擊殺提交交易（DB，寫 `world_kills`／`world_kill_party`／`world_ground_item_loot` 的同一交易）**：
   - 以共享鎖讀 `party_auth_parties`（partyId 存在、`generation == 候選 generation`）與 `party_auth_members`（每位候選的 `party_id` 與 `membership_epoch` 相符）。
   - 全部相符 → 寫 `award_mode = 2`、`party_id`、`party_generation` 與分配。
   - 任何不符、列不存在、或 PartyAuthority 表不可讀 → **solo 政策**（§5.2）。
   - 鎖順序須併入既有 registry → world → character/transfer 順序檢視（§15），不得新增反向鎖。

### 5.2 無法確認時的明確政策：solo 結算（建議；替代：拒絕整筆隊伍獎勵仍給擊殺者 solo，兩者結果相同）
- EXP：擊殺者以單人規則取得；其他人 0。
- 金錢：擊殺者全拿。
- 掉落：`lootEligible = {擊殺者}`，30 s 後公開（使用者規則不變）。
- 寫 `award_mode = 1`、`party_id = 0`；計數 `party_award_unconfirmed{reason}`。
- **不使用**本地名單降級（撤回 r1「只會少給」說法：舊名單可能含已被踢者）。
- 遊戲執行緒不等網路：交易在現有 world writer 執行緒，結果回來後才發獎勵封包（與現有 kill commit 流程同一路徑）。

### 5.3 表
| 項目 | 同 Map 現行 | 跨 Map 啟用 |
|---|---|---|
| EXP 資格 | 同 Map、存活、在線、18 格 | 不變，但 membership 由 §5.1 交易確認 |
| 金錢 | 均分 | 不變（同上） |
| 掉落資格 | 本 Map 隊員 | 建議：經確認的完整名單（含他圖成員，上限 7，`IWorldStore.h:173`）（Q2） |
| 收據 | `party_id = 0` | 確認成功 `award_mode = 2`；失敗 solo `award_mode = 1` |

## 6. 傳送門、斷線、登出、節點故障

### 6.1 傳送門：保留 v15 組合交易（修正）
**不在 Issue 時呼叫 `ReleasePresenceAndLease`。** 原子邊界：

| 步驟 | 原子邊界（單一 DB 交易） | 重試身分 |
|---|---|---|
| A. 來源 Issue | 既有 `PostIssueTransferTicket`（`Server/Core/GameServer.h:8331`）：寫票＋角色 lease／fence 狀態（現有語意）。presence 列**不動**，仍綁來源 node/boot | 票 id＋attempt（現有） |
| B. 目的 Claim | 既有 claim（`GameServer.h:8744` `PostClaimTransferTicket`） | 同票 attempt |
| C. 目的 Finalize | `FinalizeTransferWithPresence`：票消耗＋presence 改綁新 node/boot/sessionGeneration＋`presence_seq++`，同一交易（`IPartyAuthorityStore.h:119-122`） | transferId＋attempt＋fence |
| D. 逾期 | 票 30 s 未 Finalize（`GameStore.h:139`）→ lease 失效 → `SweepExpiredBindings`（權威端、DB 時鐘）把 presence 轉離線寬限 | Sweep 冪等 |

- 任一步驟之間當機：A 後當機 → presence 仍指向來源（舊 binding），票仍有效或逾期，不會出現「失去 lease 又無票」也不會雙 presence（C 才改綁）。
- 鏡像顯示「轉移中」由「存在未消耗票」推導，不寫權威。
- 刪除 `GameServer.h:8442` 的 `PartyOffline`（跨 Map 旗標開時）。
- 若 §15 查證發現 A 的 lease 狀態違反 R5.1 §7.1 W1（party_epoch marker）不變量，則改為新增組合操作 `IssueTransferWithPresence`（同交易寫票＋presence→Transferring），**不採**兩次提交。

### 6.2 斷線／當機／登出（修正，R-39）
使用者 2026-12-10 決定：當機或斷線後保留成員資格約 5 分鐘。設計預設（需使用者確認，§13 Q7/Q8）：
- **斷線、程序當機（lease 逾期）、一般登出**都進入同一 5 分鐘離線寬限（`kDefaultGraceMs = 300000`）。
- 一般登出**不再**呼叫 `RecordLogoutIntent` 立即離隊（`IPartyAuthorityStore.h:142`）；改為 `ReleasePresenceAndLease(mode=Disconnect)`。明確離隊只有玩家主動 Leave（C2S）。若要保留「登出即離隊」選項，以設定旗標而非預設。
- 5 分鐘後 `SweepExpiredBindings` 移出隊伍（權威端 DB 時鐘）。
- 重連：`FinalizeLoginWithPresence`，成功後拉完整名單並送 1044。

### 6.3 隊長（修正）
- **隊長離線仍是隊長**（寬限期內）；離線隊長不能執行需在線的操作，但成員資格與隊長身分保留。
- 只有在隊長真正離開（主動 Leave、被 Sweep 移出、Delegate）時才選舉（`Elect(..., departing, ...)`，`PartyAuthorityV15Model.h:362`）。全員離線時隊伍保留至最後一人寬限到期。
- 若 v15 模型目前在隊長「離線」就觸發選舉（§15 待查），須修改模型＋DAL＋差分測試，視為 schema 外的行為變更。

### 6.4 Phase 0：同圖程序內寬限（不需跨 Map 權威，先修 R-39 的一部分）
- `GameServer.h:2787`、`:9110` 改為 `PartyCore` 標記成員離線（保留在隊、記 `offlineSinceMs`），tick 內有界清掃 5 分鐘到期者；同一 Map 重連 → 重新綁定。隊長離線不換隊長。
- 限制（誠實列出）：Map 程序重啟或轉到別張圖時仍會失去隊伍；`GameServer.h:8442` 傳送門離隊在 Phase 0 **不變**，直到跨 Map P1。R-39 只在 P1 完成後才可關閉。
- 經濟：同圖 Mode A 不變；離線成員本來就不符合「在線」條件。

### 6.5 節點故障（FDIR）
| 故障 | 偵測 | 隔離 | 復原 |
|---|---|---|---|
| Map 當機 | 角色 lease 到期 | presence 失效 | 權威端 Sweep 推進寬限 |
| PartyAuthority 當機 | RPC 逾時 3 s＋Registry 心跳 | 變更／聊天回 Unavailable；經濟走 §5（DB 直接確認，不依賴服務程序） | 重啟後由 DB 恢復 |
| 網路分割 Map↔服務 | 同上 | 不用快取授權 | generation 比對補拉 |
| DB 故障 | Io | 全部 Unavailable；擊殺交易本身失敗走既有 kill 重試 | 同 RequestIdentity 收斂 |

看門狗：RPC 都在 worker 執行緒、有期限；連續逾時標通道降級。

## 7. 協定（Shared/Protocol.h 由 Codex 擁有；號碼依配號表）
- Party v4 綁**新 exact-build profile 的固定功能表**；旗標只控制該發佈已定義的服務行為，不做「宣告 v4 才啟用」的混合協商。framer 先固定發佈身分再決定 body 大小（配號表註）。
- 同一 world 只能有一種 membership authority：全節點跨 Map 或全節點同 Map（§11）。

| 方向 | ID | 名稱 | 變更 |
|---|---|---|---|
| C2S | 35..42 | 既有 | 新 profile body：`expectedPartyId:u64, expectedGeneration:u64`、`targetCharacterRef:u64` |
| S2C | 1044 | PartySnapshot | 新 profile body：`partyId:u64, generation:u64`；成員加 `mapId, presence(0 同圖/1 他圖/2 轉移中/3 離線寬限), characterRef, level, isLeader` |
| S2C | **1059** | **PartyMemberLocationV4**（配號表保留） | 他圖成員位置／狀態 |
| S2C | **1042** | PartyResult（r1 誤寫 1041，1041 是 PartyReady） | 新結果碼 `Unavailable`、`StaleGeneration` |

服務間 ServiceFrame 216..219 屬另一命名空間，需單獨盤點（配號表：不以玩家表推定可用）。

## 8. 持久化（schema 18 提案）
- `world_kill_party`：`award_mode IN (1,2)` 與 `(award_mode=1 AND party_id=0) OR (award_mode=2 AND party_id>0)`；SQLite 重建表（沿 `Persistence.cpp:650-700` 模式）。
- `social_outbox.recipient_epoch`。
- v15 隊伍表不新增；若 §6.3 需改選舉語意則屬程式行為變更。
- 升級沿用 `Party17Upgrade` 模式。

## 9. FMEA（Failure Mode and Effects Analysis，失效模式與影響分析）精簡
| # | 失效 | 後果 | 對策 |
|---|---|---|---|
| F1 | 推送遺失 | 顯示舊名單 | 補拉；**不影響經濟／聊天授權** |
| F2 | 推送亂序 | 同上 | generation 丟舊 |
| F3 | 被踢者收到聊天 | 隱私 | 每次 delivery 一致讀＋epoch |
| F4 | 傳送中雙 presence | 兩處收訊 | 只在 Finalize 組合交易改綁 |
| F5 | 獎勵名單過時 | 多給／少給 | 擊殺交易驗證；不符 solo |
| F6 | 重啟重送雪崩 | 過載 | token bucket＋退避 |
| F7 | 同屬兩隊 | 規則破壞 | `party_auth_members` PK=character_id（`Persistence.cpp:501-506`） |
| F8 | Issue 後當機 | 失去 lease 無票 | §6.1 不在 Issue 改 presence |
| F9 | 隊長斷線換人 | 違反預設 | §6.3 |

## 10. 測試（含突變體 mutants）
1. `party_mirror_tests`：generation 單調、亂序、上限；M1 同 generation 不同名單被接受。
2. `party_authority_daemon_tests`：loopback mTLS；M3 不寫去重收據；M4 推送早於 commit。
3. `gameserver_crossmap_party_tests`（雙 GameServer＋SQLite）：A 傳送到 B 仍在隊；B 擊殺時他圖成員在 lootEligible、不在 EXP。M5 恢復 8442 PartyOffline；M6 lootEligible 只取本地。
4. **經濟授權**：在 Mirror 讀取後、擊殺交易前於 DB 踢人／換隊 → 交易結果 solo 且被踢者不在 lootEligible；M9 擊殺交易不驗 epoch；M10 不符時改用本地名單。
5. **轉移原子性**：failpoint 在 A 後、B 後、C 前當機 → 無「無 lease 無票」、無雙 presence；M11 Issue 時 ReleasePresence。
6. 分割：A 與服務斷線、B 踢人；A 不投遞給被踢者；M7 用快取授權。
7. **聊天 epoch**：轉移暫存中被踢再重入 → 舊訊息不投遞；服務重啟重送不重複。
8. **寬限（R-39）**：斷線／當機／一般登出 299 s 回來仍在隊；301 s 已離隊；隊長離線 299 s 仍是隊長；M8 本機時鐘；M12 登出呼叫 RecordLogoutIntent。
9. Phase 0：同圖重連 299/301 s；Map 重啟後失去隊伍（已知限制，斷言而非隱藏）。
10. PG 多程序 `pg_crossmap_party_process`；bot 200 人／50 隊延遲 p50/p99、tick p99 不劣化 > 5%。

Codex：新 profile codec、PacketValidation、Qt 隊伍面板（他圖／轉移中／離線寬限／離線隊長）、舊 profile 隔離。

## 11. 旗標與上線（依審查順序）
0. **Phase 0**：`--party-offline-grace`（Map，預設 ON 於新 profile）：同圖寬限。
1. 固定授權／原子邊界（本文件 §5、§6.1）並以 failpoint 測試。
2. PartyAuthority lifecycle＋有界 RPC（`--party-authority`，Social）。
3. PartyMirror 顯示／重連（`--cross-map-party`，Map）；同 world 全節點一致，Registry 能力不一致 fail-stop。
4. 社交投遞 scope 3。
5. 經濟 Mode 2＋schema 18。
6. 遠端 HP（1059 擴充）。

## 12. 風險（提案，接在藍圖 R-40 之後）
| 編號 | 風險 | 處置 |
|---|---|---|
| R-39（已登記） | 斷線／傳送立即離隊 | Phase 0（部分）＋P1（關閉） |
| R-41（提案） | 同 Map 聊天改走 Social 增加延遲 | 量測 p99；超標則同 Map 本地＋serverMessageId 去重 |
| R-42（提案） | PartyAuthority 與 Social 同程序連帶故障 | FDIR＋可拆 `MMOParty` |
| R-43（提案） | schema 18 重建 `world_kill_party` | Party17 式升級＋備份 |
| R-44（提案） | 跨 Map 開關不一致 | Registry 能力檢查 fail-stop |
| R-45（提案） | 擊殺交易加讀 party 表造成鎖競爭／死鎖 | 鎖順序審查＋PG 並發測試 |

## 13. 開放問題（需使用者決定；以下為建議，非已核准）
| # | 問題 | 建議 |
|---|---|---|
| Q1 | PartyAuthority 放 MMOSocial 或 MMOParty | 先 MMOSocial |
| Q2 | 他圖隊員算入掉落 30 s 獨享？ | 算（經確認的完整名單） |
| Q3 | 他圖隊員分 EXP／金錢？ | 不分 |
| Q4 | 轉移中收隊伍聊天？ | 算成員，Finalize 後重新授權投遞 |
| Q5 | 第一階段顯示他圖 HP？ | 不顯示 |
| Q6 | Social 故障時退回只發同圖？ | 不允許 |
| Q7（新） | 一般登出也給 5 分鐘寬限？ | 是（設計預設） |
| Q8（新） | 隊長離線仍是隊長？ | 是（設計預設） |
| Q9（新） | 無法確認隊伍時：solo 結算 vs 整筆暫緩重試 | solo |

## 14. 工作量（估算，未實測；r2 上修）
| 項目 | 擁有者 | r1 | r2 |
|---|---|---|---|
| Phase 0 同圖寬限（PartyCore、GameServer、測試） | Claude | — | 2 天 |
| PartyAuthority daemon＋RosterChanged | Claude | 3–4 天 | 3–4 天 |
| PartyMirror＋GameServer 接線（變更、傳送、登入、斷線、登出、隊長） | Claude | 4–5 天 | 5–6 天 |
| 轉移原子邊界（含 W1 查證；必要時新組合操作） | Claude | — | 1–2 天 |
| 擊殺交易內 membership 驗證＋solo 政策 | Claude | 1–2 天 | 2–3 天 |
| Social scope 3（epoch 授權） | Claude | 2 天 | 2.5 天 |
| schema 18 遷移＋升級 | Claude | 2–3 天 | 2–3 天 |
| 測試（含 failpoint、PG 多程序） | Claude | 4 天 | 5 天 |
| v15 選舉語意調整（若需要） | Claude | — | 0–1.5 天 |
| 新 profile Party wire、PacketValidation | Codex | 2 天 | 2 天 |
| ClientCore／Qt 面板 | Codex | 3 天 | 3 天 |
| 根 CMakeLists | Codex | 0.5 天 | 0.5 天 |
| **合計** | | Claude 16–20／Codex 5.5 | **Claude 22.5–29／Codex 5.5** |

## 15. 工程待查（非產品決策）
1. `Elect` 的呼叫點：隊長 presence 轉離線時是否觸發（`PartyAuthorityV15Model.h:362` 及 R5.1 §9.5）。
2. `PostIssueTransferTicket` 在 Issue 時對 character lease 的處理是否與 presence 仍綁來源相容（R5.1 §7.1 W1）；不相容則用 `IssueTransferWithPresence`。
3. 擊殺交易加入 party 表讀取的鎖等級與順序（R5.1 §8 lock order 與 world writer）。
4. SQLite 單節點模式下 party 表與 world 表同檔，確認同一交易可讀。
