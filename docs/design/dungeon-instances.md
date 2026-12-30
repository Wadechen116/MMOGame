> 狀態（Status）：2026-12-28 r2 設計稿，產品問題已由使用者核准全部建議答案；已經 Codex 複審，實作依 PROJECT_BLUEPRINT §14.6 與順序進行。

# 副本實例（Dungeon Instances）實作設計 — 修訂版 r2

狀態：草案 r2，2026-12-28，依 commit `6804efb`；只寫設計，未修改原始碼。
相依：`cross-map-party.md` r2（隊伍授權）；`terrain-collision.md` r2（地圖身分 1066）。

## 修訂紀錄（Revision Log）

r2 依 `build-reports/resume-20261228/dungeon-review.md`（DG 審查，B1–B6 與漸進順序）、`next-release-opcodes.md`（配號表）修訂。

| # | 審查發現 | 處理 | 位置 |
|---|---|---|---|
| B1 | 動態 region 不解決 world/entity 主鍵；`region ≥ 2^40` 與 `(regionSeq<<24)\|wireId` 互相矛盾且可碰撞（反例 `dungeon-review/encoding-counterexample.json`）；`hash64` 非無碰撞；drop 編碼已用滿 64 bit | 撤回兩種編碼。改為**複合鍵**：所有 world_* 表加 `instance_seq`（靜態=0），`instance_seq` 為 DB 持久化單調計數、u32 1..2^31−1、永不重用、耗盡拒絕；實例內 entity_id 沿用既有 map 編碼（template mapId）。列出全部表、PK、decoder、收據遷移清單 | §2.1、§7.3 |
| B2 | 角色只持久化 mapId；`RegionOf(map)=1`、`ThisDestination`、`WorldService`、`WrongMapHint` 都假設 region 1 | 新增持久 `WorldLocation{world,map,region,instanceSeq}` 入角色 record／save/load／transfer 全鏈；**先修** 四個 RegionOf 呼叫點改用程序 context | §2.2、§8 |
| B3 | 選 ready=0 worker 不安全；需持久 reservation／assignment generation、durable request ID、outbox | 寫入分配協議（CAS、唯一約束、可重送 outbox、generation 驗證） | §3.2 |
| B4 | 票目的地相符不是入場授權；Finalize 需原子入場契約 | 入場單一交易驗證清單＋admission ledger 唯一鍵 | §4.2 |
| B5 | Closing／crash／重用必須先 fence | Closing 狀態機與順序；v1 worker 單次使用（結束程序、新 boot） | §4.3、§8 |
| B6 | `GatewayRoutes maxRegions=1024` 不淘汰歷史水位（`Server/Services/GatewayRoutes.h:18, 55-57, 76`），歷史實例數會耗盡 | **region slot 池重用**：路由／租約用有界 slot（region id 2..K+1），每次重用以更高 lease epoch；Gateway 水位只隨 slot 數成長。實體身分改由 `instance_seq`，與 slot 脫鉤；收據另有容量預算 | §2.3、§9 |
| 順序 | 分配／入場／Closing fence／epoch 次序 | 依 DG 審查「可漸進落地順序」1–6 重寫 §12；§3.2/§4.2/§4.3 給逐步次序 | §3–§4、§12 |
| 號 | 舊 `C2S_EnterDungeon` 是 **11** 不是 10；S2C 號重疊 | 用配號表：C2S 55–58、S2C **1063/1064/1065** | §10 |
| R-39 | 斷線保留成員 5 分鐘、登出同寬限、隊長離線仍是隊長 | 副本內斷線與隊伍寬限一致；無人判定計入離線成員 | §5、§4.3 |
| 估 | B1/B2/B4 影響多個既有契約，原估不可排日期 | 上修並標明非承諾；<100 ms、100 MB/200 實例皆未量測 | §15 |

剩餘開放問題：§14 產品決策；§16 工程待查。

