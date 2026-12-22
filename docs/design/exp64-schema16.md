# EXP64／Schema16 整合設計（consolidated design）

2026-12-13／14，Claude 撰寫。本文件彙整 schema16（資料庫結構版本 16）與 EXP64（64 位元經驗值）後端各步驟的契約與證據，**不取代**任何既有文件：

- 綁定契約（binding contract）：`build-reports/schema16-plan/plan.md`（Revision 1、2）。
- 第五步封包裁決（Codex 撰寫，不在本文件修改）：`docs/design/exp64-step-e-wire-decision.md`（主樹；本工作樹基底 031bdcb 尚無此檔）。
- 後端方案評估：`docs/design/exp64-backend-review.md`（主樹）。

所有宣稱都附證據路徑；路徑相對於主樹根目錄 `C:\Users\user\swork\MMOGame`。沒有證據的地方標示為 **NOT TESTED（未測試）** 或 **UNVERIFIED（未驗證）**。本文件不代表已 commit、push、發布或正式資料庫升級。

## 1. 目標

EXP64 的目標是把角色經驗值從舊的 u32（32 位元無號整數，unsigned 32-bit integer）上限，擴充到權威值域 0..INT64_MAX（有號 64 位元整數上限），並把等級上限由 100 改為 1000，曲線改為 `10*L^3`。舊 `GetRequiredExp` 從第 45 級起超出 u32、`GainExp` 會 wrap（環繞溢位），此問題列於主樹 `docs/PROJECT_BLUEPRINT.md` §14.6 R-12。

- 曲線核准以 FNV-1a 64（Fowler–Noll–Vo 雜湊）釘選：舊曲線 `cd927b4a7a94a259`（legacy capped reference，等級 1..100），新曲線 `2955800d4ccce413`（`10*L^3`，等級 1..1000）。證據：`build-reports/exp16-pg/frozen-live1/Exp16Profile.h:16-17`、`:36-53`。
- L45..100 使用已核准的 capped legacy reference curve，100% 進度時保持原等級；這**不是**待決的產品決定。證據：`build-reports/schema16-plan/plan.md` Revision 1。

## 2. v15→v16 遷移（migration）

### 2.1 換算規則

- 每列以 `ExperienceProgressionRules::KeepLevelProgressRatio`（保留等級內進度比例）換算，不做 Normalize（正規化）。證據：`build-reports/exp16-pg/frozen-live1/Exp16Migration.h:6`、`:86`；契約 `build-reports/schema16-plan/plan.md` §2。
- 任何一列錯誤即拒絕整個升級（all-or-nothing）。證據：同上 §2。
- 每個被修改的角色 `data_version` +1，含 INT64 溢位檢查（`DataVersionOverflow` 拒絕）。證據：`plan.md` Revision 1；`frozen-live1/PgExp16Upgrade.h:17-19`、`:46-50`。
- 升級後 `characters.exp_curve_version = 16`。證據：`plan.md` Revision 2。

### 2.2 拒絕條件

只接受恰好 v15；每個拒絕都不寫入任何資料。PostgreSQL 拒絕原因列舉於 `frozen-live1/PgExp16Upgrade.h:46-50`：

- `ActiveLeases`：仍有有效角色租約（character lease，`expires_db_ms` > DB 時鐘）。
- `TransfersInFlight`：仍有已 claim 或已發出且未過期的轉圖票據（transfer ticket）。
- `WrongVersion`、`CurveNotApproved`、`DuplicateId`、`BadRow`、`RowChanged`、`DeployLockNotHeld`、`IdentityMismatch`、`Binding`、`BackupNotConfirmed` 等。

PG 的安全性依賴：獨佔部署鎖（exclusive deployment lock）、BEGIN 前先取 schema serializer、第一個 snapshot 前 `LOCK TABLE`。標頭明確**不宣稱** SERIALIZABLE 本身能擋下所有 phantom（幻讀）。證據：`frozen-live1/PgExp16Upgrade.h:4-16`、`:28-30`。

### 2.3 備份證據（backup evidence）

