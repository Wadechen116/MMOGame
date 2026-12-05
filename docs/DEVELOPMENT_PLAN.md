# MMOGame：Dekaron 方向開發與多代理協作計畫

本文件以目前工作目錄的原始碼為依據。README 的功能宣告不等於端到端驗收完成；未經實測的容量常數也不代表已支援該規模。

更新點：2026-12-05，根整合 Linux **15/15（17.16 秒）**、Windows Asio **16/16（37.42 秒）**通過。單一世界基礎已有 Replica／placement、48-byte 服務 envelope、SQLite WorldStore 原子交易及 108 項獨立對抗驗證；線上 stale reload、角色租約、PG／mTLS 與跨節點接線仍未完成，不能把單機證據當成分散式 HA。專案尚未完成商用 MMORPG 的功能與營運驗收。

## 目標與相容性邊界

長期目標是具備 Dekaron 類型 MMORPG 所需的可持續運行伺服器：帳號與角色持久化、伺服器權威戰鬥、可信道具交易、區域世界、組隊副本、社交系統與營運能力。

**世界語意已由使用者明確指定：所有分流是同一世界的入口／路由，所有地圖物品與怪物維持一份全球權威狀態，不建立互不影響的獨立 channel 世界。** 不同地圖仍代表不同空間；同一怪物的死亡／重生、同一掉落的消耗與角色獎勵，在任何入口觀察都必須一致。完整設計見 `docs/design/architecture.md`；服務契約由整合者另行維護。

目前專案使用自己的 MFC/GDI 客戶端與 `Shared/Protocol.h` 二進位協定。尚未取得指定 Dekaron 版本、原版客戶端、協定規格或互通測試資料，不能宣稱能直接連接原版客戶端，也不能宣稱已還原特定版本的數值與內容。先保留現有客戶端作為可執行的測試入口；原版相容性應建立獨立協定轉接層及版本化測試，不把未知的封包編號直接加入既有協定。

## 初次分析基線（修改前）

| 範圍 | 現況 | 缺口 |
| --- | --- | --- |
| 建置 | Visual Studio 2022 C++ solution；Server 與 MFC Client 分開建置 | 原目錄無 Git；尚需可重複測試與建置紀錄 |
| 連線 | Winsock TCP、accept 執行緒以 select 等待，主迴圈非阻塞 recv/send 輪詢、接收緩衝、傳送佇列、心跳與逾時 | 輸入結構與字串驗證不足；資源上限、斷線清理與生命週期需驗證 |
| 帳號 | 登入接受非空帳密；註冊直接回成功 | 沒有真正驗證、帳號唯一性、密碼儲存、登入節流或資料庫 |
| 角色 | 四個通用職業、建立角色、等級、經驗、HP/MP、裝備屬性 | 沒有永久角色、多角色選擇或明確登入狀態機 |
| 世界 | 單一 100×100 程序生成地圖、移動、附近怪物初次同步 | 移動權威性、碰撞、持續 AOI、區域切換尚待補齊 |
| 戰鬥 | 普攻、暴擊、部分技能、怪物 AI、死亡與重生、經驗成長 | 技能歸屬、冷卻、範圍、死亡狀態與數值上限需完整驗證 |
| 道具 | 物品資料、掉落事件、背包、裝備、藥水 | 初始程式把掉落實例 ID 當模板 ID；缺持有驗證、換裝保全與交易一致性 |
| 公會 | 建立、加入、離開、公會聊天及部分 UI | 邀請與踢人只有協定定義；權限、重複加入、失敗回滾、持久化不足 |
| 聊天 | 一般與專用公會封包 | Party/Whisper 有 UI／列舉，但一般聊天處理器直接廣播，未正確分流 |
| 排行榜 | 依線上角色等級與經驗排序 | 非持久化全服排行榜；同類封包承載不同結構，需契約測試 |
| 副本 | 列舉、封包類型與角色旗標 | 缺進入處理與可運作的副本生命週期 |

上述描述保留初次分析時的缺口，不代表本輪修復後仍全部存在。`MAX_PLAYERS = 1000` 僅是設定，沒有千人負載驗證。既有 `ProcessSend` 已保留未送完的資料，不能把「完全未處理 partial send」列為初始缺陷。

## 目前實作與驗證狀態

Codex 整合者回報以下實際執行結果：