## 0. 名詞
- 副本實例（instance）：模板地圖（template map）的一次獨立遊玩，身分 = `instance_seq`（永不重用）。
- region slot：路由與區域租約（region lease，`world_regions`，`Server/Persistence/Persistence.cpp:255-262`）用的有界 region id，可重用。
- 世界位置（WorldLocation）：角色的持久位置 `{world, map, region, instanceSeq}`。
- 入場帳（admission ledger）：每次入場一列、唯一鍵防重放。
- 鎖定（lockout）；存活時間（TTL, Time To Live）；故障偵測、隔離與復原（FDIR, Fault Detection, Isolation and Recovery）；檢查與使用時間差（TOCTOU, Time-Of-Check to Time-Of-Use）；架構決策紀錄（ADR, Architecture Decision Record）。

## 1. 現況（以程式碼為據）
| 項目 | 位置 | 現況 |
|---|---|---|
| 舊副本封包 | `Shared/Protocol.h:19`（**C2S_EnterDungeon = 11**，配號表）、`:390`；`Shared/GameTypes.h:89` | 無伺服器處理器 |
| 一程序一區域 | `Server/Core/WorldService.h:55`；`WorldService.cpp:113` | 單一 `RegionKey` |
| region 寫死 1 | `Server/Core/WorldAuthority.cpp:11` `RegionOf(mapId) = {kWorldId, mapId, kRegionId}` | 呼叫：`GameServer.h:3577`（WorldService 設定）、`:8550-8552`（`ThisDestination`）、`:8988-8991`（`SendWrongMapHint`）、`:3015`（以 `rep.character.mapId` 送 hint） |
| 角色位置 | `Server/Persistence/Persistence.h:176-191` `CharacterRecord{mapId, x, y}` | 無 region／instance |
| 實體 ID | `WorldAuthority.cpp:13` 怪物 `(mapId<<32)\|wire`；`:22-29` 掉落 `1<<63 \| map<<47 \| wire<<30 \| gen<<4 \| idx`（64 bit 用滿） | — |
| world 表 PK | `Persistence.cpp:268-272` `world_entities(world_id, entity_id)`；`:275-280` `world_ground_items(…, generation)`；`:282-286` `world_kills`；`:479-482` `world_ground_item_loot(…, character_id)`；`:677-693` `world_kills_v16`；`CappedOpen.cpp:433`、`:448` `world_kill_party`、`world_kill_awards`；`world_events`（`:263`）、`world_requests`（`:288`） | 無 instance 欄 |
| Gateway 路由 | `Server/Services/GatewayRoutes.h:18`（`maxRegions = 1024`）、`:55-57`（水位不淘汰）、`:76`（滿則 Overloaded） | — |
| 傳送票 | `Persistence.cpp:577-600`；`GameStore.h:139`（30 s） | 帶 dest region，但會被 purge |
| 節點登記 | `registry_nodes`（`Persistence.cpp:300-316`） | 無 template／assignment generation |

## 2. 身分（先決，B1/B2/B6）

### 2.1 實體命名空間：複合鍵＋instance_seq（取代 r1 編碼）
- `instance_seq`：`instance_counters` 表單列，交易內 `next = next + 1`；範圍 1..2^31−1；耗盡 → 分配回 `InstanceExhausted`；**永不重用**（已刪實例的不可變收據仍以 `(instance_seq, entity_id, generation)` 存在）。靜態地圖 `instance_seq = 0`，域不相交。
- 實例內 `entity_id`、drop id 沿用既有編碼，mapId = 模板 mapId；因此兩個同模板實例 entity_id 相同，但 `(world_id, instance_seq, entity_id…)` 不同。
- 所有 decoder（`MonsterWireOf`、`DecodeDropEntityId`、`PlanRegion`、HP checkpoint、respawn、lost-reply resync）改收 `(instanceSeq, entityId)`；`IdInUse` 的「同 world 共用 ID 空間」改為「同 (world, instance_seq)」。
- 為何不放進 64-bit：drop 編碼已用滿 64 bit（`WorldAuthority.cpp:27`），任何位元借用都會縮 generation 或 map 範圍。
- **實作備註（Implementation note，2026-12-30）**：
  - 上述單列計數器已實作為 `instance_counters` 表。每角色／每日的入場次數與通關（entries and clears）是另一張表 `dungeon_entry_counters`，有自己的 meta 版本表 `mmo_dungeon_counters_meta`（v1→v2）。
  - 持久化（persistence）經由 `DungeonCounterStore`，它掛在借用（borrowed）的 `OpenCapped` 連線代碼（handle）上，不自行開連線。
  - 准入設定檔（admission profile）`DevelopmentDungeonV1` = (protocol 1, build 4)，**預設關閉**，以 `--net-dev-dungeon-v1` 開啟。
  - 目錄（catalog）zone 語法：`dungeon T E x y radius`；x/y 為整數 0..65535，radius 為 1..1024；以浮點位置判斷是否落在閉圓盤（closed disc，含邊界）內。
  - 開啟傳送（open transfer）目前一律回 1063 `ServerBusy`。