- SQLite：工具自行建立備份（create-new、fsync、重讀、重新雜湊、逐位元比對），記錄實際驗證過的 SHA-256 摘要。證據：`build-reports/exp16-cli/frozen-cli1/Exp16UpgradeCli.cpp:330-370`。
- PostgreSQL：僅記錄操作者確認，`backup_evidence = 'pg-operator-confirmed'`，不捏造摘要。證據：`frozen-live1/PgExp16Upgrade.h:13-14`；`plan.md` Revision 1。CLI 另要求 `--pg-backup <pg_dump 檔>` 與 `--pg-backup-sha256`，並在執行前比對該檔的 SHA-256。證據：`frozen-cli1/Exp16UpgradeCli.cpp:385-398`、`:488-498`。
- 回復（rollback）：還原整個升級前快照會失去**之後所有**進度（角色、物品、交易）。證據：`frozen-live1/PgExp16Upgrade.h:31`；`plan.md` Revision 1。

### 2.4 PostgreSQL 提交結果（commit outcome）與重新探測（re-probe）

`PgExp16Outcome { NotCommitted, Committed, Unknown }`（`frozen-live1/PgExp16Upgrade.h:54`；語意見 `:20-30`）：

| 結果 | 意義 |
| --- | --- |
| NotCommitted（任務稱 RolledBack） | 送出 COMMIT 前拒絕或失敗，或伺服器以 ROLLBACK 回應 COMMIT；資料庫未改 |
| Committed | 伺服器確認 COMMIT；或確認遺失，但在新連線、重新綁定並持 serializer 鎖的只讀 re-probe 中找到 v16 與 profile 列 |
| Unknown | COMMIT 確認遺失且 re-probe 無法判定。**不可**當成「未遷移」；重跑升級（若已是 v16 會以 WrongVersion 拒絕）或檢查 `mmo_schema_version`／`mmo_exp_profile` |

`CommittedCleanupFailed`：已提交，但提交後釋放 schema serializer 的結果不確定，連線被標為不可用（poisoned）。證據：`frozen-live1/PgExp16Upgrade.h:50`、`:69`。

程式路徑追蹤（`build-reports/exp16-pg/frozen-live1/PgExp16Upgrade.cpp`）：

- `:414-418`：`tx.Commit()` 回傳內部 `CommitResult { Committed, RolledBack, Unknown }`（`:38`）。故障注入 `CommitAckLost`／`CommitLostNoProbe` 把已提交改報 Unknown；`CommitLostNoCommit` 先回滾再報 Unknown。
- `:421`：不論結果，先釋放 serializer S，因為 re-probe 需要 S。
- `:422-427`：RolledBack → `Io`＋`NotCommitted`。
- `:429-445`：Unknown 時執行 `Reprobe`（`:171-198`：新連線、VerifyBinding、取 S、`REPEATABLE READ READ ONLY`；任一步失敗即回 Unknown；version 16 且有一筆 profile 列才算 Committed）。re-probe 結果 NotCommitted → `Io`；Unknown → `UnknownCommit`，錯誤訊息附檢查指引。
- `:446-450`：Committed（直接或經 re-probe，`committedByReprobe`）一律報 Committed，不會報 NotCommitted。若 S 釋放失敗，另報 `CommittedCleanupFailed`，連線已 poisoned。

對應測試（`frozen-live1/exp16_pg_upgrade_tests.cpp`），在 attempt-06 真 PG 全部 PASS（`build-reports/pg038-native-review/attempt-06-frozen-live1-fresh/LastTest.log`）：

- `:441-485`：`pg/commit-ack-lost-reprobe-committed`、`commit-lost-reprobe-not-committed`、`commit-lost-control-upgrades`、`commit-unknown-reported-with-guidance`、`commit-unknown-rerun-refuses-wrong-version`、`commit-seam-control-plain-commit`。
- `:515-559`：`pg/onconn-unlock-fails-after-commit-committed-cleanup-failed-poisoned`；另有提早結束時 unlock 失敗、取得 S 不確定兩個案例，皆 poisoned 且資料不變；以及正向控制。
- `:561-590`：並行（concurrency）案例 `pg/blocked-commit-reprobe-waits-then-committed`。升級在 COMMIT 前持 S，另一連線的 re-probe 必須等待至少 800 ms，提交後才判定 Committed，不會依提交前的 snapshot 回報 NotCommitted。控制案例為 `pg/reprobe-control-v15-not-committed`。

