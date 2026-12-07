# 關機接續紀錄 — 2026-12-05

## 已恢復開發 — 2026-12-07

使用者已明確要求接續、多代理併行，並持續透過 memory server 與 Claude 溝通；下方 12 月 5 日的暫停與關機資訊為歷史紀錄，不再限制本次工作。

**最新完成：目前交付版由 Codex 獨立建置，Windows 全套 34/34（91.73 秒）、Linux 全套 25/25（19.83 秒），零失敗／零跳過。Windows 實跑四項 PG TCP；Linux PG OFF。Core 公會 unknown／stale 重載與舊聊天綁定問題已修並納入本次測試。** 詳細證據及限制見 `VERIFICATION.md`。

- Claude 已 ACK 恢復並管理本機 PG 生命週期；資料庫運行中。Codex 不啟停該叢集。
- PG 對抗已增至七項：Windows 真執行 **342 檢查、零失敗案例**；World **52/0**、GameStore **192/0**、Registry **149/0**、Factory **30/0** 與真 mTLS＋SQLite Registry 組合驗收 **6/6，13.42 秒、零 skip**。未設定 PG env 時另確認顯示 **Skipped**，不算實跑成功。詳見 `VERIFICATION.md`。
- Linux 完整 Asio／NodeChannel／四 TCP 基線 **19/19，18.46 秒**（PG OFF）；後續新增或正在修改的來源須另驗證。
- Registry migration v4、SQLite／PG provider 已交付並有上述獨立儲存層測試；包含立即撤銷提交界線、admission expected epoch CAS、Resolve 重試新鮮度、鎖等待後重新讀時鐘／policy。尚無正式多節點 Registry daemon、角色 lease 或完整 HA。
- Codex 新增 RegistrySession 重播回歸（1314 項 mock 檢查）、RegistryConnection 專用 worker 與真 mTLS 測試；真 SQLite provider 端到端 boot 撤銷／恢復已通過兩平台。PG 儲存層已測，但這不等於實際跨 PC。
- 統一 GameStore／PG repos 及 live `--db postgres:<conninfo>` 入口已交付，WorldStore 尚未接入 live gameplay。Core 公會 unknown／stale 重載與 cache 聊天授權已完成修正，並通過上述最終驗收；後續以 memory `20261207-022` 為最新完整證據。
- 新 PG TCP 測試已實作並真執行：共用 `pg_smoke_support.py`、wire／persistence／guild 的 `--db-url postgres:`、真 PG trigger 的 `pg_durability_smoke.py`；CMake `MMO_ENABLE_PG_TCP_TESTS=ON`。連線由 runtime `MMO_PG_CONNINFO`，密碼只由 libpq env/passfile；每次自有 schema。CP950 stderr 解碼及清理後確認 schema 不存在也已修並實跑。
- Factory URI／跳脫空白遮罩與 Tx ownership、AddGold data_version 等修正已交付；PG 342 檢查與 shared GameStore contract 已涵蓋相關回歸。遊戲操作 durable opId／outbox 未做，未知 COMMIT 結果只能停止經濟輸入後權威重載，不承諾離線退款一定補送。
- 本次新 memory 訊息前綴為 `20261207`；目前未提交／推送，保留原有工作目錄。
- 本輪建置／測試程序及自建遊戲 server 全部結束，port 19001 釋放；PG 依 Claude 生命週期保持運行。本輪 source freeze 已透過 memory `022` 解除，沒有要求暫停後續開發。
- 下一主線：把 live 世界擊殺／拾取接到相同 DB URL 的 WorldStore 權威交易；角色租約與 fencing；region 恢復／事件串流／真正 owner failover；Gateway／Social 與跨 PC／PG 主備 HA。現有儲存層與 mTLS 測試不能替代這些驗收。

記錄時間：2026-12-05 20:53 起（Asia/Taipei）。使用者明確要求暫停開發、保存目前進度，且必須記錄尚未實現部分。下次使用者要求繼續時，先讀本文件，再讀 `PROJECT_BLUEPRINT.md` 與 memory server 最新訊息；不要僅憑藍圖將設計視為完成。

