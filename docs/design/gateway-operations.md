# Gateway 操作入口與驗收界線

接續狀態（2026-12-08）：Core portal、Gateway frontend TLS／多 region、Qt automatic Claim／Finalize 已整合，真 PostgreSQL雙 Map＋TLS Gateway＋Windows Qt E2E **PASS10.78s**，273個來源 SHA256 測前後一致。此結果是單機／offscreen／目前測試案例，不是 WAN、HA 或完整 server regression。Gateway CLI 預設要求 upstream mTLS＋RouteOpen，只有明確 `--allow-raw-upstream` 才使用舊裸 TCP。

較早 Gateway／Shared／Qt 選定階段為 Windows **9/9 PASS35.63s**、Linux **8/8 PASS20.42s**、Windows Qt **4/4 PASS34.83s**，TLS＋preface JUnit32 cases／零 failure、error、skip／14.217s，51個 owned 來源一致；這些歷史結果不與最新 E2E 相加。新舊證據及範圍分列於下方與 `../VERIFICATION.md`。

本文件對照 `tools/gateway_main.cpp`、`Server/Network/GatewayIngress.h` 與 CMake。`MMOGateway` 提供固定 region 或 TLS-preface 多 region 的有界 byte proxy；Registry mTLS 提供路由，另一組 upstream mTLS 與固定 RouteOpen record 驗證實際連到的 Map。玩家 TLS 由獨立 frontend cert/key 明確啟用；未配置時玩家 hop 仍是 plaintext，不能用 upstream mTLS 代替。跨 PC 部署與 PG 主備 HA 尚未驗收。

## 建置

Windows PowerShell，從 repository 根目錄執行：

```powershell
$cmake = 'C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
& $cmake -S . -B build-gateway -G 'Visual Studio 18 2026' -A x64 -DMMO_BUILD_SERVER=ON -DMMO_BUILD_ASIO=ON -DMMO_NETWORK_BACKEND=asio -DMMO_BUILD_NODE_CHANNEL=ON -DMMO_WITH_POSTGRES=ON
& $cmake --build build-gateway --config Debug --target MMOGateway MMORegistry MMOGameServer mmoctl --parallel 3
$env:PATH = "$PWD\third_party\pgsql\bin;$env:PATH"
```

`MMOGateway` target 需要 `MMO_BUILD_NODE_CHANNEL=ON` 與 OpenSSL 3；Map TLS ingress 同時需要 Asio backend。缺少 ingress 支援的 binary 收到 Map gateway 旗標時拒絕啟動，不改用 raw。上例也建置 Registry／Map／operator tools，供同一部署使用；Gateway 本身不開資料庫。PATH 提供專案 portable bundle 的執行期 DLL，不會啟動或停止 PG daemon。Linux 使用相同選項，省略 VS generator／`-A`，並使用已配置的 OpenSSL／libpq SDK。

## 可信部署資料

先依 [Registry 操作文件](registry-operations.md) 準備同一 DB／schema 上的 Registry 與 registered Map。以下例子固定 world=1、map=701、region=1；Map 為 node 2，玩家 backend 是 `127.0.0.1:19001`，Registry 為 node 1、`127.0.0.1:19443`。本文使用 IPv4，避免把不同 CLI 的 IPv6 表示法混用。

專用 CA 與各節點憑證由操作者提供，憑證須含精確 DNS SAN `node<ID>.mmo.internal`，不接受 wildcard 或 CN fallback。Registry 控制面與 upstream 資料面各自配置 CA／cert／key；測試 fixture 雖共用一個 CA，部署命令仍分開列出，不能假設一組旗標會替另一組配置。下列路徑為部署範例，fixture CA／private keys 不作正式憑證使用。Registry listener 的可信 allowlist 至少包含 `--peer 2:Map --peer 3:Gateway --peer 4:Gateway`；role 大小寫遵循 Registry CLI。

`$db` 僅供操作者及 Registry／Map 使用，不含密碼：

