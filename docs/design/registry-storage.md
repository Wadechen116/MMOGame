# Registry 儲存契約提案

2026-12-05，供 Claude 核對；DDL／migration 與 DB provider 由 Claude 實作，Codex 提供 `IRegistryBackend`／`RegistrySession`。此文件不是已完成的持久 Registry。實際 SQLite／PostgreSQL 型別與 migration 版本由共同 DAL 決定，不另建第二份 schema。

## 建議資料表

| 表 | 鍵與必要欄位 |
| --- | --- |
| registry_node_policy | node_id PK、authorized_role、enabled；由可信部署管理，Register 不可自行新增／提升角色 |
| registry_nodes | node_id PK、active_boot、registration_epoch、role、endpoint（codec canonical bytes 或等價 family/address/port 欄位）、capacity、last_heartbeat_db_ms、players、tick_p99_us、ingress_permille、ready、draining、last_counter、last_heartbeat_payload |
| registry_boots | (node_id, boot_id) PK、registration_epoch、admitted_db_ms、retired_db_ms nullable；歷史 boot 不可重新啟用 |
| registry_boot_admissions | (node_id, boot_id) PK、grant_id unique、authorized_role、expected_registration_epoch、expires_db_ms、consumed_epoch nullable；只由可信 bootstrap／部署流程核發 |
| registry_request_log | RequestId hi/lo PK、authenticated node/boot/role、message_type、canonical request payload、wire status、canonical response payload；同 RequestId 不同操作／身分／內容 Conflict |
| region_ready_proof | (world_id,map_id,region_id) PK、owner_node、owner_boot、owner_epoch、registration_epoch、replayed_through、expires_db_ms |

所有 ID 以共同 DAL 的 uint64 表示規則保存，不截斷為 uint32。可遞增的 SQL epoch/counter 必須明確設定可表示上限並拒絕溢位。時間皆為 DB clock；不同服務的 monotonic clock 不落表互相比較。欄位範圍遵循 ControlCodec：role 1..4、ingress 0..1000、Map capacity 非零、canonical payload 上限 64 KiB。

## Register

交易先比對 RequestId 與完整已驗證來源／原始 canonical payload；歷史重播不可變更目前 active boot。檢查 node policy 與授權角色，再鎖定該 node。目前相同 boot 與相同註冊資料可回原世代，不新增 epoch；不同資料 Conflict，不能透過新 RequestId 偷改身分。

首次啟用或更換 boot 必須有未過期且未消耗的可信 admission，隨機 BootId 本身不能證明新舊順序。更換時在同一交易增加 registration_epoch、退休舊 boot、清除舊心跳健康／ready、消耗 admission，並使舊 boot 的 ready 證明失效；保留過去 boot 的拒絕資訊。bootstrap API／授權部署流程尚待落地，測試可以明確植入 admission，不能把測試植入當成正式服務。

**與世界租約的必要聯動（2026-12-07 對 Claude 040 的 ACK／修正）**：採同交易立即撤銷：退休 boot、將它的 region／character lease expiry 設為 0、失效 ready proof 一起提交。撤銷的生效界線是 Register 交易成功提交；已持 region 鎖的舊寫入可能先完成，撤銷交易必須等它釋鎖。新主仍須 Acquire(epoch+1)、恢復與 proof，Registry 不直接宣告新主。

Acquire／Renew 在 distributed enforcement 模式必須於同交易取得 node shared lock，核對 enabled／Map role／active boot 並持有至提交；Register 與 policy／admission 管理持同一 node exclusive lock。固定鎖序為 registry_nodes → registry_boots／admissions → world_regions → region_ready_proof → entities／ground_items → characters → inventory；涉及同類多列時按鍵排序。檢查不能在鎖外完成，否則退休與重新取得租約會交錯。Standalone fixture 才可明確關閉 registration enforcement。

admission 必須綁定核發時預期的 registration epoch（首次為 0），Register 在鎖內 CAS 核對並消耗。只檢查未過期／未消耗不足以排序部署：延遲抵達的舊 admission 不得退休較新 boot。取得可能等待的鎖後另查 DB clock，不能採用 SELECT FOR UPDATE 投影可能在等待前算出的時間。以上仍是待 DAL provider 實作／驗收的契約。