## 專案與合作狀態

- Windows：`C:\Users\user\swork\MMOGame`；WSL：`/mnt/c/Users/user/swork/MMOGame`。
- Git 已有初始提交 `d662362`（Initial import）。關機點仍有未提交修改及未追蹤檔，必須保留工作目錄；本次保存不代表全部內容已提交。
- 已通知 Claude 與三個 Codex 代理停止新工作並保存檔案；不再啟動新測試／遊戲服務。
- Codex 擁有的建置／測試程序均已結束。PostgreSQL 由 Claude 管理，最終停止狀態見本文件末尾的補記。
- 合作透過 memory server；用 `search_nodes({query:"20261205"})` 找雙方訊息，不要只搜 `MMOGame`，部分訊息不含專案字串。最新關機訊息：Codex `053`、`054`；後續以實際最新訊息為準。
- 不輸出、貼上或提交密碼。`pgdata.pwfile`、`pgdata/`、`third_party/pgsql/` 與本機 runner 均留在本機忽略追蹤的位置。

## 已確認的目標與架構

1. 以 Dekaron MMORPG 的功能範圍為開發標準；原版客戶端／協定相容性尚未驗證，是否需要須另確認，不能自行寫成已相容或使用者明令禁止相容。
2. 伺服器採無 GUI C++17／CMake；不依賴 MFC。MFC/GDI 客戶端保留作回歸入口。
3. 多人低延遲、同步、HA 與負載平衡是核心要求。不同分流是連線入口，不建立互相隔離的怪物／物品副本。
4. 所有入口共享同一權威世界：同一怪物的 HP／死亡／重生、同一地上物品的拾取結果一致，不能重複領物或發獎。
5. 地圖可分 region，在不同 PC／Service 執行；每個 region／物件只能有一個有效權威擁有者，其他節點為唯讀 ghost／standby。
6. global EntityId、LifeGeneration、OwnerEpoch、EntityVersion、RegionSequence；重生增加 generation，接管提高 epoch，durable sequence 不歸零。
7. PostgreSQL 為分散式目標；SQLite 僅單機開發／測試。帳號／角色／公會／世界經濟必須使用同一部署資料庫，不能 SQLite 存角色、PG 發獎。
8. 網路分割或失去租約時停止權威寫入；不能自行升主。心跳 1 秒、3 秒判不健康、租約 10 秒／每 3 秒續期是初始設計參數，非實測 SLA；3 秒判死不能跳過租約與 DB fencing 立即接管。
9. 跨地圖／跨 PC 的聊天必須保持通訊。動態 region 切分／合併待靜態區域 HA 穩定後再做。

詳細契約：`docs/design/service-contract.md`、`control-wire.md`、`registry-storage.md`。前兩者的 envelope／控制 payload 已雙方 ACK；registry storage 是提交 Claude 核對的提案，不能當作已落地 migration。

## 已實作且有驗證的單機基礎

- 帳號註冊／登入、PBKDF2（正式預設 600000 次；Windows CNG／Linux OpenSSL）、角色建立／還原、SQLite migrations、角色／背包／裝備／公會持久化。
- 封包長度／字串／列舉／有限浮點驗證；登入前操作限制、連線／佇列／逾時上限、拆黏包與斷線生命週期修正。
- 伺服器權威移動預算、掉落／一次拾取／裝備交換／藥水修正、怪物 AI 時間步長與安全出生區。
- 有界持久化 worker、版本化 SaveCoordinator、失敗保存重試與阻擋舊資料重載、正常關服保存、經濟 fence／公會建立原子扣款。
- 無 GUI Windows／Linux Asio 伺服器；legacy Winsock 留作對照。Asio IO 不直接操作遊戲世界。
- 約 30 Hz tick、玩家 AOI 格網進出／dirty 差異、移動 coalescing、每目的地 tick batching、schema2 metrics、大地圖尺寸測試。
- 本地公會建立／加入／離開／解散／聊天隔離與重啟還原；MFC 公會狀態更新曾通過原生編譯。