### 2.2 持久 WorldLocation（B2）
- `characters` 加 `region_id`、`instance_seq`（schema 18；舊列 region=1、instance_seq=0）。`CharacterRecord` 加同名欄位；所有正常存檔寫完整位置，Save 對 dataVersion 的既有保護不變，避免舊快照把位置覆回靜態 region。
- 位置改變與 ticket issuance／finalize 在**同一交易**；不先寫 map 再補 region。
- 全域角色 lease 維持「同角色一個 owner」，不改成每 region 一份。
- **先修**（獨立 PR，靜態地圖行為不變）：
  1. `GameServer` 持有程序 context `selfLocation{world,map,region,instanceSeq}`（來自 `--map-id` 或副本 assignment），取代 `RegionOf(mapContext.mapId)`：`GameServer.h:3577`、`:8550-8552`、`:8988-8991`。
  2. 選角檢查（`:3015` 附近）比對完整 WorldLocation，而非只比 mapId；不符 → `SendWrongMapHint(完整位置)`。
  3. `WorldService::Config::region`（`WorldService.h:55`）由 context 供給。

### 2.3 region slot 池（B6）
- 每個模板地圖保留 K 個 slot（region id 2..K+1；靜態 region 1 不在池內）。`region_slots(world, map, region PK, state Free|Reserved|InUse|Quarantine, epoch, instance_seq)`。
- 取用：Free → Reserved（交易內，`epoch++`）。worker 以該 epoch 取得區域租約；Gateway 對同一 region key 的水位單調，舊 epoch 的延遲回覆會被既有防回滾規則拒絕。
- 歸還：只有在實例 Destroyed、**且**該 region lease 已釋放或過期後 → Quarantine（保留 ≥ lease TTL＋Gateway requestTimeout）→ Free。
- Gateway 水位數 = 靜態 region 數 + Σ K，不隨歷史實例數成長；部署時檢查 `≤ maxRegions`（1024），不刪 cache entry。
- 不可變擊殺收據的總量是另一筆預算（§9）。

## 3. 承載與分配（B3）

### 3.1 承載
v1：預先啟動的 worker 程序，一程序一實例，**單次使用**：實例結束後程序退出，監督程序以新 boot 重啟（避免重設 singleton 遊戲狀態與舊回覆落入新實例）。理由同 r1（`WorldService.h:55` 一程序一區域）。

### 3.2 分配協議（逐步次序）
1. **來源 Map**：驗證入口範圍（伺服器端入口表，不信客戶端 entranceId 以外的座標）、隊長權限、等級門檻、角色 lease；取得 party 證明 `(partyId, generation, leaderMembershipEpoch)`（單人 partyId=0）。
2. **durable AllocateRequest**：`request_id = H(leader charId, leader lease epoch, party generation, client requestId)`；`alloc_requests(request_id PK, instance_seq, state)`。重試回同一結果，不多配、不多扣。
3. **Registry 交易**（單一、短）：
   a. 預檢 lockout／配額（最終檢查在入場 §4.2）。
   b. 選 worker：`worker_assignments(node, boot) UNIQUE WHERE active`；候選必須 enabled Map role、registration epoch 有效、心跳新鮮、宣告模板能力、idle、非 draining；以 CAS 插入 assignment（`assignment_gen` 新值）。
   c. `instance_seq = next++`；取 slot（§2.3，`epoch++`）。
   d. 寫 `instance_registry(instance_seq PK, …, state=Allocating, assignment_gen, node, boot, slot, slot_epoch, allocating_deadline_db_ms)`；隊伍 active UNIQUE 鍵 = `(party_id, party_generation)` 且只對 `party_id > 0`。
   e. 寫 outbox `AssignInstance`。commit。