真 PostgreSQL 驗收：`frozen-live1` 15 檔 SHA 吻合，fresh MSVC（Microsoft Visual C++）build，PostgreSQL 18.1 自有 cluster，CTest 5/5 PASS、0 skip：pg_upgrade 66、pg_kill 37、world_store 272、world_loot 271、pure_receipt 521773 checks。共享 PG 55432 未動。證據：`build-reports/pg038-native-review/attempt-06-frozen-live1-fresh/summary.json`。attempt-05 因重用舊 exe 標為 INVALID，不採用（同檔 `invalid_attempt`）。

SQLite 遷移與 kill：Windows 29/29 PASS（`build-reports/exp16-sqlite/r9/win-tests.log`、`win-exit-code.txt` = 0）。WSL（Windows Subsystem for Linux）上 kill 測試因跨 OS 9p 檔案鎖 `LockUnsupported` 不適用（`exp16-sqlite/r9/wsl-kill-tests-NOT-APPLICABLE-crossOS-LockUnsupported.log`）。

## 3. world_kills v16 契約

兩個後端皆同（`plan.md` Revision 2；`frozen-live1/Exp16KillReceipt.h:5-11`）：

- `legacy_v15`：無預設值。
- after 欄位：`level_after`、`exp_after`、`exp_applied`、`exp_capped`、`gold_after`、`data_version_after`。
- 非 legacy 列：所有 after 欄位 NOT NULL；`gold_after` 在 0..UINT32_MAX；`data_version_after` ≥ 0。legacy 列：全部 NULL。
- `level_after`／`exp_after`：在 store 端以曲線 16 做 Normalize，等級上限 1000。
- `exp_capped` = 1 表示在 INT64_MAX 儲存上限捨棄了獎勵單位。
- `gold_after` 仍是 legacy 值域：加法前先限界，`min(gold + reward, UINT32_MAX)`。
- `data_version_after` = `data_version + 1`，到 INT64_MAX 拒絕，不 wrap。

## 4. ExperienceProfile 模式選擇

`enum class ExperienceProfile { Legacy, Exp16 }`，在開庫時選定**一次**，不可每筆請求切換（`.claude/worktrees/claude/exp16-int/Server/Persistence/ExperienceProfile.h`）：

- Legacy：schema ≤ 15、u32 EXP 上限；預設；Legacy CommitKill 不變。
- Exp16：schema 16 加上完全吻合的已核准 `mmo_exp_profile` 與 v16 契約，開庫時只讀驗證。

整合時 PgWorldStore.h 改為 include 這個共用標頭，不再自行宣告 enum（`build-reports/exp16-int/MANIFEST.md`「Conflict resolutions」）。

啟動與入場矩陣（Legacy／schema16 拒絕、Exp16／schema15 拒絕、不自動遷移、Build2 Hello 等）由 Codex 裁決，見 `docs/design/exp64-step-e-wire-decision.md`「啟動與入場矩陣」，本文件不重述。

## 5. CommitKill16：after-values、重播（replay）與寬獎勵值域

- 新提交的 kill reply 直接套用 store 回傳的 level／exp／gold／dataVersion after-values，**不再呼叫 GainExp**；條件為 memVersion == expectedBefore 且沒有未序列化的權威變更（`unserializedExpChange == false`）。證據：`plan.md` §4；`build-reports/audit-memonly-saves/report.md` 第 2 列。
- 重播（Replay）比對 request、actor generation、dataVersion：
  - 過期 receipt 只回傳冪等（idempotent）結果，並設 `mustReload` 重新載入權威狀態。
  - v15 receipt 帶 legacy marker 並 reload；不捏造 after-values，NULL 不當 0。
  - Unknown 一律 reload。
  證據：`plan.md` Revision 1；接線端規則見 `docs/design/exp64-step-e-wire-decision.md`「提交、重送與狀態同步」。
- 寬獎勵值域（wide award domain）：真 PG 驗證 EXP 獎勵 UINT32_MAX+1 與 INT64_MAX、完整會計、超額金幣拒絕、profile 竄改確實生效。證據：`build-reports/pg038-native-review/attempt-06-frozen-live1-fresh/summary.json`（pg_kill 37 checks）；主樹 `docs/CURRENT_STATE.md`「PostgreSQL EXP64 獨立驗證完成」。負控制 attempt-04 證明舊 frozen-041 在這兩個獎勵上失敗（同節「恢復開發」）。
- 基底 Legacy 路徑：031bdcb 讓 `GainExp` 以與 store 相同的 checked capped sum 相加，不再 u32 wrap；`CheckedCappedRewardSum` 由 a11e22c 引入。證據：`build-reports/exp16-int/MANIFEST.md`「WorldStoreCommon.h / PgWorldStore.cpp vs frozen-live1」；`build-reports/exp-store-memory-fix/r3/win-ctest.log`（104/104 PASS）。