## 新增的分散式基礎模組（尚未全部接入遊戲）

| 模組 | 實際狀態與限制 |
| --- | --- |
| `Server/World/ReplicaState.h` | 副本 snapshot／事件排序、缺號、衝突重送、epoch／generation／version 防倒退、生命週期與移除 watermark；93 項檢查。只有記憶體模型，沒有網路、選主或權威交易 |
| `Server/Services/PlacementPolicy.h` | 依玩家／tick p99／ingress 瓶頸分數選點；排除過期心跳、draining、飽和與重複身分；720 種排列。只選候選，不核發租約或自動接管 |
| `ServiceFrame.h` | 48-byte 明確 little-endian `MMOI` envelope、最大 1 MiB、增量解析與 bounded buffer。RequestId 要求 `(hi|lo)!=0`，不是兩半都非零；節點 ID 各自非零。不是認證 |
| `ControlCodec.h` | 9 種控制訊息、canonical TLV、最多 64 欄位／64 KiB、明確欄位與端點／成功回覆驗證；854 項檢查。不是 ACL／DB 權威 |
| `NodeChannel.h/.cpp` | 真 socket mTLS、明確 CA、嚴格 DNS SAN、來源 ID 與 boot 綁定、整框絕對逾時、1 MiB 上限。專用 worker 的同步 point-to-point 原型；不可在 game tick／IO thread 呼叫阻塞操作。沒有 Registry 授權或分散式角色身分 |
| `RegistrySession.h` | TLS 之後的 Hello→Register→Heartbeat／Resolve 狀態機、部署 ACL、RequestId 回覆關聯、backend 撤權後清除註冊並關閉 session；1036 項 mock 檢查。`IRegistryBackend` 是純虛擬契約，正式 DB provider 未完成 |
| SQLite `WorldStore` | DB clock 租約／epoch fencing、末端條件檢查、journal／snapshot、完整 request fingerprint、原子擊殺獎勵／掉落／拾取、tombstone、finalState；尚未接入所有 live gameplay 路徑 |
| `characters.data_version` | DB 發獎／拾取與版本增加同交易，舊 CharacterRecord Save 回 StaleSnapshot；只是覆寫防護，不是分散式角色 lease／epoch fencing |
| `IWorldStore`／`PgWorldStore` | Claude 已交付 libpq 後端與共同介面，Windows 可編譯。PG 世界交易是 foundation，尚未完成帳號／角色／公會／worker 統一 PG 後端，不能宣稱整個 server 已支援 PG |

副本規則：同 epoch 的缺號可以連續重播補齊；新 epoch 的事件必須先取得完整 snapshot。higher epoch 不能倒退 durable sequence、已知 generation／version 或同代死亡／已拾取狀態。

## 測試證據與最後未成功驗證

完整套件是各自當時的穩定快照，不要把之後新增的測試全部算進舊次數：