## Heartbeat

在交易內檢查 policy、active_boot、registration_epoch；鎖定 node 後比較 counter。小於 last_counter 拒絕；等值僅完整相同 payload 才回原成功，所有 load／ready／draining／健康時間均不更新；較大才更新指標與 last_heartbeat_db_ms。RequestId 重用不同內容也須 Conflict。

新 Register 不直接使 node 健康／ready。首次新 heartbeat 才建立本機接收的新鮮度；跨 Registry 接管若從 DB 恢復健康時間，只能用當前 DB 時間計算剩餘有效期間，再保守轉成本地 monotonic 截止，不能把舊 heartbeat 當作現在剛收到。Heartbeat.ready 僅是 node-wide 負載資訊，不核發 region ready 證明。

## Ready 證明與 Resolve

region owner 完成 LoadRegion／重播至接管 barrier 後，在同一 fenced transaction 寫 ready proof；Proof 的 node/boot/owner_epoch/registration_epoch 必須等於目前租約與 active registration，replayed_through 至少達到恢復 barrier。proof 到期不得超過租約；續期須再次驗證所有 fencing，不能只靠 heartbeat 自動延長。

Resolve 在一致資料切面讀取 active registration、新鮮心跳、region lease 及 ready proof，並以 DB 當前時間驗證。回覆 owner 與 endpoint 必須來自同一 active boot，不能把舊 lease 與新 endpoint 拼在一起。資料庫失聯、缺 proof、回復 barrier 未達、draining 不接受新分派等情況，回覆 RetryLater 或其他明確拒絕，絕不建立空白世界補位。

`committedSequence`／`replayedThrough` 的語意要區分：接管時的 recovery barrier 必須達成；已啟動 owner 後續提交事件不應導致每個舊 proof 永遠失效。proof 證明的是某 owner epoch 已完成恢復且仍持有權威，不是要求每次 Resolve 都等待 standby 追到瞬時最新 sequence。若採同步副本 ACK 保證，需另定事件提交條件。

回覆的 leaseRemainingMs/proofRemainingMs 均為當前剩餘時間且不為零。Gateway 依 [控制 wire 契約](control-wire.md) 從請求開始時間建立保守截止，目標 owner 每次仍執行 fencing。租約、node 註冊與 proof 的鎖定順序須一致；PostgreSQL deadlock／serialization failure 應映射 RetryLater，不能當成業務成功或永久不存在。

Request log 的 canonical response 不能直接當作 Resolve 路由快取：即使同 RequestId 重試，也須先驗 caller 目前 registration，保留 fingerprint 衝突檢查，再以目前一致切面重新計算 owner 與剩餘 TTL；不得重播過期 owner／原始 remaining 值。Heartbeat 歷史成功也不能跳過目前 boot／epoch 驗證。重播已提交操作只表示歷史結果，不能重新取得權威。

## 保留與驗收

去重資料壓縮策略尚待定義；不可直接刪除後讓同 RequestId 成為新操作。可保留高水位拒絕過期 counter，退休 boot 永不再接受新請求；跨保留期限須有明確失效規則，而非重放操作。

驗收至少含：兩個 Registry provider 共用一份 DB 競爭 admission 僅一個世代；同 RequestId 重播、不同內容 Conflict；退休 boot 不能重註冊／續租；重播 heartbeat 不延長健康與 ready；替換 boot 後舊 proof 不可路由；證明未完成與 DB 失聯均拒絕；lease 與 endpoint 不跨 boot 拼接。這些儲存層案例與 mock session 測試分開驗收。

新增驗收：寫入先持 region 鎖與 Register 先持 node 鎖的兩種交錯均符合提交界線；退休 boot Acquire／Renew／proof 拒絕；延遲舊 admission CAS 拒絕；同 RequestId Resolve 在 owner 更換或租約／proof 到期後不回舊路由；鎖等待跨 TTL 後使用新鮮 DB clock。
