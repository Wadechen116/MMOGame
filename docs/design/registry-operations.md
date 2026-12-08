# Registry 操作與部署入口

本文件對照目前的 `mmoctl`、`MMORegistry`、Registry backend factory 與 Map 註冊介面。命令範例是本機開發啟動方式；不代表已完成正式 HA、資料庫備援、自動選主或跨 PC 故障驗收。測試結果仍以 `docs/VERIFICATION.md` 及各次來源快照的實測紀錄為準。

## 1. 元件與信任邊界

| 元件 | 實際工作 |
| --- | --- |
| `mmoctl` | 可信任的本機部署工具，直接對指定 DB 呼叫 `SetPolicy`／`IssueAdmission`；不開網路管理埠 |
| `MMORegistry` | mTLS listener、固定 worker pool、有界連線佇列；控制線路只有 Hello／Register／Heartbeat／Resolve |
| `RegistryBackendFactory` | 每個 worker 擁有自己的 DB 連線與 Registry engine；SQLite DB 比 engine 晚解構，可經 `IRegistryBackend` 安全持有 |
| Map registrar 介面 | Map 先取得 active registration，再以同一 node／boot 開啟有 registration enforcement 的持久層與世界權威 |
| Ready proof 路徑 A | Map 的 world worker 透過同一部署 DB 的 DAL 寫入 `region_ready_proof`；不是目前控制線路上的新訊息 |

`--peer` 是 Registry listener 的憑證身分／角色允許清單；DB policy、boot admission、region lease 與 ready proof 仍須分別成立。Map 傳來的 Hello 不會自行授予角色、建立部署 policy 或核發 admission。`mmoctl` 應由可信任部署操作者執行，Map 本身沒有透過控制線路自授權的功能。

Registry provider 不使用 Map 的 `requireRegistration=false` 來跳過授權，也不會替 Map 選擇 standalone 模式。Map 的 standalone 與 registered 啟動模式由其註冊流程決定。

## 2. 建置入口

`mmoctl` 與 `mmo_registry_backend_factory` 是獨立 target；`MMORegistry` 另需 `MMO_BUILD_NODE_CHANNEL=ON` 及 OpenSSL 3。以下同時建置已接上 Registry client 的 `MMOGameServer`，啟用 server、Asio transport 與 NodeChannel。PostgreSQL 需 libpq；SQLite 永遠保留作單機測試，缺少 PG 的 build 對 `postgres:` 明確拒絕，不改用 SQLite。

Windows PowerShell 範例，從 repository 根目錄執行：

```powershell
$cmake = 'C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
& $cmake -S . -B build-registry -G 'Visual Studio 18 2026' -A x64 -DMMO_BUILD_SERVER=ON -DMMO_BUILD_ASIO=ON -DMMO_NETWORK_BACKEND=asio -DMMO_BUILD_NODE_CHANNEL=ON -DMMO_WITH_POSTGRES=ON
& $cmake --build build-registry --config Debug --target mmoctl MMORegistry MMOGameServer --parallel 3
$env:PATH = "$PWD\third_party\pgsql\bin;$env:PATH"
```

產物位於 `build-registry\Debug`。PATH 設定供專案內 portable libpq／OpenSSL DLL 使用；不會啟動或停止 PostgreSQL。Linux 使用相同 CMake 選項及 target，省略 Visual Studio generator／`-A`，並使用已配置的 libpq／OpenSSL SDK。

## 3. 指定資料庫與憑證

接受的 DB 字串為一般 SQLite 檔案路徑、`sqlite:<path>` 或 `postgres:<keyword conninfo>`。同一部署的 Registry、Map game/world store 與 ready-proof publisher 必須選同一資料庫與 schema。

```powershell
$db = 'postgres:host=127.0.0.1 port=55432 dbname=mmogame_test user=mmo'
$env:MMO_REGISTRY_DB = $db
$env:PGPASSFILE = 'C:\private\mmogame.pgpass'
```

`PGPASSFILE` 指向操作者準備的 pgpass 格式檔；也可使用既有 libpq 認證環境。不要把密碼放進 `--db` 或 URI。專案的 `pgdata.pwfile` 是初始化用的單行密碼檔，不能直接當作 pgpass 格式檔。

`mmoctl` 的 `--db` 沒有另外的 `--db-env` 旗標，可傳入上面的 `$db` 變數；該值只含非密碼的連線設定。`MMORegistry` 支援 `--db-env MMO_REGISTRY_DB`，與 `--db` 互斥。工具不輸出 DB URL、原始 libpq 診斷或被拒絕的 argv 值。

若使用隔離 schema，必須先建立該 schema，再明確提供，例如 `options='-csearch_path=mmo_registry_fixture'`。所有相關服務都要使用相同 schema。Registry factory 保留顯式 `options=`，不會展開 service file／`PGOPTIONS` 中的 startup options；必要的 `search_path` 應寫在顯式 conninfo 中。