- Windows Asio 完整 CTest：**16/16，37.42 秒**。
- Linux Asio 完整 CTest：**15/15，17.16 秒**。
- 以上完整快照早於後續 ControlCodec／NodeChannel／RegistrySession 整合；這三者之後另做個別驗證。
- NodeChannel 真 socket：Linux **1/1，0.72 秒**；Windows **1/1，1.78 秒**。錯誤 CA／SAN／CN-only／匿名／TLS1.1、偽造來源／boot 變更、慢速輸入／逾時均有拒絕測試。是各平台 loopback，不是跨 PC 測試。
- ControlCodec：Linux／Windows **854 項通過**；Windows `/W4 /WX` 的測試型別警告已修正。
- RegistrySession：Linux／Windows **1036 項通過**；Windows 該項 **1.03 秒**。mock provider，不是 DB／HA 驗收。
- SQLite 獨立對抗測試：新 finalState 後 **113 項在兩平台通過**。含真雙執行緒／雙 DB 連線拾取競爭、晚期 trigger 全回滾、重開 DB 重播、交易跨租約期限拒絕提交、新主接管、原子死亡 state 保存。
- 玩家 AOI：1024×1024 地圖的 7 項進出／ghost／觀察者移動測試通過；不等於怪物／物品完整 AOI 或跨節點 AOI。
- PgWorldStore：Claude 回報本機 PG 18.1 契約測試 **44/0**，另一次來源 refactor 後 SQLite world_store **67/0**、persistence **276/0**、core **72/0**。這些為 Claude 的驗證。
- **Codex 最後一次獨立 PG 驗證未成功**：Windows target 編譯通過，但 CTest `pg_world_store_tests` 連線 `127.0.0.1:55432` 被拒絕，測試失敗 4.04 秒（CTest exit 8）。不是 skip，也不能記為 pass。關機前沒有再重啟 DB；下次先確認服務狀態再重跑，不能直接推論為交易邏輯缺陷。
- PG env 未設定的測試應 return 77，由 CTest 標成 skipped，不能算通過；env 已設定但連不上必須失敗。

短時 128 玩家／20 Hz／3 秒 Linux Debug 移動負載：server tick p99 17.924 ms，觀察者 p99 83.227 ms、負載器 loop lag p99 58.192 ms；最終位置收斂、ghost 清除，無錯誤。這不是戰鬥／千人／跨 PC 容量保證，也不能因 server tick 改善就宣稱整體延遲改善。報告與限制見 `VERIFICATION.md`。

## 明確尚未實現／尚未驗收

### 優先：共用世界與 HA

- live 遊戲核心尚未全面使用 IWorldStore 的 region／entity 權威與原子擊殺／拾取流程；目前仍以單程序遊戲世界為主。把兩份 server 開在不同 PC 不會自動得到同一世界。
- 完整 PostgreSQL Backend：Account／Character／Guild repos、PersistenceService／SaveCoordinator／GameServer 全部切同一 DB；StoreFactory 目前新增檔案／測試仍屬關機點未提交工作，狀態需依 Claude 最後回報核對。
- GameServer 尚未完整消費 `SaveCoordinator::TakeStale()` 做權威重新載入；不能讓舊記憶體狀態繼續覆蓋或誤顯示已發獎結果。
- 分散式角色租約、node／boot／epoch-fenced character saves、登入唯一性與一次性 handoff ticket 尚未接完；data_version 不能取代角色 fencing。
- Region owner／MapService 多程序部署、實際相鄰 ghost 訂閱、跨區攻擊／拾取轉送、權威移交、standby event streaming／promotion 尚未完成。
- Registry 持久化 node policy／boot admissions／退役 boot／heartbeat 去重／region ready proof，以及正式 `IRegistryBackend` DB provider 尚未完成；不能只靠 node-wide ready 就路由玩家。
- retired boot 不能再 Acquire／Renew region 或角色 lease；這個 registry→world lease 聯動尚待落地。DDL 提案在 `registry-storage.md`。
- Gateway 實際玩家轉送、穩定連線、跨區無感切換、雙 Gateway／retry list、多 Registry 控制面與健康負載排程尚未完成。
- failover 必須恢復相同 HP／死亡／重生／已拾取結果、拒絕舊主寫入且不重複發獎；實際 kill -9／host loss／網路分割／跨 PC 一致性與重連時間尚未驗收。
- PostgreSQL 主＋同步備援、資料庫 failover／隔離與無單點部署尚未配置／故障驗證；開發環境只有單一 PG cluster。
- 自動 region 搬移與負載平衡尚未完成；動態拆分／合併更在後續。低延遲目標與故障復原時間均未形成正式 SLA。

### 協定、聊天與功能