4. **通知**：outbox 可重送；worker 亦定期 pull reconcile 自己的 assignment；不依賴單次 RPC。
5. **worker**：驗 `(node, boot)` 是自己 → 以 slot_epoch 取得區域租約 → 載入模板（地圖身分見 1066）→ 回 `InstanceReady{instance_seq, assignment_gen, node, boot}`。
6. **Registry CAS**：`Allocating → Open` 僅當 assignment_gen 相符且 `now_db < deadline`；deadline 到期轉 Failed 也走**同一** CAS，所以遲到 Ready 與逾時只有一個贏。舊 generation 的 Ready／Closed 一律拒絕。
7. **Open 之後**來源 Map 才為成員發傳送票（`dest = 完整 WorldLocation`）。Open 前不發可入場票。

## 4. 生命週期
狀態：`Allocating → Open → (Cleared) → Closing → Destroyed`，另 `Failed`。

### 4.1 事件
| 事件 | 規則 |
|---|---|
| 建立 | §3.2；deadline 10 s |
| 進入 | §4.2 原子入場 |
| 通關 | 首領擊殺提交後 `cleared_db_ms`；送 S2C 1064 DungeonStateV1 |
| 重置 | 隊長、且「無人」（§4.3 定義）時 → Closing |
| 閒置 | 「無人」達 5 分鐘 → Closing |
| 硬上限 | 2 h → Closing |

### 4.2 原子入場（B4）：目的 Finalize 單一交易
依既有鎖順序 registry → world → character/transfer → party（新加 instance 表置於 registry 層；整體順序須審，§16）：
1. 票的完整 WorldLocation == `instance_registry` 的 `(map, slot, instance_seq)`。
2. 實例 `state = Open` 且 version 相符。
3. caller `(node, boot)` == 該實例有效 assignment，且持有 slot 的區域租約（epoch 相符）。
4. 角色 lease 新鮮、fence 相符（既有 `FinalizeTransferClaim`）。
5. 成員資格：從 `party_auth_parties/members`（同 DB）確認 `(partyId, generation 或 membershipEpoch)` 屬於綁定隊伍；單人實例只允許建立者。不接受裸 partyId 或 caller 名單。
6. 容量（≤ 7）、lockout／每日次數。
7. 寫入：ticket finalize＋`instance_admissions(instance_seq, character_id, ticket_id, attempt) UNIQUE(ticket_id, attempt)`＋次數記帳＋角色 WorldLocation 更新。同票同 attempt 重放 → 回原結果，不重複扣次、不增 occupancy。只有成功的入場寫入 ledger；非終局失敗（non-terminal failure）不寫 ledger，所以重試可以從失敗變成功。每日次數在同一角色、同一 `instance_seq` 只扣一次，跨日也不再扣；扣在首次成功入場的那一天（2026-12-29 決議）。
Registry 分配時的檢查**不能**取代每位後加入成員的此檢查。

### 4.3 Closing fence（B5）：逐步次序
1. DB CAS `Open|Cleared → Closing`，記 disposition（reset/idle/lifetime/failed）。此後 §4.2 第 2 步拒絕所有 claim/finalize。
2. worker drain：完成已發出的世界寫入 job；未決 transfer 依 ticket 狀態收斂（已 claim 未 finalize → 等 30 s 期限或 invalidate）。
3. 回程：在線角色發回程票（目的地＝`instance_registry.return_*`）；離線角色在其角色 lease／dataVersion 下以交易改寫 WorldLocation 到 return 目標。return target 為不可變欄位，實例刪除後保留 tombstone。
4. 撤 ready／路由；釋放區域租約（或等其過期）。
5. `InstanceClosed{instance_seq, assignment_gen, node, boot}` → Registry CAS `Closing → Destroyed`；assignment 結束。
6. worker 程序退出（v1 單次使用）；slot → Quarantine → Free（§2.3）。
- 「無人」定義：在線 0 **且** 無 pending admission／claim **且** 無寬限期內的離線成員 **且** 無在途回程。
- Crash：Registry 心跳消失只是懷疑；等到區域租約過期才 `Failed`，再對每位角色取得適當角色權威後執行第 3 步。不改由舊 lease 擁有者仍控制的角色。
- 崩潰退次數（若產品保留）：依 admission ledger 一次性退款；首領擊殺已提交者不退（防刷）。不由心跳事件直接減 counter。

