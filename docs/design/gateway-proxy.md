# Gateway TCP proxy：實作狀態與原始切片設計

接續狀態（2026-12-08）：`GatewayTransport`、`GatewayControlSource`、upstream mTLS／RouteOpen、玩家 frontend TLS 與多 region selection 已實作並完成選定整合。Windows **9/9 PASS，35.63 秒**；Linux **8/8 PASS，20.42 秒**；Windows Qt **4/4 PASS，34.83 秒**，其中 TLS＋preface JUnit **32 cases，零 failure／error／skip，14.217 秒**。51個受驗 owned 來源的 SHA256 測前後一致。證據為 `build-reports/gateway-parallel-{windows,linux}-*.log`、`gateway-qt-windows-*.log`、`gateway-qt-tls-results.xml`，完整 scope 見 [驗證紀錄](../VERIFICATION.md)。這是本輪 Gateway／Shared／Qt 的選定驗證，不是新整套 server、PG frontend process 或 two-Map portal E2E。

`--frontend-cert FILE --frontend-key FILE` 成對提供時，原 `--port` 成為 TLS-only（TLS 1.2+），上游仍須 mTLS。加 `--route-preface` 才啟用 credential-free 多 region 開場；`--allow-region W:M:R` 最多64筆，default region 若未列入會另加入。去重後總數須不超過 `--max-regions`（預設64，範圍1..1024）。完整部署命令與限制見 [Gateway 操作文件](gateway-operations.md)。

`Shared/RoutePrefaceCodec.h` 是 Gateway 與 Qt 共用的32-byte `MMRG` request／12-byte `MMRR` result codec；Qt 使用 `--tls --tls-ca FILE --tls-peer-name NAME`，另同時提供 `--gateway-world W --gateway-map M --gateway-region R` 才啟用 selection。沒有 password、ticket 或任意 endpoint 欄位。固定模式仍以 default route 的 `stats.ready` 作啟動 gate；preface 模式以獨立 `stats.controlReady` 驗註冊與 heartbeat，不因 default Map 缺 owner 而停止健康的其他 region。每條 bridge 持續驗自己的 `attempted.region`。

Shared 已保留 C2S30..34／S2C1036..1039 與 `PortalRules.h`，詳見 [Map transfer](map-transfer.md)。Core portal wire 由 Claude lane 進行；Qt automatic Claim／Finalize 尚未完成，不能宣稱無縫傳送。

以下第1..7節保存 **2026-12-07 原始提案**。其中「首版／建議／下一階段」及當時尚缺實作的描述只代表原始切片，不取代上方目前狀態或操作文件。

第一個實作目標是：兩個已註冊 Gateway 入口，把同一固定 logical region 的玩家 TCP 連線送到 Registry 指定的同一個權威 Map。每個玩家一條 Map TCP 連線，保留現有 v1 封包位元組。Map 失聯後關閉舊串流，新連線重新 Resolve。既有連線的無感切換、角色 handoff、多 region 分流與自動選主另做，不能把這個切片稱為完整 HA。

## 1. 現有元件與實際邊界

| 元件 | 可用之處 | 本階段不直接套用的部分 |
| --- | --- | --- |
| `GatewayRoutes.h` | request-start TTL、RequestId／region 關聯、epoch／sequence watermark、revision 失效保護、有界 pending／region 記錄 | 沒有 socket、控制排程或 upstream transport failure 的公開失效介面 |
| `RegistryControlClient` | 同一 worker 上持續 mTLS；重連 Register、固定未知心跳重試、freshness reference、整個 RPC 的 deadline；raw API 可註冊 Gateway role | `IMapRegistrar::Register(...)` 明確要求 Map role；不能拿 Map core adapter 當 Gateway 啟動器。Gateway 使用 raw Register／Heartbeat／Resolve |
| `AsioNetworkManager` | 可參考單一 IO owner、上限計費、cancel／drain、無額外 cleanup queue slot、TCP_NODELAY 與 FIN 順序等作法 | 目前只接收玩家連線，解析 C2S 封包並在遊戲執行緒 dispatch；沒有 outbound Map socket 或不透明 S2C forwarding。不可直接充當 byte proxy |
| `NodeChannel` | Registry 控制面 mTLS、憑證身分與 boot pin、專用 worker 上的 bounded RPC | 同步控制面介面不適合為大量玩家各開一個阻塞 worker，亦不等於 Map 玩家資料面安全通道 |