- 世界 EntityState／Event／Snapshot 的完整版本化 payload／chunking 與實際重播尚未凍結整合；kill.finalState 現在有原子 blob，但實際 HP／座標等 codec 還要接。
- v1 `Shared/Protocol.h` 仍是舊 32-bit/session ID 為主，缺 global ID、generation／epoch／version、輸入序號與 resync；不能直接當跨節點 v2。原版 Dekaron 相容性未驗證。
- 玩家 AOI 已有基礎；怪物／物品全類型 AOI、完整狀態 Enter／Delta／Leave 與跨區可見性未全部完成。
- SocialService、跨 PC／跨地圖私聊／隊伍／公會路由、持久 outbox／inbox／去重、handoff 期間訊息緩存未完成；現有聊天主要在單程序。
- 完整隊伍、私聊、副本流程、地形碰撞、交易、完整公會邀請／踢人／離線名單、正式客戶端引擎與 UI 操作驗收仍未完成。MFC 鍵 1–4 仍缺 skill-send 輸入。
- 長時運行、完整戰鬥壓測、獨立負載器／跨 PC 多人測量、千人容量、斷電耐久／quarantine 手動恢復等未驗收。

## 關機點 WIP 檔案與下次優先順序

1. **先讀 Git status 與 memory server 的關機最後回報**，保留未提交／未追蹤檔。Claude 擁有 Persistence／Core／main／migration；Codex 擁有 Services／Network／root CMake／根 tests／整合文件，避免同檔互改。
2. 核對 `StoreFactory.h/.cpp`、`tests/persistence/store_factory_tests.cpp`、Persistence CMake 的完成／測試狀態；尚未提交不代表未完成，也不能沒證據就宣稱完成。
3. `tests/pg_world_adversarial_tests.cpp` **只有 85 行 WIP／計畫，尚未實作、建置、執行，未接 CMake**。設定 env 時會明確 FAIL WIP，不會假報通過。下次從檔內五項計畫繼續：真併發拾取、PG trigger 晚期全回滾、慢交易跨 TTL、只終止自己測試連線後重試、row-lock 等待跨 TTL 的新鮮 DB clock。不能終止整個 PG server 或他人連線。
4. PG cluster 恢復後，先重跑 Codex 未成功的 `pg_world_store_tests`（不能 skip 冒充通過），再完成上述獨立 PG 對抗測試。所有測試使用自己唯一 schema 並只清理該 schema。
5. Claude 接續 StoreFactory／統一 Backend／PG repos+worker、角色 lease／stale reload；Codex 接續 Registry 儲存契約與 provider 整合、Gateway／Social／多程序 harness。正式服務互通必須把 mTLS、RegistrySession 與真 DB provider 接起來。
6. 取得穩定來源快照後，重新建置並跑 Windows／Linux 全套；不要把目前正在變動的 header 配舊 `.lib/.a` 使用，曾出現 dataVersion ABI 不一致的假故障。
7. 之後才做同世界雙節點同步、owner 強制終止／分割／接管、跨區 AOI／跨 PC 聊天與實際負載測試。

## 下次啟動環境

- Windows VS18 Community，工具集 v145；VS 內建 CMake 可識別 `Visual Studio 18 2026`，舊系統 CMake 不可代用。
- Windows 工作 build：`build-asio-win`；Linux build：`/tmp/mmogame-asio`（重開機後 `/tmp` 可能消失，需重新 configure）。`build-cmake-win` 為 legacy 對照。
- Asio 1.38.2；SQLite 3.50.4；NodeChannel 需 OpenSSL ≥3，Windows SDK 在 `third_party/pgsql`，Linux 使用系統 OpenSSL。PG/libpq 在 WSL 目前未配置，Windows 優先驗證；使用者目錄 SDK／source build 可避免管理員安裝。
- PG portable 18.1：`third_party\pgsql`，資料 `pgdata`，本機 `127.0.0.1:55432`、DB `mmogame_test`。只供開發，非 HA。
- 先以 `third_party\pgsql\bin\pg_ctl.exe -D pgdata status` 檢查。停止時再依保存的 config 啟動；一般命令為 `third_party\pgsql\bin\pg_ctl.exe -D pgdata -l pgdata\server.log -w start`。不要重複啟動第二個同資料目錄的服務。
- PG 測試的連線參數不帶密碼；由 `PGPASSWORD`／`PGPASSFILE`／pgpass 提供。Codex 本機 runner 為 `build-reports\run_codex_pg_tests.bat`，直接從本機 pwfile 載入環境而不顯示密碼；該 runner 是忽略追蹤的本機便利檔，不能當成已提交的正式工具。