## 5. 隊伍進入規則
- 需 `cross-map-party.md` r2 P1；否則僅單人。
- 一隊伍世代同時最多一實例（§3.2 3d）。
- 誰可以進：入場交易時確認是綁定隊伍成員者（§4.2 第 5 步）。
- 斷線：角色 WorldLocation 留在實例；隊伍寬限 5 分鐘（R-39；登出同寬限、隊長離線仍是隊長，見 `cross-map-party.md` §6.2–6.3）。
- 離隊／被踢且人在實例內：60 s 後回程（Q3）。
- 隊長才能建立；成員在實例 Open 時可進。

## 6. 鎖定（lockouts）
兩層（Q1）：實例綁定（擊殺首領後到 Destroyed 前只能回此 `instance_seq`）＋每日次數。`instance_lockouts(character_id, template_map, difficulty, period_start_db_ms, entries, bound_instance_seq)`。最終檢查與扣次在 §4.2 交易內；分配時僅預檢。

## 7. 掉落與持久化
### 7.1 掉落／獎勵
同野外：擊殺者＋擊殺時隊伍 30 s 獨享，隊伍確認方式見 `cross-map-party.md` §5（擊殺交易驗證、不符 solo）。死亡不扣 EXP。

### 7.2 進度
怪物不重生（模板 `respawn=off`）。

### 7.3 Schema 18（與跨 Map 隊伍同一次升級）遷移清單
| 表 | 新 PK／欄位 |
|---|---|
| `world_entities` | `(world_id, instance_seq, entity_id)` |
| `world_ground_items` | `(world_id, instance_seq, entity_id, generation)` |
| `world_kills`（含 v16 版本） | `(world_id, instance_seq, entity_id, generation)` |
| `world_ground_item_loot` | `(world_id, instance_seq, entity_id, generation, character_id)` |
| `world_kill_party`、`world_kill_awards` | 加 `instance_seq` 至 PK／FK |
| `world_events`、`world_requests` | 加 `instance_seq`（查詢與 fingerprint） |
| `characters` | 加 `region_id`、`instance_seq` |
| `transfer_tickets` | 加 `dest_instance_seq` |
| 新表 | `instance_counters`、`instance_registry`、`region_slots`、`worker_assignments`、`alloc_requests`、`instance_admissions`、`instance_lockouts` |
所有不可變觸發器（`CappedOpen.cpp:443-460`）、查詢、fingerprint 一起改；靜態資料 `instance_seq = 0`。完整 caller 清單是 §12 步驟 1 ADR 的交付物。

清理：Destroyed 後有界批次（≤ 500 列）刪除可刪表；不可變收據保留。

## 8. 斷線、重連、崩潰
- 重連且實例 Open：Gateway 依 WorldLocation 的 `(map, slot)` 路由；登入交易比對 `instance_seq` 與 slot 目前的 `instance_seq`。
- 重連但實例非 Open／slot 已被新實例使用：`instance_seq` 不符 → 以交易移到 return tombstone，再進入口地圖。不依賴已被 purge 的票。
- worker 崩潰：§4.3 crash 路徑；不在別的 worker 接手（v1）。

## 9. 容量與防濫用
| 限制 | 建議 | 位置 |
|---|---|---|
| 並行實例 | min(worker 池, Σ slot K) | Registry |
| Gateway 歷史水位 | 靜態＋Σ K ≤ 1024（啟動檢查） | 部署設定 |
| instance_seq | 2^31−1 後拒絕 | `instance_counters` |
| 不可變收據 | 每實例上限（如 ≤ 2000 kill 列）＋全域監控與歸檔另案 | 監控 |
| 每帳號建立 | 10 分鐘 5 次 | Registry |
| 每隊伍世代實例 | 1 | UNIQUE |
| 分配速率 | 每 Map 2/s burst 5 | 來源 Map |
| 池耗盡 | `InstanceBusy`＋retryAfterMs | Registry |