```powershell
$db = 'postgres:host=127.0.0.1 port=55432 dbname=mmogame_test user=mmo'
$registryTls = 'C:\mmo-registry-tls'
$upstreamTls = 'C:\mmo-upstream-tls'
$registryCa = "$registryTls\ca.crt"
$upstreamCa = "$upstreamTls\ca.crt"
$env:PGPASSFILE = 'C:\private\mmogame.pgpass'
& .\build-gateway\Debug\mmoctl.exe policy --db $db --node 3 --role gateway --enabled true
& .\build-gateway\Debug\mmoctl.exe policy --db $db --node 4 --role gateway --enabled true
& .\build-gateway\Debug\mmoctl.exe admit --db $db --node 3 --boot 300 --grant-id 3001 --role gateway --ttl-ms 60000 --expected-epoch 0
& .\build-gateway\Debug\mmoctl.exe admit --db $db --node 4 --boot 400 --grant-id 4001 --role gateway --ttl-ms 60000 --expected-epoch 0
```

`PGPASSFILE` 須是 pgpass 格式，密碼不得出現在 argv／DB URL。Gateway 命令不接收 `--db` 或 `--db-env`，不開 game/world store、不配置怪物或掉落、不自授 policy／admission。首次 registration 的 expected epoch 為 0；重啟每個 registered Gateway／Map 都使用新的非零 boot，查證目前 registration epoch 後由操作者核發新的 admission。不能重啟同一 boot 並將 heartbeat counter 重設為 1；也不能放寬去重或 freshness 來容忍它。

## Map 的 TLS-only 玩家入口

Registry 已依 [Registry 操作文件](registry-operations.md) 啟動，且操作者已授權 Map node 2／boot 200 後，先在獨立終端啟動 Map。`$db` 與上列 TLS 路徑變數須在該終端可用：

```powershell
& .\build-gateway\Debug\MMOGameServer.exe --db $db --port 19001 --node-id 2 --boot-id 200 --map-id 701 --advertise-ip 127.0.0.1 --registry 127.0.0.1:19443 --registry-node-id 1 --registry-ca $registryCa --registry-cert "$registryTls\node2.crt" --registry-key "$registryTls\node2.key" --gateway-ca $upstreamCa --gateway-cert "$upstreamTls\node2.crt" --gateway-key "$upstreamTls\node2.key" --gateway-peer 3@300 --gateway-peer 4@400
```

Map 只在 registered mode 接受 `--gateway-ca`／`--gateway-cert`／`--gateway-key` 與至少一筆可重複的 `--gateway-peer NODE@BOOT`。全部 TLS 檔案必須提供；node／boot 非零，boot 在 1..INT64_MAX，同 node 不得重複，Map 不得把自己列為 Gateway。此模式使 advertised player port 19001 成為 TLS-only；玩家透過 Gateway 19003／19004，不能直接以舊裸玩家協定連到 19001。

`--gateway-peer 3@300` 是受信任部署者對 Gateway node 與 boot 的精確 pin；node 同時須由憑證證明。它不是每條連線向 Registry 查詢 active registration，也不保證 Map 可獨立得知 Gateway 已被撤權。Gateway 自己的 Registry worker 仍負責 freshness／撤權 fail-stop；Gateway boot 更換時，操作者需同步調整 Map 的 pins 與 admission，不能只核發新 admission 就假設舊 Map config 自動接受新 boot。此版本沒有熱更新 pins。

## 兩個 Gateway 入口

每條命令各在一個終端啟動，Map 的 backend listener 與 ready proof 須先正常：

```powershell
& .\build-gateway\Debug\MMOGateway.exe --listen 127.0.0.1 --port 19003 --advertise-ip 127.0.0.1 --node-id 3 --boot-id 300 --registry 127.0.0.1:19443 --registry-node-id 1 --registry-ca $registryCa --registry-cert "$registryTls\node3.crt" --registry-key "$registryTls\node3.key" --upstream-ca $upstreamCa --upstream-cert "$upstreamTls\node3.crt" --upstream-key "$upstreamTls\node3.key" --world-id 1 --map-id 701 --region-id 1 --allow-upstream 2@127.0.0.1:19001 --registry-wait-ms 30000
& .\build-gateway\Debug\MMOGateway.exe --listen 127.0.0.1 --port 19004 --advertise-ip 127.0.0.1 --node-id 4 --boot-id 400 --registry 127.0.0.1:19443 --registry-node-id 1 --registry-ca $registryCa --registry-cert "$registryTls\node4.crt" --registry-key "$registryTls\node4.key" --upstream-ca $upstreamCa --upstream-cert "$upstreamTls\node4.crt" --upstream-key "$upstreamTls\node4.key" --world-id 1 --map-id 701 --region-id 1 --allow-upstream 2@127.0.0.1:19001 --registry-wait-ms 30000
```