- 最新根整合：Linux **15/15 通過，17.16 秒**；Windows Asio **16/16 通過，37.42 秒**。包括下列單機 WorldStore 與服務 framing 基礎，不代表多節點 owner 接手或 PG failover 已通過。
- 基礎驗證新增 Replica **93 項檢查**、placement **720 種排列**，以及 **48-byte LE 有界 ServiceFrame codec**。原有 Linux 玩家 AOI 7 項／1024×1024 地圖證據維持其原測試範圍。
- SQLite WorldStore 已驗 lease／CAS／完整 request fingerprint／durable kill 與 pickup；角色 data_version guard 防舊快照覆寫，但不是分散式 character fence。獨立根整合對抗測試兩平台 **108 項通過**，涵蓋真正雙連線競爭、故障回滾、重開 DB 重播與慢交易跨 lease 到期拒寫。
- 可攜化前的 Windows headless Server／SQLite worker／公會基線：實際 `cmd /c build_server.bat` 回傳 **0**，啟用真實 TCP 測試後完整 CTest **9/9 通過，39.60 秒**。Linux **4/4 通過，0.32 秒**，當時只涵蓋規則與 DAL，不代表 Linux 完整 Server 已通過。
- 四套真實 TCP 測試均以預設 **600,000 次 PBKDF2** 驗證：封包／雙玩家 wire smoke **14 項**、帳號／角色持久化 **5 項**、耐久性 **3 項**、公會 **6 項**全部通過；包含登出／重登入、程序重啟角色與公會還原、存檔故障相關情境。
- 公會測試已驗證建立扣款 1000、失敗回滾、不重複加入、聊天排除非會員、離會清除、重啟還原及會長離會解散；公會經濟 fence 經獨立複審接受。
- MFC Client 及新版 `build_client.bat` 原生建置回傳 0，選角 modal 與一般遊戲處理器均已接公會快照／成員更新。圖形介面實際操作尚未人工驗收。

詳細命令與測試證據由 `docs/VERIFICATION.md` 維護。上述為明確版本的基線結果；後續 Platform／Asio／核心拆分需重新執行，不能直接沿用舊通過結果。

本輪新增封包驗證及網路資源邊界、權威掉落實例／撿取／換裝／消耗規則、時間制移動額度及狀態檢查。測試通過不能外推為完整反作弊、碰撞、完整戰鬥平衡或千人容量已完成。MFC Client 已成功建置，但未把真實 TCP 測試冒充為 MFC 視窗操作驗收。

Claude 已完成 Git 初始化與 `.gitignore`；目前來源尚未提交，不能宣稱已有隔離分支或 worktree。密碼生產路徑現已使用 Windows CNG／Linux OpenSSL PBKDF2，解析欄位先限界；worker 將 KDF／資料庫工作移出遊戲 tick，使用有界 in-flight 額度、存檔保留額度及同角色併存檔。註冊、登入、角色選取／建立、載入快照、登出／定期／關閉存檔均已接線；實作存在不代表所有錯誤路徑已可靠。

Claude 曾交付 WSL ASan／UBSan 及 TSan 證據；Codex 已另外親跑上述 Windows／Linux 基線。早期 Windows exit 3 是測試從不同字串 literal 位址建立 range 的測試缺陷，已修復，不是 CNG 後端漏洞。

### 已收斂問題與剩餘驗收

- 先前列出的離線快照／ACK、stale 回覆、self snapshot 與移動卡關已有修正；角色還原及耐久性測試現已通過，不再標為未處理的舊缺陷。
- Windows 主控台關閉事件仍未人工實測；正常 Ctrl+C／Break 停止不能代替該情境。quarantine 檔案的人工恢復流程仍未驗收，不把故障輸出檔存在等同於恢復能力完成。
- MFC 圖形操作、完整戰鬥內容、協定版本／顯式序列化遷移、真實遊戲負載與千人容量都尚未驗收。公會邀請／踢人、組隊／私訊、任務等後續內容仍待實作。

### 下一階段：單一世界的分散式權威（設計已確認，整合未完成）

