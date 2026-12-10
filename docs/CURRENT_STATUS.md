# 目前能力與剩餘工作

更新：2026-12-10；Follow驗收基底為 `d761a62`，PartyAuthority STORE驗收快照為 `d65477f1`；Follow與STORE均已回寫工作樹並核對受驗來源雜湊；Codex未提交／推送。
本頁整理目前狀態，不修改 `PROJECT_BLUEPRINT.md` 的歷史階段紀錄。
各測試數字只對應其受驗快照；不能相加成目前提交的完整 server／PG／Qt 聯合驗收。

## 已完成並有指定範圍證據

| 能力 | 目前可確認內容 | 證據與範圍 |
| --- | --- | --- |
| 每人獨立隊員跟隨 | 隊伍選可見同Map存活目標、約1.5停距等待／再跟進，nonleader可用；手動操作／死亡／AOI／離隊／轉圖等取消並顯示原因 | Linux strict ASan／UBSan26,248 checks；Windows完整freshTLS13/13 PASS104.84s、0skip，含Qt Follow27cases及真雙Qt SQLite跟隨／存檔。45來源前後相同，打包v1／v2 cleanPATH smoke通過。`build-reports/follow-20261210-final-manifest.json`；不含尋路／視野外或跨Map跟隨。 |
| 持久掉落物歸屬 | schema13永久角色owner、不可變kill-time eligible、DB絕對30／60秒窗口、pickup授權與唯一consume／fencing同交易；舊ownerless公開 | 獨立Linux ASan／UBSan89/89、Windows PG12/12、P2後SQLite5/5及真TCP12checks通過；分階段快照見`build-reports/ground-owner-20261210-acceptance-status.json`。修正並複驗SQLite CAS SQL錯誤映射；不含金錢分配或跨Map隊伍。 |
| PartyAuthority持久層 | schema14 SQLite／PG、每op同交易rules／generation CAS／durable receipt、session fencing、DB clock、升級、並行與故障恢復 | d65477f1獨立驗收：Windows基線SQLite11/11＋PG12/12，修正後affected2/2（9426／9926checks）；Linux ASan／UBSan91初輪90/1、唯一CLI路徑誤判以同binary定向補驗通過，942tracked source吻合。`build-reports/authstore-20261210-acceptance-status.json`；不含service／wire／GameServer／ticket+presence整合。 |
| PartyAuthority純模組 | generation／membership與session epoch、grant與去重；修正空session cache保留及極值時間溢位 | immutable c9b76d9；Linux strict ASan／UBSan1,560,050 checks與獨立87checks、Windows strict suite1/1通過。僅純模組；已在d761a62合入純模組；schema14 DB store已另行驗收，RPC／lease／跨Map仍待整合。 |
| 同Map隊員HP | Party v2／1046完整與部分狀態、自己與其他成員HP／MaxHP、Snapshot清理、每收件者250ms delta限頻、有界合併、v1隔離；Shield明示未提供 | Qt完整10/10 PASS74.08s、Windows Core7/7 PASS22.91s（Vitals接線7,980 checks）、v1 TCP八階段PASS7.76s；後續僅欄寬修正，另以party29cases與最終打包v1／v2 smoke通過。`build-reports/vitals-20261210-final-manifest.json`。真雙Qt測Full／membership流程；delta／故障／rate採in-process server harness。 |
| 同 Map 七人隊伍 | 可單人成隊、邀請／接受／拒絕、七人上限、踢人、手動轉讓、登出／斷線交接、最後離隊刪除、成員聊天、快取重送與能力協商 | 本方真 TCP 八階段 PASS6.27s；native Core6/6 PASS12.60s；Qt完整10/10 PASS53.88s（含真雙 GameSession，零skip）。`build-reports/party-20261210-final-manifest.json`。同 Map、SQLite／offscreen範圍；不含跨Map、分配或人工遊玩。 |
| Registry 持久後端與服務程序 | SQLite／PG provider、啟動核准、註冊／心跳／Resolve、Registry daemon 與 mmoctl 已存在 | `Server/Services/RegistryBackendFactory.cpp`、`RegistryDaemon.cpp`、`tools/registry_main.cpp`；`VERIFICATION.md` 的 Registry／bootstrap 紀錄。不是多 Registry HA。 |
| 可靠跨 Map 私訊／公會訊息 | SocialStore、常駐 Social、Map bridge／worker／main 注入、持久去重、重連重送及玩家 UI receipt 已接通 | `MapSocialWorker.cpp`、`StoreSocialBackend.cpp`、`Server/main.cpp`；`pg_social_map_process`、`pg_social_qt_process`，見 `VERIFICATION.md` 的 Map Social 節與 `build-reports/map-social-qt-windows-manifest.json`。同機實測。 |
| Gateway 玩家 TLS／多 Map 選路／Qt 自動傳送門 | 玩家 TLS、mTLS 上游、RouteOpen、目的地 allowlist、一次性票據 Claim／Finalize、Qt 自動重連轉圖 | `build-reports/portal-integration-manifest.json`：真 Registry＋PG＋雙 Map＋TLS Gateway＋Qt 指定流程通過；不是任意斷流透明續接或 HA。 |
| 物品視野／聊天範圍／移動積壓 | ItemLeave 1040／重入、Normal 聊天可選 AOI、同時間額度下的移動追趕已實作 | `VERIFICATION.md` 的 2026-12-09 紀錄、Core 對應測試。聊天預設仍為 legacy。 |
| Windows Qt 可選插值 | 預設固定 100ms；opt-in 學習遠端快照 cadence、完整批次取樣、有界 jitter window 與單調 render clock | Qt **8/8，51.86s**；純 timing **7,820** strict ASan／UBSan checks；真 remote 玩家 smoke 學得 cadence、兩角色登出存檔。`build-reports/adaptive-20261209-final-manifest.json`。不是整體畫質／延遲改善保證。 |
| Windows↔WSL NodeChannel probe | 真服務憑證身分與首框 boot 的固定 request／reply；兩平台各 35 項本機檢查、跨 OS 6 組控制符合預期 | `tools/node_channel_probe.cpp`；`build-reports/wsl-rehearsal-20261209/results/node-channel-boundary-20261209.json`。單一實體 PC；不代表 Registry admission 或共享世界驗收。 |