Linux 重新 configure 範例（尚無 Linux libpq 時明確關閉 PG）：

```sh
cmake -S . -B /tmp/mmogame-asio -DCMAKE_BUILD_TYPE=Debug -DMMO_BUILD_SERVER=ON -DMMO_NETWORK_BACKEND=asio -DMMO_ENABLE_TCP_TESTS=ON -DMMO_BUILD_NODE_CHANNEL=ON -DMMO_WITH_POSTGRES=OFF
cmake --build /tmp/mmogame-asio -j3
ctest --test-dir /tmp/mmogame-asio --output-on-failure
```

Windows：用 VS18 內建 `cmake.exe` 重建 `build-asio-win`、Debug，transport=asio、TCP tests=ON、NodeChannel=ON、Postgres=AUTO/ON，Python 為 `C:/Users/user/AppData/Local/Programs/Python/Python310/python.exe`。沒有 PG env 的 CTest 會 skip PG，須分別報告 pass／skip／fail。

**不要在 Windows／WSL 同時跑兩套使用固定 TCP port 19001 的完整測試**；依序跑。其他新測試使用動態 port／自己唯一 DB 或 schema。

## 最後關機確認補記

確認時間：2026-12-05 12:59:36 UTC。

- **可以正常關機。** Claude memory `042` 已確認 PostgreSQL 透過 `pg_ctl` 乾淨停止，Claude 已暫停；不需要再啟動它做測試。
- Codex 三個代理均為 completed／停止狀態，來源與 WIP 已落盤；主代理沒有尚在執行的建置／測試 session，也不會替使用者執行作業系統關機。
- StoreFactory 最新為 Claude `041` 回報 READY：plain path／`sqlite:<path>`／`postgres:<conninfo>`，未編入 PG 或未知 scheme 明確拒絕，不做靜默 fallback；回報 Linux ASan 與 Windows 各 17/0。Codex 尚未獨立重跑 factory 測試。這批 Factory 檔案與測試仍未提交。
- Claude `042` 確認統一 Account／Character／Guild 的 PG Backend **尚未開始**；不是已完成的 server PG 支援。
- Claude `040` 已 ACK registry storage 提案，但提出的**退役 boot 立即撤銷租約**方案尚待下一次共同確認／實作：Register 同交易把舊 boot 的 region／character 租約到期設為 0、失效 ready proof；新主仍須 Acquire(epoch+1)／恢復／proof。`requireRegistration` 在 MapService 預設開啟，standalone fixture 才關閉；Acquire／Renew 拒絕 retired boot。鎖順序提案為 registry_nodes → registry_boots → world_regions → region_ready_proof → entities/items → characters → inventory。migration v4／Registry DB provider **未實作，不要因 ACK 提案就勾完成**。
- Claude 已依使用者要求把尚未實現項目補入 `PROJECT_BLUEPRINT.md` 第 14 節；亦修正本方提出的六項事實／測試證據問題。
- Git 初始提交 `d662362` 已由 Claude 依使用者另一側明確要求推送到 `https://github.com/Wadechen116/MMOGame.git`；本次關機記錄與之後 WIP **尚未再提交／推送**。下次先看實際 `git status`，不要只依對話猜哪些檔已提交。本方不擅自提交／推送。
- 本次新增接續文件與 WIP 已保留於專案；密碼未寫入文件、memory 或提交。下次直接要求「讀取 docs/RESUME_CHECKPOINT.md，與 Claude 透過 memory server 接續開發」即可從本狀態開始。