所有列出的 listen／port／advertise／node／boot／Registry endpoint／Registry node／三個 Registry TLS 檔案／world／map／region 旗標都必須提供，且至少一個 `--allow-upstream`。預設另要求完整三個 `--upstream-ca`／`--upstream-cert`／`--upstream-key`；缺漏或不完整設定回 exit 2，不把 Registry TLS 設定複製過來。`--listen` 是 numeric bind address；advertise 是可用 numeric endpoint，不能用 wildcard。CLI port 為1..65535，API 測試的 port=0 不適用 CLI。node／Registry node 為非零 uint64，boot／world／region 為1..INT64_MAX，map 為1..65535。Gateway node 不可等於 Registry node。

只有明確加入無參數的 `--allow-raw-upstream` 才啟用舊 raw TCP，且不可同時提供任何 upstream TLS 旗標；`--allow-raw-upstream true` 並非合法語法。raw 模式須搭配未配置 Map gateway ingress 的舊玩家 listener，不包含 RouteOpen／Map process identity 驗證。secure 連線遇到 TLS／preface／deadline 失敗只關閉，不能自動嘗試 raw。

`--allow-upstream NODE@IP:PORT` 精確比對 Registry 回傳的 owner node 與 numeric endpoint，不是指定固定路由或授予 Map 權威。最多16筆，可重複旗標但不可重複相同 target；沒有 CIDR／hostname／wildcard 規則。路由仍須通過 Registry registration、heartbeat、lease／ready proof 及 epoch／sequence 驗證。固定模式不可從 v1 payload 改選 region；多 region 使用下節獨立 TLS preface。

本例全部是同機 loopback。跨機時必須改成受信任且可達的私有 endpoint，並同步更新 advertise、Registry 與 allow-upstream。兩個入口只增加入口數量，沒有讓單一 Map 或單一 PostgreSQL 自動變成 HA。

## 玩家 frontend TLS 與多 region selection

在上述 upstream mTLS 命令加 `--frontend-cert C:\mmo-player-tls\server.crt --frontend-key C:\mmo-player-tls\server.key`，原 `--port` 即成為 TLS-only 玩家 listener（TLS1.2+），不另開 plaintext fallback port。兩個旗標須成對，frontend 憑證須符合玩家設定的驗證 DNS name；它與內部 `node<ID>.mmo.internal` 憑證分開配置。frontend TLS 不能搭配 `--allow-raw-upstream`。

加 `--route-preface --allow-region 1:702:1 --max-regions 64`，才啟用多 region selection。`--route-preface` 必須同時有 frontend TLS 與 upstream mTLS；沒有 preface 時不可提供 allow-region。可重複 `--allow-region WORLD:MAP:REGION` 最多64筆，不能重複同一 tuple；default `--world-id/--map-id/--region-id` 若未列入會另加入，已列入則不重複。去重後總數須不超過 `--max-regions`，預設64、合法1..1024。例如64筆其他 region 加 default 是65筆，必須明確設至少65。所有 region 的 world／region1..INT64_MAX、map1..65535；還須各自有可用 Registry route 與受允許的 upstream endpoint。

`Shared/RoutePrefaceCodec.h` 定義 credential-free LE32-byte `MMRG` request／12-byte `MMRR` result。Gateway 先解密 frontend，再精讀32 bytes，不吞掉 coalesced login；只有完成 upstream mTLS／RouteOpen 才回 Ok。allowlist 在 lookup 前檢查，不能由玩家指定任意 address。cache miss 非阻塞觸發 resolve、回 RetryLater1000ms並關閉；不在資料 IO owner 等 RPC，也不自動重播 login。