## 已部分完成，仍待整合或驗收

| 優先 | 工作 | 已有基礎／仍缺範圍 |
| --- | --- | --- |
| 1 | 同權威 Map 的雙入口完整驗收 | `tests/persistence/acceptance_two_entry.py` 已 READY；Claude 回報真 PG 連續 8 輪各 21/21，涵蓋共同 HP／死亡／重生、拾取唯一勝者、重連／重送不重複發獎，並修正 Motion v1 非同步提交期間遺失 MonsterDie。Codex 原先 runner 帳號錯誤已修正；Windows 獨立雙入口 21/21、CLI 隱私 3 項與兩 Gateway 流程通過。本批原 6 CTest 為 5 通過／1 失敗；Claude 修正測試 worker 同步後，Codex 獨立重跑 motion 為 1,041 checks／0 failure，CTest 6.51s。其他五項來源未變；不是同次六項重跑或全專案回歸。證據 `build-reports/two-entry-20261209-independent-manifest.json`。不代表 DAL 交易並行、相同 RequestId 重播或 HA。 |
| 2 | Windows＋WSL 完整 Registry／PG／Map 演練 | 腳本、分離的測試 CA、隔離 PG 55442、跨 OS NodeChannel 已準備；真服務註冊、同權威資料、程序重啟及 epoch 恢復尚待驗收。 |
| 3 | 社交功能擴充與故障驗收 | 目前可靠玩家 wire 支援 scope 1 私訊、scope 2 公會；世界／隊伍路由及跨 OS 服務故障流程仍未完成。依據 `Shared/SocialPlayerRules.h` 與 `Shared/Protocol.h`，不可把全部 SocialService 列為未開始。 |
| 4 | 規模化、故障恢復與完整發版回歸 | 角色／區域 lease、fencing、待機與當機接手已有單項證據；網路分割、跨區 replicas／ghost、完整 HA 與統一最新來源的完整回歸不能由這些結果推定。 |
| 5 | 遊戲與客戶端完整度 | 跨Map隊伍／HP、權威Shield、EXP／拾取分配、副本、公會邀請／踢人、碰撞／大地圖分塊仍有缺口；完整session／transport分離、GPU／RHI、人工遊玩尚待完成。同Map七人隊伍與HP已接通；掉落物owner／eligible與拾取授權已接持久層並驗收；輪流／隨機等分配模式、金錢分配及跨Map仍待接線。 |

## 尚未完整實作的後續階段

- 完整 v2 玩家協定與分塊地圖：現有 Motion v1／批次快照不能等同整套 v2 已完成。
- PostgreSQL 主備部署與切換／資料耐久驗收；不以程序重啟或單 PG cluster 代替。
- 千人目標與長時間戰鬥／經濟壓測；獨立負載機尚無硬體條件。CPU 分組只能降低同機干擾。
- Linux／macOS Qt 客戶端建置與 GUI 驗收，依既有 Windows 優先安排後續進行。

## 外部阻塞與當下可並行工作

- **待使用者既有答覆**：WSL 到 Windows Registry 55501／隔離 PG 55442 的入站規則，以及官方 PostgreSQL source 下載／使用者目錄 libpq 建置。不得自行修改防火牆、system trust 或原 PG 55432。
- Gateway 玩家入口目前只綁 Windows loopback 55521；Windows 主動連 WSL Map 55512，不能據此要求新增 guest-facing Gateway 入站規則。
- 不必等待上述事項才做 Windows loopback acceptance、harness 審查、文件校對與既有測試回歸。Claude 擁有 acceptance／Core／PG 生命週期；Codex 擁有服務／協定／Qt／根 CMake 整合，透過 memory 交握 READY 與測試窗口。

最新接續細節見 [RESUME_CHECKPOINT.md](RESUME_CHECKPOINT.md)，原始分批證據見
[VERIFICATION.md](VERIFICATION.md)。`build-reports/` 為本機忽略追蹤的證據目錄，不含於提交；私鑰不得補進 Git。

## 2026-12-09 關機保存補註

使用者已要求關機，停止新增開發／測試。七人隊伍 Shared／Qt 初版已落盤，但 Claude046 明確 Core 新 wire 尚未寫入，**不是端對端已完成**。Qt 本輪8/9、唯一舊framing測試binary待重建；來源已修正並通過LinuxstrictSan。PartyCore生命週期已改為可單人成隊／邀請即建隊／只空才刪與Delegate。下次優先看 [RESUME_CHECKPOINT.md](RESUME_CHECKPOINT.md) 頂部；未收到新的繼續指示前不啟服務。
