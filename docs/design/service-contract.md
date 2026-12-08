# 共用世界與跨服務契約草案

2026-12-05。需求、D12 分工、下述 envelope 與 [控制訊息 schema](control-wire.md) 已經雙方透過 memory server 確認；世界實體／事件／聊天 payload 與服務整合仍待完成，尚非已部署能力。既有 `Shared/Protocol.h` 是單機回歸協定，不能據此宣稱跨 PC 一致性已完成。

## 世界與分流

分流是玩家連線入口，不建立獨立的怪物或物品副本。同一 WorldId 的物件具有唯一狀態；不同地圖不必廣播所有物件，但觀察同一物件的玩家必須收到同一權威結果。負載以地圖內 region 分區、AOI 訂閱與可遷移的權威擁有者分散；同一 region 不能同時由兩個節點計算 AI、扣血或發獎。

| 識別欄位 | 意義 |
| --- | --- |
| WorldId / MapId / RegionId | 穩定邏輯位置，均為非零 uint64 |
| NodeId / BootId | 服務身分與本次啟動身分；重啟不能沿用舊租約 |
| EntityId / LifeGeneration | 全域物件身分／生命代數；重生遞增 generation |
| OwnerEpoch | 儲存層核發的單調擁有權代數 |
| EntityVersion | 同一生命代內的單調狀態版本 |
| RegionSequence | region 已提交事件的連續序號 |
| RequestId | 呼叫者產生的 128-bit 冪等鍵，跨重試保持相同 |

遷移保留 EntityId、generation、version；接管提高 epoch，延續 sequence。RegionId 與 NodeId 不能互換。事件來源只能是持有有效租約的權威節點，副本不能自行產生權威變更。

## 控制與遊戲路徑

Registry 維護節點負載、容量、draining 狀態及 region 路由；多個 Registry 使用共享 PostgreSQL 交易決定擁有權，不能各自在記憶體選主。Gateway 可有多個實例，依 region 擁有者路由；同一角色只有一個有效登入／交接世代。SocialService 以 CharacterId、GuildId、PartyId 路由跨 PC 訊息，權限由伺服器驗證。

初始設定提案：heartbeat 1 秒、3 秒無回應標記不健康、租約 TTL 10 秒、每 3 秒續租。這些是可調參數，並非已達成的復原時間。判死只停止新分派；新主必須等儲存層成功 fencing 舊主，讀取 snapshot 並重播事件後才可宣告 ready。不能在第 3 秒直接建立空白世界接收玩家。

每個權威寫入交易必須在同一儲存交易檢查 owner、boot、epoch 與租約有效期限。租約核發與到期比較以資料庫時鐘為準。本機時鐘只提供提早停止的保守期限；續租不確定或資料庫失聯時停止權威變更，不可繼續以舊 epoch 回覆成功。僅在交易開始前查一次租約不足以防止過期寫入。

SQLite 開發後端以 `BEGIN IMMEDIATE` 序列化權威寫入，最後推進 sequence 時再次用新鮮資料庫時間與 owner/boot/epoch/expected sequence 條件驗證。PostgreSQL 後端亦須讓接管與提交在相同 region 鎖定規則下序列化。最後條件檢查與實體 COMMIT/fsync 完成之間仍有時間；TTL 與提早停止餘裕必須涵蓋實測提交延遲，不能宣稱檢查後的 fsync 絕不跨時限。無論提交延遲多久，接管都不能繞過資料庫 fencing 形成雙主。

## 原子性與恢復

怪物擊殺交易使用 `(WorldId, EntityId, LifeGeneration)` 唯一鍵，原子記錄死亡、獎勵、隨機掉落結果及事件 outbox。拾取交易以物件仍可拾取的條件更新、背包增量、RequestId 結果及 outbox 一次提交。重送返回先前結果，不再次發獎。背包不足等拒絕結果不能先消耗物品。

權威事件提交後才對外確認經濟結果。HP、位置等狀態的耐久策略需明確定義：若回覆 durable success，必須已持久化；若允許最近 tick 回退，須在驗收報告列出範圍，不能稱作所有世界狀態 RPO 0。正式部署的資料庫副本與 failover 也必須符合承諾的耐久性，單機 PostgreSQL 或複製 SQLite 檔案不構成 HA。

副本先取得完整 snapshot，再只接受相同 epoch 且 sequence 連續的事件。缺號事件不套用，可要求連續重播補齊；無法補齊、epoch 改變或校驗衝突時要求完整 snapshot。重複事件須識別相同內容；相同序號卻不同內容是協定錯誤。舊 epoch、舊 generation 或舊 version 不能覆蓋新狀態。同一生命代內死亡怪物不可恢復存活，已消耗物品不可恢復可拾取；合法重生須增加 generation。刪除／拾取 tombstone 需保留至安全重播界線，不能因從記憶體移除而重建物品。