Qt 命令範例（檔案及 name 為操作者設定）：

```text
MMOGameQtClient.exe --host 127.0.0.1 --port 19003 --tls --tls-ca C:\mmo-player-tls\ca.crt --tls-peer-name game.example --gateway-world 1 --gateway-map 702 --gateway-region 1
```

三個 gateway destination 參數必須一起提供且要求 TLS；它們不改 host／port／CA／verification name。TLS／selection 完成前不送帳密或 heartbeat。Windows bundle 提供 matching Schannel plugin；Windows system trust 仍適用，CA 檔不是 exclusive pin。Qt network setup 原始總預算為5秒，包含 TCP／TLS／selection，CA 檔案同步載入不計在此 network deadline。

Gateway 在這條玩家連線完成 frontend TLS 後才設 RouteOpen v2 `frontendTls=true`；這不是 client/account authentication。Map 將已驗證 v2 attestation 發布為 immutable `GetIngressSecurity()==FrontendTlsAttested`；plaintext／v1／v2-false 仍是 Plaintext。Shared C2S30..34／S2C1036..1039 與 `PortalRules.h`（empty Respawn、TransferStatus0..6）已接入 Core／Qt。Qt 經原 Gateway 的新 TLS 連線自動 Claim／Finalize，保留原 host／port／CA／驗證 name，ticket 只在記憶體且不記錄；同一個 target socket／attempt 才能取回同一 claim receipt。target 須先送 Complete，再送 CharacterCreated／world，之後才重啟遊戲與 Social／Motion。詳見 [Map transfer](map-transfer.md)。

## 雙 Map portal 的已驗證設定與恢復

`Server/Data/portals_two_maps.txt` 使用 world1、map1／region1 和 map2／region1，logical destinations 是 `1:1:1`、`1:2:1`。目前每張 Map 的 region 都是1，map 本身已在權威 key 內，沒有 Map `--region-id` 旗標。兩個 Map 都配置 `--map-size 1000 --portals FILE --enable-portals`；Gateway default 指 map1，並加入 `--route-preface --allow-region 1:1:1 --allow-region 1:2:1` 及兩個實際 backend 的 allow-upstream。Qt 從 `--gateway-world 1 --gateway-map 1 --gateway-region 1` 登入。走入 portal101 的900..908／500..508矩形會轉往 map2 的120,504；portal201 返回 map1 的880,504。

真程序 fixture 的獨立拓樸是 Registry node1、Gateway node3、Maps node2／4；不能把上方「兩 Gateway」示例的 node4 Gateway policy 直接當成這個 map2 node4 的 policy。測試只修改自己 schema 內已 logout 且無 live lease 的角色座標，使 Qt 從899.95,504走入 portal；不在正式流程修改 DB 座標或繞過身份驗證。

broken claim stream、target crash／claim lease更換或實際 Finalize I/O失敗／未知結果，都保守回到原角色 committed destination 的正常重新登入，不跨 socket 自動重放 claim，也不把角色寫回 source。可重試的 Gateway RetryLater只處理 setup；同一 live admission 的安全 RetryLater仍有原始總期限。

Claude156 的 v12 hardening 使 normal Acquire 遇到 live unfinalized Claimed lease 時，同 owner／boot 在30秒內也回 LeaseHeld，不能 Keep 原 claim epoch；超過 recovery window 才可 takeover higher epoch，並使舊 ticket 失效。已 expired／released lease 可更早按正常規則取得。這30秒不是 Finalize hard deadline。Core 的 live claim 同時保留 account／character，阻止本 node 的普通 login/select 搶入；orphan 透過 `PostReleaseFenced` 精確釋放原 epoch，晚到 cleanup 不可釋放新的 takeover epoch。若有界釋放排程失敗，依 lease TTL 收斂，不做 unfenced release。

## 時限、狀態與退出