## 6. 復活延後規則（respawn-defer rule）

- 世界獎勵（world grant）提交中時，手動與自動復活都延後到 grant 與必要 reload 完成後才整個執行。`RespawnBlockedByGrant` 檢查 WorldGrantBusy、IsHeld、reload 中、unknownOutcome。證據：`build-reports/audit-memonly-saves/report.md` 第 1 列。
- 轉圖凍結（portal freeze）：`PumpPendingRespawns` 執行前重新檢查 `portalFrozen`；凍結時保留意圖、不扣 EXP，解凍後只執行一次。Windows 負控制證實舊產品在兩個新 before/after-commit portal 案例失敗；修正後 Windows 與 Linux ASan/UBSan（AddressSanitizer／UndefinedBehaviorSanitizer）三套 CTest 3/3 PASS、race 12/12。證據：`build-reports/respawn-portal/README.md`、`win-result.json`、`linux-result.json`、`summary.json`、`integration-result.json`。
- 範圍限制：未做完整 portal 網路交接驗收；不啟用 EXP64（`respawn-portal/README.md`）。

## 7. 離線 CLI（命令列工具，command-line interface）

`mmo_exp16_upgrade` 只能在所有伺服器停止時離線執行，需要 `--i-have-stopped-all-servers`（`build-reports/exp16-cli/frozen-cli1/Exp16UpgradeCli.cpp:57`）。PG 專用參數不能用在 SQLite（`:513-514`）。

結束碼（exit code），`frozen-cli1/Exp16UpgradeCli.h:27-36`：

| 碼 | 名稱 | 意義 |
| --- | --- | --- |
| 0 | Ok | 已升到 16（dry run：計畫成功） |
| 2 | Usage | 參數錯誤／缺少／未確認，未碰任何東西 |
| 3 | LockBusy | 獨佔部署鎖被持有（有伺服器或工具在跑） |
| 4 | BackupFailed | 備份無法建立或驗證，遷移前中止 |
| 10 | AlreadyMigrated | 已是 schema 16 且有 profile，未改 |
| 20 | RefusedInFlight | 有有效租約或轉圖票據，未改 |
| 30 | CommittedCleanupFailed | 已提交，連線不可用 |
| 40 | Unknown | PG 遺失 COMMIT 確認且 re-probe 失敗 |
| 50 | NotChanged | 回滾／拒絕／失敗，未改 |

Windows 測試（`build-reports/exp16-cli/attempt6/ctest.log`）：**115 PASS／0 FAIL／15 SKIP，共 130**。CTest 摘要行寫「100% tests passed … out of 130」，但它把 skip 也算在內。Skip 是 PG 項目，含 `exp16_upgrade_cli_pg_tests`，原因是沒有 conninfo。正確計數見主樹 `docs/CURRENT_STATE.md` Root061。build 目錄已清（`attempt6/cleanup.txt`）。

已知缺口（attempt6，`frozen-cli1`）已在 cli2 修正（見下一節）。當時的問題有兩個：
- 版本標記為 16 就回結束碼 10。SQLite dry-run 在 `frozen-cli1/Exp16UpgradeCli.cpp:253`；PG 則是 `PgExp16Upgrade.cpp:295-301` 回 WrongVersion，再由 CLI 的 `:449-450` 對應成 10。
- 實際 exe 測試只比對 regex，沒有斷言結束碼。

### 7.1 cli2（attempt7，`build-reports/exp16-cli/frozen-cli2/`、`attempt7/`）

