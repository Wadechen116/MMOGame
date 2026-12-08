# Gateway 路由快取與失效規則

接續狀態（2026-12-08）：`Server/Services/GatewayRoutes.h` 仍是純路由狀態元件，使用 `ResolveRegionResult`，本身沒有 socket／RPC worker。正式 `GatewayTransport`／`GatewayControlSource` 已接入 bounded proxy、frontend TLS、upstream mTLS／RouteOpen 及多 region selection；角色 session handoff 與完整 portal E2E 尚未完成。下方 cache 單元測試與本輪選定整合均不代表跨 PC 或 HA 驗收。

## 正式多 region 呼叫層

`Lookup(now)` 保留 operator default region／prewarm；`Lookup(region,now)` 可對受允許的 region 非阻塞 demand resolve。`GatewayControlSource` 每 region 保存 single-flight、backoff 與永久 watermark，預設最多64 regions（可設1..1024），總 pending32、worker jobs／results 各最多32。先 refresh live routes，再輪轉 tracked misses。world／region 為1..INT64_MAX、map 為1..65535；超量 demand 不淘汰既有 route 或 rollback fence。worker 的 timeout／拒絕／回覆一律綁原 `job.ticket.region`，TransportFailed 只使同 region／revision／epoch 的 attempted route 失效。

`--route-preface` 要求 frontend TLS 與 upstream mTLS；CLI `--allow-region W:M:R` 最多64筆，加上必要的 default region 後須不超過 `--max-regions`。Transport 在 lookup 前檢查 allowlist，bridge 以自己的 `attempted.region` 持續驗權。`Shared/RoutePrefaceCodec.h` 的32-byte request／12-byte result 只選 logical region，沒有帳密／ticket／endpoint。Qt 的三個 `--gateway-world`／`--gateway-map`／`--gateway-region` 參數須一併提供並啟用 TLS。

global registration／heartbeat 的 `IsControlReady(now)` 與 default route 是否存在分開。preface startup 使用 `stats.controlReady`，fixed startup 沿用 `stats.ready`；default 無 owner 不會因此終止其他健康 region。global freshness／撤權仍 fail-closed，不能以任何 cached region 取代它。

本輪 Windows選定 **9/9 PASS35.63s**、Linux選定 **8/8 PASS20.42s**、Windows Qt **4/4 PASS34.83s**（TLS＋preface32 cases、零 failure／error／skip、14.217s），51個 owned 來源 SHA256 前後一致。證據見 `build-reports/gateway-*` logs 與 [驗證紀錄](../VERIFICATION.md)；未包含完整 two-Map portal E2E 或 PG frontend process。

## 呼叫方式

單一擁有者執行緒操作 `GatewayRoutes`，每次提供同一個**本機 monotonic 毫秒時鐘**，時間不得倒退。元件不讀系統時間、不啟動執行緒、不排入背景工作。跨服務 DB clock 不得當成本機時間傳入。

1. 部署提供 `GatewayRoutesConfig`：非零且在每次元件生命週期／重啟時不同的 `requestNamespaceHi`、pending 上限、region 上限、RPC timeout 與保守安全餘裕。request namespace 是可信呼叫端的唯一性責任，不是憑證或授權來源。
2. 在 Resolve 請求**開始、進入傳送佇列之前**呼叫 `BeginResolve(region, startedAtMs)`。成功取得含128-bit local RequestId 與 region 的 ticket。正式 control worker 保存此 local ticket；`RegistryControlClient` 另產生 wire RequestId，不能把兩者視為同一 ID。client 驗 wire correlation 後，worker 將結果綁回原 local ticket。
3. 同一 RPC 的重試保留原 ticket／RequestId／開始時間；不得重建 ticket 把等待時間歸零。元件自行核發遞增 low counter，拒絕耗盡而不回繞；namespace 在重啟後不得重用。
4. 經已驗證 Registry 通道取得並解碼回覆後，呼叫 `AcceptResolve(id, result, receivedAtMs)`。元件檢查目前 pending RequestId、精確 region，以及 codec 要求的完整 ready／owner／epoch／sequence／endpoint／兩項 TTL。回覆來源的 mTLS、角色 ACL、Registry 註冊與 proof 真實性由通道／正式 provider 處理，本元件不能證明這些權威。
5. `Find(region, nowMs)` 只回尚未到期的路由副本。送往 MapService 的操作仍須帶正確 owner／epoch／角色授權，並由目標執行當前 DB fencing；快取命中不代表租約自查後絕不被撤銷。

