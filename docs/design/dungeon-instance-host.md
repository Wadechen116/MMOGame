> 狀態（Status）：2026-12-30 草案 r1，僅設計、未改原始碼。待 Codex 複審與使用者決策（§9）。對應風險 R-63（High，`docs/PROJECT_BLUEPRINT.md` §14.6）。

# 副本實例主機節點（Dungeon Instance Host）設計

相依：`dungeon-instances.md` r2（§2.2 selfLocation、§2.3 region slot、§3.2 分配、§4.2 原子入場、§4.3 Closing fence）、`dungeon-wire.md` rev4、`map-transfer.md`、`gateway-routing.md`、`route-open-wire.md`、`registry-operations.md`、`registry-storage.md`、`service-contract.md`、`cross-map-party-r2.md`。
依據：commit `9e64bf3`（dxfer）、`build-reports/dxfer/RESULT.md`、`build-reports/dwire/RESULT.md`、`Server/World/DungeonInstance.h`、`Server/Persistence/DungeonCounterStore.h`、`Server/Services/ControlCodec.h`、`Server/Net/DungeonWireCodec.h`。

## 0. 名詞
- 實例主機節點（instance-host node）：在一個 region slot 上執行一個副本實例的 Map 程序。
- 入口節點（entrance node）：玩家觸發副本入口（entrance zone）的靜態 Map 程序。
- 實例狀態機（instance state machine）：`Allocating → Open → (Cleared) → Closing → Destroyed`，另 `Failed`（`DungeonInstance.h`）。
- 分配世代（assignment generation，`assignment_gen`）、slot 租約紀元（slot lease epoch，`slot_epoch`）、節點開機身分（boot identity，`boot`）。
- 柵欄（fencing）：以單調世代拒絕過期節點的寫入或訊息。
- 冪等（idempotency）：同一請求重送只產生一次效果。
- 交易外寄箱（transactional outbox）：與狀態變更同一 DB 交易寫入、可重送的訊息列。

## 1. 現況與缺口
| 項目 | 現況 | 缺口 |
|---|---|---|
| 實例模型 | `InstanceManager` 在入口節點記憶體內（dxfer） | 玩家傳送後位於另一節點，模型看不到他 |
| 傳送 | 入場後 `StartPortal` 到 `{world, T, region}`（catalog `instance` 指令） | 目的 region 沒有任何節點承載，也沒有節點認得 `instance_seq` |
| BossKilled／clears | `BroadcastMonsterDie` hook 只在「擊殺者與模型同節點」時生效 | 正式部署永不成立 |
| 回程 | `DungeonPumpReturns` 只處理本節點成員 | 同上 |
| 計數 | `DungeonCounterStore` 在入口節點借用 `OpenCapped` handle；entries 於 Create 後 +1、clears 於 BossKilled +1 | clears 寫入點必須搬到看得到首領的節點，且不可雙計 |
| 身分 | §2.2 selfLocation、§2.3 region slot 未實作；`RegionOf(map)=1` 仍寫死 | 一程序一 region 無法表達實例 |
| 控制線路 | `ControlType` 只有 Hello／Register／Heartbeat／ResolveRegion | 無分配、就緒、事件、關閉訊息 |

dxfer 目前只在 dev profile（`DevelopmentDungeonV1`，`--net-dev-dungeon-v1`）下作用；本設計完成前 R-63 不可關閉。

## 2. 承載模型（Hosting model）

### 2.1 兩個選項
| 面向 | A：專用實例主機程序＋region slot（dedicated host） | B：入口節點程序內承載實例 region（in-process region） |
|---|---|---|
| 延遲（latency） | 傳送需一次跨程序 RouteOpen；p99 增加一次 mTLS 握手（同機房 < 數十 ms，未量測） | 不換程序，但仍需換 region，Gateway 依然要路由新 region key |
| 故障隔離（failure isolation） | 實例崩潰只影響該實例；入口野外不受影響 | 實例崩潰拖垮入口地圖與所有野外玩家；首領戰 tick 與野外 tick 互搶 |
| 程式改動 | 沿用「一程序一 region」（`WorldService.h:55`）；只需 selfLocation 由 assignment 供給 | 須把 `WorldService`、AOI、實體表、world_* 寫入改為多 region；違反現有 singleton 假設，改動面最大 |
| 運維（ops） | 需 worker 池、監督程序（supervisor）、slot 設定；程序數增加 | 程序數不變，但容量規劃與入口耦合 |
| 與路由模型契合 | Gateway／Registry 已以 `(world, map, region)` 定址，slot 只是新的 region id（2..K+1） | RouteOpen 需一條串流多 region 或多次自述，需改 `route-open-wire.md` |
| 安全柵欄 | region lease＋`slot_epoch` 現成（`world_regions`） | 同程序多 lease，柵欄失效時影響面大 |