| 項目 | 目前 CLI |
| --- | --- |
| startup wait | `--registry-wait-ms` 1000..600000，預設 30000 |
| clients | `--max-clients` 1..4096，預設 256；closing callbacks 也佔 slot |
| connecting | `--max-connecting` 1..256，預設 min(32, max-clients)，不能大於 max-clients |
| connection setup | `--connect-timeout-ms` 1..60000，預設1000；從 accept 起同一總期限涵蓋 frontend TLS／selection（若啟用）、upstream TCP／TLS／RouteOpen，不能各階段重設 |
| write | `--write-timeout-ms` 1..60000，預設 5000 |
| idle／FIN drain | `--idle-timeout-ms`／`--drain-timeout-ms` 1..60000，預設 30000／5000 |
| exit 0 | 正常 signal stop 並完成清理；`--help` 也回 0 |
| exit 1 | 本地初始化或 transport／source 內部停止 |
| exit 2 | 參數缺漏、未知／重複旗標或非法範圍／設定 |
| exit 4 | Gateway 自身控制身分遭拒絕／撤銷，或本機權威健康檢查 fail-stop |
| exit 5 | startup wait 內未完成相應 readiness：fixed 要 default route；preface 要 registration／heartbeat controlReady |

除了可重複的 `--allow-upstream`／`--allow-region`，其他旗標不可重複。`--help` 在解析到該位置時立即成功；它之前已遇到的非法參數仍會拒絕。

首次在主迴圈觀察到相應 readiness 的時間必須嚴格早於 startup deadline；同一次 poll 同時看見 ready 與到期仍回 exit5。fixed 沿用 default route 的 `stats.ready`；preface 使用全域註冊與 heartbeat 的 `stats.controlReady`，不要求 default Map 有 owner，因此其他健康 region 不會因 default miss 被 startup timer 終止。曾及時 ready 後，啟動期限不再限制後續 route 恢復；global 撤權／freshness 仍 fail-closed。停止與 worker 清理可能另花時間。

bound port 只代表 listener 已綁定。ready 訊息須按 fixed／preface 模式解讀；numeric `route owner_node=... owner_boot=... owner_epoch=... revision=...` 仍記錄 default route 的 owner，不是所有 region 的清單。每條玩家串流必須完成自己的 upstream mTLS／RouteOpen 才可轉送。fixed route miss 直接關閉；preface 選擇尚無 route 的區域回 RetryLater並關閉。每條 bridge 持續檢查自己的 attempted region，單區失效不清另一區路由；自身撤權才關閉全部。

每條串流固定兩個16 KiB buffer，Read→Write完成後才再 Read，沒有 payload deque 或 per-client thread。secure 模式在取得匹配的104-byte `Ok` 前不讀取／轉送玩家遊戲 payload；啟用 preface 時只先讀固定32-byte selection。Map 先讀取固定96-byte request，通過 peer pin 與 authority 驗證、完成 reply 寫入並再次驗權後才發布 session／執行玩家 callbacks；每次 admission 沒有同步 DB I/O。Map 的 TLS＋RouteOpen pending 共用有界 handshake 配額（API 預設64）與從 accept 起算的期限（預設3000ms），尚未通過 admission 的連線不觸發玩家 connect／receive／disconnect callbacks。

Map authority snapshot 使用 WorldService 已有的本機保守期限：成功 Acquire／Renew 的原始開始時間加 DB 回報剩餘租期，再扣既有安全邊界，並受 registration heartbeat cutoff 限制；單純發布 snapshot 不能以現在時間延長 TTL。region recovery、首個 ready proof 與 registration health 也是 ready gate。IO read／write／poll 及遊戲 callback dispatch 重驗 tuple 與期限；失效、停止／fail-stop 就清除 ready 並關閉已開串流。

Raw 模式保留 FIN flush 後 TCP half-close；secure 模式先 flush 已接受的 writes，允許反方向在有界 drain deadline 內完成，未實作與既有同時讀取相容的 TLS 透明 half-close。需要結束遊戲 session 時使用玩家協定 logout；不能宣稱任意 raw FIN 行為在 TLS 模式完全透明。owner／endpoint 更替、route 到期或控制健康失效會關閉舊串流；相同 owner 的新 proof／revision 不應無故切斷串流。Ctrl+C／Ctrl+Break 或 Linux SIGINT／SIGTERM 要求停止，取消並 drain data handlers 後由 IO owner 收尾 control worker；不管理外部 DB daemon。

