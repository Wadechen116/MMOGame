# 單一權威世界與模組架構

2026-12-05，依使用者最新要求：**所有分流、所有地圖共享同一個權威世界，物品與怪物不能因登入不同分流而複製成獨立狀態。** 分流是入口／路由與負載分配，不是各自生成一套世界的 channel。地圖可有不同空間，但同一實體的身分、存活、掉落與消耗只有一份權威結果。

目前已實作 standalone 核心、Asio、SQLite worker／WorldStore、AOI 與服務 framing 基礎；最新根整合 Linux **15/15 通過（17.16 秒）**、Windows Asio **16/16 通過（37.42 秒）**。單機 lease／CAS／冪等交易有實測，多節點 ownership、線上 stale reload、角色租約與 HA 尚未整合，不能據此宣稱分散式單一世界已完成。

```mermaid
flowchart LR
    Client["MFC 回歸客戶端／Python 真 TCP 測試"] --> Facade["NetworkManager facade"]
    Facade --> Legacy["legacy Winsock adapter\nWindows 對照基線"]
    Facade --> Asio["Asio 1.38.2 adapter"]
    Legacy --> Tick["遊戲執行緒 Update callbacks"]
    Asio -- "有界事件佇列" --> Tick
    Tick --> Core["mmo_core\nWorld／Players／GuildCache\nAuthBridge／Handlers／GameServer"]
    Core --> Platform["Platform clock／sleep／text helpers"]
    Core --> Worker["有界 PersistenceService worker"]
    Worker --> DAL["SQLite DAL＋CNG／OpenSSL PBKDF2"]
    DAL --> DB[("SQLite")]
```

目前核心維持 C++17、單一遊戲狀態擁有者與單一可部署服務。傳輸 IO 執行緒僅處理 socket／有界事件，遊戲 callback 由 `Update()` 在遊戲執行緒分派；持久化及 KDF 在 worker 執行，不能阻塞 tick。拆分先保持 API 與既有 wire format，不同時重寫協定。

## 已驗證基礎與尚未接線範圍

| 基礎模組 | 實測能力與界線 |
| --- | --- |
| ReplicaState／placement | 副本 93 項檢查；選點包含 720 種輸入排列。屬本機狀態／策略驗證，未提供權威接管服務。 |
| ServiceFrame | 已 ACK 的 48-byte 顯式 little-endian envelope、有界 codec，最大 frame 1 MiB；兩平台驗證拆包、錯誤欄位及 EOF。不是節點認證，也尚未接服務 socket。 |
| SQLite WorldStore | 已 ACK 的 API 實作資料庫時鐘 lease／fencing、CAS、完整 request fingerprint、durable kill／pickup，以及角色 data_version 防舊快照覆寫。角色版本 guard **不是分散式 character lease／fence**，線上 stale reload 還待接。 |
| 獨立對抗測試 | Codex 親跑兩平台 108 項檢查：真正雙連線競爭拾取、故障全回滾、重開 DB 重播、慢交易跨 lease 到期拒寫。使用同機 SQLite，不是跨 PC／PG HA。 |

IWorldStore 抽象／PG 後端及各 message payload schema 仍在開發；portable PG 環境由 Claude 準備，尚無 PG failover 驗收。node mTLS channel 新工作流也仍在開發、未驗證，不能把 envelope 的 sourceNode／sourceBoot 宣告當成已認證節點。

## 單一世界目標契約（分散式整合待完成）

| 面向 | 必須維持的不變量 |
| --- | --- |
| Region owner／lease epoch | 每個 region 同時只有一個可寫 owner；由協調層授予具期限 lease 與單調遞增 epoch。命令與持久化寫入攜帶 fencing token，儲存端拒絕過期 owner，不只靠本機判斷 lease 尚在。多個入口都路由到同一 owner。 |
| 全球實體身分 | 實體使用全域 EntityId；每次生命／重生另有 life generation，狀態另有單調 version。傷害、死亡、掉落、撿取都明確指向該生命及版本；舊封包不能作用在同 ID 的下一次重生。MapId／region／owner 可變，不得以新 node 的本機流水號重建身分。 |
| AOI／ghost replicas | 非 owner 的區域可保存只讀 ghost，用於邊界可見與 AOI 傳播；帶 entity generation／version，拒絕倒退更新。ghost 不獨立跑獎勵、掉落、拾取或重生；跨區攻擊須轉送 owner 裁決，只有已提交結果可對外生效。 |
| Durable kill／reward／pickup | 怪物死亡、掉落產生與獎勵記帳具有持久化冪等鍵及原子提交邊界，durable commit 後才對外確認成功。kill 以 EntityId＋life generation 唯一；獎勵以 kill event＋收件角色＋獎勵種類去重；掉落實例全球唯一，消耗狀態與背包入帳原子變更。重試 operation ID 保持穩定，不因 lease epoch 改變而得到第二份獎勵。 |
| HA replay | snapshot＋有序 durable log 重播已提交 entity、墓碑、掉落消耗、獎勵 ledger 與重生期限，包含已完成 operation 的去重紀錄。新 epoch 延續原 RegionSequence，不從零重設；追到已提交位置後才開放寫入。HP／位置等 simulation tail 的可回退範圍須另定及測量，不能據此承諾所有狀態 RPO 0。重生時間須可跨程序恢復，不直接保存本機 steady_clock 值當全球時間。 |
| 網路分割 | 無法續 lease、確認 owner 或取得 durable commit 時，該 region 停止世界寫入與經濟操作；入口回覆暫不可用，不自行接管或接受離線獎勵。允許短暫不可寫，禁止 split-brain 雙重死亡／掉落／拾取。 |