### 2.2 建議：A（專用實例主機程序，v1 單次使用）
- 理由：改動最小且與既有 gateway／registry／route 模型一致；故障隔離最符合 FDIR（Fault Detection, Isolation and Recovery，故障偵測、隔離與復原）原則；B 需重寫多 region 世界層，風險遠高於多一次 RouteOpen。
- 形態：監督程序預先啟動 N 個 idle Map 程序（`--instance-worker`，無 `--map-id`），向 Registry 登記 role=Map、能力＝可承載的模板清單、`idle`。
- 單次使用：實例 Destroyed 後程序退出，監督程序以新 `boot` 重啟（與 r2 §3.1 一致），避免殘留 singleton 狀態與舊回覆落入新實例。
- 量測後再考慮重用或一程序多實例（§6 P6 之後）。

## 3. 權威（Authority）

### 3.1 所有權分工
| 狀態 | 權威 | 說明 |
|---|---|---|
| `instance_registry` 列（state、assignment、slot、return target） | Registry DB（唯一真相） | 所有轉移以 DB CAS（compare-and-swap，比較後交換）完成 |
| 實例遊戲內狀態機（成員在場、清怪、BossKilled、idle 計時） | **實例主機節點**（持有 assignment 且持有 slot region lease） | 入口節點不再持有 `InstanceManager` 的權威副本 |
| 入場前預檢（入口範圍、隊長、門檻、quota 預檢） | 入口節點 | 只讀，不扣次 |
| 入場扣次、admission ledger | 實例主機節點的 Finalize 交易（r2 §4.2） | 見 §5 |

`InstanceManager` 搬到實例主機節點，且每個主機只持有一個實例；入口節點保留純函式的預檢與 catalog。

### 3.2 事件如何抵達擁有者
- 入場（entry）：玩家帶傳送票到主機，主機在 Finalize 交易內寫 ledger＋entries（無需轉送）。
- BossKilled／clears：首領死在主機本機，`BroadcastMonsterDie` hook 直接呼叫本機模型；不需跨節點。這是選 A 後 R-63 主要缺口自然消失的原因。
- 狀態變化回報 Registry：主機以 `InstanceEvent` 控制訊息（§6）上報 Cleared／Closing／Closed；Registry 以 CAS 更新列。上報失敗由主機重送（outbox），Registry 亦可由主機心跳攜帶的 `(instance_seq, state, version)` 收斂。
- 入口節點需要知道結果（例如通知隊伍）：訂閱 Registry 狀態或由 1064 直送玩家；入口節點不再是必要路徑。

### 3.3 冪等與世代柵欄
- 所有控制訊息帶 `(instance_seq, assignment_gen, node, boot, slot_epoch, msg_seq)`。
- Registry 規則：`assignment_gen` 或 `boot` 不符 → `StaleEpoch`；`msg_seq ≤ last_applied_seq` → 回原結果（冪等）。
- 主機寫 DB（world_*、計數、ledger）前驗證本機 region lease 仍有效且 epoch 相符（沿用 RouteOpen authority snapshot 期限）；lease 失效 → fail-stop，不再寫入。
- clears 冪等鍵：`(instance_seq, character_id, boss_entity_id)` 唯一；重放不再 +1（§5.2）。
- slot 重用時 `slot_epoch++`，Gateway 水位單調，舊 epoch 的延遲回覆被既有防回滾規則拒絕（r2 §2.3）。

## 4. 傳送流程（Transfer flow）