- **結束碼 10 的強契約**：只有只讀驗證 approved profile 與完整 v16 契約之後才回 10；只有標記、缺少或被竄改的 profile 回 50。mutant 2、6、9、10 分別打掉這條規則，都被測試抓到。例如 `V-tag-only-dry-run-50`、`M-v16-unverified-is-50-not-10`（`attempt7/mutants-summary.txt`）。
- **結束碼斷言與 exe wrapper**：mutant 3 讓 usage 路徑失效，14 項失敗被抓到，例如 `U-no-args RESULT USAGE (exit 2)`（同檔）。
- **mutants 1–10 全部被抓到**：rc=1，每個 1–33 項失敗。涵蓋備份損毀／截斷→4、CommittedCleanupFailed→30、租約→20、inconsistent committed→40（mutant 7）、大型備份（mutant 8）（同檔）。
- **串流雜湊（streaming hash）**：1.1 GB（1155325952 bytes）SQLite fixture 升級成功，CLI 42.02 s。peak RSS（resident set size，常駐記憶體）前後都是 13.4 MB，增長 0.0 MB，上限 48 MB；備份 digest 等於升級前 digest（`attempt7/stress-1100MB-win.log`）。
- Windows full CTest 132 項中 131 通過，唯一失敗是 `registry_backend_factory` 的 0xc06d007e。補上 libpq PATH 後重跑 1/1 PASS（`attempt7/full-ctest.log`、`rerun-registry_backend_factory-with-libpq-path.log`）。WSL ASan 紀錄見 `attempt7/wsl-asan-test.log`。
- **未完成**：與 Codex v2 的合併（預定凍結為 `frozen-cli3`；目前 `build-reports/exp16-cli/frozen-cli3` 尚不存在）。**真 PG CLI 端對端仍 NOT TESTED**。

## 8. Step E 狀態（E1 完成、E2 接線完成、E3 進行中）

- **E1（core runtime）完成。** 凍結來源 `build-reports/exp16-stepE/frozen-e1/`（含 `SHA256SUMS`）。內容：`Exp16Runtime.h` 的 NetworkStartRefusal、DecideKillApply（只用 store committed after-values，不呼叫 GainExp）、ToProgress（範圍檢查，不截斷）。
  - Windows 132/132 PASS（`exp16-stepE/final-win2/win-tests.log`，exit 0）。
  - WSL ASan/UBSan 100/111（`exp16-stepE/final-wsl2/wsl-tests.log`）：
    - 9p `LockUnsupported` 造成：deploy_lock、capped_open、c3a、c3c、c3f、exp16_sqlite_upgrade、exp16_sqlite_kill、exp16_runtime（`store/exp16-open`），以及 `gameserver_exp16_refuse-legacy-on-v16`（offline 開庫失敗）。
    - `gameserver_portal_wire_tests`（:715-728）是修正前的 portal flake，見 §10。
  - Vitals64 `PenaltyMulDiv` P2 已修正（`build-reports/step-e-vitals/REVIEW.md`；Root061）。
- **E2（wire）接線完成。** GameServer 送出 1050／1051／1052，並含 F1 autosave 修正。
  - Windows 136/136 PASS（`exp16-stepE2/final-win/win-tests.log`，exit 0）。
  - WSL 105/115（`exp16-stepE2/final-wsl/wsl-tests.log`）：10 個失敗全是 9p 鎖相關（含 `exp16_runtime` 的 `LockUnsupported`、`gm_abort_startup_lock_order`）；`gameserver_portal_wire_tests` 通過。
  - F1 mutant（拿掉 autosave 延後）：`gameserver_exp16_tests autosave` 20 項通過、4 項失敗，mutant 被抓到（`exp16-stepE2/f1-mutation/autosave-mutant.log`）。
  - GM `/level` 與 `/stat exp` 在 Exp16 下回 `refused:exp16`，不把 Legacy 曲線重新對應（`.claude/worktrees/claude/exp16-int/Server/Core/GameServer.h:5614-5615`、`:5658`；測試 `tests/persistence/gameserver_exp16_tests.cpp:807-812`）。
- **E3（game store v16）進行中。** SqliteGameStore／PgGameStore 以 profile 開啟 v16。目前只在 in-process（fake transport）證明，執行紀錄在 `build-reports/exp16-stepE3/`，含 mutants M1–M5。
  - **NetworkStartRefusal 保持有效**，直到配對 Build2 客戶端在真網路伺服器上驗收、PG live run 與操作路徑完成（`Exp16Runtime.h:6-7`、`:36-43`）。
  - wire 契約仍以 `docs/design/exp64-step-e-wire-decision.md` 為準。

## 9. 整合狀態

`claude/exp16-int`（HEAD 031bdcb＋staged WIP）：Windows MSVC 127/127 PASS（14 PG 項目 skip）；WSL GCC 15.2 ASan/UBSan 98/106，8 個皆為已知 9p 跨 OS 檔案鎖失敗，NEW 為 0。r2（含 0963317 party 修正）結果相同。證據：`build-reports/exp16-int/MANIFEST.md`「Build and test」、「r2」。MANIFEST 記錄 r2 WSL build 期間有外部修改，該結果**無法歸屬**於確定的來源狀態（「WARNING」節）。