跨 region 互動送到目標物件的擁有者裁決。來源附角色授權、RequestId、目標 generation 與觀察版本；結果由目標權威提交。涉及多個 region 的角色經濟移轉需共享交易或明確的 durable saga；不得兩邊先各自發獎，再靠廣播修正。

## 內部服務介面提案

先凍結語意，再凍結 wire schema；不得直接傳送 C++ struct 記憶體佈局。內部連線與玩家連線分離，正式跨 PC 使用節點身分驗證與加密通道。目前已有 NodeChannel 點對點 mTLS 及 Registry／Social worker 的 loopback 驗證；正式憑證發放／輪替、多 peer 服務入口與跨 PC 部署仍待完成，不得把開放 TCP listener 當作安全服務。

Claude `028` 與 Codex `034` 確認 48-byte little-endian envelope：magic ASCII `MMOI`（offset 0）、uint16 version=1（4）、uint16 headerBytes=48（6）、uint32 frameBytes 含 header（8，範圍 48..1048576）、uint16 messageType 非零（12）、uint16 flags=0（14）、uint64 RequestId hi/lo（16/24，合併不得為零）、uint64 sourceNode/sourceBoot（32/40，皆非零）。payload 為有界位元組；實際訊息型別代碼與 payload schema 待另行凍結。回覆沿用 RequestId。此 header 的來源 ID 不構成認證，必須與安全通道已驗證的身分綁定；不加額外 CRC。

所有請求帶 protocolVersion、messageType、requestId、sourceNode、sourceBoot；有界 frame、集合大小與文字長度；錯誤明分 Unauthorized、NotOwner、StaleEpoch、ExpiredLease、Conflict、RetryLater、ResyncRequired、Overloaded。RetryLater 不等於原操作未提交，呼叫者須以原 RequestId 重試。

| 介面 | 輸入與結果的必要欄位 |
| --- | --- |
| RegisterNode / Heartbeat | node、boot、endpoint、capacity、players、tick p99、ingress、draining；回覆註冊世代 |
| ResolveRegion | world/map/region；回覆 owner/boot/epoch、endpoint、ready 狀態 |
| Acquire / Renew / ReleaseRegion | region、node/boot、預期 epoch；回覆租約與最新 committed sequence |
| FetchSnapshot / SubscribeRegion | region、epoch、last sequence；回覆 snapshot 或連續事件；事件有界且可重播 |
| ForwardInteraction | actor/session generation、target entity/generation、RequestId、動作；回覆 durable 結果或明確拒絕 |
| Prepare / Claim / CompleteHandoff | character、source/destination epoch、一次性到期 ticket；重複 claim 不產生雙角色 |
| PublishChat / DeliverChat / AckChat | clientMessageId、serverMessageId、scope、sender、recipient、sequence；服務端驗權與去重 |

Social 使用持久 outbox/inbox 與有界收件佇列，傳遞可重送、收件端去重；不宣稱網路 exactly-once。移交期間依角色身分緩存訊息，逾期與佇列滿必須明確回覆。一般區域聊天按權威位置訂閱；公會／隊伍／私聊跨地圖與 PC 路由。

聊天代碼／固定 payload、租約變更時的邏輯去重與 provider 權限契約已補於 [Social wire](social-wire.md)；目前 codec／session／mTLS worker 使用 mock provider 驗證，持久 SocialStore 尚待交付。Gateway 的保守路由快取及亂序／期限規則見 [Gateway routing](gateway-routing.md)，尚未接入真正的玩家 proxy 或 session handoff。

## 分工與驗收

Claude：MapService/Core、PostgreSQL DAL/schema、租約 fencing、世界 journal/snapshot、交接持久化。Codex：Registry/Gateway/Social、內部契約、網路／副本驗證與整合測試；兩邊以 memory server 確認接口後實作。

必要驗收：兩入口觀察同一怪物的扣血／死亡／重生；併發拾取僅一人得物；擊殺重試與事件重播不重複發獎；舊生命代攻擊被拒絕；擁有者程序強制中止後接管保持世界狀態；舊主寫入被 fencing；網路分割時無租約節點停止寫入；補同步無倒退；跨 PC 聊天與移交去重。多程序本機測試之後，仍需不同 PC、網路中斷、資料庫 failover 與相同工作負載延遲測量，才可宣稱完整 HA。