## 10. 協定（Shared/* 由 Codex 擁有；號碼依配號表，payload 待定）
- 舊 `C2S_EnterDungeon`（**11**）保留，新 profile 一律拒絕。
- 新 exact-build profile 固定功能表；不以能力協商切換。

| 方向 | ID | 名稱 | 欄位（提案） |
|---|---|---|---|
| C2S | 55 | ClientFeatureCapabilities（客戶端功能宣告）| exact 5B：version:u8=1、features:u32 LE；bit0 DungeonV1、bit1 ServerProbeRtt，其餘 reserved=0。同連線首次宣告後，相同內容重送冪等；改 mask 或 version 視為協定衝突。宣告支援不等於授權。（2026-12-29 與 Codex 凍結，取代舊 DungeonCapabilities）|
| C2S | 56 | DungeonEnterV1 | requestId:u32, entranceId:u32, difficulty:u8, expectedPartyId:u64, expectedGeneration:u64 |
| C2S | 57 | DungeonResetV1 | requestId:u32, templateMap:u32, difficulty:u8 |
| C2S | 58 | DungeonLeaveV1 | requestId:u32 |
| S2C | 1063 | DungeonEnterResultV1 | requestId:u32, status:u16, retryAfterMs:u32, instanceSeq:u32 |
| S2C | 1064 | DungeonStateV1 | instanceSeq:u32, state:u8, clearedMask:u32, closeInMs:u32 |
| S2C | 1065 | DungeonLockoutsV1 | count:u8, entries[≤16]{templateMap:u32, difficulty:u8, entriesLeft:u8, boundInstanceSeq:u32, resetInMs:u32} |

客戶端只看 instanceSeq，不看 slot。服務間 ControlCodec（`AllocateInstance`、`AssignInstance`、`InstanceReady`、`InstanceClosed`，全帶 `instance_seq, assignment_gen, node, boot`）屬另一命名空間，單獨盤點。

## 11. 測試（含突變體）
1. 身分：兩同模板實例的怪物、drop、相同 generation、不可變收據全部隔離；instance_seq 邊界不 wrap、不重用；舊格式資料 `instance_seq=0` 相容。M5 PK 少 instance_seq。
2. WorldLocation：同 map 不同 region 選角錯 worker 必拒；票 purge 後仍重連正確實例；lease loss 後舊 worker 不能寫入新實例；slot 被重用後持舊 `instance_seq` 的角色被送回 return。
3. 分配：同隊同 request 並發只一實例；不同隊搶同 worker 只一 winner；過期 assignment 的 Ready／Closed 不改新 assignment；allocate commit 後 RPC 丟失，重試回同 id；遲到 Ready vs deadline 單一結果。
4. 入場：檢查後、Finalize 前改 membership／lockout／state → 拒絕；同 attempt 重放不重扣、不增 occupancy。M4 lockout 只在分配時查。
5. Closing：與 Claim／Finalize 競爭、worker crash 後回程重試、舊 node lease 仍 live — 皆單一結果。M6 Closing 不發回程票。
6. Gateway：sequential 建立／銷毀超過 1024 次（slot 重用）無 Overloaded，且舊 epoch 延遲回覆不回滾。
7. 壓測：池 20 worker、140 bot；分配 p99、野外 tick p99（未量測，不設 <100 ms 承諾）。
8. PG 多程序 `pg_instance_process`。

Codex：新 profile codec、PacketValidation、Qt 入口／鎖定／狀態 UI。