任何與 pending ID 關聯的回覆都消耗該 ticket，包括格式錯誤、region 不符、拒絕或過期。未知 ID 不會變更路由。時鐘倒退拒絕且不消耗 pending；呼叫端必須修正其時鐘傳遞錯誤。RPC timeout 後的 pending 在後續操作中清除，延遲回覆不可重新使用。

## 保守截止時間

唯一可用的 route deadline 為：

```text
startedAtMs + min(leaseRemainingMs, proofRemainingMs) - safetyMarginMs
```

先確認 remaining 大於 margin，再做檢查過的加法。加法溢位、到達期限（`receivedAtMs >= deadline`）或已超 RPC timeout 都拒絕。**不能改成收到回覆後再加 TTL**。例如請求於 100 ms 開始、200 ms 收到，lease 剩 1000 ms、proof 剩 400 ms、margin 25 ms，路由在 475 ms 到期，而非 575 ms。

此算法刻意把 RPC／排隊時間算進安全預算，可能提早失效；資料庫租約／proof 在查詢後被撤銷仍須由目標 fencing 拒絕。元件不承諾時鐘漂移或提交延遲的正式 SLA。

## 擁有權與失效

每個 region 保留最高 owner epoch、不可倒退的 durable sequence、該 epoch 的 node／boot／endpoint。較低 epoch 或 sequence 拒絕；同 epoch 換 node、boot 或 endpoint 是衝突，清除目前路由並要求新的 Resolve。較高 epoch 立刻使舊路由失效，即使新回覆的 sequence 倒退或 TTL 不足而不能安裝，新 epoch／原有 sequence 下限仍保留，避免退回舊主。

每次安裝有獨立 revision token。呼叫端保留**實際送出操作所使用的路由副本**，遇到目標 `NotOwner`／`StaleEpoch`／`ExpiredLease` 時傳回 `Invalidate(attemptedRoute, status, now)`。只有目前仍為同 revision、node、boot、epoch 才會清除；舊操作的延遲錯誤不會清除已更新的路由。其他錯誤不會自動失效。

失效時一併封鎖該 region 已經發出的 Resolve ticket，防止在途舊回覆重新建立被拒的路由；需要重新 BeginResolve。這是保守的重查策略，不是協定上的 authority generation。較高 epoch 的新回覆會替換舊路由；同 epoch 合法更新的 sequence 不得倒退。

Registry 拒絕回覆沒有 owner epoch 可比，因此當目前沒有 active route，或 cache revision 仍等於該 RPC 開始時觀察到的 revision，就清除並封鎖已發出的 lookup。即使區域從未快取，或原路由等待期間已到期，較早在途的成功回覆也不能在拒絕後重新建立路由。若已安裝不同 revision 的較新成功結果，舊 RPC 的失敗不會抹掉它。Gateway 自身註冊被撤銷時，外層服務還須停止所有未獲授權的路由工作；本元件只管理個別 region，不能代替全域授權狀態機。

## 有界資源與驗收範圍

pending 與 region 記錄均受設定上限控制。過期／失效路由的 epoch／sequence watermark **不自動淘汰**，region 上限包含這些記錄；否則刪除後可能接受先前已拒的舊世代。達上限回 `Overloaded`，由部署依穩定 region 集合配置容量；本元件沒有不安全的自動遺忘／LRU 回退。pending 超時會回收，但 region watermark 留存。

`tests/gateway_routes_tests.cpp` 使用顯式假時間與解碼後的回覆資料，檢查完整 proof 欄位、RequestId／region 關聯、回覆延遲與亂序、epoch／sequence 倒退、同世代身分衝突、新主不可用時舊路由失效、延遲 target 錯誤、在途回覆失效屏障、容量與 uint64 溢位。測試沒有網路／DB／玩家轉送；實際 Registry→Gateway→MapService 的 mTLS、多程序故障與 session handoff 需另驗收。