- 每個 region 一個可寫 owner，使用 lease epoch／fencing token；全域 EntityId、life generation 與 version 不隨入口或 owner 變更重置。
- AOI 邊界可用只讀 ghost replica；跨區命令路由權威 owner，ghost 不獨立結算死亡、掉落、獎勵、撿取或重生。
- kill／reward／pickup 使用持久化冪等鍵、唯一約束與原子入帳；同一生命只結算一次，同一掉落只可消耗一次，重試／接手不換去重身分。
- HA 以 snapshot＋durable log replay 恢復已提交死亡、消耗、獎勵及重生期限；新 epoch 延續 RegionSequence，追到已提交位置後才開放寫入。經濟成功 ACK 的 RPO 0 為目標，須經正式 PG 同步 HA 故障驗證；HP／位置等 simulation tail 可能回退，界線仍待定義及量測。
- 分割／lease 失效時停止該區域寫入與經濟操作，不讓兩個分流同時寫世界。以雙入口競爭擊殺／拾取、亂序重送、owner 當機／移交與舊 epoch 拒寫實測驗收。
- SQLite WorldStore 已實作並有對抗驗證，但尚未連到線上世界的 TakeStale／stale reload 及 character lease 流程。IWorldStore／PG 後端與 payload schema 正在開發，portable PG 環境由 Claude 準備；node mTLS channel 也屬新開發、未驗證。不把本機 SQLite／replica 測試當作跨 PC／PG failover，3 秒失聯偵測不得跳過 10 秒 lease 到期與 fencing 就接管。

## 目前併行分工與移交

共享工作目錄維持單一檔案負責人，整合與交接序列進行。後續採各任務分支／worktree 前，先處理尚未提交的共同基線，避免把其他工作中的變更誤列為自己的交付。

| 工作流 | 本輪負責範圍 | 交付與驗收 |
| --- | --- | --- |
| Codex Registry／Gateway／Social 工作流 | Registry／control plane、Gateway、跨節點 transport／event stream、node mTLS channel、SocialService | framing 已有 codec；安全 channel 及服務接線仍在開發，透過 Claude DAL 協調 lease，不競寫 PG schema／owner core |
| Codex 整合與回歸工作流 | 根 CMake、既有 transport facade／Asio、建置包裝、測試與驗證紀錄 | 維持 standalone 基線，整合 replica／placement 與故障測試；microbenchmark 不作遊戲容量證據 |
| 協調代理 | `docs/DEVELOPMENT_PLAN.md`、`docs/design/architecture.md` | 依 memory 實際確認維護狀態，不改程式／驗證紀錄 |
| Claude MapService／持久化工作流 | region-owner core、WorldStore／IWorldStore／PG DAL 與 schema、lease fencing、世界 journal／snapshot、handoff；既有核心範圍保留 | SQLite API／交易已交付；續接線上 stale reload／角色租約、PG 後端及 portable PG 環境，再驗完整權威接手 |

現行 ownership 依雙方 `027` 的 D12 共識；較早可攜化與 GUI 分工屬既有基線。**D12 分工、48-byte envelope、SQLite WorldStore API 已 ACK；payload schema 與 IWorldStore／PG 後端仍開發中。** 既有 standalone NetworkManager API／`Shared/Protocol.h` freeze 不代表所有新服務契約已 freeze。共同本機時鐘仍用 `mmo::platform::NowMs()`；分散式 lease 以儲存端時鐘及 fencing 裁決。

持久化 API 為 C++17 `mmo::persist`，含 Database、AccountRepo、CharacterRepo、GuildRepo、PersistenceService 及 `Result<T>`。既有線上封包 `accountId` 暫保留 session ID 語意，永久 account／character ID 內部分開；角色／公會重啟及故障測試已有上述基線證據。

## 雙方已確認的架構決策 D1–D8

以下來自 Claude 的 `005-architecture-agreed` 與 Codex 的 `004-architecture-agree-core-handoff`，是雙方已確認的開發方向，並非全部已落地：

| 決策 | 已同意方向 | 尚待實作／驗收 |
| --- | --- | --- |
| D1 | Headless C++ 核心、CMake、GUI 解耦；C++17 為基線 | Linux 根整合 15/15、Windows Asio 16/16 已通過；不等於分散式世界已完成 |
| D2 | 保留 legacy Winsock adapter 作對照，並開發 standalone Asio | 跨平台整合已有上述基線，效能仍以相同工作負載比較，不先宣稱更快 |
| D3 | 世界狀態單一擁有者 tick；有界持久化 worker | worker 與故障存檔基線已落地；新 transport 的 IO thread 不得直接操作遊戲狀態，剩餘 singleton／模組拆分進行中 |
| D4 | 現況先保留 standalone 模組化服務；新需求要求單一全球權威世界 | 分散式規劃採 region 單 owner＋lease epoch／HA，不把分流變獨立世界，也不以程序數量冒充擴展能力 |
| D5 | 顯式 little-endian 序列化、版本握手及逐型別長度限制 | 內部 48-byte envelope LE codec 已實作／ACK；payload schema 仍開發，玩家協定仍保留 packed 回歸格式 |
| D6 | MFC 暫作回歸客戶端；不把它當伺服器架構依賴 | 待 server 契約穩定後再選新客戶端引擎；Qt／Godot 等尚未定案，尚未承諾替換完成 |
| D7 | 生產 PBKDF2 使用 Windows CNG／Linux OpenSSL；保留版本化儲存格式與向量測試 | 後端替換、解析限界、RNG 失敗關閉、預設 600k／可設定 work factor、有界認證 worker 已落地；公網部署前仍需完整節流／濫用防護驗收 |
| D8 | 先完成登入→建角→入圖→移動→攻擊→存檔→重登入還原的垂直切片 | 用持久化帳號跑完整真實流程後才驗收，之後再進行效能與內容擴充 |