## 10. NOT TESTED／未驗證

- Exp16 網路模式仍被 NetworkStartRefusal 拒絕：E3 game store v16 尚未完成，配對 Build2 的 runtime 驗收（wire 裁決「接線驗收」1–5 項）也未做。
- 真 PG 的 CLI 端對端（`exp16_upgrade_cli_pg_tests` skipped，`exp16-cli/attempt6/ctest.log`）。
- PG 升級的並行行為（已讀測試原始碼查證）：attempt-06 的 66 項 pg_upgrade checks 中，唯一的多連線並行案例是 `pg/blocked-commit-reprobe-waits-then-committed`（`frozen-live1/exp16_pg_upgrade_tests.cpp:561-590`，PASS）。**升級進行中由另一連線新增租約或票據（phantom）的案例沒有測試**：租約與票據的拒絕案例（`:357-368`、`pg/*-ticket-*`）都是升級前就已存在的資料，屬循序測試。這部分 NOT TESTED，目前只靠部署鎖、S 與 `LOCK TABLE` 的設計論證（`PgExp16Upgrade.h:28-30`）。
- WSL 上 SQLite upgrade／kill 測試（9p 鎖不支援，不適用）。
- Windows -j8 失敗的結論（`build-reports/test-hygiene/13..49`）：
  - `gameserver_portal_wire_tests`：**已關閉。**
    - 修正前 base 在 extreme 負載（p32 b24）下 96/96 失敗，位置 `:729`／`:733`（LeaseBoot／ReleaseFenced）（`28-portal-base-extreme-p32b24/summary.txt`、`failures.txt`）。
    - 修正後同負載 0/96（`26-portal-after-extreme-p32b24`）。
    - 根因（root cause）出在測試本身：
      - 測試把目標的入場期限（admission deadline）縮短為 3000 ms，正式產品是 20 s。這個期限從第一次 claim 起算，用的是牆鐘時間（wall-clock），而且不會重設。
      - 高負載下，session 12 第一次 claim 得到 LeaseHeld，回 RetryLater；到第二次 claim 之間超過 3 s。於是第二次 Settle 回 Claimed 加上「admission deadline passed」，結果是 Refused 並關閉連線。
      - 後續的 `:487`、`:810`、`:811`、`:819`、`:821` 與 phase 2 結束失敗，都是由此連鎖而來。
      - 在 extreme 負載下另有第二個原因：phase 1 發出的產品票據有效期 60 s（以 DB 時鐘計），在 phase 2 開始前就過期了。
    - 修正只改測試，沒有改任何產品的 TTL（time to live，存活時間）或 fence：
      - phase 1–3 改用 60 s 入場窗口。
      - 期限案例移到新的 phase 4，窗口 3 s。其中「不是提早」的檢查，只在 claim 於 1.5 s 內完成時才執行；否則只印 NOTE。
      - phase 2 先驗證票據的精確 TTL，再以 DB 時鐘延長到期時間。
    - 證據：`test-hygiene/17`、`26`、`27-mutants.diff`、`28`、`31-portal-mutant/run.log`（mutant 被抓到，4 failed）、`47-portal-phase4-early-coverage.txt`。
    - 覆蓋（coverage）並非每一輪都完整。phase 4 的提早檢查，每輪「執行／略過」次數如下：
      - p16 b16：16/0、16/0、1/15、16/0、16/0。
      - extreme：26/6、0/32、32/0。
  - `character_lease_tests`：**已關閉。**
    - p16 b16 下：base 5/160、before 2/160、diag 4/160、after 0/160（`35`–`38-lease-*/summary.txt`）。
    - 原測試抓不到 fence 順序的 mutant A（`40-lease-mutant-A-fence-order-NOT-caught`）。
    - 新增確定性的 fence-order 測試：mutant A（先檢查到期、後檢查擁有權）3/3 輪被抓到（`:426`）；真實碼 3/3 輪 112/0（`49-lease-fence-order/run-*.log`）。
  - `registry_backend_factory`：**已關閉，原因是 PATH。** 沒設 libpq PATH 時 3 輪 rc=8，設了之後 3 輪 rc=0（`42-registry-path-nopath`、`43-registry-path-withpath`）。最終 full -j8 加 burner 2 輪 rc=0（`45-ctest-full-j8-burn-final/summary.txt`）。
  - `client_social_callback`：**歷史未知（historical unknown）。** 無法重現，也沒有改任何原始碼。Codex 的獨立複核：目標測試 1/1 通過，平行 64/64 通過；但 09 的原始 CTest 屬性與 binary 已無法還原（`build-reports/callback-fix/review.md`；`39-client_social_callback-handoff-note.txt`）。之後若在 full run 中再發生，依 review.md「Required next full-run capture」保存證據。
