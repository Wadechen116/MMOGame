# 內部控制訊息 payload 提案

2026-12-05，Claude `032` 已確認本契約並補充狀態碼 11..14。搭配已確認的 [48-byte envelope](service-contract.md)。2026-12-07 已有 loopback mTLS worker 串接驗證，尚無正式多節點 Registry listener 服務。EntityState、世界事件與聊天內容另定 schema，不以本契約取代。

## 共通編碼

控制 payload 上限 65536 bytes。開頭 uint16 schemaVersion=1、uint16 fieldCount（最多 64），之後為依 tag 遞增且不得重複的欄位：uint16 tag、uint32 byteLength、byteLength bytes。所有整數 little-endian。未知必要 tag（小於 0x8000）拒絕；未知選用 tag（大於等於 0x8000）可跳過。缺少必要欄位、長度不合、尾端多餘資料或非正規順序都拒絕。編碼時不傳送未知欄位。

bool 恰為一個 byte，只允許 0/1；region 恰為三個 uint64（world/map/region，皆非零）；不傳送原生 struct 或浮點記憶體。端點是 family byte（4 或 6）、uint16 port（非零）、4 或 16 bytes 網址；禁止 unspecified、multicast 位址，正式跨 PC 不得廣告 loopback 作遠端入口。測試可明確使用 loopback。

封包的 sourceNode 必須等於 mTLS 憑證已驗證的節點；sourceBoot 在連線首次宣告後固定。這只建立連線身分，boot 是否為目前有效程序仍須 Registry／資料庫註冊驗證。流程為 TLS → Hello → Register；註冊前不處理 Heartbeat/Resolve。Hello role 必須等於部署 allowlist 對該憑證節點指定的角色，每種訊息再套用明確 ACL；不能假定持有受信憑證就可呼叫所有方法。Map 跨區查路由可由 ACL 授權，不硬編為僅 Gateway 可用。訊息本身不能授予角色或區域權限。

## 訊息代碼與欄位

以下 tag 均為必要欄位，除非另標示。RequestId 由 envelope 攜帶，回覆沿用；訊息結果明確表示成功或拒絕。

| type | 名稱 | payload 欄位 |
| --- | --- | --- |
| 1 | NodeHello | 1 role:uint8（Registry=1、Gateway=2、Map=3、Social=4） |
| 2 | NodeHelloResult | 1 status:uint16 |
| 10 | RegisterNode | 1 role:uint8、2 endpoint、3 capacity:uint32 |
| 11 | RegisterNodeResult | 1 status:uint16、2 registrationEpoch:uint64（成功才有） |
| 12 | Heartbeat | 1 registrationEpoch:uint64、2 counter:uint64、3 players:uint32、4 tickP99Us:uint32、5 ingressPermille:uint16、6 ready:bool、7 draining:bool |
| 13 | HeartbeatResult | 1 status:uint16 |
| 20 | ResolveRegion | 1 region |
| 21 | ResolveRegionResult | 1 status:uint16、2 region、3 ownerNode:uint64、4 ownerBoot:uint64、5 ownerEpoch:uint64、6 committedSequence:uint64、7 endpoint、8 ready:bool、9 leaseRemainingMs:uint32、10 proofRemainingMs:uint32（成功時 3..10 皆必要且兩期限非零） |
| 65535 | Error | 1 status:uint16 |

status：Ok=0、InvalidInput=1、Unauthorized=2、NotFound=3、NotOwner=4、StaleEpoch=5、ExpiredLease=6、Conflict=7、RetryLater=8、Overloaded=9、ResyncRequired=10、AlreadyTaken=11、InventoryFull=12、LeaseHeld=13、StaleSnapshot=14。此為 wire 狀態碼，須明確映射 DAL 錯誤，不直接 cast C++ enum。DAL Io 映射 RetryLater，表示結果未知、以原 RequestId 重試；不是保證原交易未成功。拒絕回覆不得提供不完整的成功路由。

Map capacity 必須非零；其他服務可為零。Register 的同 RequestId、同 node/boot 與相同 payload 重試回覆原註冊世代，不產生新註冊。不同內容 Conflict。新 boot 不因持有同節點憑證就自動取代活躍 boot；替換須可信 bootstrap／部署授權與共享資料庫 CAS，原子撤銷舊 boot 的心跳／路由，舊 boot 不能重新搶回註冊。歷史成功重播不代表目前仍有效，所有後續操作仍檢查目前註冊世代。此替換授權流程尚待另定，不能假裝已實作自動重新註冊。

Heartbeat counter、registrationEpoch 皆非零；counter 作用域為 `(node, boot, registrationEpoch)`。等值 counter 僅當完整 payload 相同才能重播原結果，所有狀態及健康時間完全不更新；內容不同 Conflict、counter 倒退拒絕。重連不得歸零。Registry 重啟／接管後，舊 counter 重播不能重新讓節點變健康，須新 counter 或新的有效註冊世代。Registry 用本地接收的 monotonic 時間記錄心跳，不能比較不同 PC 的 monotonic clock。ingressPermille 範圍 0..1000，1000 表示飽和。

Resolve 只回覆已完成資料恢復且擁有有效租約的路由。node-wide Heartbeat.ready 不是 region 的 ready 證明。可信 ReadyProvider 必須核對 region/node/boot/ownerEpoch/registrationEpoch、replayedThrough 與有效期限；重播位置至少達到接管的恢復 barrier。資料庫租約、LoadRegion 與 ready 證明須一致；沒有 ReadyProvider 或資料庫失聯時回覆 RetryLater，不把「找到 process」視為可遊玩。

回覆兩個 remaining 期限必須來自目前資料庫租約與可信證明，Gateway 快取不可超過兩者較短者。呼叫者從送出 Resolve 的本地 monotonic 時間計算保守截止（扣除完整 RPC 時間與餘裕），不能在收到回覆後直接再加完整 TTL。過期路由不得用於新操作，目標 owner 每次仍檢查權威 fencing。此表尚未定義 acquire/renew/handoff、角色命令或聊天訊息；需與 IWorldStore 和地圖核心共同凍結後加入。

## 專用 worker 串接（2026-12-07）

`RegistryConnection.h/.cpp` 的 `RunRegistryConnection` 串接 `NodeChannel` 與 `RegistrySession`。呼叫者獨占 channel／backend；不得放在 game tick 或 Asio IO thread。通道以既定 deadline 處理 I/O，backend 另須設定有限 DB timeout。此函式不建立 listener、執行緒或背景佇列。

部署傳入可信 node／boot／role／ACL，第一個已經 mTLS 驗證的 frame 必須匹配預期 node／boot，才進入 session／provider。Hello 的 role 不會成為授權來源。每連線最多 1..4096 個請求（預設 64，含 Hello），到上限關閉；撤權或格式錯誤先送出可用的最後回覆，再關閉。RetryLater 可在配額內以相同 RequestId 重試。回傳結果包含結束原因、收件／dispatch／回覆數與 channel error，供外層服務記錄。

目前真 loopback mTLS 測試涵蓋正常控制流程、兩種撤權、ACL／角色／可信身分拒絕、格式錯誤、backend 例外重試、空閒逾時及請求上限；provider 為 mock。這不證明持久 Registry、多 PC、服務重啟或世界 HA，正式 DB provider 與部署入口仍須另驗收。