## 4. 由操作者建立 policy 與 admission

首次部署 Map node 42、boot 1001：

```powershell
& .\build-registry\Debug\mmoctl.exe policy --db $db --node 42 --role map --enabled true
& .\build-registry\Debug\mmoctl.exe admit --db $db --node 42 --boot 1001 --grant-id 2001 --role map --ttl-ms 60000 --expected-epoch 0
```

這只建立授權資料；`admit` 成功不等於 Map 已 Register 或可路由。Map 的 Register 交易會驗證未過期、未消耗的 admission，並以 `expected_registration_epoch` 對目前 node epoch 做 CAS。

首次 Register 使用 `--expected-epoch 0`。若 node 42 的目前 registration epoch 已為 1，下一次部署必須用新的 boot、未使用的 grant ID，並帶 expected epoch 1：

```powershell
& .\build-registry\Debug\mmoctl.exe admit --db $db --node 42 --boot 1002 --grant-id 2002 --role map --ttl-ms 60000 --expected-epoch 1
```

目前沒有 `mmoctl status` 命令。操作者應從可信部署紀錄或同一 DB 的只讀查詢確認 epoch，例如：

```sql
SELECT node_id, active_boot, registration_epoch
FROM registry_nodes WHERE node_id = 42;
```

延遲到達、expected epoch 已過時的 admission 不能退休較新的 boot。已退休的 boot 不可重啟成同一身分。grant ID 在該資料庫的 admission 表內唯一；重複核發可能得到 `Conflict`。遇到 `Io` 時結果可能已提交，先查證原本的 node／boot／grant，不要藉由換新 ID 猜測或補償。

停用 node：

```powershell
& .\build-registry\Debug\mmoctl.exe policy --db $db --node 42 --role map --enabled false
```

Policy 停用會在同一 DB 交易撤銷 active boot 的 region／character leases 與 ready proofs。撤銷以交易提交為界線；已持鎖的舊寫入可能先完成。接管者仍須取得新 epoch、恢復世界並重新發布 proof。

### 參數與回傳值

| 項目 | 規則 |
| --- | --- |
| `mmoctl --role` | 小寫 `map`／`gateway`／`social`／`registry` |
| node ID | `mmoctl` 與 `MMORegistry` 接受非零 uint64 十進位 |
| boot、grant ID | 非零、最大 `INT64_MAX` 的十進位；不接受符號、hex 或溢位 |
| expected epoch | 0 至 `INT64_MAX`，每次 admission 都必須指定 |
| admission TTL | 1 至 86400000 ms；是 admission 的有效期，不是 region lease TTL |
| bool | `true`／`false`，不接受 `1`／`0` |
| 旗標 | 重複、未知、缺漏或錯用另一個子命令的旗標均拒絕 |
| exit 0 | 操作回覆 `Ok` |
| exit 1 | DB 開啟／操作失敗；`Io` 可能是結果未知 |
| exit 2 | 無效參數、無效 DB 設定或 build 未提供所選 backend |

正常操作與拒絕回覆使用 JSON；ID 欄位為字串，避免 uint64 在外部 JSON 使用端失去精度。`--help` 輸出文字用法。

## 5. 啟動 Registry listener

準備專用 CA 及節點憑證，包含精確 DNS SAN `node<ID>.mmo.internal`。下例 Registry 自身為 node 1，接受憑證身分 node 42，其固定角色為 Map：

```powershell
& .\build-registry\Debug\MMORegistry.exe --db-env MMO_REGISTRY_DB --listen 127.0.0.1 --port 19443 --node-id 1 --boot-id 9001 --ca C:\mmo-tls\ca.crt --cert C:\mmo-tls\node1.crt --key C:\mmo-tls\node1.key --peer 42:Map --timeout-ms 5000 --max-workers 4 --max-queued 16 --max-requests 64
```

這裡 `--peer` 的角色字樣是區分大小寫的 `Registry`／`Gateway`／`Map`／`Social`，與 `mmoctl` 的小寫參數不同。可重複 `--peer` 以列出不同 node，但同一 node 不可重複或賦予多個角色。TLS 身分來自憑證 SAN，再與允許清單及 frame 來源綁定；不採用未受信任 Hello 的角色宣告。

`--listen` 必須是數字 IP；CLI port 為 1..65535。worker 上限 1..16，排隊上限 1..256，每條連線請求上限 1..4096（含預先讀取的 Hello）。`--timeout-ms` 為 1..60000。

Listener 成功綁定後會輸出 ready 訊息。這表示可接受控制連線；backend 是在 authenticated request 的 worker 路徑檢查，因此該訊息不是 DB 可用性或 Map 可路由的證明。Ctrl+C／Ctrl+Break（Windows）或 SIGINT／SIGTERM（Linux）要求停止；listener 不會替其他服務關閉 DB daemon。

## 6. Map 與 ready proof 的順序

Registered Map 的現有核心介面採以下順序：

