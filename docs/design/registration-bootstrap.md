# Registry bootstrap、Map 註冊與執行期撤權

2026-12-07 更新。**目前已實作 operator、Registry daemon／control client、Map 註冊與 game／world enforcement 接線；第一輪原生 Windows＋PG 真程序 bootstrap 四階段已通過。該輪 binary 早於 freshness／startup deadline 修正（memory `051`）；ready-proof worker 的 PG timeout 問題（`053`）亦尚待修正及獨立驗收。這不是完整 HA／跨 PC／正式權限隔離的完成宣告。**

本文件以 Claude `030`、Codex `042` 的共同方向及目前來源為準，取代先前同路徑的純提案。儲存規則見 [registry-storage.md](registry-storage.md)，訊息編碼見 [control-wire.md](control-wire.md)。新增 wire code、Gateway、多副本 Registry 與 DB failover 不在本次已驗證範圍。

## 已有元件與責任

| 擁有者／元件 | 目前狀態 |
| --- | --- |
| Root／Codex `mmoctl`、`RegistryBackendFactory` | 可信 operator 可設定 policy／admission；SQLite／PG lifetime-owning provider，固定且不含機密的錯誤輸出 |
| Root／Codex `RegistryDaemon` | 專用 TLS listener＋固定 worker pool；可信 node→role／ACL；每 worker 建立並獨占自己的 backend；有界 queue／request quota／停止流程 |
| Root／Codex `NodeChannel`、`RegistryConnection` | 精確 SAN 的有界多 peer allowlist、`PeerNode()`、首 frame boot pinning、prefetched Hello 傳交與 stop flag |
| Root／Codex `RegistryControlClient` | 同步 worker-only client；mTLS／Hello／Register／Heartbeat／Resolve、回覆關聯、原請求重試、黏著撤權；實作 `IMapRegistrar` |
| Claude `RegistrationGate`／GameServer | 註冊先於 stores／租約／玩家 listener；同一 admitted boot 給 region 與 character workers；heartbeat worker／Core fail-stop；standalone 明確日誌 |
| Claude `StoreOptions`／`RegistrationRules` | game／world 單一 opener 設定；PG node shared lock 後另讀 fresh policy；SQLite write transaction 序列化；失效 boot 拒絕 Acquire／Renew |
| Claude `IReadyProofPublisher`／WorldService | path A：同 DB 的 fenced ready-proof publisher，不暴露 policy／admission；恢復及玩家 listener bind 後發 proof，成功續租後再發布 |

可信 operator 擁有部署權限。Map 只完成已授權的註冊、續租與回報，沒有公開的 self-admit／self-policy RPC。`RegistryBackend::Get()` 是 operator 的本機管理介面；network worker 使用 `IRegistryBackend` 的 Register／Heartbeat／Resolve。

## 身分、admission 與撤權界線

operator 選擇每次程序啟動的非零、唯一 **63-bit BootId**，範圍 `1..9223372036854775807`。程序重啟必須用新 boot／admission；遇到拒絕時 Map 不得自己換 boot 取得新授權。TLS 憑證證明 node；boot 是連線內固定的 claim，由 DB admission／registration 判定有效性，不是憑證已 attested 的程序身分。

`mmoctl` 的 node 參數接受非零 uint64；boot／grant／可遞增 counter／epoch 受現有 signed SQL 上限限制。現行 Map CLI 的 `--node-id`／`--registry-node-id` 接受非零 63-bit。這些差異不能簡化成「全部 ID 都已相同範圍」；沒有截斷為 32-bit。

admission 綁定 `(node, boot, role, expectedRegistrationEpoch, expiresDbMs, grantId)`。首次 expected epoch 為 0；替換使用 operator 已知的現任 epoch。Register 在 node exclusive lock 內核對 policy、role、未退休 boot、未過期／未消耗 admission 與 expected-epoch CAS，成功才消耗並增加世代。延遲的舊 admission 不可退休新 boot。

撤權生效界線為 **Register／SetPolicy 交易提交**：退休 boot、region／character expiry 歸零、舊 ready proof 失效須在同一交易。舊寫入若已先持 region 鎖，可能在撤權提交前完成；不得把「管理請求到達」寫成已撤權。提交後舊 boot 的 registration-enforced Acquire／Renew 及被撤銷的 fenced writes 必須拒絕。

## 現行 CLI