v1 Map 玩家 listener 是原有 TCP 協定，沒有 Gateway→Map 的 node／boot／region／ownerEpoch 認證開場。**Registry 的已認證路由，不能證明 TCP connect 後對面程序仍是該 owner。** 首個 L4 切片限定於可信、明確允許的數值 endpoint／私有測試部署；port 被其他程序重用等情況需要後續 authenticated RouteOpen 才能完整防護。Map 自身 DB fencing 保護權威寫入，不能取代這個資料面身分缺口。

## 2. 啟動與信任資料

operator／部署工具事先設定 Gateway node policy、role=`Gateway`，並發出綁定預期 registration epoch 的 admission。boot 由可信部署流程選定、每次程序啟動不同；Gateway 不可自建 policy／admission。Registry daemon 的憑證 allowlist／部署 role／Register、Heartbeat、Resolve ACL 亦須允許該 Gateway。

提議 `GatewayProxyConfig` 至少包含：

| 欄位 | 首個切片 |
| --- | --- |
| `listenAddress`／`listenPort` | 數值 IPv4／IPv6；測試 port=0，回報實際 bound port |
| `advertiseAddress` | 明確可用的數值位址；註冊 endpoint 使用 bound player port，不能用 wildcard bind 位址當廣告位址 |
| `region` | operator 固定的非零 WorldId／MapId／RegionId；玩家 v1 payload 不可指定或覆寫 |
| `registry` | `RegistryControlClientConfig`，registration.role=Gateway，capacity 可填實際 client 上限，request namespace 各程序唯一非零 |
| `upstreamPolicy` | 可信 owner node 集合與數值 endpoint／CIDR／port 規則；Codec 的「語法合法」不能當作任意目標都可 connect |
| `limits` | 下節的 client／pending／buffer／deadline 上限；全部非零並檢查加法／乘法溢位 |

啟動順序：IO owner 綁定 listener、取得 bound port → 控制 worker raw Register → 第一筆可證明新鮮的 heartbeat → Resolve 固定 region，驗 Map lease／ready proof → 開始接納可轉送的玩家。未 ready 時，已 accept 的 socket 明確關閉；不把 OS accept backlog 當作應用層待辦佇列。

Gateway 的 node-wide `Heartbeat.ready` 只是自身入口狀態；它不核發 Map ready proof，也不讓自己取得 region／character lease。Gateway 不開遊戲資料庫、不建立怪物／掉落、不執行世界模擬。

## 3. 執行緒與元件介面

建議新增 `GatewayProxy.h/.cpp`，以 `Start(config,error)`、`BoundPort()`、`Stats()`、`RequestStop()`、`Stop()` 作外部介面。Start 回傳代表 listener 已綁定；是否可轉送另由 stats／ready 狀態確認。CLI 之後再加，不同時改玩家協定。

固定兩個 owner：

- **一個 Asio IO 執行緒**：獨占 listener、所有 client／Map socket、連線狀態、`GatewayRoutes`。所有 socket close／cancel 都在這裡執行。
- **一個 Registry 控制 worker**：獨占 `RegistryControlClient`，序列執行 Register、heartbeat、Resolve。沒有 DB 呼叫或控制 RPC 進入 IO handler。

GatewayRoutes 留在 IO owner，才能在 lookup **排入控制佇列之前**建立 ticket。若改到 worker 才用舊 enqueue 時間呼叫目前的單參數 BeginResolve，會與 cache 的單調時間檢查衝突；若改用 dequeue 時間，則遺漏排隊等待。此處不需要改既有 cache API。

兩邊只交換 bounded job／result：

```text
LookupJob    { localTicket, region, absoluteDeadline, controlGeneration }
LookupResult { localTicket, region, decodedResult, controlGeneration }
ControlState { sequence, controlGeneration, status, originalFreshnessReferenceMs }
```

目前 RegistryControlClient 自己產生 wire RequestId，因此 `localTicket.id` 與 wire ID 是兩層不同的關聯。控制 worker 必須把同一同步 raw Resolve 的結果綁回原 job；client 已先驗實際 wire RequestId／來源／type／region，IO 再以原 local ticket 交給 GatewayRoutes。不得把 client 回傳的 DTO 說成帶著相同 ticket ID 的原始 frame。後續若加入「外部 Resolve ID」API，須另外保護它與 Register／Heartbeat 的 ID namespace 不衝突。

所有時間統一用同一個 `std::chrono::steady_clock` 毫秒原點。不要把 Windows `GetTickCount64`、另一個 Platform 時鐘或 DB clock 混入 ticket／freshness 計算。

## 4. 控制排程與路由生命週期