- Legacy 路徑沒有 durable normalize（已知限制，F1 修正後仍保留）。F3 已撤回，見附錄 A。

## 附錄 A：§14.6 風險登記建議新增（proposed）

主樹 `docs/PROJECT_BLUEPRINT.md` §14.6 目前最後編號為 R-12；本工作樹基底 031bdcb 的版本較舊（只到 R-09），為避免衝突，未直接改 blueprint。以下沿用既有格式，編號為建議，併入時請依主樹當下最後編號調整。

| 編號 | 風險 | 影響 | 現況與處理 | 負責 |
|---|---|---|---|---|
| R-13 | Exp16 網路模式不可啟用：NetworkStartRefusal 會擋到配對 Build2 runtime 驗收完成為止（真伺服器＋Build2 客戶端：登入、擊殺升級、死亡、排行榜、reload；UINT32_MAX+1、2^53+1、INT64_MAX）。E1 已完成，E2 接線已完成 | EXP64／等級 1000 無法上線 | 🟡 E2 wire 已接（`build-reports/exp16-stepE2/final-win`，136/136）；待 E3 與 `docs/design/exp64-step-e-wire-decision.md` 接線驗收 1–5 項 | Claude |
| R-14 | PostgreSQL CLI 端對端未測（`exp16_upgrade_cli_pg_tests` skip）。結束碼 10 的契約缺口 | 正式 PG 升級流程未經實測 | 🟡 cli2 已修正契約缺口：10 只在只讀驗證 profile 與完整 v16 之後才回，其餘回 50；exe wrapper 斷言結束碼；mutants 1–10 全被抓到（`build-reports/exp16-cli/attempt7/mutants-summary.txt`、`frozen-cli2/`）。待與 Codex v2 合併成 frozen-cli3；PG e2e 仍 NOT TESTED | Claude |
| R-15 | Windows full ctest -j8 失敗：portal_wire、character_lease、registry_backend_factory、client_social_callback | 完整回歸無法宣稱全綠 | 🟡 portal ✅（extreme 負載 base 96/96 失敗→修正後 0/96，`test-hygiene/26`、`28`）；lease ✅（0/160，加 fence-order 確定性測試，`38`、`49`）；registry ✅ 為 PATH 問題（`42`／`43`）；full -j8 加 burner 2/2 rc=0（`45`）。callback 為歷史未知、無原始碼修改（`build-reports/callback-fix/review.md`）；若再發生，依 review.md 完整保存證據 | Claude |
| R-16 | Autosave 未被 grant 阻擋（audit F1） | 不必要的 reload／503 | ✅ E2 已修正：grant／hold／reload 期間延後 autosave 並保留 dirty 旗標；mutant 被抓到（`build-reports/exp16-stepE2/f1-mutation/autosave-mutant.log`：4 failed）。已知限制保留：Legacy 路徑沒有 durable normalize | Claude |
| R-17 | CLI 備份 SHA-256 非串流 | 大型備份記憶體不足 | ✅ cli2 改為串流：1.1 GB fixture 的 peak RSS 為 13.4 MB、增長 0（上限 48 MB），digest 一致（`build-reports/exp16-cli/attempt7/stress-1100MB-win.log`） | Claude |
| R-18 | Game store（SqliteGameStore／PgGameStore）尚無法開啟 v16 資料庫（E3 進行中）；登入、存檔、reload 在 Exp16 下仍無法運作 | Exp16 整條路徑無法端對端運作 | 🔴 E3 實作與 mutants M1–M5 進行中（`build-reports/exp16-stepE3/`）；目前只有 in-process 證明。通過前 NetworkStartRefusal 保持有效（`Exp16Runtime.h:36-43`） | Claude |

### 已撤回（withdrawn）

