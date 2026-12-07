# 驗證紀錄

2026-12-05，Codex 整合驗證。此處區分已執行結果與尚未完成的驗收；工作中的程式變更不自動繼承較早結果。

## 2026-12-07 接續驗證

**最終交付版獨立整合驗收：Windows Asio 完整 CTest 34/34，91.73 秒；Linux Asio 完整 CTest 25/25，19.83 秒。零失敗、零跳過。** Windows 設定真 PG 連線並啟用 `MMO_ENABLE_PG_TCP_TESTS=ON`；Linux PG OFF。兩平台依序使用 port 19001，測試結束已釋放。完整紀錄保存在忽略追蹤的 `build-reports/final-windows-20261207.log`、`final-linux-20261207.log`。

Windows 四項 PG 真 TCP 分別為 wire **5.86 秒**、帳號／角色完整程序重啟 **8.72 秒**、公會 **9.64 秒**、耐久 **7.16 秒**。耐久測試透過真 AFTER UPDATE trigger 與不隨 rollback 還原的 sequence 證明故障注入，再驗證回滾／阻擋舊登入、移除 trigger 後保存重試，以及仍有線上 socket 時正常關服提交與重啟還原。所有 Python PG fixture 均驗證自有 schema 清理完成；修正 CP950 stderr 解碼後，完整紀錄沒有 Python traceback／解碼執行緒錯誤。

本次還包含最終 GuildReconcile／GuildCache 修正與測試：讀取公會結果未知不當作離會、stale 公會建立立即 hold/reload、權威重載移除舊公會聊天綁定。該層測試使用真 SaveCoordinator 與執行時共用的 helper，屬 socket-free policy/cache 驗證；未注入實際 PG COMMIT 回覆遺失。Windows GameServer 仍有既有 unused/sign-conversion 與部分測試 delay-load linker warnings，不能宣稱整個專案零警告。

以上仍不是跨 PC／完整 HA：WorldStore 尚未接入 live gameplay、角色 lease、Gateway／Social、region 事件串流／接管與 PG 主備故障驗收皆未完成。遊戲資料操作尚無 durable opId／outbox，未知結果只能停止經濟輸入並重新讀取權威資料，不能承諾離線補款必定重試完成。

以下是同日較早的個別驗證，數量不與最終 34／25 項相加。