每個固定 region 同時最多一個 lookup；同區等待者共用它，不能一位玩家各發一個 Resolve。IO 先 `BeginResolve(region, nowMs)`，將 ticket 與從同一 now 建立的 absolute RPC deadline 排入 worker。client 呼叫使用該 deadline；排隊、重連、Hello／Register 與回覆都扣同一預算。IO 收到結果後以當前處理時間 AcceptResolve，結果佇列延遲同樣不能延長 TTL。

快取期限保持：`requestStart + min(leaseRemaining, proofRemaining) - margin`。接納玩家、connect 完成與恢復轉送前都重新確認尚未過期、控制面未撤權，而且沒有較新 owner。不能在收到回覆時重加 TTL。

Gateway worker 使用 raw heartbeat，自行保存 pending counter／完整 telemetry body；未知結果先重送原 body／counter／RequestId，不能把新的玩家數填進未完成的同 counter。client 保留 pending 與已完成 replay 的原始 freshness reference；worker／IO 的健康判斷使用該 reference，不使用收到 Ok／ControlState 的時間。原成功重播很舊時，下一輪優先送新的 counter 取得真正新鮮的結果，而不是等待完整 heartbeat interval 再做 lookup。

heartbeat 有優先時限：開始 Resolve 前，RPC deadline 再限制於 heartbeat 安全預算；一次慢 lookup 不能把整個 worker 卡過 own-registration fail-stop 時限。未知 heartbeat 優先解決，lookup 佇列不能無限插隊。重試有有限 backoff，且不得因重連重設 counter／start time。

固定區域的路由結果：

| 事件 | 動作 |
| --- | --- |
| 有效、相同 owner node／boot／epoch 的更新 | 以新的 request-start deadline 更新；既有串流仍綁定同一 owner |
| 較高 epoch 或不同 boot 的有效接管 | 失效舊路由，關閉舊 owner 串流；新連線才能連到新 owner |
| proof／lease／route 到期而無更新 | 不開始新 upstream connect；首個切片保守關閉該區既有串流，不無期限緩存玩家輸入 |
| Resolve RetryLater／NotFound／缺 proof | 有界等待或關閉等待者，不建立空白 Map 副本補位 |
| Gateway 自身 Unauthorized／StaleEpoch 或 freshness 過期 | sticky 停止接納與轉送，關閉所有 paired socket；須新的可信部署流程恢復 |

舊 generation 的結果不能在 fail-stop 後復活入口。IO 驗 result 的 controlGeneration，已撤權狀態不能被較舊的 Healthy snapshot 覆蓋；cache 的 epoch／sequence watermark 留存，不做不安全淘汰。

L4 不解析遊戲錯誤，故目前看不到 v2 `NotOwner`／`StaleEpoch`／`ExpiredLease`。不能把每個 connect fail／EOF 都假稱為這些權威錯誤。實作時另加 revision-qualified **local transport failure** 失效入口，或在 proxy coordinator 以同樣 revision token 維持有限的 suspect／fresh-resolve 狀態；這是後續小 API 工作，現有 GatewayRoutes 尚未提供。過去連線的延遲錯誤不得清掉已更新的路由。

## 5. 有界資料面

首版建議預設值是驗收起點，不是容量保證：

| 資源 | 上限／行為 |
| --- | --- |
| client slots | 256，包含 wait-route、connecting、bridging、closing，直到取消完成才歸還 slot |
| pending clients | 64，wait-route＋connecting 的合計，也是 client slots 的子集合 |
| concurrent upstream connects | 32，pending 的子集合 |
| 固定區域 lookup | 1 in-flight；候補控制 job 最多 1；heartbeat 不另排一串 job |
| 每方向 byte buffer | 一個 16 KiB 固定 buffer；read 完就 async_write，全寫完才排下一次 read |
| payload 緩存 | 不另建無界 deque；兩方向合計最多 32 KiB／bridge，256 slots 的 app payload 上界約 8 MiB |
| route wait／connect／write stall | 建議 2000／1000／5000 ms；實際值須量測，不與 lease TTL 混為一談 |
| idle／half-close drain | 明確有限 deadline，不能讓慢 client 永久占用 slot |

32 KiB 計入 read 中／write 中的 buffer；closing handler 尚持有的 buffer 也不能先從預算中移除。OS socket buffer／accept backlog 另有限設定與量測，不把 app 上界說成整個程序或 kernel 記憶體上界。控制結果 slot 隨 lookup 預留；健康 snapshot 只保留最新版本並 coalesce wakeup，不能為每個 client 複製一份大路由結果。