### 4.1 端到端步驟與失敗回滾
| # | 步驟 | 執行者 | 失敗／逾時處理 | 預算 |
|---|---|---|---|---|
| 1 | 入場請求（C2S 56）＋預檢 | 入口節點 | 預檢失敗 → 1063 對應 status；無任何寫入 | 本機 |
| 2 | `AllocateInstance`（durable `request_id`） | 入口 → Registry | Registry 不可達 → 1063 `ServerBusy`＋retryAfterMs；重送同 `request_id` 得同結果 | 2 s |
| 3 | Registry 交易：選 idle worker、`instance_seq`（`AllocateSeq`）、slot Free→Reserved（`slot_epoch++`）、寫 `instance_registry(Allocating, deadline)`＋outbox `AssignInstance` | Registry | 池滿 → `InstanceBusy`；交易失敗整筆回滾，seq 若已燒掉不重用 | 含於 2 |
| 4 | `AssignInstance` → 主機：驗 node/boot、取 slot region lease、載入模板、生怪 | 主機 | lease 取不到或載入失敗 → `InstanceReady(fail)` → Registry CAS → `Failed`、slot → Quarantine | 8 s |
| 5 | `InstanceReady` → Registry CAS `Allocating→Open`（`now_db < deadline`） | Registry | 遲到 Ready 與 deadline 同一 CAS，只有一個贏；輸者主機自行退出 | deadline 10 s（r2 §4.1） |
| 6 | Registry 回入口 `AllocateResult{Open, location}`；入口為每位成員發傳送票（dest = 完整 WorldLocation） | 入口 | 發票失敗 → 該成員 1064 `Returned`；其餘成員不受影響 | 1 s |
| 7 | `StartPortal` → Gateway `ResolveRegion` → RouteOpen 到主機 | Gateway | 路由失敗 → 票逾時（30 s）→ 角色仍在入口；1064 `Returned` | connectTimeoutMs |
| 8 | 玩家抵達、主機 Finalize 交易（r2 §4.2：ledger＋entries＋WorldLocation） | 主機 | 任一檢查失敗 → 拒絕入場，玩家回入口（票的 source）；不扣次 | 2 s |
| 9 | 抵達確認：主機送 1064 `Entered`/`Snapshot`；首位抵達才啟動 idle 計時 | 主機 | 10 s 內無人抵達 → 視為「無人」走 idle 規則 | — |
| 10 | 遊玩；BossKilled → clears（§5.2）→ 1064 `Cleared`；或 reset／idle／2 h → `Closing` | 主機 | 主機崩潰見 §4.3 | — |
| 11 | 回程：主機為在線成員發回程票到 `return_*`（入口 map、region 1、zone 中心）；離線成員以交易改寫 WorldLocation | 主機 | 回程票失敗重試 3 次，仍失敗 → 離線路徑 | 30 s/人 |
| 12 | `InstanceClosed` → Registry CAS `Closing→Destroyed`；釋放 lease；slot → Quarantine → Free；程序退出 | 主機／Registry | Closed 遺失 → Registry 等 lease 過期後自行收斂 | lease TTL |

### 4.2 時間預算（timeout budget）
- 玩家感知：從按下入場到看到副本 ≤ 15 s（步驟 2–8 總和；超過即 1063 `ServerBusy`）。
- 分配 deadline 10 s 為硬上限；步驟 6–8 在 Open 之後另計，受票 TTL 30 s 限制。
- 全部數值未量測，P5 壓測後校正。

### 4.3 崩潰與失聯
- 主機崩潰：Registry 心跳消失只是懷疑；等 slot region lease 過期才 CAS → `Failed`，再以角色權威把成員 WorldLocation 改到 return target（r2 §4.3）。
- 入口崩潰：分配已 durable，Registry 依 outbox 照常推進；未取票的成員因無票，重新登入時位於入口；實例 idle 規則回收。
- Registry 崩潰：主機持續遊玩到 lease 期限；控制訊息留在 outbox 重送；lease 無法續約則主機 fail-stop。

## 5. 持久化（Persistence）