- 後續穩定 DAL／Registry 交付版由 Codex 獨立 Windows 驗證 **6/6，13.42 秒，零 skip**：PG 對抗已增至 **7 案例、342 檢查**（新增巢狀交易不動呼叫者，以及停權跨 node lock wait 不得重新取得租約）；World **52/0**、GameStore **192/0**、Registry **149/0**、Factory **30/0**，以及真 mTLS＋SQLite Registry 撤銷／恢復。這些是實際連線結果，不代表跨 PC／HA 或後續 Core 修正已驗收。
- 固定開發快照另經 Linux **20/20 非 TCP（5.61 秒）＋4/4 TCP（16.62 秒）**。773 個 git-listed 檔案複製前後與測試後 SHA256 均一致；證據在 `/tmp/mmogame-resume-snapshot-1796609718295298665/`。此快照早於 AddGold 等後續修正，PG OFF，不與較早 19 項套件相加。
- Linux 重新 configure／建置完整 Asio server、NodeChannel、四組 TCP、SQLite DAL／core 與工廠：CTest **19/19 通過，18.46 秒**，PG 明確關閉。此快照早於後續 Registry／統一 GameStore 修改，不能套用到正在開發的版本。
- Windows 真 PostgreSQL：原契約測試 **44/0**；新增 `pg_world_adversarial_tests` **235 項檢查、5 項案例及自有 schema 清理通過**。兩項 CTest **2/2，6.41 秒**（adversarial 3.95 秒、contract 2.42 秒），已設定連線並實際執行，沒有 skip。
- PG 對抗案例涵蓋真雙執行緒獨立連線拾取／重開重播、晚期觸發器失敗的擊殺與拾取全回滾、慢交易跨 TTL 拒寫、僅終止測試自身 backend 的重連／冪等重試，以及觀察特定 worker 真正等待 row lock 後跨 TTL 接管。觸發器另用不隨 rollback 還原的 sequence 證明注入確實執行。這不等於 PG 叢集或跨 PC failover 驗收。
- `PgWorldStore::LockRegion` 已由 Claude 修為取得 row lock 後另查 DB clock；上述實測採修正後版本。這次成功取代關機前「資料庫已停止、連線被拒」的未成功驗證紀錄。
- RegistrySession 新增相同 frame／RequestId 下 owner／TTL／proof／撤權改變的回歸，**1314 項 mock 檢查通過**。Windows `/W4 /WX` 與 Linux 嚴格建置成功；與工廠選定 CTest 分別 **2/2，1.31 秒**及 **2/2，0.01 秒**。只證明 session 每次呼叫 provider 及處理當次結果，不證明持久 Registry 正確性。
- Factory 修正後另經 Linux ASan／UBSan **28/0，1/1，0.04 秒**。URI 日誌遮罩的後續修正尚待 owner 交付與重跑。
- 新 `RegistryConnection` 透過真 loopback mTLS 將 NodeChannel 接入 RegistrySession：Windows `/W4 /WX` 建置及 CTest **1/1，3.43 秒**，Linux 根 CMake 嚴格建置及 CTest **1/1，0.20 秒**。12 個連線場景含配額、撤權、ACL／身分拒絕、錯誤格式、例外重試與 timeout；provider 為 mock，沒有持久 Registry／HA 結論。

以下保留各歷史快照的驗證，數量不與上列相加。

| 驗證 | 實測結果 | 範圍及限制 |
| --- | --- | --- |
| 原始 Visual Studio solution，Debug/x64，`PlatformToolset=v145` | Server、Client 均成功 | 已安裝 VS18；預設 v143 整合缺失。此結果為持久化串接前的基線 |
| Linux 根 CMake + CTest | 4/4 通過，0.33 秒 | 封包／資源規則、道具、移動、持久化 DAL 與有界 worker；OpenSSL 後端。完整 socket server 尚需 Windows |
| Windows CMake | 無 GUI server、SQLite、CNG DAL、有界 worker 可編譯 | 已涵蓋帳號與角色持久化核心串接；公會新變更另待驗收 |
| Windows CTest 三組規則 | 3/3 通過 | 封包與資源限制、道具一致性、伺服器時間移動預算 |
| Windows `network_lifecycle` CTest | 1/1 通過，1.54 秒 | 真實動態 port：初始化失敗／重試、獨占綁定、Winsock 引用平衡、回呼執行緒、重複關閉與重新啟動 |
| Windows 完整 CTest | **5/5 通過，2.93 秒** | 含最新持久化 worker/DAL。先前退出碼 3 為測試從兩個不同字串常值建立指標範圍的錯誤；改為同一來源後已修復並重跑 |
| Windows 正式建置入口＋完整 TCP CTest | **9/9 通過，39.60 秒，批次檔退出 0** | `build_server.bat`；啟用 `MMO_ENABLE_TCP_TESTS`。含 native 4 組、DAL/worker、公會等 4 組真 TCP。P0＋公會持久化的整合基線 |
| 原型帳號處理器下真實 TCP smoke | 14/14 通過 | 拆包、黏包、異常封包、雙玩家入場／移動、自身修正、登出後不處理尾隨封包、重新連線；自建 server 已結束 |
| 真帳號新版 TCP smoke | **14/14 通過** | 使用預設 600000 次 KDF、隔離暫存 DB、本機 19001；已清理自建程序 |
| 帳號／角色跨程序重啟 smoke | **全部通過** | 預設 600000 次 KDF；錯誤帳密、重複帳號／同時登入、跨帳號角色拒絕、登出重連與完整程序重啟後的名稱／原職業／位置還原。先前移動失敗修正為出生安全區及按時間推進怪物 AI，未降低 KDF |
| 故障恢復與線上正常關服 smoke | **3 項全部通過** | 真 SQLite trigger 拒絕 UPDATE；驗證失敗回滾、阻擋舊資料重載、解除故障後保留快照重試；線上 socket 不登出直接 Ctrl+Break，退出 0、DB 寫入最新位置，重啟還原。沒有跳過或以強制結束替代正常關服 |
| 公會客戶端狀態更新 | Windows 原生編譯通過 | 選角還原公會快照、成員更新／離會與非同步 UI 刷新；GUI 實際操作與新公會伺服器連線驗收另待 |
| 公會真實 TCP／資料庫驗證 | **6 項全部通過** | 固定成本 1000、金幣不足與同名建立失敗不改 DB 金幣、加入／重複加入／離開、聊天隔離、完整重啟還原、會長退出解散及客戶端清除 |