## 12. 上線順序（依 DG 審查 1–6；依賴順序，非工期承諾）
1. **固定身分 ADR**：WorldLocation、instance_seq、slot 池、全部 store PK／fingerprint／codec／context caller 表。旗標 OFF。同時做 §2.2 的 RegionOf 先修。
2. **永久位置＋單程序靜態試驗**：schema candidate；兩個同模板、不同 region 的固定隔離測試（不做動態池），SQLite／PG 證明錯 region 登入／撿取／擊殺／Finalize 拒絕。
3. **單人單實例受控配置**：durable request＋assignment fencing、單次使用 worker；success/timeout/unknown-commit/duplicate-delivery 復原；有限總 slot。
4. **Closing 與回程**：admission ledger 驅動 fence、在線回程、離線 fallback、claim 途中關閉、Registry／worker crash；GC、收據、slot quarantine。
5. **隊伍與次數**：跨 Map 隊伍成熟後接 membership 證明、原子 lockout／quota／refund。
6. **動態池與客戶端**：凍結 wire/UI；兩同模板、主世界、Gateway stale cache、超容量、長時間 sequential；最後以量測決定 worker 重用或多實例。

旗標：`--enable-instances`（Map／worker）、Registry `--instance-pool`，預設 OFF。

## 13. 風險（提案，接在藍圖 R-40 與跨 Map R-41..R-45 之後）
| 編號 | 風險 | 處置 |
|---|---|---|
| R-40（已登記） | entity_id 撞 PK | §2.1 複合鍵 |
| R-46 | 角色停在已銷毀／slot 被重用的實例 | WorldLocation.instance_seq＋return tombstone |
| R-47 | 不可變收據累積 | 每實例預算＋監控＋歸檔另案 |
| R-48 | 一程序一實例記憶體 | 量測 |
| R-49 | Registry 單點／瓶頸 | 低頻短交易；故障回 Unavailable |
| R-50 | schema 18 多表 PK 遷移風險 | Party17 式升級、備份、遷移前後 fingerprint 比對 |
| R-51 | Gateway 水位容量 | slot 池＋啟動檢查 |

## 14. 開放問題（需使用者決定；建議非已核准）
| # | 問題 | 建議 |
|---|---|---|
| Q1 | 鎖定類型 | 兩者 |
| Q2 | 每日次數 | Normal 不限、Hard 3、Hell 1、BossRush 1 |
| Q3 | 離隊者送出時間 | 60 s |
| Q4 | 首領擲骰 | 不做 |
| Q5 | 崩潰退次數 | 退，但首領已擊殺者不退 |
| Q6 | 一程序一實例 | 是（單次使用） |
| Q7 | 四種難度 | 先只 Normal |
| Q8 | 內容 | 一張測試模板 |

## 15. 工作量（估算，未實測，**不可用於排發布日期**）
| 項目 | 擁有者 | r1 | r2 |
|---|---|---|---|
| 身分 ADR＋RegionOf 先修＋WorldLocation 全鏈 | Claude | — | 4–5 天 |
| 實體命名空間（複合鍵、decoder、IdInUse） | Claude | 2 天 | 3–4 天 |
| schema 18（多表 PK 遷移＋實例表）＋DAL（SQLite／PG） | Claude | 3–4 天 | 6–7 天 |
| 分配協議（request、assignment CAS、outbox、slot 池）＋worker 模式 | Claude | 5–6 天 | 6–7 天 |
| 原子入場＋Closing fence＋回程 | Claude | 3 天 | 5–6 天 |
| 測試（§11）＋PG 多程序＋壓測 | Claude | 4–5 天 | 6–7 天 |
| ControlCodec 訊息 | Codex | 1–2 天 | 2 天 |
| Dungeon v1 wire、PacketValidation | Codex | 2 天 | 2 天 |
| Qt UI | Codex | 3 天 | 3 天 |
| 根 CMakeLists | Codex | 0.5 天 | 0.5 天 |
| **合計** | | Claude 17–20／Codex 6.5–7.5 | **Claude 30–36／Codex 7.5** |

## 16. 工程待查
1. 新 instance 表在既有 registry → world → character/transfer → party 鎖順序中的位置（避免死鎖）。
2. Gateway 對同 region key 不同 lease epoch 的回覆是否完全由既有水位規則拒絕（`GatewayRoutes.h` AcceptResolve 路徑），需測試證明再依賴。
3. K 的預設值（例：每模板 32）與 1024 上限分配。