### 5.1 寫入位置
| 寫入 | 位置 | 機制 |
|---|---|---|
| `instance_seq` 配號 | Registry 交易 | `DungeonCounterStore::AllocateSeq`（或 Registry 內等價交易）；入口節點不再配號 |
| `instance_registry`、`region_slots`、`worker_assignments`、outbox | Registry 交易 | 新表（r2 §7.3） |
| entries +1 | 主機 Finalize 交易 | 只在首次成功入場；以 admission ledger 唯一鍵防重複 |
| clears +1 | 主機 BossKilled 處理 | 與 `dungeon_clear_receipts` 唯一列同交易 |
| world_* 實體 | 主機 | 帶 `instance_seq`（r2 §2.1） |
| 角色 WorldLocation | 主機（入場、回程）／Registry 收斂（崩潰） | 角色 lease＋dataVersion |

### 5.2 DungeonCounterStore 重用與防雙計
- 主機與 Registry 各以自己的 `OpenCappedSqliteHandle` 借出連線，`Attach(borrowed)`；store 不自行開檔（dwire 不變）。
- 現行 `Increment(entries)` 在入口 Create 後呼叫 → **移除**，改由主機 Finalize 呼叫，避免入口＋主機雙計。
- `Increment` 本身不冪等，因此 clears 與 entries 都要先插入唯一收據列（`instance_admissions` UNIQUE(ticket_id, attempt)、新 `dungeon_clear_receipts` UNIQUE(instance_seq, character_id)），插入成功才 Increment，兩者同一交易。這需要 store 提供「在呼叫方交易內」的變體（`IncrementInTxn`），因 SQLite 借用 handle 的交易由呼叫方開啟。
- `AdoptNextSeq` 只用於單程序 dev profile；多程序時唯一配號者是 Registry，主機只接受 assignment 給的 seq。
- PostgreSQL 後端：dwire 目前 detached（fail closed）。PG 版本需另一 store 實作，列為 P4 前置。
- 遊戲執行緒阻塞（dwire 風險）：主機上的計數寫入移到 persistence worker，結果以 job 回呼，不在 tick 內等 busy timeout。

## 6. 線路需求（Wire needs）

### 6.1 伺服器內控制訊息（Claude 擁有；`ControlCodec` 新 ControlType）
所有訊息共同前綴 `InstanceHeader` 40 B：`instance_seq:u32, assignment_gen:u32, node_id:u64, boot_id:u64, slot_epoch:u64, msg_seq:u64`。

| ControlType | 方向 | 本體大小 | 主要欄位 |
|---|---|---|---|
| `AllocateInstance` = 30 | 入口 → Registry | 64 B | request_id:16B, template:u32, difficulty:u8, party_id:u64, party_gen:u64, leader_char:u64, return map/x/y |
| `AllocateInstanceResult` = 31 | Registry → 入口 | 40 B＋status | 結果狀態、WorldLocation(world,map,region,instance_seq)、retryAfterMs |
| `AssignInstance` = 32 | Registry → 主機 | Header＋24 B | template, difficulty, slot region, deadline_db_ms |
| `InstanceReady` = 33 | 主機 → Registry | Header＋4 B | ok/fail reason |
| `InstanceEvent` = 34 | 主機 → Registry | Header＋16 B | event(Cleared/Closing/MemberCount), reason, cleared_db_ms |
| `InstanceClosed` = 35 | 主機 → Registry | Header＋8 B | disposition, returned_count |
| `InstanceAck` = 36 | Registry → 主機 | Header＋2 B | WireStatus（含 StaleEpoch 柵欄） |
| 心跳擴充 | 主機 → Registry | +24 B | instance_seq, state, version（收斂用） |

全部 ≤ `ControlMaxPayloadBytes`；固定長度、little endian、未知欄位拒絕。

### 6.2 客戶端可見變更（Shared/Protocol.h 由 Codex 擁有）
- 不新增 opcode。1063（24 B）、1064（32 B）格式不變。
- 1064 狀態值需確認是否需新增：`Transferring`（已發票、未抵達）與 `HostLost`（主機失聯、即將回程）。若 Codex 同意，只用 1064 既有 state:u8 的新值，大小不變（§8 Q1）。
- 1064 的發送者由入口節點改為主機（Entered／Cleared／Closing／Returned），入口只在傳送前送 Open/Returned。