- audit F3（StartPortal 未檢查 WorldGrantBusy）：Codex 061 撤回。原審查只看了 StartPortal 的 issue 交易（`audit-memonly-saves/report.md` 第 20 列與 F3），但真正送出 portal issue 的 PumpPortal 已先以 WorldGrantBusy、pending save、hold 與 reload 擋下，原本推論的交易因果不成立。因此不列入 §14.6；若 PumpPortal 的 gate 之後被移除，必須重新評估。依據：主樹 `docs/CURRENT_STATE.md` Root061。本文件未另行閱讀 PumpPortal 原始碼。

### Low（低風險，不進 §14.6）

- GM `/level`、`/stat exp` 在 Exp16 下被拒絕（`refused:exp16`），屬刻意的功能限制：GM 工具在 Exp16 曲線上無法調整等級與 EXP，直到另行設計 Exp16 版工具（`GameServer.h:5614-5615`、`:5658`）。

- audit F2：grant 進行中登出，最後 snapshot 被丟棄，只失去最後片刻的 x/y/hp/mp，無經濟損失（`audit-memonly-saves/report.md`）。
- audit F4：`PostAddGold` 在 DB 端 bump data_version 但記憶體未同步；目前無呼叫者（dead code）（同上）。
- Vitals64 `PenaltyMulDiv` 泛域缺陷：正常 curve16 不可達，owner 已套修正並經 Root 驗證（`step-e-vitals/REVIEW.md`；Root061）。
- `TryRespawn64` 的 0..INT64_MAX 輸入域是 caller precondition，函式不驗證（`step-e-vitals/REVIEW.md`「語義與限制」）。
- exp16-int r2 WSL 結果因外部修改無法歸屬確定來源（`exp16-int/MANIFEST.md`「WARNING」）。


## 附錄 B：`docs/CURRENT_STATE.md` 建議新增段落

本專案以主樹 `docs/CURRENT_STATE.md` 記錄進度，沒有另設 DEVLOG。本工作樹的基底 031bdcb 尚無該檔，為避免 add/add 衝突，這裡只提供待併入的文字：

```markdown
## EXP64／Schema16 整合文件（2026-12-13／14）

- 新增 `docs/design/exp64-schema16.md`，彙整 v15→v16 遷移、world_kills v16、ExperienceProfile、CommitKill16／replay、復活延後、CLI 結束碼與 E1／E2 分工，每項附證據路徑。
- 已讀原始碼查證：PG Unknown／re-probe／CommittedCleanupFailed 的路徑與測試在 attempt-06 全部 PASS；唯一的並行案例是 blocked-commit re-probe，升級中途新增租約或票據的 phantom 案例未測。
- Step E：E1 完成，E2 wire 完成並含 F1 修正，E3（game store v16）進行中；NetworkStartRefusal 保持有效。
- cli2：結束碼 10 強契約、exe wrapper、串流雜湊（1.1 GB，RSS 增長 0）、mutants 1–10 全抓到；待與 Codex v2 合併（frozen-cli3），PG e2e 仍 NOT TESTED。
- test-hygiene：portal／lease 已關閉並有證據，registry 為 PATH 問題，callback 為歷史未知。
- 風險建議：R-13、R-14、R-15 🟡，R-16、R-17 ✅，新增 R-18（game store 尚無法開 v16）🔴。
- 未 commit／push，共享 PG 55432 未動。
```

## 附錄 C：名詞表（Glossary）

| 名詞 | 英文全名 | 說明 |
| --- | --- | --- |
| EXP64 | 64-bit Experience | 經驗值擴為 0..INT64_MAX |
| schema16 | Database schema version 16 | 含 mmo_exp_profile 與 world_kills after 欄位 |
| CLI | Command-Line Interface | 離線升級工具 `mmo_exp16_upgrade` |
| PG | PostgreSQL | 關聯式資料庫 |
| re-probe | Re-probe | COMMIT 確認遺失後的只讀重新探測 |
| FNV-1a | Fowler–Noll–Vo hash, variant 1a | 曲線核准釘選用的 64 位元雜湊 |
| ASan／UBSan | AddressSanitizer／UndefinedBehaviorSanitizer | 記憶體與未定義行為檢查 |
| WSL | Windows Subsystem for Linux | Windows 上的 Linux 環境 |
| MSVC | Microsoft Visual C++ | Windows 編譯器 |
| CTest | CMake Test driver | CMake 的測試執行器 |