## 可重跑入口

### Asio 與 AOI 最新補充（2026-12-05）

Windows `build-asio-win` Debug：完整 CTest **11/11 通過，38.30 秒**，含 Asio 原生 transport、legacy lifecycle、三組規則、四組真 TCP、DAL/worker 與 core。Linux Asio 完整 server 的前一穩定快照 **10/10 通過，18.03 秒**；後續 batching/map-context 版本另完成建置與下列 AOI／負載驗證，沒有把不同快照的結果視為同一次測試。

Linux `aoi_smoke.py --spawn /tmp/mmogame-asio/MMOGameServer --map-size 1024`：**7 項通過**。驗證遠距不可見、雙向 ENTER、離開 LEAVE、離開後無幽靈移動、只有觀察者移動也會發現靜止目標，以及登出清除。此測試只驗證玩家 AOI；尚非跨節點或全類型物件同步。

擁擠安全區、128 名已登入玩家、各 20 Hz 移動、3 秒、Linux Debug 同機負載器：新版 batching 快照 `8e59e62c…` 的 server tick p99 **17.924 ms**，1 次 overrun；觀察者端延遲 p99 **83.227 ms**，負載器 event-loop lag p99 **58.192 ms**。最後所有位置一致、離線幽靈移除、零錯誤；中間移動樣本覆蓋率 96.159%，不能解讀為保證每個輸入逐一廣播或封包遺失率。前版 tick p99 41.570 ms、19 次 overrun；但新版端到端延遲較差且負載器明顯落後，因此不能宣稱整體延遲改善。原始結果在忽略追蹤的 `build-reports/asio-linux-world-128-postbatch.json`，包含完整 binary hash、環境、指標與測試限制。

這是短時移動同步測量，沒有怪物戰鬥、跨 PC、HA、正式登入吞吐或千人容量保證。資料庫只在負載 fixture 降低 KDF 成本；正式帳號回歸仍使用預設 600000 次。

新增的 portable 副本排序與負載選點基礎已接入根 CMake：Linux 兩項 CTest **2/2 通過，0.01 秒**；Windows Debug 以 `/W4 /WX` 建置並 **2/2 通過，2.16 秒**。副本測試包含完整 snapshot、事件缺口、衝突重送、epoch／generation／version 倒退、拾取結果與移除後 watermark；選點測試包含飽和、過期心跳、身分衝突、無效浮點值及 720 種輸入排列。這些模組尚未連接遊戲流程、資料交易或服務網路，不能視作跨節點拾取競爭與 HA 驗收。

副本生命週期後續補強至 **93 項檢查**：同世代死亡怪物與已拾取物品不能靠增加版本恢復，須增加 generation。更新後 Linux 測試通過；Windows `/W4 /WX` 重建及該項 CTest 通過（0.84 秒）。