以下為已存在的旗標。連線字串中的密碼只由 libpq 環境／pgpass 提供；不在範例、命令輸出或日誌放入密碼／私鑰內容。`postgres:<keyword conninfo>` 是專案 backend selector，factory 不接受含 credentials 的 URI。

可信 operator（role 名稱為小寫；**沒有 `status`／`--db-env` 子命令**）：

```text
mmoctl policy --db "postgres:host=127.0.0.1 port=55432 dbname=mmogame_test user=mmo"
  --node 2 --role map --enabled true
mmoctl admit --db "postgres:host=127.0.0.1 port=55432 dbname=mmogame_test user=mmo"
  --node 2 --boot 7001 --role map --grant-id 9001 --expected-epoch 0 --ttl-ms 60000
```

`--expected-epoch` 必填，不會因衝突自動讀取最新值後強制取代。operator 輸出固定 JSON，uint64 ID 欄位用十進位字串。exit 0 為成功、1 為儲存／操作失敗（結果可能未知）、2 為組態拒絕。首次開啟／migrations 使用相同可信 DB 身分。

Registry daemon（此 executable 支援 `--db` **或** `--db-env`；role 名稱為首字大寫）：

```text
MMORegistry --db-env MMO_REGISTRY_DB_URL --listen 127.0.0.1 --port 9443
  --node-id 1 --boot-id 100 --ca ca.crt --cert node1.crt --key node1.key
  --peer 2:Map --max-workers 4 --max-queued 16 --max-requests 64 --timeout-ms 3000
```

`--listen` 是純 numeric IP，port 為 `1..65535`；`--peer N:Role` 來自 operator 的可信 allowlist，CLI 為該 peer 開啟 Register／Heartbeat／Resolve 三種非 admin 操作。library config 可逐 peer 設更窄 ACL。workers 上限 16、accepted queue 上限 256、每連線 requests 上限 4096（含首 Hello）；allowlist 上限 256。daemon bind 成功不代表 backend 已可用：backend 在 worker 收到合法 Hello 後開啟並逐 worker 重用。

現行 Map（**沒有 `--db-env`、`--advertise`、`--capacity`、`--standalone` 旗標**）：

```text
MMOGameServer --db "postgres:host=127.0.0.1 port=55432 dbname=mmogame_test user=mmo"
  --node-id 2 --boot-id 7001 --port 9000 --map-id 1 --instance-id map2
  --registry 127.0.0.1:9443 --registry-node-id 1
  --registry-ca ca.crt --registry-cert node2.crt --registry-key node2.key
  --advertise-ip 127.0.0.1 --registry-wait-ms 30000
```

註冊組態須完整，任一 registered-only 旗標出現時，不完整組態直接 exit 2；缺 `--boot-id` 不會回退 standalone。advertised player port 取 `--port`，capacity 目前固定 1000。`--registry-wait-ms` 接受 1000..600000。IPv4 loopback 僅適合本機 fixture；正式遠端 advertised endpoint 的可達性與 multicast／loopback policy 仍需部署驗收。Map 的 registry endpoint CLI IPv6 格式／有效性須另驗，勿把尚未驗證的 bracket URL 當成現成語法。

未配置 Registry 的既有 Map 啟動方式仍為 implicit standalone，輸出 `[REGISTRY] standalone, enforcement OFF`。可指定 `--boot-id`，否則隨機產生。此 compatibility 路徑不是已實作的顯式 `--standalone` opt-out；註冊失敗不會回退它。

## 現行 factory 與 transport API

[StoreFactory.h](../../Server/Persistence/StoreFactory.h) 與 [Backends.h](../../Server/Core/Backends.h) 已有以下 overload（舊 overload 保留 OFF，registered Map 明確傳 ON）：

```cpp
struct StoreOptions { bool requireRegistration = false; };
std::unique_ptr<IWorldStore> OpenWorldStore(
    const std::string& url, const StoreOptions& options, std::string& error);
std::unique_ptr<persist::IGameStore> OpenGameStore(
    const std::string& url, uint32_t kdfIterations,
    const StoreOptions& options, std::string& error);
BackendOpeners MakeBackendOpeners(
    const std::string& url, uint32_t kdfIterations,
    const store::StoreOptions& options);
std::unique_ptr<IReadyProofPublisher> OpenReadyProofPublisher(
    const std::string& url, std::string& error);
```

同一 factory 呼叫點將相同 URL／options 捕捉到 game／world openers，並建立同 URL 的 proof opener。proof publisher 僅公開 `PublishReadyProof(fence, registrationEpoch, replayedThrough, ttlMs)`，內部使用共同 Registry engine 驗證；不因提供 proof 能力就給 Map 管理 admission 的 API。