1. 由操作者預先建立 policy／admission；Map 使用明確 node、非零 boot、可連線的 advertised IP／player port 進行 Register，初始 ready=false。
2. Register 成功後，game store、world store 及 proof publisher 都從同一 DB URL／StoreOptions 產生，啟用 registration enforcement；region 與 character leases 使用同一 boot。
3. 取得 region lease，還原／重播權威世界，綁定玩家 listener。
4. World worker 透過同一 DB 的 `IReadyProofPublisher`（路徑 A）發布 proof，綁定 node／boot／owner epoch／registration epoch／replayed-through。Proof 到期不超過 region lease；續租不會自動延長 proof，worker 必須重新發布。
5. Resolve 仍要同時驗證目前 registration、心跳新鮮度、非 draining 狀態、lease 與 proof。單獨的 node-wide ready、註冊成功或 listener ready 都不夠。

`Server/main.cpp` 已接上 `RegistryControlClient`。對應上面的 node 42、boot 1001 admission 與 Registry listener，可啟動：

```powershell
& .\build-registry\Debug\MMOGameServer.exe --db $db --port 19001 --node-id 42 --boot-id 1001 --map-id 701 --advertise-ip 127.0.0.1 --registry 127.0.0.1:19443 --registry-node-id 1 --registry-ca C:\mmo-tls\ca.crt --registry-cert C:\mmo-tls\node42.crt --registry-key C:\mmo-tls\node42.key --registry-wait-ms 5000
```

本例明確使用 IPv4；`--registry` 是數字 IP 加 port，不使用 hostname。`--advertise-ip` 是玩家可連到的數字 IP，不能是 wildcard；`--port` 同時是玩家 listener 與註冊公告的 port。跨機部署須填入實際可達位址，不能沿用範例的 loopback。

啟用 registered mode 必須完整提供 `--registry`、`--registry-node-id`、`--registry-ca`、`--registry-cert`、`--registry-key`、`--boot-id`、`--advertise-ip`；建議一併明確提供 `--node-id`、`--db`、`--port`。Map node／boot 與 Registry node ID 為非零、最大 `INT64_MAX` 的十進位。`--registry-wait-ms` 可為 1000..600000，預設 30000。任何 Registry 選項只提供一部分會拒絕啟動；未建置 NodeChannel 的 binary 也會拒絕 registered mode。完全不帶 Registry 選項才沿用 standalone 模式，不能作為本流程的驗收。

首次真 PostgreSQL bootstrap smoke 已通過：無 admission 的 Map 在玩家 listener／世界權威建立前拒絕；合法 admission 產生相符 registration、heartbeat、lease 與 durable ready proof；policy 停用撤銷 world／character leases 與 proof，Map fail-stop；舊 boot 拒絕與新 boot 接替亦已執行。這是單機、隔離 schema 的實測，尚不等於跨 PC 或 production HA 驗收。

原始 heartbeat freshness 與 startup 剩餘期限問題已修正並通過 Windows 54/54、Linux 39/39 完整驗收；短 idle 連線下另外加入快速且有界的心跳重試。舊 counter 回覆仍使用原始時間，不能靠收到回覆延長健康期限；startup 使用剩餘預算且拒絕逾期 Ok。這些限制不等於資料庫 DNS／網路／shutdown 已有完整牆鐘上限，實際範圍見 `docs/VERIFICATION.md`。

## 7. DB 時限與目前限制

共用 `pg::PrepareBoundedConninfo` 已套用到 Registry backend factory，以及 `StoreFactory` 的 game／world／ready-proof 三條 PostgreSQL 生產連線路徑。各路徑都在 `PgGameStore::Open`、`PgWorldStore::Open` 或 `PgRegistryStore::Open` 與其 schema migration／advisory lock **之前**，用 `PQconninfoParse` 解析並重建 conninfo：顯式 options 保留，最後加上固定 `statement_timeout=5000`、`lock_timeout=3000`；`connect_timeout` 固定為 5 秒。非法 conninfo、URI 與密碼欄位明確拒絕，錯誤訊息不帶原始輸入。

Connect timeout 是 libpq 的每個 host 嘗試語意，不是 DNS、多 host 清單或整個 startup／shutdown 的總牆鐘上限。statement／lock timeout 是每個 DB statement 的限制，不能把數個 statement、TLS 作業與 worker 收尾總和寫成 5 秒保證。SQLite 沿用既有 5000 ms busy timeout；這是鎖等待限制。

直接呼叫原始 `PgGameStore::Open`、`PgWorldStore::Open`、`PgRegistryStore::Open` 或 `pg::Conn::Open` 不會自動套用這組時限；部分測試 fixture 刻意使用原始入口與自己的設定。生產呼叫應經上述 factory。這些元件亦未證明跨 PC 延遲、完整 Gateway 玩家轉送、Registry 多副本故障接管、PG primary／standby failover 或無單點部署已驗收完成。