## 7. 分階段實作計畫（Phased implementation plan）
| 階段 | 內容 | 驗收測試 |
|---|---|---|
| P0 先修 | r2 §2.2：`selfLocation` 取代 `RegionOf(map)=1` 三處呼叫點；選角比對完整 WorldLocation | 靜態地圖既有 ctest 全過；新測：同 map 不同 region 錯節點登入被拒＋WrongMapHint 帶完整位置；突變體 `IHOST_MUTANT_REGION1` 必失敗 |
| P1 身分 | schema：`characters.region_id/instance_seq`、world_* 加 `instance_seq`、`region_slots` | 兩個同模板實例的怪物／掉落／收據隔離；舊資料 instance_seq=0 相容；SQLite 版本升級測試 |
| P2 主機程序 | `--instance-worker` 模式、idle 登記、`AssignInstance`/`InstanceReady` codec＋Registry CAS；單人、單 slot | codec fuzz／邊界；遲到 Ready vs deadline 單一結果；stale assignment_gen 被拒；重送冪等 |
| P3 傳送與權威搬移 | 入口改為預檢＋Allocate；主機 Finalize 扣 entries；BossKilled／回程在主機 | **多程序真 TCP 測試** `ihost_multiprocess`：Registry＋Gateway＋入口 Map＋1 主機 Map 四個程序、本機 TCP＋mTLS dev 憑證、bot 客戶端走完 入場→傳送→擊殺首領→Cleared→回入口；DB 中 entries=1、clears=1；kill -9 主機後角色回到入口且不重扣 |
| P4 Closing／崩潰／計數 | outbox 重送、`dungeon_clear_receipts`、`IncrementInTxn`、slot Quarantine、主機 fail-stop | 控制訊息遺失／重複注入；Registry 重啟；同票重放不重扣；突變體：去掉收據唯一鍵 → 雙計被測出 |
| P5 隊伍＋壓測 | 隊伍 membership 證明（cross-map-party r2）、多 slot 池 | 7 人隊同時傳送；20 worker／140 bot：分配 p99、野外 tick p99 量測並記錄；超過 1024 次 sequential 建立無 Overloaded |
| P6 正式 profile | 客戶端 UI（Codex）、預設仍 OFF、旗標 `--enable-instances` | Windows 原生＋PG 多程序 `pg_instance_process`（需使用者核准使用 PG 叢集與埠） |

## 8. 新增／更新風險（僅提案列，不修改 blueprint）
| ID | 等級 | 描述 | 擁有者 | 關閉條件 |
|---|---|---|---|---|
| R-63（更新） | High | 維持 OPEN；關閉條件改為「P3 多程序真 TCP 測試通過＋P4 崩潰測試通過」 | Claude | 測試報告 |
| R-64（提案） | Medium | 入口與主機雙寫計數造成雙計；遷移期間兩條寫入點並存 | Claude | P3 移除入口 Increment＋收據唯一鍵突變測試 |
| R-65（提案） | Medium | 主機崩潰後角色停在無人承載的 region，需等 lease TTL 才回程，玩家卡住時間 = TTL | Claude | P4 量測 TTL 與回程延遲並設上限 |
| R-66（提案） | Medium | worker 池耗盡時入場全拒（`InstanceBusy`），無排隊機制 | Claude／使用者 | P5 量測後決定池大小或排隊 |
| R-67（提案） | Medium | `DungeonCounterStore` 無 PG 實作，PG 部署副本計數 fail closed | Claude | P4 前提供 PG store 或明確限制 |
| R-68（提案） | Low | 跨程序傳送增加一次 RouteOpen 延遲，未量測 | Claude | P5 p99 數據 |

## 9. 開放問題（Open questions）
給 Codex：
1. 1064 是否新增 `Transferring`、`HostLost` state 值？客戶端如何顯示？
2. 主機送出的 1064 與入口送出的 1063 可能亂序（玩家切換連線），客戶端能否只以 instanceSeq＋state 收斂？
3. 控制訊息 ControlType 30–36 編號是否與 Codex 端任何保留號衝突？
4. `IncrementInTxn` 介面是否接受（store 由呼叫方開交易）？

給使用者：
5. worker 池預設大小（建議 dev 4、正式依量測）與每模板 slot 數 K。
6. 主機崩潰時是否退還當日 entries（r2 建議：首領未死者退，已死者不退）？
7. 玩家等待分配的上限要 15 s 還是更短？池滿時要回「稍後再試」還是排隊？
8. P6 的 PG 多程序測試需使用專用 PG 叢集與埠（56600–56699 範圍），執行前需核准。