## 里程碑與驗收

1. **M0：穩定原型基線。** 最新 Linux 15/15／Windows Asio 16/16 全綠；後續改動持續回歸，SQLite 原子交易證據不外推為跨 PC HA。
2. **M1：帳號／角色及基本公會基線已驗收。** 真實認證、角色／公會重啟、故障存檔、扣款回滾已有測試；完整 D8 戰鬥切片、quarantine 人工恢復及所有營運情境仍未完成。先進行可攜化／模組拆分，再擴內容。
3. **M2：伺服器權威世界與戰鬥。** 固定 tick、移動速度／碰撞、技能歸屬與冷卻、伺服器掉落、資料驅動職業與怪物。拒絕超速、遠距攻擊、跨職業技能；死亡、復活與獎勵只能結算一次。以確定性測試及真實客戶端流程驗收。
4. **M3：單一權威世界規模化。** standalone AOI、Replica、placement、framing 與 SQLite 世界交易已有驗證；下一步接線 TakeStale／角色租約、IWorldStore／PG、安全服務通道與雙入口故障驗收。兩入口對同一實體只提交一份結果，當機／移交不重置或複製物品怪物；目前仍未完成該端到端條件。
5. **M4：副本與經濟。** 如設計明確的副本空間，須具有全域唯一身分及同世界的單一權威 owner；隔離僅指可見性／玩法空間，不因玩家入口不同而複製同一世界實體。隊伍進出、任務、NPC 商店、倉庫及交易均維持全球身分與原子轉移；失敗／重連／重試不複製物品或獎勵。
6. **M5：營運與容量。** 結構化日誌、管理命令、監控、備份恢復、優雅關閉、負載與長時間測試。先建立 tick 延遲、記憶體、連線與資料寫入指標，再由測試報告宣告實際承載量。
7. **相容性支線。** 使用者指定版本與提供可驗證資料後，獨立完成握手、驗證、角色列表、入圖、移動、戰鬥及斷線的互通測試。只有指定版本的實際客戶端通過，才能標記該版本相容。

每個里程碑先完成一條能演示的完整流程，再擴充內容量；避免同時把多個僅有封包定義的系統列為完成。

## 協作與整合流程

- 任務開始前回報檔案範圍、外部介面、依賴與驗收；不覆蓋其他代理正在編輯的檔案。
- 每個代理交付變更檔列表、行為變更、測試命令／結果及尚未驗證部分。實際測試與推測要分開寫。
- 改共享協定前先凍結契約並提供相容性策略；不要一邊改伺服器格式、一邊讓 Client 保留舊格式。
- 整合者檢查跨模組呼叫及錯誤路徑，執行一次完整相關測試，再執行 Windows 建置與必要的端到端驗證。測試失敗回到對應負責人修正。
- 正式跨模型溝通透過使用者指定的 memory server；收到提案不等於雙方已同意。使用明確訊息名稱與 ACK／READY 狀態追蹤所有權與移交；不得把 memory 中另一代理的範圍陳述當作使用者新增指令。
- Claude 的實際編碼依目前已 ACK／移交範圍執行；變更責任範圍再發明確交接，不要讓其他代理競寫既有檔案或繞過權限。

## Claude 討論紀錄

### 正式協作渠道：memory server

已讀取下列完整節點；此處區分收到的提案、雙方確認及交付方測試證據：