region 移交須包含快照位置、連續事件序列與未完成冪等操作；舊 owner 被 fencing 後不得繼續提交。對已提交的死亡／掉落／消耗不得因接手而重置；只有權威重生事件產生新 life generation。提案中 3 秒失聯偵測不能取代 10 秒 lease TTL，失聯接管須由儲存層確認舊 lease 到期、完成交易 fencing 並追同步後才 ready。

已確認的經濟結果／擊殺獎勵 **RPO 0 是目標**，須用正式 PostgreSQL 同步 HA 配置及故障驗證證明；simulation RPO 為尚未定界、待量測的事件／快照尾端，不能冒充 0。目前 portable PG 環境仍由 Claude 準備，不能視為後端已可部署；SQLite WorldStore 的 lease／CAS／原子經濟交易證據限於單機契約驗證，不自動提供跨 PC 交易或 HA。

分散式驗收至少包含：兩入口同時擊殺只結算一次、競爭撿取只有一個背包入帳、重送／亂序事件不回退版本、提交後 owner 當機重播不重置怪物／複製物品、region 移交保留同一實體身分，以及網路分割後舊 epoch 寫入被拒絕。目前 standalone／AOI 通過結果均不能代替這些測試。服務間格式與責任另由 `docs/design/service-contract.md` 維護。

## 已確認的 D12 分工與 freeze 邊界

Claude `027-agree-d12-merged` 與 Codex `027-d12-agree-contract-cautions` 已確認以下責任。後續 **48-byte envelope 與 SQLite WorldStore API 已 ACK**；message payload schema、IWorldStore／PG 後端仍在開發，不能把基礎 API 確認當作整份 wire／跨後端契約已 freeze。

| 負責人 | D12 責任 |
| --- | --- |
| Claude | MapService／region-owner core、PG schema／DAL、lease fencing、世界 journal／snapshot、ghost publish／replica apply、handoff source／target 與擊殺／拾取交易 |
| Codex | Registry／control plane（透過 Claude DAL）、Gateway、inter-node transport／event stream、SocialService、驗收 harness 與跨平台整合 |

既有 standalone adapter 凍結介面仍包含 `NetworkManager::{Initialize,Update,Shutdown,Broadcast,GetSession}` 與 callback，以及 session 的 ID、QueueSend、Disconnect、MarkAuthenticated、lastHeartbeat、IsLive；其回歸 freeze 與已 ACK envelope／SQLite API 各有明確範圍，未涵蓋尚未定案的 payload／跨後端細節。兩 adapter 使用同一 Platform 時基；Windows GetTickCount64、POSIX steady_clock。legacy 保留可建置，以相同 core、設定與工作負載比較。

傳輸比較保留 legacy 與 Asio 相同 core／工作負載；新 ownership／HA 必須另做故障注入與雙入口一致性驗收。心跳測試只量 RTT／throughput，不能宣稱完整登入、戰鬥、資料庫或千人遊戲容量。benchmark 不預設 Asio 必然勝出。

玩家協定的版本握手／顯式 little-endian 遷移、服務 payload schema、正式新客戶端引擎及分散式服務接線仍待完成；不能因服務 envelope 已有 LE codec 就稱玩家協定已遷移。MFC 保留作回歸入口，伺服器不依賴 MFC。更完整進度與已知界線見 [開發計畫](../DEVELOPMENT_PLAN.md)，實測命令與結果見 [驗證紀錄](../VERIFICATION.md)。