Claude 的 SQLite `WorldStore` schema v3 另經 Codex 獨立建置測試：Linux `world_store_tests` **1/1 通過，0.62 秒**，Windows `/W4 /WX` **1/1 通過，1.07 秒**。涵蓋資料庫時鐘租約、舊 epoch fencing、RequestId 完整內容比對、一次擊殺獎勵與拾取、重播與 tombstone。此項的兩個連線仍是順序呼叫。

新增獨立 `world_store_adversarial_tests`，**108 項檢查通過**：真正雙執行緒／雙連線競爭僅一次拾取、輸家刷新序號仍無法領物、資料庫重開後同請求不增發；晚期 trigger 拒絕造成的擊殺／拾取交易全回滾（含 request log、sequence）；解除故障後原 RequestId 可成功重試；非怪物不可領擊殺獎勵、容量外堆疊拒絕；200 ms 慢 UDF 讓交易跨越 150 ms 租約，末端檢查回覆 ExpiredLease 並回滾，新主才可接管。Windows 與 Linux 都通過。這是共用 SQLite 檔案的單機交易驗證，不是跨 PC 資料庫 HA。

48-byte 服務 envelope 的獨立測試亦已通過兩平台嚴格建置，涵蓋 LE golden bytes、所有切分點、最大 1 MiB frame、單批 30000 frames、錯誤長度／身分欄位、回呼拒絕／例外與截斷 EOF。編解碼尚未接 socket，也不提供節點認證。

目前整合上述模組與角色 data_version 防舊快照覆寫後，Linux Asio 完整 CTest **15/15 通過，17.16 秒**，Windows Asio 完整 CTest **16/16 通過，37.42 秒**（多一組 Windows legacy lifecycle）。角色線上 stale reload、分散式角色租約、PostgreSQL 後端、服務連線與世界權威接管尚未完成；不能當成已完成世界 HA。

Linux：

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Windows：`build_server.bat` 使用 `vswhere` 找到 Visual Studio 內建 CMake，輸出於 `build-cmake-win`。使用此機的新版 CMake，因系統舊版 CMake 不認得 VS18 generator。

```text
python tests/server_smoke.py --spawn build-cmake-win/Debug/MMOGameServer.exe --port 19001
python tests/persistence_smoke.py --spawn build-cmake-win/Debug/MMOGameServer.exe --port 19002
python tests/durability_smoke.py --spawn build-cmake-win/Debug/MMOGameServer.exe
python tests/guild_smoke.py --spawn build-cmake-win/Debug/MMOGameServer.exe
```

完整 Windows CTest 需先以 `-DMMO_ENABLE_TCP_TESTS=ON` 設定 CMake，並指定可執行的 `Python3_EXECUTABLE`。四組 TCP 測試由 CTest 序列執行，共用專用本機 port 19001，遇到既有 listener 不會接管。

上述新版 smoke 均已執行；結果分列於上表。測試只清理自己啟動的程序與暫存資料，遇到既有 listener 會拒絕接管。

## 可靠性修正與限制

- 已修正登出後保留版本化快照至成功確認，失敗重試，舊 ACK 不清除新快照；上述真實故障測試通過。
- 關服持續失敗會嘗試隔離快照檔並以非零狀態退出；此持續故障／手動恢復支線尚待獨立驗收，不等於斷電恢復保證。
- Windows 主控台關閉事件已加入有時限的保存等候；目前實測的是 Ctrl+Break，尚未測視窗關閉、登出或系統關機事件。
- 非同步回覆已加入連線存活檢查；延遲登入回覆與同一 tick 斷線的專項壓力驗證尚待。

## 未驗證範圍

千人負載／長時間運行、GUI 真實操作、地形碰撞、怪物／物品完整 AOI、跨節點共用世界、HA／PostgreSQL failover、跨 PC 聊天、副本／交易、公會邀請／踢人／完整離線名單，以及任何指定原版 Dekaron 客戶端的相容性，均未完成驗收。版本庫已初始化，目前未建立提交或推送。