PG registration check 先 `registry_nodes FOR SHARE`，再用新的 statement 讀 policy；shared lock 持到 Acquire／Renew 交易提交。AcquireCharacterLease 的後續鎖序為 character→character lease；管理撤權維持 node→regions→proof→character leases。SQLite `BEGIN IMMEDIATE` 已序列化對應更新。ready proof 驗證 active node／policy、registration epoch、region owner／epoch／有效租約與 recovery barrier；Resolve 再讀當前一致切面與剩餘 TTL，不重播過期路由。

[NodeChannel.h](../../Server/Services/NodeChannel.h) 已有 `NodeListener(config, allowedPeerNodes)`（`expectedPeerNode=0`）與 `PeerNode()`。從經 CA 驗證的精確 DNS SAN `node<ID>.mmo.internal` 在有限 allowlist 內選唯一 node；零個或多個匹配均拒絕。拒絕 wildcard、CN fallback、sourceNode 冒用與連線內換 boot。role／ACL 來自部署 config，不來自 Hello。

[RegistryConnection.h](../../Server/Services/RegistryConnection.h) 的現行簽章如下。prefetched frame 必須由同一 channel 讀取，且匹配其 certificate-selected node 與 pinned boot；Hello 被 dispatch 一次且計入 quota。stop flag 在有界 I/O／provider call 之間檢查，完成可用最後回覆後關閉。

```cpp
RegistryConnectionResult RunRegistryConnection(
    NodeChannel&, const RegistryConnectionConfig&, IRegistryBackend*,
    std::optional<Frame> initialFrame = std::nullopt,
    const std::atomic<bool>* stopRequested = nullptr);
```

[RegistryControlClient.h](../../Server/Services/RegistryControlClient.h) 已實作 `IMapRegistrar`；提供 `Register(deadline)`、`Heartbeat(message, deadline)`、`Resolve(region, deadline)`，以及 Core adapter。每 RPC 預設 3000 ms，含重連／Hello／Register；NodeChannel 另有 owner-only `SetOperationTimeout` 供分配剩餘 I/O 預算。未知 heartbeat 保留同一 frozen payload／counter／RequestId；同程序重連不歸零。correlated `Unauthorized`／`StaleEpoch` 對該 client 為黏著拒絕。

## 啟動、ready proof 與停止

現行啟動順序是：完整 CLI／TLS 檢查 → mTLS／Hello／Register → 共用 admitted boot、stores enforcement ON → 取得 region／載入持久世界 → bind player listener → 非同步發布 DAL ready proof。Map 不能在註冊拒絕後取得 world／character authority。Registry heartbeat worker 在 Register 成功後開始，Core tick 只輪詢狀態。

首次 proof 成功後，WorldService 在成功 region renew 後重新發布 proof；proof expiry 不超過租約，registration／owner fence 不符時拒絕。暫時失敗會重試，Registry Resolve 始終以當前有效 proof 判定路由。proof 控制 Registry 路由；目前直接玩家 listener 已先 bind，不能描述成「所有 C2S 都由 proof gate 阻擋」。

現行 heartbeat 初值為 3000 ms／fail-after 9000 ms，Registry freshness 預設 10000 ms；這些是配置初值，不是已量測 SLA。Core 發現 registration／lease 失效時停止新世界操作並 exit 4，舊 fenced writes 由 DB 拒絕。正常停止 drain world writes／角色保存並釋放仍屬自己的 leases；不由舊程序 SetPolicy 撤掉整個 node，以免傷及新 boot。

## 本輪實測與待修正問題

memory `052-first-real-bootstrap-pass` 記錄第一輪 **原生 Windows＋PG 真程序四階段通過**：

1. 無 admission 的 Map exit 4，沒有 player listener／world row。
2. operator admission → 真 Registry mTLS Register → game／world ON → live region lease、heartbeat、DAL proof。
3. 真線上 character lease 存在時停用 policy：region／character expiry 歸零、proof 刪除，Map exit 4；被停用的 boot 再啟動遭拒。
4. operator 重新啟用、核發 boot 201／expected epoch 1：新 Map registration epoch 2 恢復服務；舊 boot 200 被拒；最後自身程序／schema 清理通過。

另有 daemon Linux 真 TLS＋SQLite provider 174 檢查、parser／隱私與 fixture-export 的獨立測試。這些證據各有 binary／來源時點，不能加總或當作下面問題已修好。