## 驗收與限制

最新 `pg_portal_qt_process` **PASS10.78s**，273個來源 SHA256 before/after一致：source交付／釋放、cached same-socket Claim、其他socket Refused無actor、Complete FIRST＋唯一Created、PG finalized target lease／epoch、再次Finalize不增actor、Qt target fresh Motion／heartbeat／chat與logout，以及owned WrongMap421／1037和foreign character hint privacy。controller先驗PG finalized／owner，再建立release file讓Qt正常結束；Map2 PNG已保留。

證據：`build-reports/portal-process-windows-tests.log`、`portal-process-windows-details.log`、`portal-process-source-{before,after}.json`、`portal-final-qt-{tls,portal,portal-ui,client}-results.xml`、`qt-portal-two-maps.png`。首次兩次未成功 run 保存在 `portal-process-{first,second}-failure.log`；診斷發現 harness 的 `data_version>seed` 假設不屬於 DAL契約，不能將那些失敗解讀成 Core handoff失敗。`data_version` 是 external grant／stale-snapshot version，save／transfer不遞增；正式oracle驗 `character>=seed AND receipt>=seed AND character>=receipt`，其餘 lease／epoch／state／map／boot／timestamps 不變。單機、offscreen與目前案例的界線保留，不宣稱 WAN／HA／完整 server regression。

前一 Gateway／Shared／Qt 選定階段見 `build-reports/gateway-parallel-{windows,linux}-*.log`、`gateway-qt-windows-*.log`、`gateway-qt-tls-results.xml`。更早代理 component 的114 transport／193 ingress／20,853 codec／105 CLI checks仍是歷史切片，不與新測試數量相加，也不能視為本輪全鏈 sanitizer。

`MMO_ENABLE_GATEWAY_PROCESS_TESTS=ON` 註冊 raw `pg_gateway_process` 與 secure `pg_gateway_tls_process`。後者對同一 `gateway_process_smoke.py` 加 `--authenticated-upstream`；兩者都必須使用 full `--phase all`。需 server、NodeChannel、PostgreSQL 與測試 fixture target。強制驗證兩名玩家分別通過兩個 Gateway、觀察同一 monster／drop、僅一人取得持久 inventory，以及新 boot Map 在同 backend port 恢復後的新 Gateway 登入。Map boot 為 200→201→202、registration epoch 為 1→2→3；每次替換都核對兩個 Gateway 的持久 Resolve receipt、已安裝 owner 的 numeric log 與玩家 heartbeat。結果 JSON 明列 `authenticated_upstream` 與 `transport`，不能把 raw 結果當成 secure 結果。fixture 只使用自己的 schema／動態 port／child；DB 未設定回 77，已設定但不可達為 FAIL。

較早 raw 真 PG 流程曾通過（28.26秒），原始證據 `build-reports/gateway-resume-pg-process.log`；Windows58/58、Linux42/42也是當時來源的基線。後續 upstream TLS 真程序驗證另依 `../VERIFICATION.md` 的歷史來源解讀；以上均不能直接證明本輪新增玩家 frontend TLS、multi-region 或 portal E2E。

RouteOpen 固定 96-byte request／104-byte reply，綁 Gateway node／boot、Map node／boot、world／map／region、owner epoch 與每串流 128-bit nonce；reply 必須逐欄匹配且為 `Ok`。搭配 Map 憑證驗證與接收端目前權威，才可拒絕 backend port 被不同身分／boot／epoch 程序重用；單靠 Registry route log 或 exact endpoint allowlist 仍不夠。格式與驗證責任詳見 [RouteOpen wire](route-open-wire.md)。

Gateway 不透明重播登入／攻擊／拾取，也不把既有 upstream 串流直接切往另一 Map。已實作的 portal 使用明確 Core ticket／Qt reconnect 協定走新的連線；Gateway不自行建 Map或選主。Gateway boot pins 不提供獨立的 live Registry 撤權查詢；玩家外部加密仍須明確配置 frontend TLS。不宣稱 PostgreSQL failover、跨 PC 或完整 automatic HA 已驗收。