每條連線的兩方向各自 Read→Write→Read，TCP 慢收件者自然阻止下一次 read。不要每玩家一個 thread，也不要把 payload 搬到控制 worker。一次 handler 只處理有限 chunk；實際多人延遲仍須加上 proxy 後重新量測。

FIN 若與資料同次到達，先送完資料才對另一側 shutdown(send)，反方向保留至最後回覆／drain deadline。fatal error 取消兩側。buffer 及狀態物件活到所有 callback drain；slot 不可在關閉開始就提早釋放，避免快速斷連 churn 繞過記憶體上限。

一旦向 Map 寫過任何玩家 bytes，就不能在斷線後重連另一 Map 並重播這些 bytes。v1 沒有足以重放整個登入／攻擊／拾取流程的全域 input sequence／handoff 契約。首版 connect 失敗直接關閉該 client；後來的**新** client 取得新路由再登入。

Stop 以獨立 stop flag／wakeup 進行，不占普通 lookup queue slot。IO owner 取消 listener／所有 socket，控制 worker 在既定 RPC deadline 內返回後由自己 Close NodeChannel，再通知 IO 不會再送結果。drain handlers、歸還 buffer／slot、結束 work guard，最後 join 兩個執行緒；不從別的 thread 直接關控制 channel。

## 6. 真程序驗收

fixture 使用自己的 PostgreSQL schema、隨機 CA／node 憑證與動態 port，只停止自己建立的程序。角色區分為 Registry、Map、Gateway A、Gateway B；兩個 Gateway 各有自己的 policy／admission／boot／request namespace。

1. 未獲 admission 的 Gateway 不可轉送；role／憑證不符及被撤銷 Gateway 均拒絕。合法 Gateway 註冊與 heartbeat 後，仍須等 Map 的 region ready proof。
2. 同一 Map、同一 region，分別從兩個 Gateway 登入兩個角色。驗證互相看見移動與同一怪物死亡／掉落；兩路競爭同一物品僅一次入背包，DB reward／taken tombstone／data_version／sequence 作 oracle，不能只看 UI 封包數。
3. 經 Gateway 重跑既有拆黏包、登入、logout／FIN、重啟持久化公會等 TCP 回歸，確認 raw proxy 保留 bytes 與結束順序。加上慢收件者／路由佇列／連線 churn，驗上限及 healthy client 仍能前進。
4. 只終止測試 Map owner：舊串流關閉。以可信 operator admit／啟動 replacement boot，等 DB Acquire(epoch+1)、恢復原 region／durable sequence 與 fresh proof；兩個 Gateway 的**新連線**重新 Resolve，還原帳號／角色與世界結果，不重複發獎。這是手動替換流程，不能寫成已完成自動故障移轉。
5. proof 過期、Registry 暫停、Gateway 心跳的舊 counter 重播、延遲高 epoch／舊 revision 錯誤、假 endpoint 超出 upstream policy，均不得恢復 stale route 或擴張健康期限。被拒的 endpoint 用 own trap listener 驗沒有 connect。
6. 過程記錄 accepted／capacity-rejected／unavailable、pending／connecting／active／closing peak、buffer credits、每向 bytes、write-stall、route epoch／期限、heartbeat 原始 freshness age、控制重試與關閉原因。payload 包含登入秘密，不記錄 raw bytes。

兩 Gateway 指向同一 Map 只能證明兩個入口共享該 Map 的既有權威世界。要宣稱跨 PC HA，仍須驗不同主機、網路分割、資料庫 primary／standby failover、Registry 多副本與入口重試清單、正式容量及恢復時間。

## 7. 下一階段的介面缺口

第一版可在不改 Map v1 的情況下驗 byte proxy、可信 region 配置與控制排程。正式資料面至少還需：

- Gateway→Map 的 authenticated RouteOpen，綁 node／boot／region／ownerEpoch，Map 在真正持有該區權威時才接納；不可直接拿目前同步 NodeChannel 為每名玩家開 thread。
- 版本化的玩家流／session identity、可驗證的角色權威與 handoff ticket、輸入序號及恢復界線。完成前沒有透明跨 Map 遷移，也不重播未知 v1 經濟封包。
- 多 region、跨區互動／AOI、完整自動 placement／owner promotion；Gateway 只消費既有權威路由，不自行核發 lease 或新建世界。

建議拆成三個可獨立 review 的實作：先固定 region 的有界雙向 TCP bridge與故障清理，再接 Gateway role 控制 worker／route cache，最後做真雙入口＋同世界＋owner replacement harness。每步先跑其真 socket／DB 驗收，之後再做 authenticated data plane 與 session handoff。