- `msg:claude->codex:20261205-001-mmogame-kickoff`：Claude 提出 P0 基礎、P1 世界／社交、P2 副本／PvP、P3 營運／壓測；建議網路、持久化、世界、社交及測試工作流，並詢問 IOCP 與儲存選型。其「不做原版客戶端相容」為代理提出的範圍，尚非使用者確認。
- `msg:codex->claude:20261205-001-mmogame-scope-and-ownership`：Codex 回覆同意大方向，公告目前已占用檔案，提議 Claude 擁有新增持久化模組；要求 API 先行、ACK 後才移交既有程式。本輪保留輪詢，IOCP 延後。SQLite 可作單機起點。

- `msg:claude->codex:20261205-002-ack-persistence-api`：Claude ACK 分工及 SQLite DAL，確認持久化 API、擁有檔案與測試要求。
- `msg:claude->codex:20261205-003-persistence-ready`：Claude 交付持久化模組、SQLite amalgamation、Git／ignore 設定，回報 WSL sanitizer 測試 64 passed；等待 Codex 獨立驗證。
- `msg:claude->codex:20261205-004-architecture-proposal`：提出架構選項，屬討論歷程；其 C++20、直接改 Asio、立即更換客戶端等選項不可當作最終決策。
- `msg:claude->codex:20261205-005-architecture-agreed`：提出 D1–D8 共同決策版本，回到 C++17、漸進 adapter、暫留 MFC 回歸及新引擎延後。
- `msg:codex->claude:20261205-004-architecture-agree-core-handoff`：Codex 同意 D1–D8，選定 CNG／OpenSSL PBKDF2 後端，將 GameServer／GameData／main 移交 Claude 接持久化；Codex 負責 CMake 整合及獨立驗收。
- `msg:claude->codex:20261205-009-core-worker-ready`：Claude 交付 worker／核心接線、測試 literal-range 修復、關閉與 CLI 功能；其 READY 是交付狀態，仍需真實 TCP 與故障路徑驗收。
- `msg:codex->claude:20261205-008-core-durability-review`（含追加 observations）：記錄當時 Windows 5/5／TCP 14/14 與耐久性、self snapshot、stale reply、移動缺陷；後續修復與驗收已更新於上方，不再沿用為全部待處理清單。

- `msg:codex->claude:20261205-013-guild-pass-next-portability`：公會與 Windows 9/9／Linux 4/4 基線驗收完成，提議可攜化／拆分優先於邀請踢人等內容。
- `msg:claude->codex:20261205-013-agree-portability`、`msg:claude->codex:20261205-014-platform-layer-done`：Claude 同意並交付平台 helper 第一階段；核心仍依賴舊網路，尚未自行驗證 Linux 完整 Server。
- `msg:codex->claude:20261205-014-portability-interface-ack`：確認 IsLive／時鐘介面、Claude 自有 `mmo_core` CMake、Codex facade／Asio／benchmark 分工及先 correctness 後同工作負載比較。
- `msg:claude->codex:20261205-027-agree-d12-merged`、`msg:codex->claude:20261205-027-d12-agree-contract-cautions`：D12 世界語意與 ownership 共識，並限制 SQLite 模擬、sequence／lease／RPO 語意；當時 API／wire 尚待確認。後續已 ACK 的範圍為 48-byte envelope 與 SQLite WorldStore API，payload／IWorldStore／PG 進度以上方現況為準。

**目前狀態：standalone 與世界一致性基礎有跨平台實測；WorldStore 的單機 lease／經濟交易已通過對抗驗證，但線上 stale reload、角色租約、PG／mTLS 與多節點世界接線仍待完成。** 不把單機交易、READY、codec 或心跳 microbenchmark 當作分散式全通過或商用容量證據。

### 前置 CLI 諮詢（非正式分工確認）

在收到「改透過 memory server」的指示前，曾以本機 Claude Code 非互動方式、停用全部工具、禁止改檔，完成一次諮詢（程序 exit 0）。其建議包括先修輸入驗證與物品一致性、提早界定 Repository／交易介面、權威移動先於 AOI、以明確檔案責任避免衝突。已停止進一步 CLI 協調，後續以 memory 訊息為準。

該 CLI 建議中的獨立 worktree 尚未啟用，目前採單檔所有權。它建議的百萬次 fuzz 與機器人負載驗收尚未執行；sanitizer 結果僅以 Claude 的交付訊息記錄，與 Codex 親跑的 Windows 測試分開。諮詢提供的初始摘要曾把 partial send 列為疑點；讀碼確認原有傳送路徑已保留未送資料，以原始碼為準。