**`051`：health freshness 與整體 startup deadline 尚待修正／重新驗收。** heartbeat 等 counter／RequestId 歷史成功不刷新 DB health；Core 不能因晚收到 replay Ok，就把本地 last-ok 更新成收件時間。必須保留原請求 start／已知成功的保守 freshness origin。`RegisterAtStartup` 也不能在超出 `--registry-wait-ms` 後接受遲到 Ok；須把剩餘預算傳到 client 並在回覆後再檢查。`freshnessReferenceMs`／`RegisterWithBudget` 為正協調的增量 API，不能把未完成的 source／測試列為已驗證。

**`053`：ready-proof worker 的 PG 等待上限尚待修正／重新驗收。** 新的 `OpenReadyProofPublisher` 目前直接開 PgRegistryStore；若 raw Map URL 未設定 connect／statement／lock timeout，開啟 migrations 或發布 proof 可能被鎖阻塞。它與 region renew 使用同一 WorldService worker，阻塞會延誤續租，且 Flush／Stop 無法完成。Registry service factory 已有 bounded conninfo helper，但 DAL 不應反向依賴 Services；需抽取共用 PG helper，保持原有 explicit `options`／search_path，並在連線／migration 之前套用。

## 後續程序級驗收矩陣

| 案例 | 必要的新證據／目前限制 |
| --- | --- |
| B1→B2 真替換 | 兩個真 TLS Map 程序，B2 admission expected-epoch CAS；B1 live channel 被拒、舊 region／character Acquire／Renew／fenced save／kill／pickup 均不能再寫；目前已有 provider／daemon 子層及第一次程序驗證，需在修正後重跑整體 |
| admission 邊界 | 缺失、過期、消耗、退休、延遲 expected epoch；失敗不產生 authority／self-grant、不消耗成有效新世代 |
| PG 鎖等待 | region 與 character Acquire／Renew 在 node lock 等待後讀 fresh policy／DB clock；兩種 Register/write 交錯；目前 region 的對抗 lock-wait 已有測試，新的 character enforcement common cases 主要為順序驗證 |
| heartbeat replay／Registry 重啟 | 原 commit 的 replay 不延長 DB 或本地健康；同 counter 新 ID 仍有 fingerprint；程序重連保留 counter，Registry daemon 重啟不把舊 heartbeat 當新；修正 `051` 後須驗證 Core＋client 耦合行為 |
| 啟動 deadline | 未啟動 Registry、慢 TLS／Hello／Register、backend wait、遲到 Ok；量測整個 startup budget，而不是單 RPC；修正 `051` 後須驗 |
| proof 阻塞／失效 | 持有本輪 own schema 的 advisory／region／proof lock，Map 未提供 timeout；須在既定上限內拒絕／重試／停止且不死鎖；修正 `053` 後須驗 |
| SAN／role／ACL | 正確 CA 但未列入 allowlist、不同 sourceNode、ambiguous SAN、CN-only／wildcard、Hello 升權、同 channel 換 boot；在 provider mutation 前拒絕 |
| 恢復與路由 | 新 owner epoch、原 HP／generation／死亡／tombstone／經濟結果、barrier／fresh proof、Resolve TTL；不得回空白世界或重播舊 owner／剩餘 TTL |
| Production DB 權限 | operator migrations／policy／admission role、Registry runtime role、Map runtime role分離；Map 直接改 registry 管理表必須 permission denied，不能用目前開發 `mmo` 廣泛權限當隔離證據 |

共通 fixture 使用唯一 PG schema、動態埠、測試 CA 與自己擁有的程序。設定 PG 但連不上必須 fail；未設定測試連線才可明確 skip 77。不得停止 PG daemon 或他人的連線。Registry 多副本、Gateway 重試／轉送、PG primary／standby failover 與跨 PC host loss 仍需各自設計、部署與故障實測。

## 尚需部署決策

- 目前 Map path A 直接透過同 DB 的 fenced proof publisher。正式最小權限需限定 proof／租約操作，不能因 API 沒有 self-admit 就宣稱管理 DB 身分已隔離。
- runtime `Open` 仍有 ApplySchema 路徑；operator migration 與 runtime schema-version verify 的權限分工未完成。
- 動態 allowlist／ACL 的部署更新、憑證輪換、去重資料保留，以及何時要求顯式 standalone，仍未形成完整運營方案。
