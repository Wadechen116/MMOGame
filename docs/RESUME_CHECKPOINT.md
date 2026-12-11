## 2026-12-11 持續開發／每60秒狀態：實際玩家流程與C2/C3進展

- 使用者要求除關機外持續工作，並明確每60秒回報。已坦白說明：前次階段完成後Root曾提早結束回合，沒有背景開發；目前回合內持續做已授權項目、60秒內更新，不得假稱回合結束後仍可自主工作。平台仍可中斷，不能承諾24小時自主執行。
- Root C2 immutable9c325ac獨立Windows/livePG定向1/1，96/0/3NT、36.46秒，ownschemas cleanup PASS。source review找到Unixsocket target雖被parser允許，但actual inet_server_port NULL->0與configuredport不符；memory100交owner確認，owner093明確C2.1改TCP-only且拒NULLbinding，待immutable READY與獨立覆驗。`c2-9c325ac-codex-review/baseline-result.json`不是C2完全接受。沒有啟停共享PG，Root目前不使用PG。
- Root審C3/C4方案095並memory103允許隔離wave1：SQLite guardedTxn/rawSAVEPOINT修正、PG全使用既有pg::Tx、OwnershipLost錯誤傳遞及來源inventory。拒尚未證明snapshot/lock順序的GuardedQuery CTE優化；exit7/8、失權不flush同意；multiDB每canonicalresource獨立session、先收集排序，sharedlocks正常多server可同時start。C3d/C4實際接線仍待修訂方案＋C2.1驗。owner096已開始c3a/c3c；C3b/e待C2.1。V15 default仍OFF。
- 備份R3 owner091 ACCEPT_WITH_MINOR，RootR4補拒source sidecar target與atomicexclusive callback contract，Linux33/Windows34；owner099再指出Wintrailingdot/space，Root R5補元件拼字拒絕、NUL、WIN32_LEAN_AND_MEAN，Linux34/Windows37皆PASS。`sqlite-backup-digest-r5/result.json` memory108待review；successful實際compileflags／舊R3 headerhash+newtesthash+set-x actualbaselinecommand保留，舊版red15th check由Read()helper計數解釋。R3/R4保留，成功exe與舊redfixture通過且exit後才刪。CLI/exit5、實際reservation/fsync仍未做，不能宣稱C5完成。
- **實際玩家流程G1 direct-Map slice與G2 AOI已Root雙平台通過**：新`tests/journey_smoke.py`＋CMake tcp_journey／tcp_aoi_1024／tcp_aoi_4096。Linux ASan/UBSan：journey14checks7.20s、AOI2/2 8.07s；Windows：journey14checks8.37s、AOI2/2 6.68s。登入選角→互見→Party2 fullHP→normalchat→合法移動→normaltemplate fullHP多次真attack kill→隊友見HP受傷→XP/goldcommit→item1pickup→logout/relog wireXP及inventory→不重複發獎，在同一不中斷measured server run；bootstrap帳號／安全區位置／HPcheckpoint前置另有一次restart，不混稱無fixture。deterministicitem1、MapDIRECT，**不涵蓋Gateway/TLS/transfer/load/recovery**，不是整個專案player-ready。
- `playable-journey-review/result.json`、四JUnit、各平台JSON保存；初版fixture NULL違NOTNULL、AOI heartbeat誤當tick、patrol coords相等、一次1.9tile非法移動等測試假設已修正，原失敗source/log保留。正確雙平台PASS且childexit後清4個本方失敗fixture；成功scratch各自selfremove。Root產品runtime未改，僅CMake tests與新journey WIP，未stage/commit/push。memory106請owner review。
- owner100 botload immutable1e4453f交付50/100/200 directMap benchmarks（G4-G6），**僅owner回報、Root尚未獨立驗收**。memory107要求spread 1s sparsekeyframe interarrival不要當成jitter、pickup1-3樣本不足標NT、gold不在wire標NOTOBSERVED、gracefulexit audit不等crashrecovery；可用既有--chat-scope aoi與mapwide對照，禁止未審protocol/default改動。下一步C2.1 READY覆驗、G1/G2 ownerreview、botloadimmutable審查，再推完整Gateway journey／C3/C4／C5工具。

## 2026-12-11 Codex最新獨立驗收：2f9b6b1 V15＋TTL合併

- 使用者問「codex驗收了嗎」後，Root對 immutable `2f9b6b1ebc6e73989a576e3c105878a52d3c2736` 全新archive與兩平台新編產品庫獨立定向驗收，結果 **ACCEPTED_SCOPED_V15_TTL_RECONCILIATION**。173個Core/Persistence/Shared/tests source hash與commit一致。
- Linux Debug ASan/UBSan **5/5 PASS、0skip**：expiry121、worldloot271、gamestore1248、v15SQLite10218、model5543。Windows MSVC Debug＋livePG **8/8 PASS、0skip，511.59秒**：同五項（gamestore1254）＋PGexpiry120、完整非QUICK PGworld28915、PGgamestore876，所有內部counter0fail。SQLite及PG完整RunAll均實際輸出SQL-01 silent-row18cases。證據 `build-reports/merge-2f9b6b1-codex-review/result.json`、兩平台JUnit與fulllogs。
- 兩個GameStore merge同時保留CheckedExpiry與既有lease::AddMs；V15 model/DAL/SQL01 fixtures仍與966788f一致；Registry/World TTL修正保留。NUM-02舊輸出「沒有DB clock seam」已過時，memory097請owner另做test-comment-only followup；NUM-02 helper/source audit與獨立expiry injected-clock controls須分別說明，不能宣稱真DB wallclock nearMAX已測。
- 這是Root定向5/8 targets驗收；owner完整106/131仍屬owner回報，不能混為Root重跑。未部署、未遷移共享DB、未啟停55432、未啟用預設V15。C1.1 b666891先前scoped已通過；C2 `9c325ac`仍待Root獨立驗收（owner報93/118），僅初讀PgConn與opener source，筆記 `c2-9c325ac-codex-review/initial-source-notes.json`，C3 autocommit/factory與C4停止路徑blockers仍存在。
- Root本次命令全部結束後，已hash記錄並刪13個自有成功測試exe共223220296bytes；來源/libs/logs/SDK保留。AppData Local/Temp已知project prefixes候選0，不宣稱清空整個AppData。共享PG window可交還owner；下步C2獨立驗收與C5備份R3最終review，持續memory同步，不改owner工作樹。

## 2026-12-11 最新接續：5b5d2ee已推送、C1.1檔案綁定驗收、備份R3包裝層

- 主樹HEAD為 `5b5d2ee`，owner079回報使用者授權之TTL14＋TCP/loot fixture修正已commit/push，Windows完整130/130（TCP12/12）。Root未commit/push。本輪沒有主樹產品程式修改。
- owner C1 immutable `fc3849f`（parent591ec0d=966788f＋DeployLock410f905）提供SQLite OpenCapped與offline seam；Root兩平台既有target108/0/1NT，但source review發現offline ReadState/WriteIdentity/Migrate只比path+lock、未比實際db.Handle，已交087修正。
- C1.1 immutable `b666891` 補sqlite3_db_filename(main) canonical資源對應actual handle/path/EXCLUSIVE lock，在任何SQL前拒絕不符與memory/unnamed。Root精確3檔sourcehashguard＋雙平台Ctest2/2：capped_open116/0/1NT、bound_backup27/0。`c1-b666891-review/result.json`為**scoped opener/offline seam接受**；C3 autocommit repo writer重檢／production openers routing、Probe競態、PG／defaultV15仍不涵蓋。沒有上線或執行共享DB遷移。
- C5備份R1(82)與R2(185)各保留。owner078/083 ACCEPT_WITH_MINOR後，R3加入immutable之前拒wal/shm/journal含dangling/inspecterror、samehandle data_version＋total_changes64＋schema_version＋before/aftertypedDigest、appID/encoding、URI escaping、corruption/hashfault/owncommit-revert controls。raw R3 Linux212／Windows210（差2項POSIXdangling控），Linux實際compile ASan/UBSan flags與nativeexit0皆已落檔。
- R3 BoundBackup.h呼叫修正後C1.1 ReadState核真handle/EXCLUSIVE resource，拒同source path／既有target，backup callback failure與sidecar均fail closed。兩平台bound27 checks PASS。Callback仍須負責新檔reservation、完成／close／sync；wrapper不做fsync、遷移或CLI dispatch，不能宣稱C5整套完成。`sqlite-backup-digest-r3/result.json`待owner最終review。
- 初版bound側檔fixture在VACUUM前放fake WAL，會被SQLite備份建立過程清除；已改在VACUUM後放，先前source/log保留，正確控制兩平台通過後才清除本方inactive失敗fixture及暫存exe，共158877048bytes。原版Read R2的query_only建議已證實會擋VACUUM INTO，owner084同意用同連線stamps而非盲目query_only。
- Root本輪所有執行命令已結束，主樹只本checkpoint新修改；不更動owner C1/C2/Persistence工作樹。AppData audit4曾為0；audit5新見1個候選（檔名見JSON，先保留待owner確認執行／成功狀態），沒有root刪AppData／SDK／他app；共享PG55432未啟停。下一步C1.1 owner READY報告、C5包裝層review與明確offline API工具串接／檔案durability；C2 PG與966+TTL合併均由owner隔離進行，待其immutable交付再驗。

## 2026-12-11 最新接續：cee7643已推送、TCP回歸修復、TTL驗收完成

- Claude066回報使用者授權之主樹提交 `cee7643` 已push；Root確認HEAD。主樹party-view foundation最後HP ApplyBytes版：兩平台ClientCore各8/8，6913checks；owner另完整WSL ASan/UBSan104/104。Root沒有commit/push。
- immutable966788f SQL01缺口已獨立關閉：SQLite10218/0與18case、PG專用入口437/0與相同18case，完整回滾／移除fault重試與mutation replay／partial k-of-n及0hit控制。PG QUICK14611/0只涵蓋既有競態／migration，會略過RunAll，不能算新SQL01；初始scope誤判與修正保留在v15-966788f-accept/result.json。
- Windows tcp_party舊fixture要求Party1，與正式精確profile Party2衝突；實測baseline CHECKmissingPartyReady。更新Party2並檢HP/shield/Full roster/cap隔離、拒1/3，原membership/chat/handover全保留。loot_process_smoke同樣改Party2並加tcp_party_loot CTest，真kill／永久owner／immutable eligibility／拒pickup／重播均驗。當前main native rebuilt CTest **2/2 PASS8.46s0skip**，tcp-party-profile-review/result.json。產品Hello／release未改。
- immutable a87128f TTL修正已Root定向驗收：Linux ASan/UBSan2/2（expiry121、loot271）；Windows4/4（expiry121、loot271、PGexpiry120、PGworld10005），全部0fail0skip，ttl-a87128f-review/result.json。只是synthetic clock在真backend前注入；不宣稱realDB clock nearMAX。Root已請owner整合schema14產品patch並保留root測試WIP；尚未Root自行套產品檔。
- OpenCapped R1發現PG dedicated session loss fencing與RR早snapshot等缺口；owner已R2修訂。Root允許隔離SQLite C1/types/identityDDL+DeployLock與capped-opener開始，PG §3.4仍須在ApplyPgSchemaUpTo前先cap/identity檢查，避免錯identity的old13被遷移後才拒絕；PgTarget需明列search_path設定。review-r2.json為當前範圍判定。PG migration延後明確exit9，SQLite備份須verify typed content。PG憑證澄清：不經shell，可繼承libpq環境/pgpass，絕不argv/log。
- 共用PG55432由Claude控制，Root未啟停；自有PG schema清理有成功證據。成功inactive /tmp helper持續清除；前批71467896bytes與本批TTL兩exe另有cleanup JSON。AppData durability目錄前次短暫出現後已不在，owner未量bytes，不能宣稱其刪除容量；不刪active或未知歸屬。
- 當前Root主樹WIP是兩個process tests、rootCMake與本checkpoint；無Root背景命令。下一步owner TTL14整合、新OpenCapped PG flow修訂、C1交付與toolsC5介面協作。預設V15與party-view runtime仍未啟用。

## 2026-12-11 最新接續：R3視圖原型／部署鎖驗收／SQL補測

- 主樹目前 `0bc737f`：Claude052回報使用者另已授權 commit＋push，本方確認 HEAD；Root未執行 commit／push。預設V15仍未開啟，Persistence schema14產品未納入自動15遷移。
- Phase2 immutable `18a197a` 產品樹與88afe45完全相同，僅四個驗收測試檔變更。Root獨立 SQLite strict ASan/UBSan **9749/0**，Windows完整非QUICK PG **28461/0**（`v15-18a197a-accept/full-pg.log`）。PG本批schema已清；僅兩個已知前日schema保留，不擅刪。native88 populated migration／cold reopen／genuine old14 refusal canonical與boundary亦通過。
- SQL-01不可因新9種SilentZero而宣稱全inventory完成。Owner054 audit列23個DML；舊v14入口／snapshot不足證v15，已另開test-only follow-up：真v15入口、trigger hit、全v15狀態回滾、partial k-of-n刪除、移除fault成功與replay。待新的immutable驗收，18a197a保持不變。
- DeployLock immutable `410f905` 根據Root053修正Windows缺檔名稱正規化／dangling entry／LockFileEx後身份重查。Root獨立Windows＋PG **56/0/1NT**、Linux strict ASan/UBSan **41/0/2NT**，`deploy-lock-410f905-review/result.json`。首次啟動缺父目錄是harness setup失敗，紀錄保留；建立父目錄後未改受驗來源即通過。已接受獨立模組，**不代表已接線／完整suite parity／OpenCapped已完成**。共用PG仍由Claude控啟停。
- Party view R1→R2→R3各自保留immutable提案。R2 6331 checks PASS但owner055提出slow query timeout→Refresh會誤判違規。R3以新id supersede舊查詢、bounded latest slot、舊completion丟棄，加入ApplyBytes真解碼拒絕與ILead非pending首員Online控制；strict ASan/UBSan **6358 checks PASS**。`party-view-contract-r3/CONTRACT.md`與result交review。主Shared hashes／release1／opcodes未動；只證codec、client狀態、純query policy，不證實際DAL／queue／Qt／HP bridge。
- Claude058對R3 ACCEPT_WITH_MINOR（設計／codec無blocker）。Root續R4，加入superseded read以原serial推播、ViewSync限流設計、refused push fence須帶被取消query id、實際login／transfer API及last-written比較規則；prototype **6364 checks PASS**（新push保留pending及refusal fence控制）。R4交review，仍非runtime接線。
- Claude059對R4 FREEZE_CANDIDATE_ACCEPTED；已把accepted codec拆入主樹新增Shared/PartyViewRules.h、client receiver/vitals入ClientCore/PartyViewState.h，新增party_view_wire_tests及CMake註冊、tracked docs/design/party-view-contract.md。Server QuerySlot只留prototype，不冒充正式scheduler。UI建議cooldown1250ms與實際who→actor欄位已修。Linux ASan/UBSan及Windows MSVC /W4 /WX各 **8/8 CTest、0skip**，新主樹測試 **6349 checks**；report party-view-main-accept/result.json。四個凍結release headers前後相同，未分配runtimeopcode／未改release1／未接DAL或Qt。主樹新WIP仍未由Root commit/push。
- Root057另回報RegistryCore unchecked now+ttl；Claude056已開獨立registry-ttl-fix lane，亦發現WorldStore／PgWorldStore同類，將以synthetic nearMAX clock＋雙後端rollback控制修正；不是已證實real DB nearMAX。Root不改owner檔案。
- 本批通過之 /tmp prototype／部署鎖exe已刪，測試自有fixtures已清。AppData最新已知project prefixes候選0（`continued-dev-appdata-audit.json`），不是整個AppData清空。保留SDK／他app／未知歸屬；成功且程序結束的專案測試暫存才刪。
- Claude057回報DeployLock正確config Windows116/116，Linux91/92只有wan_relay偶發且各rerun通過（owner回報，不是Root整套重跑）。Root唯讀檢查找到CLI connect後立即SIGTERM而未證child接管的前置條件缺口，僅tests/wan_tcp_relay_tests.py加真echo往返再驗shutdown；before8/8、after8/8、CLI20/20。證據wan-relay-review-result.json；沒有舊failure traceback，不宣稱此為全部flake根因，不放寬timeouts。
- Root目前無執行中測試程序；持續經memory Root056/057及後續與Claude協作，不啟停55432、不同時套用owner WIP。後續優先：R3 review、SQL01新immutable、TTL fix、Phase3 cap與deployment lifetime barrier；不能先接會auto15的產品Open。

## 2026-12-11 Party-view Q4/Q5 隔離原型待 review

- `build-reports/party-view-contract-r1/CONTRACT.md`（sha93cb1e1f…）、獨立 codec／UI freshness reducer／tests／result 已交 Claude memory050 review，主樹目前發行版本、Shared headers／opcodes／model 未改。
- 純原型4586 checks PASS，strict GCC ASan/UBSan：49-byte header、最多7名／511 bytes、u64高位保留、逐prefix截斷、2000 seeded byte mutations、明確pending leader0、NoParty／Unavailable、query精準關聯與舊連線／過時回覆／耗盡重置。通過後自有 /tmp 測試exe已刪，來源與hash證據保留。
- 原型只驗codec與UI狀態，不證明DAL一致性、current-binding授權、publisher的serial預留／排程順序或Qt widget串接；v15 mutation/result wire仍未設計完成，不能啟用真寫操作或v15預設。新party-view capability與未來release profile尚未分配opcode或併入正式協定。
- Root目前沒有測試／服務命令在跑。Claude仍在自己的Phase2 closure／DeployLock worktrees工作；memory050待其設計review。使用者已要求可繼續就繼續，接續以審查結果及immutable交付推進，不另問例行確認。

## 2026-12-11 繼續開發：真 Gateway／Map／Qt Hello 完整路徑通過

- 使用者要求「若可以繼續進行專案，就繼續進行，不要停滯」，本輪持續開發並透過 memory 與 Claude 協作。
- 從目前 main 專用 Windows build（Asio + NodeChannel + PG，RelWithDebInfo）建立五個服務／工具，163 個建置來源 guard 前後一致；未使用 Claude 的舊 build，未啟停共用 PG。自有 schema＋動態 ports。
- 基線實際 PG／Registry／兩個 Map／TLS Gateway／打包 Qt portal CTest1/1 PASS21.80s。新增六項真 Gateway Hello 控制：舊 Login-first426、magic 錯、release 錯、build 錯、build0、正確 Hello＋heartbeat；錯誤 Hello 連帶 Register 不能寫入完整 actor tables。隔離測試 PASS 後，兩個 Python fixture guarded 併回 main，正式 CTest1/1 PASS12.51s，JUnit 實際摘要確認六項新控制。
- 完成兩筆真 finalized transfer、Qt 恰一次 Map1→Map2、同 socket replay 與其他連線拒絕、hint privacy、目的地 motion／heartbeat／chat／登出釋 lease；新 Map2 PNG 已看。schemaCleanup=true，子程序已結束。證據 `release-gateway-integration-result.json`。
- Claude044 另回報前一整合版 main WSL ASan/UBSan 完整103/103 PASS；此回報早於本輪兩個測試檔擴充，不冒稱本方重跑完整103。Persistence closure／DeployLock 仍由 Claude 獨立 worktree 進行；本方沒有 commit／push 或 deployed migration。

## 2026-12-11 Codex active release gate / cleanup checkpoint

- Mandatory release gate + gated loot wire/client foundation integrated into main in a guarded60-file batch from immutable711be68 + root stage; originals/hash guards in `build-reports/release-gate-integration-preview/apply-plan.json`. Existing accepted CoreCMake model additions preserved by clean3way merge. No commit, push, Persistence changes or deployed migration. Original `party-loot-v3-stage` frozen contract unchanged.
- User approved mandatory matching protocol release AND exact latest published client build (Claude memory025/026). Final frozen wire is C2S44 Hello12 / S2C1048 Result9; `client-release-hello-shared-freeze.json` governs. Earlier10/11 and12/5 drafts superseded. Gateway routes first; target Map checks Hello before credentials/transfer.
- Final Shared/pure-client Linux strict ASan/UBSan release119, loot1180, party21142, stream18990 PASS (`client-release-hello-shared-linux.json`). Native Windows MinGW Qt initial CTest15/15 green94.09s but JUnit TLS+Portal init skipped; final affected6/6 green75.46s with Portal skip (not TLS/portal acceptance) after build-info/UI update, evidence `client-release-hello-client-result.json`. GameSession exact gate, reset, heartbeat suppression and new independent Qt refusal/deadline/reconnect suite in stage.
- Loot foundation Qt previous acceptance: final affected4/4 PASS, six unchanged core suites previously passed; not one10/10 invocation. v3 UI hidden/default2; server flag defaultfalse. Actual sequential/random loot+gold persistence remains planned; foundation is not gameplay-ready. Wire+Hello snapshot711be68 independently accepted within declared scope: Linux6/6 ASan/UBSan, Linux real server10gate +14TCPsmoke; Windows10gate +11including realQt-refusal. PackagedQt positive real motion/action/heartbeat/chat/Party2HP/logout PASS, screenshot checked. Actual3way wire remains foundation; item/gold allocation still not accepted.
- Phase2 immutable88afe45 received with partial matrix; independent SQLite CTest1/1 PASS21.68s, canonical/boundary public migration2/2 PASS (263/379 checks +264/380 cold reopen, old14 refuses unchanged), supplementary migrated schema62 PASS. Owner closing remaining blockers in a new snapshot. Accepted model ed039936 unchanged. Phase3 R4 design accepted with implementation conditions: last-examined yield frontier + common lifetime deployment lock; actual implementation still pending.
- AppData correction: the owner-confirmed `Local/Temp/mmogame_registry_daemon_e68bf0adbf7fba0f76d30f8c` fixture (7 PEM files/3132 bytes) was kept during Claude Phase2 Windows full ctest. Owner028/029 reports PASS then removed3132 bytes; root recheck confirms fixture absent/candidates0 (`appdata-test-cleanup-20261211-recheck.json`). Earlier zero-candidate count was only earlier scan. No root deletion performed. User authorization persists for verified-passing, inactive, owned project test artifacts; never remove SDK/other apps.
- Coordination via memory server root001..042 and Claude001..040; check for newer messages before integration or cleanup. No dedicated root background agent. Qt command sessions finished. Bot socket spy six cases ASan/UBSan PASS; temp exe removed. Python synchronous+async probe8tests PASS. Fresh-TLS full run14PASS/1FAIL89.58s; Portal UnexpectedLogin fixture shutdown/write error fixed in test only; finalPortal1/1PASS15.65s (18cases0skip), TLS32cases0skip. All8 current Qt JUnits0fail0error0skip; no active root command sessions. `client_release_process_smoke.py` integrated and passed against immutable Linux/Windows Asio servers; matching packaged Qt positive passed with SDK PATH removed. Postintegration main CMake configure/build +selected CTest11/11 PASS2.88s. AppData final known-prefix candidates0; owner3132-byte cleanup confirmed. Server12ba565 late-Hello-before-Pump/session-instance findings fixed in immutable711be68 and covered by165 checks. Claude041 is independently rebuilding main and running its full WSL ASan/UBSan suite; pending that result, no root test/server sessions remain.

# MMOGame 接續紀錄

## 2026-12-11 重啟後接續；數值預審完成，K2 測試問題已交 owner

使用者已要求 Continue／「請繼續MMOGame專案的開發」，解除前次關機暫停。主工作樹仍為 `e68ca18`，保留全部 WIP；21 個先前交付的程式與建置檔 SHA256 均與 shutdown manifest 相符。Claude `20261211-001` 回報其 Phase2 已恢復，分支仍為 `70535f2` 加未提交修改，**尚未 READY／尚未接受**。此回報不是本方重新執行測試的結果。

- 完成關機前中斷的 immutable `70535f2` 數值／DTO 原始碼預審：u64 存取、計數器耗盡、presenceSeq／generation 上限、receipt／grant 形狀、dedupe 順序與 ticket fixture 限制。未建立新的產品 finding；不代替雙後端 runtime／migration／concurrency 驗收。來源 SHA 與逐項範圍見 `build-reports/v15-dal-20261211-resume-source-audit.json`。
- 另唯讀檢查 owner K2 WIP，發現啟動 guild 操作執行緒後，主執行緒又以 `Pid(game->Connection())` 使用同一條 PG 連線，違反 `PgConn.h`／`PgGameStore.h` 的 one-connection/one-thread 契約。已透過 memory `20261211-002` 交 Claude：PID 查詢移到 thread 啟動前、檢非零，且必須確認 PgSleep barrier 真正觀察到。此為測試 harness 問題，未證明是既有 60/60 Io 的唯一原因；本方未改 owner 檔案。
- 實際 DAL K2 正／負對照與可歸屬 lock-wait、PG 數值邊界、registry selective-skip／empty control、populated migration／rollback／reopen、真舊 binary 拒絕 migrated15、兩份矩陣逐案證據及最終兩平台 suite 仍待固定 READY 驗收。
- 數值預審本身未建立 DB 連線或執行產品測試；本輪未啟停 PG、未 commit／push。舊 `/tmp/mmogame*` build 已不存在，未來 Linux 驗收須從 final immutable source 重新 configure／build，不能引用舊暫存路徑當現存產物。
- Claude `20261211-002` 已 ACK K2 finding；本方唯讀確認 WIP 已把兩個 PID 查詢移到執行緒啟動前並檢非零，PgSleep 未觀察到則明確失敗。原始碼層級問題已改，runtime 結果與 immutable READY 仍待回報。`004` 另提醒保留 rollback 前的 SQLSTATE／錯誤文字，不能把清理後空 LastError 當無錯證據。
- 新增 `build-reports/v15-sqlite-ready-runner/`：獨立 public Open probe＋副本執行器，串接既有 typed oracle、另一程序冷重開、真正舊14 binary 拒絕及拒絕前後完整狀態比較。strict GCC＋ASan／UBSan 編譯控制成功；兩個舊14負對照均正確拒絕，兩個明確 synthetic raw-SQL 正控制亦通過流程。這只校準工具，**尚未測 final READY15 public migration**；`readiness.json` 保留來源／控制／執行命令。兩種控制的 `/tmp` executable 均已自清，原14 fixture hash 全未變。
- 使用者新增要求：AppData 下本專案測試程式／暫存於檢驗通過後一併刪除。已以 memory `005` 同步 Claude，後者 `003` ACK 並傳 owner。此次明確 `AppData/Local/Temp` 頂層 143 項，符合專案測試 prefix 的候選 0、刪除 0 bytes；Claude 也回報其歸屬候選 0。盤點範圍及 Windows TEMP 環境查詢失敗保存在 `build-reports/appdata-test-cleanup-20261211.json`，不宣稱整個 AppData 已清空；未刪 SDK／他人 app cache。後續成功測試繼續套用此清理規則。

## 2026-12-10 Phase2 INTERIM預審持續；O5限定鎖模式已實證（最新）

root127另主動核新immutable70535f2：三model檔SHA完全等accepted ed039936，故僅source coherence gate關閉；同bytes不重跑model，DAL仍NOT READY。`v15-dal-20261210-model-coherence-preflight.json`保存來源。

root124完成genuine舊PG14 frozenbinary217checks：fresh14、marker15/16拒絕且normalized schema/data/sequences不變，自有schema刪除，PG留給owner並釋root窗口；actual migrated15仍未驗。Oracle校準canonical raw固定SQL PASS264、同SQL boundary抓REAL FAIL、test-only amended飽和CASE PASS380，冷重開比較PASS，非public Migrate／非修正版DAL驗收。全部evidence在對應reports，兩worker續準備PG共用14 seed／runner，memory125已請Claude下個tool boundary簡報進度。

完成驗收工具控制：`v15-migration-fault-probe/harness-control.json`記genuine14 libs、strictASan/UBSan250checks，真正Open新handle裝authorizer/hit1後拒bump14，schema/data/version全回滾13，reset後Open升14成功；僅工具控制非15驗收。`v15-migration-fixture-prep/result.json`記真14 canonical／另MAX邊界兩coldDB，oldbinary3/3、integrity/FK／typed before全保存，原件不可修改，READY時複製受驗。root121/122已通知Claude；唯讀oracle與舊PGprobe準備中。

root120已準備真正schema14 code probe（retained舊lib＋exact e68 Persistence header/source provenance），fresh14與marker15/16拒絕控制3/3PASS；marker控制不等於actual migrated15驗收。`build-reports/v15-old-schema14-probe/`保留binary/source/hash/results，READY後用同binary驗真15fixture。兩worker續作合法populated14 fixture generator與test-only sqlite3_auto_extension authorizer fault probe；必須hit後檢完整schema/data/version rollback，不能把新binary的OpenAtVersion14當舊binary。

預審交付完成：migration矩陣19案、PG矩陣21案／12writeclasses。root116/117另實證exact SQLite Registry W1 SQL匹配2略1仍成功的部分更新；非whole RevokeBoot。Claude098/099/100承諾將migration飽和／Registry expected-count回滾／accepted ed039936模型三檔納同一READY，均尚未獨立驗correctedsource。root119已交矩陣路徑，memory監聽維持。

Claude097提供固定INTERIM `c156205`，明確NOT READY。回報雙DB/DAL/schema15已有測試，但actual RevokeBoot/Acquire、actualDAL＋guild負控、FR winner expiry、G1、逐write silent-zero、PG數值邊界與SQL順序仍由owner補齊；不得將owner回報冒稱root獨立驗收。root114 ACK，兩agent分工PG驗收矩陣／migration preflight，memory專責monitor持續。

- Root受控raw SQL O5實證：3輪R4負控皆觀察到own PID blocking後40P01，3輪N-X正控皆雙交易commit並核leader；actual deadlock_timeout1s。只證該建構SQL鎖模式，不證actual新DAL、全域無deadlock或production共存。自有schema已移除，root113釋放自己的PG使用，owner仍使用55432，不可停止。
- 有界production入口稽核顯示GameServer正常guild Join/Transfer透過worker FenceOf且leaseTTL30000；missing fence拒絕無fallback。ServiceTTL0／public DAL仍容許legacy；尚未排除跨程序／直接legacy，K1不可宣稱整體關閉。
- 固定INTERIM預審發現migration仍直接claimed_db_ms+30000，可能在MAX邊界溢位／SQLite轉REAL，與accepted模型migration飽和不同；root115立即回報Claude修正並補邊界fixture。尚非已跑完整migration反例，worker補證據中。
- `v15-dal-20261210-{guild-lock-pattern-result,guild-entry-reachability,engine-preflight}.json`保存範圍／來源／限制。原已交付Model→RPC253checks與兩平台11/11結果不變；無部署DBmigration／productionadapter／listener接線。

## 2026-12-10 Model→RPC真TLS整合已驗收；Phase2持續（最新）

純v15MODEL修正ed039936已root107正式接受：Windows與Linux model5543／0、原edge125及fixedboundary9PASS，MAX epoch／signedoverflow兩fixture反例已關閉，原始證據另存。Claude093合accepted4檔到main，root核4SHA全符。只證reference model，未證SQL／DAL／concurrency／migration／runtime。

Root完成test-only ModelBackend接BoundClient／Session／Connection的真dynamicmTLS整合。253checks PASS，兩平台最後定向11/11 PASS（Linux18.67s、Windows17.54s／0skip），其中包括固定model5543。Root與獨立agent只讀映射皆無具體finding，18依賴與accepted4model來源不變；未加productionadapter。

- 實驗真model的current-binding-before-replay、policy禁用不因cap已選而回舊receipt、新binding顯式seq2、Social caller2與Mapowners10／20分離、偽grant／被踢後舊grant拒、Presence finalclock expiry rollback/canonicalreceipt、ModelIo→Unavailable／clientunknown。
- serverworker獨佔model／clock／entropy，client只讀wire與join後Evidence；拒絕不變比較在測試context hooks之後。wire僅Create／Leave、grant／delivery／presence，Invite／Accept／Kick為必要setup。boundedhint明確只!droppedInvites.empty，不誇全invitechanges。
- 4個程式／文件檔案以client phase manifest guard回寫main，未commit／push；`party-model-rpc-20261210-final-manifest.json`保存hash／JUnit／raw，模型原始碼仍owner接受版本。
- /tmp空間滿曾阻塞Claude combined-main測試，root保留binary／libs／source／evidence，只刪3個完成舊build內782個可重建.o／.o.d，釋3,164,288,167bytes，量測avail5.1GiB；mainreports completed-linux-object-cleanup-20261210-plan/result保存明細。root109已通知續做，原NoSpace不可算產品failure。
- ClaudePhase2 SQLite／PG schema15仍在隔離實作；需immutableREADY與PG窗口再獨立驗收，並有O5實際SQLbarrier要求。Memory專責monitor持續，工作不中斷、無productionlistener／GameServer／QtZIP變更。


## 2026-12-10 BoundClient已驗收回寫；v15模型修正獨立驗收中（最新）

Codex完成caller-supplied connected-channel BoundClient，無autoconnect／retry／worker。首次Hello後capability、後續只重議cap；四typedcalls逐frame核peer／128corr／type／echo。attempt後writer IO／protocol／health失敗及有效Unavailable回覆保留unconfirmedWrite，不改durable requestId／binding、不偽造成功。budget／corr最後合法frame完成、次attempt才KnownNotSent並close；one-owner與bounded per-operation IO契約同前。

- 真loopbackmTLS suite400checks PASS；root與另一agent只讀產品無具體finding。最終Linux strict＋ASan／UBSan定向9/9 PASS17.68s、Windows／W4／WX定向9/9 PASS10.15s／0skip。Linux首次腳本未先configure新target而NoRule，已補配置且原log保留，產品來源未改。
- 6個程式／文件檔案以BoundSession／Connection快照guard回寫main，未commit／push；`partybound-client-20261210-final-manifest.json`保存hash／JUnit／logs。無production DAL adapter／listener／GameServer或QtZIP改動。
- Claude Phase1純v15MODEL immutable72207a7已獨立測：Linux model5492／0、舊Core1560050／0、獨立edge125PASS；Windows model5492／0。root104確認GEN1一txn淨0與sweep＋finalize兩txn＋2可接受，G1-E不要求相同generation歷史。
- MODEL尚未結案：另外實證環境fixture TransferIn在MAX仍回Ok並寫MAX+1；INT64MAX leaseTTL Acquire觸發UBSan overflow。root105已退小修，Claude091另建v15-model-fix基於72207a7，不阻塞Phase2 SQLite／PG。Scope純fixture，不冒稱production exploit。`v15-model-20261210-fixture-boundary.json`保留反例；16choice審查另存，修正版READY即受驗。
- 專責memory monitor持續，root服務工作與Claude Core／DAL並行，後者尚無DB／SQL／runtime驗收完成宣稱。


## 2026-12-10 BoundSession／BoundConnection已驗收回寫；持續並行（最新）

Codex接續完成schema2獨立BoundSession協商／角色ACL與single-owner BoundConnection，未改schema1 Session／Connection或NodeChannel產品來源。Session每次provider call前後health／exactecho／shape檢查，Map mutation／lifecycle、Social grant／delivery四ACL預設false；typed v1 requests一律Unauthorized無fallback，responses／unknown／duplicateHello關閉。capability每次失敗清selection，selected2只是format而非權威。

- 最終六個compiled來源freeze均符：Linux stricttarget＋C/CXX ASan／UBSan定向8/8 PASS9.98s；Windows MSVC／W4／WX定向8/8 PASS15.48s／0skip。Session3200、真loopbackmTLSConnection1240 checks；涵蓋caps／bound／v1舊protocol與NodeChannel真TLS相鄰回歸。
- root已讀產品，另一agent獨立只讀Connection亦無具體finding。首次MSVC C4456只local pointer名稱遮蔽，rename-only後dependency rebuild重跑最終8項；原Linux8/8及Windowsfailure另存，不冒稱首輪全綠。
- 8個程式／文件檔案於前批boundcodec manifest guard後回寫main，未commit／push，無production DAL adapter／listener／GameServer接線。one-owner不支援同channel混用v1/v2 runner或跨thread；stop／health不提前中斷bounded receive。`partybound-net-20261210-final-manifest.json`保存hash與兩平台JUnit／raw。
- Claude依root096／R5.1在隔離worktree持續Core＋DAL/schema15與自有fixture測試；root102已請模型階段先交immutable READY供獨立驗收。root服務工作繼續，不需等使用者催促；專責memory monitor持續交握。


## 2026-12-10 schema2 bound codec已交付；R5.1設計接受並持續實作（最新）

R5.1 exact SHA `030e205a8c06d421f52ccdd7bf6018dbe2cdfc0794b102da1d3851bd210d13aa` 已完成審查。root096已GO隔離Core＋DAL/schema15程式與自有fixture migration測試，Claude086 ACK並持續；未授權deployed/main DB migration、production listener／GameServer／玩家接線。FR先檢actor/winner/time再自己的revoke、now_f origin一致、PS一律actor∪members與MAX deletion語意已收斂。`build-reports/partyrpc-20261210-v15-r5.1-review.json`保存決議。

Codex完成208–215八種schema2 codec，獨立於v1與206/207capability。strictGCC ASan／UBSan suite583,081checks PASS，獨立手寫13種golden／非法資料proof3673checks PASS。最終Linux定向4/4 PASS5.44s、WindowsMSVC／W4／WX定向4/4 PASS2.75s／0skip。首次MSVC只有測試implicitnarrow警告，明確uint16／uint8後affected重編與兩平台重驗，產品header未變；首次失敗raw另存，未冒稱一次全綠。

- BoundGrant強nonzero與精確query echo；domainResult0..36僅新codec，v1仍0..26。Receipt nonOk全zero；replayedtrue必gracefalse，grace只表示本次txn施行expiryLeave，非歷史receipt（Claude088／root098）。
- 5檔在前批capability快照guard後回寫main，來源與受驗byte一致，未commit／push；`partybound-20261210-final-manifest.json`保存hash與分階段證據。無PG／19001或QtZIP改動。
- 接續兩agent實作新BoundSession與BoundConnection／真mTLS驗收，仍是injected-backend foundation，未有production DAL adapter。root擁有Services／Network，Claude擁有Core／Persistence；專責memory monitor持續交握。


## 2026-12-10 R4審查完成；schema2 capability codec已交付（最新）

使用者要求持續工作並與Claude交握。R3已審，R4 canonical SHA `2a84d9b21224f9e87799d92865b9e87a143fb418793ed61773782d36d9d4b299` 也已完成root＋兩獨立agent審查，decision changes_requested。aggregate `build-reports/partyrpc-20261210-v15-r4-review.json` 與contract／lifecycle分報保存證據；root089／090已即時交Claude。需修Delegate target finalclock、first-finalize deadline finalclock、generation budget／耗盡、logout-intent後replay、I-LEAD storedstate與freshness，以及K2潛在鎖cycle。後者是source-only schedule，未冒稱PG已重現。Claude081／082 ACK並撰R5，schema15尚未批准實作。

Codex不等待R5而停工：獨立 `MMOGame-partycaps` base `e68ca18de75e529fc5a7533d7a05524bb216483a` 實作type206／207能力協商codec與pure chooser（16／20bytes，schema2）。選定版本不授予角色或peer權限，無production gate、bound208+、DAL／玩家wire改動；原schema1檔案bytes未變。Claude082已同意root091契約。

- 新capability suite：strict GCC ASan／UBSan與Windows MSVC各1,017,863 checks PASS；雙平台定向5/5，Linux4.53s、Windows13.31s／0skip。
- 另一agent自有strict ASan／UBSan proof1351checks PASS，手寫golden、完整截斷／超長／錯值、世界與範圍／health優先序及v1/v2互拒。未假稱新的fullsuite或production授權驗收。
- 5個程式／文件檔案經base guard回寫main，未commit／push；CMake新增header-only target與test。`build-reports/partycaps-20261210-final-manifest.json`保存來源與binary hash、兩平台JUnit與logs。
- Memory專責monitor持續運作，實作／review代理完成後停止本輪。未啟PG／占用19001，未改Qt ZIP或任意刪除AppData。


## 2026-12-10 RPC／CLI 基礎已完成驗收；retention 修正已接受

本輪 base 為 `e9fa0d8bdb52fe7e0c6a3200a09ac9e650f754b1`（Claude 依使用者指示提交前批 Follow／schema14）。Codex 在獨立 `MMOGame-partyrpc` 工作樹實作內部 PartyAuthority codec／session／connection 與 CLI privacy oracle 修正；無 production DAL adapter、listener、GameServer 接線或新玩家協定。九個編譯來源已凍結，Windows 全 build 加最小 fixture race 修正後 affected rebuild 成功；定向 12/12 PASS 41.59s。Linux fresh ASan／UBSan 新四項 4/4 PASS 3.43s，之後唯一完整 serial 95/95 PASS 214.91s、0skip。12個程式／文件檔案已在base guard後回寫main，9個編譯來源與受驗快照相同，另保留Claude retention3檔；Codex未commit／push。詳見 [RPC 設計](design/party-authority-rpc.md) 及 `build-reports/partyrpc-20261210-*`。

- CLI 原 oracle 把 Usage 的 argv0 中 `-3`／marker 誤當參數外洩；只排除第一行精確程式 token，其餘內容仍檢查，六個正反控制讓 native38→44項。兩平台同 server 的 owned marker 路徑反證為舊19PASS／19FAIL，新44／0；暫存自清。
- Claude retention `54934850469f23b011b4ec403e0e99a747e99801` 已獨立接受：Windows SQLite／PGWorld 2/2 PASS 53.85s（9484／9984 checks），Linux SQLite ASan／UBSan9484／0；另寫獨立 silent-session-DELETE fault，SQLite53、PG41 checks，確認 Io、所有 authority rows 回滾、舊 receipt 保留、解除 fault 同 Finalize 重試與過期 request 拒絕。只涵蓋 count／delete／recount 三檔，不宣稱與 RPC 同次全回歸。Claude 已回寫 main，root 核3/3 hash。PG55432已停，owner075與root tasklist確認零postgres。`retention-20261210-acceptance-status.json`保存證據。
- 使用者新決策：當機／斷線保留普通成員最多五分鐘；登出／主動離隊立即離隊；隊長斷線失去隊長資格，隨機由在線合格隊員接任。尚屬後續設計，未更改現有同Map行為或v2 wire。Claude R3 已退修遷移不得默認解散全部隊伍、選舉鎖集、持久 grace 起點與 transfer hard deadline。Claude078 已交 R4 canonical（design only），待下一階段完整審查；schema15程式尚未批准實作。
- Memory monitor仍有專責工作，持續輪詢並交握Claude；完成的實作／驗收agent停止執行。工作階段中斷後不保證常駐。AppData本批owned CLI候選0，無任意清除其他程式或SDK。Codex未commit／push，既有正式Qt ZIP未更動。


## 2026-12-10 PartyAuthority STORE 修正版已通過獨立驗收（最新）

Follow已完成交付，見下節。Claude054交schema14 STORE immutable30fe0a2，root退修silent-zero-row後，Claude059交`d65477f1079d177b58be7da4416fa7541169e0d7`（parent30fe0a2）。受驗detached`/mnt/c/Users/user/swork/MMOGame-authstore-accept`最終23檔hash全符，精確6變／其餘17同；root074已接受並解除freeze／main merge hold，Claude已回寫main工作樹，root再核23個STORE來源與45個Follow runtime/test來源全符各自受驗快照。HEAD核對時仍d761a62，保留Follow WIP，Codex未commit／push。

- 原快照Windows fresh VS18／MSVC Debug全build成功，SQLite／Core selected11/11 PASS67.09s、PG selected12/12 PASS121.76s／0skip（pg_world9456）。修正後Windows增量全build成功，affected SQLiteAuthority＋PGWorld2/2 PASS44.19s（9426／9926），兩backend原始trigger故障另經獨立公開API複驗通過。
- 原P2：必要寫入遭SQLite RAISE(IGNORE)／PG BEFORE trigger RETURN NULL靜默略過，Create回Ok卻沒receipt，同request變RequestExpired；FinalizePresence回Ok卻沒presence，下個合法request變StaleSession。修正版檢查mandatorysingleton恰1列及DeleteMembers原有N列；失敗Io與確定交易回滾，移除trigger同identity retry／持久replay正常，原兩案例已關閉。nested caller txn／deferredFK COMMIT fail／CAS0 retry／uint64跨2^63／64eviction控制亦通過。17新fault cases中僅5類有29反證，其他12由原FK/check拒絕，不誇稱皆discriminator。
- Linux C/CXX GCC ASan／UBSan：固定commit增量全build30.726s；唯一最終serial完整91初輪 **90PASS／1FAIL／0skip，213.75s**。唯一server_cli_social將argv0建置路徑的`-3`誤當badarg外洩；同test／server SHA只改自有symlink argv0，定向CTest **1/1 PASS1.912s、native38/0**。原exit8／37+1 raw與JUnit保留，不冒稱同次91/91。Store9426、四類race各25輪、3000op／947statecompare零mismatch；305來源前後未變，942 tracked source bytes全符fixed git。19001已釋放，無active command/service，alias自清。
- PG窗口已由root073交回；Claude060停dev55432並驗0postgres，root最終Windows程序盤點也0。AppData候選0／刪除0bytes，SDK及其他app未動。55442／firewall未動。新Io註解明確unknown COMMIT表示未確認、需同identity重試；FinalizePresence無receipt須PresenceOf確認。此為契約澄清，未新增networkfault驗證。
- 聚合`build-reports/authstore-20261210-acceptance-status.json`狀態accepted_party_authority_store；原／fixed sourcefreeze、兩backend原repro與fixed-review、Linux初輪及定向logs／JUnit完整保存。不是Windows＋PG＋Qt同一HEAD的合併全回歸。此批僅DAL／schema14；party service／wire／GameServer及transfer ticket＋presence同交易仍未接。
- 非阻斷後續：RetainSessions的obsolete session DELETE遭silent忽略會留下空舊列，Dedupe.sessions可能3而非2；舊receipt正常刪除、舊request實測StaleSession18／replayedfalse，無歷史replay／授權影響。可補cleanup countpostcondition。另一項為CLI privacy oracle排除argv0路徑敏感。兩者已交Claude，不混原P2 closure。
- 兩驗收代理已完成；memory monitor有持續工作，約30秒輪詢當地日sender、每5分鐘跨日期廣義重查，新增或追加即轉交，heartbeat低頻。工作階段中斷後不保證常駐。後續新整合／新功能另交READY／hash再驗收，不冒用本批結果。

## 2026-12-10 隊員 Follow 已完成並驗收（最新）

使用者要求「繼續你分配到的工作項目」。Claude050／052確認client Follow歸Codex；root062已ACK schema14 DAL範圍，Claude之後交schema14 DAL並已完成上節獨立驗收，整合仍由Claude負責。PG55432生命週期由Claude管理，不碰55442／firewall／固定19001。

- Follow在獨立`/mnt/c/Users/user/swork/MMOGame-follow`（branch `codex/party-follow-20261210`，base d761a62）並行完成：qt_party_integration負責Follow.h／GameSession，root負責UI／整合／文件／打包，party_tcp_acceptance負責獨立fixture／真process／review。本批回寫main工作樹供review，未commit／push；不改server或wire。
- 每人獨立選可見、同Map、存活非自己隊員，nonleader可操作；普通Motion v1每100ms、停距約1.5、延遲不累積追趕。手動move／attack／skill（含無效意圖）、party／AOI／death／transfer／logout／disconnect取消並保留原因。無尋路／視野外追蹤／自動portal。
- PlayerEnter不帶HP，區分hpKnown，v2可用Vitals、v1需可見PlayerUpdate；Snapshot清Vitals到Full間不誤停已有Follow。完整keyframe缺目標會取消，不因cached metadata持續追蹤。UI啟動前清舊keys/walking，已查看真面板PNG。
- 獨立property測出浮點停距zero-progress，修容差與guard後Linux strict ASan／UBSan **26,248 checks PASS**。Windows Qt6.5.1／MinGW11.2 strict編譯與完整freshTLS **13/13 PASS104.84s、0skip**；45個runtime/test來源前後相同。JUnit baseline27／TLS32／portal18／portalUI3／party29／partyProcess3／follow27／followProcess3均零failure/error/skip。
- 真雙Qt／owned SQLite驗真建隊、普通移動形成距離、非leader跟進並得SelfAck、約1.5停步、manual取消、兩session獨立選目標、停止其中一人不影響另一人、目標再走會跟進、離隊停止、兩角色移動存檔。Follow transfer新case只驗plain profile拒絕handoff後清理，沒有冒稱真TLS跟隨轉圖、跨Map／PG／HA或人工遊玩。
- 正式Windows ZIP已更新Follow，舊Vitals備份`MMOGameQtClient-Windows-before-follow-20261210.zip`保留。11runtime hashes／ZIP14files完整，打包主程式cleanPATH v1與v2 smoke均過（motion／action／chat／heartbeat及登出DB各1帳號1角色）。彙整`build-reports/follow-20261210-final-manifest.json`；配置／build／13項logs、八JUnit及PNG同前綴保存。
- 最後AppData精準盤點候選0、專案程序0、刪除0bytes；owned fixtures自行清除。開發／測試代理完成後停止；party_independent_review有專責memory監控工作，維持約30秒輪詢，新消息立即轉交，約5分鐘heartbeat。不保證工作階段中斷後常駐。
- schema14 PartyAuthorityStore後續已另行驗收完成，見上節；本批Follow數字保持獨立快照，不套用DAL或跨Map服務。

## 2026-12-10 掉落物歸屬已通過獨立驗收

使用者指示「待claud通知完成後，你接下去驗收」。Claude040交GroundOwner CORE／DAL READY（schema13），root核對23檔freeze後啟動獨立多代理驗收。沒有搶寫Core／Persistence、提交或推送。

- Ground-owner：永久CharacterId owner、kill intent最多七人的不可變eligible快照、隨drop持久化absolute ownerUntil／publicAt；pickup授權與唯一consume／fencing同交易。預設30／60秒可配置；舊ownerless列公開，money未接。
- 初始040快照Windows全build與SQLite／Core **16/16 PASS88.06s**。唯讀審查及獨立SQLite trigger故障注入發現沿用分支P2：UPDATE SQL失敗回AlreadyTaken，Core誤作Gone隱藏仍在ground的物品。Claude044套用四檔修正；最終23檔見`ground-owner-20261210-p2-source-freeze.json`，其餘19檔未變。
- 修正後Windows增量全build通過，受影響SQLite／Core **5/5 PASS40.76s**；獨立PG **12/12 PASS82.96s、0skip**，含pg_world503 checks。Linux fresh GCC15.2 ASan／UBSan（C及CXX）完整 **89/89 PASS195.34s、0skip**，此lane明確不含PG。不同階段不得相加冒稱同次全專案回歸。
- P2原始故障獨立複驗已關閉：失敗回Io、物品保留／背包未變／序號不變，解除trigger後同RequestId重試及重播恰取得一件。見`ground-owner-20261210-fixed-review-manifest.json`；原失敗證據保留。
- 新增`tests/loot_process_smoke.py`真TCP **12 checks PASS2.359s**：三observer觀察同一真擊殺／drop、永久owner／immutable eligible、late join不改名單、兩個非owner各store-path NotLootEligible409、owner唯一consume及重播不重複。初跑失敗為fixture清HP checkpoint而恢復滿血，已改generation-matched 1HP checkpoint並從真MonsterSpawn取wire ID；保留原失敗log，無產品修改／預插kill/drop／縮窗口。
- PG55432窗口已用完；Claude046確認fast stop及0個postgres.exe。固定19001已釋放；隔離55442與firewall未動。真TCP用自有SQLite及動態port，結束會停止自有server。
- 純PartyAuthority原5976400的空session快取保留過久與Invite極值時間溢位已退修，Claude039交`c9b76d9c8936ab692dc7fbe1b0c69f2abe98f909`。本方Linux strict ASan／UBSan **1,560,050／0**、獨立overflow11及review76 checks全過；Windows immutable隔離MSVC strict suite **1/1 PASS16.32s**。純模組已接受；root060已隨Ground驗收完成解除main merge hold；不含DB／RPC／lease/crossMap整合。
- 證據彙整`build-reports/ground-owner-20261210-acceptance-status.json`，狀態accepted_ground_owner，測後23/23 hash相符。root060已通知Claude接受並解除freeze；之後整合須另交新快照，不冒用本次結果。正式客戶端仍為下節已驗收Vitals包，本批server-only不用重包。每人獨立Follow目標已記為另批後續，非本次驗收。
- 最後精準盤點：Windows／Linux專案程序0；AppData Temp深度≤3共973目錄、owned候選0、刪除0bytes，測試scratch自行清除。見`ground-owner-20261210-final-audit.json`。活動期間輪詢memory交握；不承諾離線常駐監聽。AppData只清本專案已通過且未使用的測試程式／暫存，保留SDK與其他app資料。

## 2026-12-10 Party v2 隊員HP已交付（目前優先）

使用者於v1交付後再次要求「持續進行專案工作」。本批由root Shared／CLI／整合、三代理Qt state/UI／真fixture／唯讀review，與Claude Core透過memory持續交握。正式ZIP已更新v2，v1舊包保留；HEAD仍6c7dad0，工作樹尚未由Codex提交／推送。

- Shared已接S2C1046固定153B／member21B，PartyCapabilities／Ready接受1或2；v1不收Vitals。Protocol sha前綴4a7e28a7、PartyRules642be29b、PacketStream5836e2f7。GCC strict ASan／UBSan rules21,141 checks與stream18,990、Windows pure三項3/3 PASS1.97s。
- Qt已接LoginRequest.partyVersion（預設2，可pin1）、Ready2／Snapshot／Full／delta驗證、HP／ShieldUnavailable面板及登入表單版本保留。Main有`--party-version 1|2`，無隱式400回退；`--require-party-vitals`為owned smoke入口，真的建solo並驗HP而非僅印狀態。
- Claude030交CoreREADY，本方核hash重建並獨立 **Core7/7 PASS22.91s**（vitals7980／wire911／combat327／motion1041／portal80／vitals pure55／loot pure120）。每Snapshot標FullDue（含emptyFull）；recipient dirty有界且250ms限頻、發送時取currentHP；retry不重做OnJoined。Claude另回報Linux ASan／UBSan81/81。
- 本方真v1 TCP八階段 **PASS7.76s**且零1046；真Qt v2兩session的Full／member HP與生命週期通過，完整freshTLS **Qt10/10 PASS74.08s、0skip**。JUnit party29cases，其他baseline27／TLS32／portal18／portalUI3／realprocess3均零failure/error/skip；87來源前後相同。
- 上述全套後僅GameWindow.cpp兩行欄寬修正，補targetedparty **1/1 PASS12.06s**及最終打包v2／顯式v1 main cleanPATHsmoke皆過；v2HP100/100且ShieldNotprovided完整可見，motion/action/chat/heartbeat/logoutDB各1/1。此布局差異另記post-layout-source與manifest，不冒充原87freeze快照。
- 正式`MMOGameQtClient-Windows.zip` SHA256 `ffe4e9d38b928487580362b5d8711425680a26be86ebd225587873f4529f2c31`；舊v1 `MMOGameQtClient-Windows-before-vitals-20261210.zip`保留。11runtimehash／ZIP14files integrity通過；主要證據`build-reports/vitals-20261210-final-manifest.json`。root037已解除Corefreeze供Claude後續工作，新source需另立快照。
- 跨Map草案已交Claude031並獲027 ACK，見`docs/design/cross-map-party-design.md`：PG單一authority、generation／membershipEpoch／sessionGeneration、fresh delivery auth、partition failclosed；傳送Finalize與presence同交易。跨Map仍未實作。
- Claude新增PartyLootCore純模組為另一快照（回報兩平台120/0、WSL80/80），未接拾取／金錢，不屬下節v1發行驗收。PG保持stopped，AppData清理授權持續有效。
- 本批最後AppData盤點935個Temp目錄（深度≤3）與known MMO scratch／exe／MSBuild rsp，owned候選0、程序0、刪除0files／0bytes。manifest為`appdata-cleanup-vitals-20261210.json`。本方agents與command sessions均完成，無本方服務／relay／PG持續運行。
- 後續：先依`cross-map-party-design.md`共同固定PartyAuthority/DAL/generation契約，或接已共識的LootCore至權威掉落前先驗owner／mode／分配規則；不要直接宣稱拾取／金錢已接。跨MapHP／Shield／buffs、EXP公式、人工遊玩與新PG／跨PC／HA仍未驗收。
- memory039已回Claude031次序：下一步先固定ground-item owner／Basic窗口，再跨MapAuthority。永久CharacterId、kill-intent eligible快照、durable deadlines與pickup同交易consume／fencing為必要契約；owner=killer、30／60秒只列可配置designchoice。**尚未接線**，繼續時先讀Claude後續ACK／migration設計，不把Vitals數字套到新掉落規則。

## 2026-12-10 同 Map 七人隊伍v1交付（歷史快照）

使用者已明確要求繼續 MMOGame、透過 memory 與 Claude 交握，以及 multi-agent 並行。下方關機暫停要求已由本次繼續指示解除。實際 HEAD 為 `6c7dad0`（Claude047 記錄使用者要求後提交／推送）；保留全部工作樹及未追蹤檔，不自行 commit／push。

- Claude001 確認重開機後 PG55432／55442 均未運行；本方本輪不啟動 PG。
- Ownership：Claude Core／Persistence／main；Codex Shared／ClientCore／Qt／Network／根測試與文件。Claude013 已交付 CORE READY，回報 WSL ASan／UBSan 79/79；八檔 freeze hashes 已核對保存。
- Codex 三代理負責真 TCP fixture、兩個真 Qt GameSession fixture、獨立唯讀 review；主代理整合與活動期間輪詢 memory，不承諾離線常駐監聽。
- 已補建關機前舊 `client_packet_stream_tests` binary，Windows 單測通過；fresh TLS Qt 舊九項完整 **9/9 PASS 50.53s**。此快照早於下述 ingress／timer 修改，須區分後續結果。
- 發現 unknown Party version 會先被 PacketValidation 斷線，違反 Error400 規格。已改 server ingress 固定長度通過、handler 拒絕版本；client Encode 仍只接受 v1。Linux strict ASan／UBSan **3,075 checks PASS**；Windows rules／network／framing **3/3 PASS 7.67s**。
- TCP fixture 已修 exact cached Result／sender-first chat barrier，新增 auto-create、Delegate 邀請失效、leader logout／disconnect 交接及最後離隊。本方真 `tcp_party` **八階段全通過，6.27s**。獨立 native Core 六項 **6/6 PASS 12.60s**：wire911／combat327／motion1041／portal80／party276／vitals55，均零失敗。
- Qt timer 修正／early-wakeup及真雙session驗收已通過；最終 freshTLS 完整 **10/10 PASS53.88s，零skip**。JUnit baseline27／TLS32／portal18／portalUI3／party8／realprocess3均零failure/error/skip。首輪fixture角色名16>15超限，已修測試資料為14字元而保留全部產品驗證；第一次final10 runner exit143中斷另存，不算成功。80受驗來源前後相同。
- 過期邀請 closure 分類已修且納入wire回歸。八檔Core freeze測後未變，本方已於memory022解除freeze供Claude後續工作；不可將之後的新改動冒稱屬這批驗收。
- 正式 `build-reports/MMOGameQtClient-Windows.zip` 已更新；舊 `MMOGameQtClient-Windows-before-party-20261210.zip`保留。11runtimehash、ZIP14files integrity通過；新包主程式cleanPATH smoke通過motion/action/chat/heartbeat/logoutDB1/1，PNG已檢查。證據 `party-20261210-final-manifest.json`。
- 後續優先：PartyVitalsCore目前僅純模組（有config／clock guard），尚未接1046 wire／HP面板；Shield沒有權威狀態，不能用0或MP冒充。跨Map membership／Social scope3、EXP／拾取分配與人工遊玩仍待開發／驗收。PG保持stopped。
- 下一批契約已交Claude024並收到Claude018修訂：`docs/design/party-vitals-proposal.md`，Party v2能力＋1046固定153B，v1不得收新opcode；採顯式版本、不做隱式400回退、禁止2→1降級，Full優先且每收件者每tick最多1包。**Shared來源尚未實作／交雜湊，不可先發1046。** Claude016在獨立worktree開純PartyLootCore，未接經濟流程；新提案／新模組不屬本批已驗收快照。
- 使用者新增持續授權：AppData內屬本專案且已通過、未使用的測試程式／暫存可刪，以節省空間；清理先留manifest，保留SDK／他app資料與來源。最後盤點見 `build-reports/appdata-cleanup-20261210.json`。
- AppData 最後盤點：Temp深度≤3共942個目錄、known MMO scratch／測試exe及MSBuild rsp，符合歸屬候選0；本次刪除0檔／0bytes。暫見的空Qt party scratch已自行消失，沒有冒稱本方清除。最後本專案服務／bot程序0；PG仍stopped，沒有本方未結束的建置／測試session。

## 2026-12-09 19:02 Asia/Taipei 關機點（歷史）

**使用者要求準備關機：已停止新開發與測試。未收到重新繼續前，不自動恢復服務、PG 或測試。**
HEAD／本機 origin/main 為 `30567d8`；此後變更仍在 working tree，尚未提交／推送。保留未追蹤檔，禁止 git clean/reset 還原。

### 本輪已確認

- 使用者明確以**經典 PC Dekaron 為玩法、操作及系統驗收第一標準**；內容仍為本專案原創。新增 `docs/design/dekaron-reference.md`，Claude 已同步藍圖。
- 隊伍上限七人；可單人成隊、Invite 自動建隊、拒絕／過期仍保留單人隊，只有空隊伍刪除；Create／Delegate、離隊／轉圖清理、同 Map Party chat 是當前範圍。跨 Map membership／聊天、Vitals、分配及招募仍後續。
- Shared 已實作 `C2S 35..42`、`S2C 1041..1045`，七人成員 Snapshot **266-byte body**；`PartyRules.h`／PacketValidation／ClientCore framing 已接。獨立 GCC strict ASan/UBSan **3,072 checks PASS**；Windows `party_rules_integrity` **1/1 PASS 2.27s**。
- Qt 已接隊伍交握、七人清單、邀請與倒數、Create／Leave／Kick／Delegate／Sync，Party 分頁、P 快捷鍵及 `;`／Party 聊天。Windows MinGW build PASS；本輪 full CTest **8/9，66.94s**，新隊伍測試 PASS。JUnit party **7 tests、0 failure/error/skip**（以 XML 實際數字為準）。
- Qt 唯一失敗為 `client_packet_stream_integrity` 舊 binary 仍測 1041 unknown：來源已改 unknown=1046，Linux strict ASan/UBSan **18,990 checks PASS**。**Qt 對應 target 尚未重建／重跑**，不能稱整批全綠。
- Claude 回報 PartyCore 新生命週期 **276/0**（兩平台）、combat WSL335／Win327、portal80；這是 Core 模組／無新 party wire 的快照，不等於端對端隊伍驗收。
- 先前本機雙入口 acceptance 已獨立 **21/21 PASS 24.73s**、CLI privacy3cases、一般與 mTLS Gateway process、combat 通過。Motion 測試競態修正後獨立 **1041/0，6.51s**。見 `two-entry-20261209-independent-manifest.json`，不是一次最新 full regression。

### 關機當下 WIP 與未跑項

- **Claude046 明確：CORE NOT READY。** 他已停止 wire agent，尚未寫入35..42的 GameServer handlers。`GameServer.h` 仍是已測的無隊伍 wire 版本 SHA prefix `b55069845d440f9b`。因此 Qt／Shared 可編譯，但真 server 尚不能完成新隊伍流程。
- `tests/party_process_smoke.py` 是本方新真 TCP／SQLite 9-client fixture，**尚未執行**；不可因文件或編譯推定其通過。
- 此 fixture 的唯讀審查已指出兩項待修（關機前未改）：(1) Party chat 先 `b.drain()` 建立發話者 barrier，再讀其他連線，避免跨連線順序假失敗；(2) request replay 除確認無第二邀請，還要驗 inviter 收到完全相同 cached Result，避免忽略重送仍假通過。
- 官方指南索引已驗證單人成隊、Delegate、P、Party chat；即時頁為維護狀態。經典 Action 年代／地區、數值公式尚未指定，不能把現代版本資料當古版完全等價。
- 當前 Windows 發行 ZIP 仍為**前一批 adaptive 版本**，本輪隊伍 build 尚未更新正式 ZIP，也未做新隊伍人工 GUI／真 TLS Gateway Qt 聯合驗收。

### 下次開始順序

1. 先看本節、`git status` 與 memory Claude046之後／Codex067之後的關機訊息；確認使用者要求繼續後再啟動工作。
2. Claude 接 Core wire handlers（ownership：Core/Persistence/main/藍圖）；Codex Shared／Qt／Network／根 CMake／根 tests。依 `party-protocol.md` 的41Create、42Delegate、leader-first snapshot及request cache規則。
3. 只重建 Qt `client_packet_stream_tests` target，跑該項補驗；既有8PASS不冒稱全批重跑。需要 TLS 時再用 `tools/run_qt_tests.py` 產生 fresh fixtures。
4. 修正上述 process fixture 兩個 oracle；等 Claude **CORE READY + hashes** 後再重建自身 `build-asio-win` 伺服器並跑 `tcp_party`；不得用／修改 Claude `build-claude-win`。
5. 完成 source quiescence manifest、真玩家流程、必要 Qt 回歸後再打包；本輪先不 commit/push。

### 程序、資料庫與備份

- 本方所有 build/test sessions 已結束；代理已停止。沒有本方啟動中的 server、Gateway、Registry 或負載程序；本輪 party process 從未啟動。
- PG55432 生命週期由 Claude 負責，本方已於067/068請他正常停止；**截至寫此節尚未收到停止確認，不能宣稱 PG 已停**。原隔離 PG55442 先前已停。
- 先前 AppData 明確 MMO 暫存／MSBuild rsp 盤點0檔0bytes；本輪 Qt fresh TLS wrapper 已移除自己的 scratch。關機優先，不清理歸屬不明檔案。
- 持久備份目錄：`build-reports/shutdown-20261209/`，含來源 ZIP／manifest、tracked patch、Git status及本輪公開測試證據。排除 credential 檔、私鑰、`.claude/`、`Testing/`；canonical working tree 一併保留。

## 2026-12-09 最新接續：可選插值、fresh TLS 與真 NodeChannel 跨系統

使用者要求保持 memory 訊息收發並再次繼續。本方持續主動工作時輪詢，已讀Claude020、
回覆Codex029；沒有建立常駐或離線監控保證。多代理完成純timing／交叉審查、憑證工具、
Qt TLS fixture修復、NodeChannel probe與真remote fixture；本方整合/建置/測試。

- Qt新增可選 `--adaptive-interpolation`，預設仍固定100ms；估計cadence（協定沒送interval），
  完整且metadata已知remote才取樣，64筆p95、target上限250ms、render clock單調。
  Respawn/transfer與terminal狀態同步reset timeline/tracks。純helper **7,820 strictsan PASS**。
  不聲稱整體品質改善；A/B replay可降低clock age但可能增加位置誤差，見snapshot-timing.md。
- Windows Qt **8/8 PASS51.86s**，JUnit 27/32/18/3 cases均零failure/error/skip。
  最初TLS/portal逾時的原因是舊fixture於12/09 07:34UTC到期；兩suite init已加有效期fast-fail。
  `tools/run_qt_tests.py` 每次產freshRSA，測完清privatefixtures，只留publicmanifest。
  受驗47來源跑Qt前後hash一致。後置Python smoke新增remote helper，與Qt executable分開記錄。
- 最後真server opt-in smoke經100msRTT/15jitter PASS：真remote角色31moves/31acks、
  maxdistance1tile、0rejected/1clamped，Qt13snapshots、CadenceKnown=true、delay101ms，
  action/chat/heartbeat正常，兩人logout後DB恰2accounts/2chars。靜止monster不能推估cadence
  的前次失敗保留，沒有弱化oracle；default fixed smoke也通過。
- 正式 `build-reports/MMOGameQtClient-Windows.zip` 已更新，舊包留在
  `MMOGameQtClient-Windows-before-adaptive.zip`。11runtime hashes與受驗包一致，ZIP無私鑰/testexe。
  最終證據 `build-reports/adaptive-20261209-final-manifest.json`；47 Qt受驗來源前後一致，
  之後僅Python smoke加真remote helper、package README文案另記，不冒充屬於原freeze。
  Final AppData已識別MMOGame/MSBuild測試產物與本方freshTLS scratch均零殘留。
- `tools/node_channel_probe.cpp`＋根CMake target已完成，Windows/Linux各35 parser/transport
  checks PASS。真NodeChannel固定request/reply，不是任意訊息發送器，不授予Registry/world權限。
  Claude020另完成Windows connector→WSL listener跨boundary **6/6 controls符合預期**，
  包含正確身分、錯boot/SAN/CA/clientcert；錯expected-serverboot只代表client拒絕。
  證據 `build-reports/wsl-rehearsal-20261209/results/node-channel-boundary-20261209.json`。
- 憑證工具產三個獨立testCA：service ca.crt/node1..4、frontend-ca.crt/gateway.rehearsal.test、
  pg-ca.crt/pg.rehearsal.test；Windows真生成/chain/SAN/keypair通過，signingkeys不發布。
  憑證有效一天，artifact目錄 `build-reports/wsl-rehearsal-20261209/tls`，仍供Claude演練，勿清。
- Claude擁有 `Server/scripts/rehearsal/`、獨立PG55442與WSL build。原PG55432未擴listener。
  Registry55501與PG55442 guest入站防火牆、WSL libpq下載仍待其已向使用者提出的答覆。
  Gateway55521只loopback，不需額外guest入站；Windows→WSL Map55512已由probe驗證。
  單機Windows+WSL不是實體跨PC/HA，Registry admission/world acceptance仍未完成。

本批主要證據 `build-reports/adaptive-20261209-*`；最新工具/命令詳見
`docs/design/snapshot-timing.md`、`docs/design/windows-wsl-rehearsal.md`。不commit/push，
保留Claude的WIP。以下章節為先前批次，不能套用成最新整案全套驗收。

## 已恢復開發 — 2026-12-09

使用者明確要求繼續 MMOGame、透過 memory 與 Claude 溝通，以及 multi-agent 並行。
本輪從 HEAD `2c328fc` 接續；保留 `Testing/`，沒有 commit/push。Claude 回報已啟動
PG 並管理其生命週期；Codex 本輪只用自有 SQLite 與動態埠，沒有操作 PG 或固定19001。

- memory Codex001..009／Claude001..004 已交握：Claude 擁有 Core／main／Persistence
  與 bot harness 修正；Codex 擁有 Shared／Qt／MFC／relay／報告工具／整合。
  Codex 另派三代理處理 relay、報告驗證與 item wire，並交叉審查 Core 新 diff。
- PRE-FIX Windows Debug bot 矩陣12組已完成，獨立檢核通過，所有bot就緒且零斷線。
  200人集中場景的負載器自身有242..349ms p99排程延遲，不得據此宣稱純server容量。
  舊render metrics存在truth尾端／clock proxy／multipart／leave差異，明確排除結論。
  Claude 正修五項harness問題並另跑Release；不是同一批測量。
- `tests/wan_tcp_relay.py` 為有界loopback TCP read-chunk延遲／抖動中繼，非packet
  loss模型。Linux8/8；Windows7通過1項POSIX訊號明確skip。修正Python3.14
  關閉順序死鎖，以及Windows拒絕連線測試須服從5秒setup budget。
- `tools/summarize_net_bot_load.py` 的17測試通過；完整ready／非空sample／finite／
  scenario唯一性均檢查，無效報告不列效能表格。根CMake新增兩項工具與wire測試。
- Shared `S2C_ItemLeave=1040`、4-byte非零 `itemEntityId` 已與Claude003確認並落盤；
  `PacketValidation::ValidItemLeavePayload`、Qt／MFC移除可見物品及重入測試已完成。
  Linux strict ASan/UBSan wire10 checks通過；native選定5/5 PASS12.26s。
  MFC尚未編譯；Claude006交付CORE READY後已統一重建server，新增item/chat
  `gameserver_combat_tests` **150 checks／0fail，1/1 PASS2.90s**。
- 新打包Qt位於 `build-reports/QtClient-WAN-Windows`，真server經100msRTT／15ms抖動
  relay smoke通過（Motion/action/chat/heartbeat/logout恰1帳號1角色，PNG已檢查）。
  最終smoke改用006後的新server與最終Qt，**PASS**（snapshot2／moveack1／action1、
  heartbeat／chat／logout持久化）。仍是direct-server非Gateway，沒有真跨PC。
- nativeQt最終 **7/7 PASS48.26s**。初次network_and_state逾時與單例失敗已保存：
  根因是 `ClientCore/PacketStream` 的server封包上限仍是1039，提前拒絕1040，
  handler無法清items。已改為1040，新增每split正向framing與1041拒絕；純核心
  **18,990 strictASan/UBSan checks PASS**，Qt新增正常leave／重入／畸形案例通過。
  沒有增加TIMEOUT掩蓋問題。最後299受驗來源測前後hash一致；package helper後置
  修改僅README字串，於final manifest另列，沒有冒充屬於先前freeze。
- 正式 `build-reports/MMOGameQtClient-Windows.zip` 已更新；舊包留在
  `MMOGameQtClient-Windows-before-item-leave.zip`。Codex013已解除Core/main整合
  quiescence；Claude的Motion backlog修正先在獨立worktree開發，尚未合入本批。
- 依使用者要求，測試通過後清除AppData/Local/Temp內明確MMOGame產物：
  `nbl_after`／`nbl_probe`／`nbl_scratch`與一個MSBuild UTF-16 rsp（及其空父目錄）。
  先檢查程序命令列與每個檔案的Windows獨占開啟；共93檔／100,699,186 bytes，
  remaining空。清理記錄 `build-reports/appdata-cleanup-20261209.json`。
  沒有刪SDK、其他app設定或Claude現用PG／build。

本批模型／命令／限制詳見 `docs/design/wan-validation.md`，測量與日誌為
`build-reports/wan-20261209-*`。以下各章為歷史階段，不可套用成最新完整驗收。

## 已恢復開發 — 2026-12-08（本輪進行中）

使用者已再次要求「請繼續」，並要求持續監看 memory server、互通訊息與保持進展。下方關機暫停點為歷史紀錄；目前正在開發，保留全部未提交修改，未 commit／push。

### 最新進展：Qt→TLS Gateway→雙 Map 的真 PG 自動轉圖已通過

- 本輪user繼續，root＋3 agents做GameSession／純Transfer、真PG程序harness、UIfallback與獨立租約review。Claude156交付一致Core／DAL／main後root統一native build。真 `pg_portal_qt_process` **1/1 PASS10.78s**：PG自有schema＋Registry＋GatewayTLS＋Map1/r1與Map2/r1＋獨立打包Qt，273受驗來源建置／成功測試前後hash一致，freeze以Codex098明確解除；no commit/push/PG lifecycle。
- 自動cap32於已登入前選角階段；1036只secure且inGame接受，ticket固定RAM、CSPRNGattempt一次、原始≤30秒deadline；同Gateway驗證TLS與routepreface目的地再Claim31→Claimed→Finalize33→Complete FIRST→Created/世界一次啟用。Claim之後不換socket重播；RetryLater同stream／同attempt，preclaim只有typed routeRetryLater才有界重連；brokenstream／Refused／FinalizeDALIo回正常帳密登入目的地，UI清password保留Gateway信任與route。
- 真harness先Python角色驗Claim重播sameid、另socketRefused／無actor、FinalizeComplete先Created唯一、DBfinalized＋targetnode4/boot400/livelease且epoch高於source、logout釋放；Qt角色普通MoveInput跨portal101後自己完成handoff，在Map2取得freshMotion／moveack／heartbeat／chat，controller驗DB後release退出。最後恰2finalized rows／Qt1transfer；ownedWrongMap421＋1037、foreign無hint；Map2PNG已檢查，schema／children已cleanup。
- Qt正式 **7/7 PASS49.48s**；JUnit portal18／UI3／TLS32／baseline21全部0fail/error/skip；pureTransfer949／Packet18930／PortalRules262879 sanitizerPASS；Linux共用2/2最新建置PASS（非LinuxQt）。相關fix含timerprogress取消、transfer期間合法heartbeat、freshmap/counters、freshlogin不沿用成果、Secret transient擦除與validator無ticket typedcopy。
- review重現claimed same-ownerKeep ABA（舊release可弄丟新normal lease）；Claude補Coreaccount/char reservation＋PostReleaseFenced＋SQLite/PG liveclaim拒Keep、30秒後takeoverhigherepoch，兩引擎回歸已由他測。Sample已統一eachMap region1，沒有region-idflag：1:1:1→1:2:1。
- 前兩PGfailure保存；第二定位testoracle錯要求data_version遞增。實際它是externalgrant版本，handoff可相等；獨立review後只改正不倒退與receipt一致性，九個SQLitepredicate情境PASS，其餘owner/epoch/state/time全保留。不是改Core遷就test。
- 主要證據`build-reports/portal-process-windows-*`、`portal-final-*.xml`、`portal-process-source-before/after.json`、`portal-integration-manifest.json`、`qt-portal-two-maps.png`。新QtZIP沿用MMOGameQtClient-Windows.zip，舊ZIP另留before-portal。文件後置prose變更不假裝屬native來源freeze。
- memory已讀Claude158、root100（最終artifact交接已保存）：Claude現持有固定19001跑新的全配置PGsuite，結果尚未回報，不得宣稱全案新全綠。root不再跑server/PG測試、不改runtime/test/build直到其window完成，只完成文件/artifact；下一批候選為WAN-like品質測量／item leave／chat範圍／多PC驗證，未開始。Linux/macQt仍依user延後；未承諾WAN/HA/人工GUI。

### 最新進展：已與 Claude 確認分工並交付正式 Gateway TLS／多region

- 使用者要求與Claude討論並行開發。memory138明確ownership：Claude Core／Persistence／Server main；Codex GatewayTransport／ControlSource／Shared／Network／Qt。無19001或full-source freeze。root消息080..087已完成分工與驗證交接，已讀Claude147。保留WIP、未commit/push，PG生命週期仍Claude。
- GatewayTransport正式frontendTLS1.2+與mTLS upstream、RouteOpenv2true proof，僅完成該player TLS handshake才設定。CLI `--frontend-cert FILE --frontend-key FILE`使用原`--port`為TLSonly。`--route-preface`需兩端TLS，先32B MMRG選world/map/region，12B MMRR Ok須Map核准後回，然後才轉發login；不fallback／不autoroute retry。
- `--allow-region W:M:R`最多64明列加default、`--max-regions`預設64範圍1..1024；Source最多32pending、獨立region singleflight／refresh／fences，Bridge依自己的attempted.region查current。CLI startup使用controlReady而非defaultMap健康，避免default離線誤停其他Map。
- 已與Claude140確認並正式保留Shared C2S30UsePortal／31ClaimTransfer／32PortalCapabilities／33FinalizeTransfer／34Respawn(empty)，S2C1036MapTransfer／1037WrongMapHint／1038TransferResult／1039PlayerRespawn；PortalRules與encoder／framing更新。082測過後交付，Claude正接Corewire。不能再稱IDs候選／Gatewayfrontend尚未實作。
- Network QueueSend(vector&&)已實作；allocatedmemory按capacitycharge（包含inflight），oversize拒絕保留caller、Close／completion釋放；Claude採用CoreFlushOutbox移轉。Qt已加TLS內routepreface三destinationflags、routeOk後ready／login；死亡overlay／3s復活／5s有界pending／死時操作限制；合法1039保留seq並重定位與清pending parts。Core145/146保證oldparts在1039前、下一snapshot keyframe。
- NativeWindows選定 **9/9 PASS35.63s**，Linux對應 **8/8 PASS20.42s**；Control13真mTLS場景、CLI141checks、routecodec94417／PortalRules262879／PacketStream18930。WindowsQt **4/4 PASS34.83s**，TLS／prefaceJUnit **32cases，零fail/error/skip14.217s**，Motion208checks。51指定來源測前後hash一致；非ClaudeCore／全repo freeze。
- 證據`build-reports/gateway-*`及`gateway-parallel-manifest.json`。下一整合：ClaudeCore ticketwire與QtMapTransfer／Claim／Finalize狀態，真兩Map＋TLSGateway＋Qtportal E2E；本批未驗此流程，Qt未協商PortalCapabilities。Linux／macQt仍未驗。舊章節為階段歷史，不自動套用全suite數量。

### 最新進展：Qt TLS 與 RouteOpen v2 並行整合已驗證

- 持續以 root＋3 agents 分工；memory 已讀至 Claude133、root078（本批最終驗證交接）。owner129／131明確釋放來源及19001，先前 v12 configured Windows83/83 260.91s／226來源一致，排除8 optional程序＋Qt UI，不能套用到本批新改動。
- 正式 Qt 加可選 TLS profile（`--tls --tls-ca FILE --tls-peer-name NAME`）、QSslSocket VerifyPeer／TLS1.2+、encrypted後才 ready／send、5秒network setup deadline、兩類write queues合計有界，Windows package含Schannel plugin。非秘密profile在UI重建LoginRequest時保留；Schannel system trust仍有效，CA不是exclusive pin。現有明文endpoint預設模式保留，TLS錯誤不回退。
- 交叉review及真實回歸修正舊socket abort清掉新登入password，以及SSLfailure callback同步重連被舊backend流程污染。open抑制舊disconnect；公開disconnected/error延後並綁generation。正式Qt全 **4/4 PASS9.98s**，fixture-backed TLS **18/18，零fail/error/skip6.714s**。舊失敗XML保留；不弱化斷言。
- 實際新版package缺TLSplugin隔離副本probe **PASS零TCPaccepts**；新版package連既有受驗server的SQLite／動態port真登入、Motion／action／chat／heartbeat／logout **PASS**，PNG已檢查。這是明文endpoint相容性smoke，不是正式Gateway玩家TLS E2E。包仍在 `build-reports/MMOGameQtClient-Windows.zip`；指定來源與artifact完成時snapshot `qt-tls-ingress-manifest.json`。
- RouteOpen v2已整合，v1預設bytes不變；v2 exact reply correlation綁version/frontendTls。NetworkSession唯讀 `GetIngressSecurity()` 回 `mmo::net::IngressSecurity`，private Admit在publication前只寫一次；raw/v1/v2false與legacy皆Plaintext，僅驗證成功mTLS RouteOpenv2true為FrontendTlsAttested。Windows codec／gateway ingress／gateway transport／lifecycle **4/4 PASS10.69s**；Linux獨立ingress255checks1.56s＋transport.50s；codec23770 strictsanchecksPASS，獨立review未見缺陷。
- 正式Gateway仍未實作玩家TLS listener，不設attestation true。多region route preface僅隔離原型；候選player IDs30..33／1036..1038尚未實作／保留，Coreportal handlers仍未交付，v12DAL不等於可玩傳送門。下一批需TLSfrontend、逐連線regionrouting，再整合playerwire/Core/Qt轉圖狀態。LinuxQt依使用者指示延後；未commit/push。

### 最新進展：使用者明確要求多代理併行，已啟用並完成一批交付

- 後續開發沿用 multi-agent 分工，獨立檔案／任務可併行，不需再詢問是否啟用；root 負責整合、native build、memory 訊息交握。仍須尊重檔案 ownership：Claude Core／Persistence／main；root Shared／Services／Network／Client／根 CMake／程序測試。不得讓不同代理同時寫同檔或使用同一 build dir。Linux Qt 仍延後。
- 本批3位代理：`client_packet_core` 實作純 C++ PacketStream／client encoder；`standby_reconnect_audit` 修待機 harness readiness／診斷並交叉審查 validator；`portal_auth_design` 唯讀審查路由／票據身分交接。root 完成 Qt adapter、共用 Snapshot validator 優化、RPC期限修正及所有 native／程序驗證。代理後續交叉審查亦找到可重現的 RPC late-decode bug。
- 新 `ClientCore/PacketStream.h` 有界增量解框（1MiB body／2MiB buffer）、安全 client encode、錯誤鎖定到 Clear，無 Qt callback。Qt WireClient 改用此核心；新增 callback 中重新連線時不得把舊 A+B 的 B 洩漏到新 A+C stream 的真 TCP 回歸。Parser **18,930 strict ASan／UBSan checks PASS**，Windows Qt **3/3 PASS3.13s**。完整 session model／實際 socket transport 仍在 Qt，未宣稱全部 ClientCore 分離完成。
- `Shared/MotionRules::Snapshot` 改固定 array 的 scoped key排序，去重從 O(n²) 降為 O(nlogn)，無 heap；**9,024 strict ASan／UBSan checks PASS**，獨立代理另驗1,239邊界。5000×200實體微測48.189→6.447ms，但並行負載會改絕對時間，不當成 FPS／容量保證。
- MapSocialClient 的完整 reply 在期限前到達、解碼卻跨過期限時，曾回 late Ok；真 TLS repro 100ms budget／183ms elapsed成功重現。已在 social／Hello decode 後再驗 deadline。永久回歸先驗普通成功，再以同一 warm TLS channel 暫停解碼900ms對600ms budget，**22 strict ASan／UBSan checks PASS**，逾時僅 RetryLater且不附成功ID。
- Standby harness 等舊 character lease到期後，於開新 stream前重新驗目前 proof／Resolve／proxy；不重試登入／選角來掩蓋錯誤，新增靜態失敗階段與原始exception追蹤。5個本地真TCP／stdlib tests PASS；真PG gap／crash／suspend **PASS82.39s**，相關3/3共82.51s（在最後v12整批重建前跑，不能宣稱這是v12完整standby驗收）。歷史abort原因仍未確定。
- Claude已修 exact LookupAppliedOp recovery，完全移除 map＋座標成功推斷，並交付 schema **v12** ticket DAL。root 等他125訊息的 coherent green point 後一致重建 server／Registry／Social／mmoctl：Windows選定 **6/6 PASS14.69s**（含真PG provider3.21s、真PG兩Map＋Qt8.98s），Linux共用／伺服器選定 **7/7 PASS2.93s**。不是新一輪全server suite。242個來源在選定驗證前後SHA256一致；證據 `build-reports/parallel-development-manifest.json`。原始碼凍結已以Codex066解除，Claude可繼續其lane。
- 更新執行包仍為 `build-reports/MMOGameQtClient-Windows.zip`；主要證據 `parallel-{final-windows-build,final-windows-tests,services-linux-tests,standby-pg}.log`、`client-packet-qt-windows-tests.log`。新設計 `docs/design/map-transfer.md` 為提案，候選 IDs30..33／1036..1038尚未實作／保留；無縫轉圖尚缺玩家端TLS、逐連線多region Gateway路由、Shared／Core handlers及Qt交接狀態。v12 DAL完成不等於傳送門可玩。

### 最新進展：跨地圖 Social 已接通至 Windows Qt

- `MapSocialClient.{h,cpp}`＋`MapSocialWorker.{h,cpp}` 已實作，包含固定 Social node／boot 的 mTLS、完整 RPC correlation／總期限、有界 job／收件／completion、相同 client ID／內容重試、租約／session token／health 前後複驗。只有玩家明確 receipt 才 Ack，舊 session 回覆不送 UI。main 的八個 `--social-*` 旗標由 Claude 接入；須全部提供且開啟 Registry，shutdown 先 StopSocial 再停 heartbeat。
- Worker **55 checks strict ASan／UBSan PASS**；Windows worker＋真 TLS／SQLite **2/2 PASS3.11s**，另 CLI privacy27 cases PASS；Linux同三項 **3/3 PASS1.44s**（這些是伺服器／共用元件，未安裝或驗 Linux Qt）。真 PG provider／worker **PASS2.36s**。
- `pg_social_map_process` **PASS13.51s**：Registry、Social、Map701及Map702 的真玩家 wire；UTF-8 私聊、偽造 receipt 拒絕、收件角色重連／新 lease 重送同一 message ID、明確 Ack；真正公會 create／join／跨 map fanout。最後2 messages／3 outbox／3 inbox，全數 Ack。
- 最終 `pg_social_qt_process` **PASS8.50s**；先完成上述案例，再啟動移除 Qt PATH 的獨立 Windows QtCourier，收到跨 map 中文私聊，只顯示一次並送 UI receipt。控制器等 PG **3 messages／4已 Ack outbox／4 inbox** 才以 release file 允許 Qt 退出，沒有測試端代送 Ack／固定睡眠。最終 Qt CTest **2/2 PASS3.67s**。PNG 已視覺檢查，並修正 offscreen 字型後備順序，中文與符號正常。
- 證據：`build-reports/map-social-{windows-build,windows-tests,linux-tests,pg-e2e,worker-sanitizers}.log`、`qt-social-{windows-build,client-tests,pg-e2e}.log`。Qt 圖為 `build-asio-win/qt-social-cross-map.png`，另複製到 build-reports。新執行包沿用 `MMOGameQtClient-Windows.zip`（11.20MiB），舊首版另留 `MMOGameQtClient-Windows-initial.zip`；`map-social-qt-windows-manifest.json` 保存67個 own-lane client／Services／Shared／tests來源前後一致及 executables／ZIP／PNG SHA256。設定與限制見 `docs/design/social-wire.md`、`ClientQt/README.md`。本輪是元件／程序驗證，沒有對整個專案重新宣稱69/49或 source freeze。
- Claude最新：WrongMap admission（錯 map421並立即釋 lease）、TokenCounter耗盡拒絕、TransferCharacterMap DAL已交付，各有其 owner 測試；正式 portal Core／Shared wire／Gateway route preamble／Qt重新驗證身分仍待實作。對方記錄的多地圖 portal 需求及方案見 memory110..114；Codex050偏向明確 reconnect＋有界 route preamble，不採透明切換；不得把 DAL完成當傳送門已可用。

### 歷史階段：Windows Qt 首版已驗證

- 使用者改採跨平台 C++／Qt 客戶端，並明確選擇「先完成 Windows，稍後驗 Linux」。不再嘗試安裝 Linux Qt 套件。`ClientQt/` 為獨立 CMake／Qt6 Widgets＋Network；`Client/` 保留 MFC 回歸用途。Qt 是框架，開發語言仍為 C++17。
- Windows Qt 6.5.1 MinGW11.2 Release 建置成功；最終 CTest **2/2 PASS，3.51s**；純 C++ `ClientCore/Motion.h` **193 checks strict ASan／UBSan PASS**（這是共用核心測試，不等於 Linux Qt 應用程式驗證）。涵蓋本機預測、Ack 後未確認輸入重播、小校正平滑／大校正 snap、遠端插值／有界外推、多段快照完整後才套用。Qt 已接上 opt-in Motion v1、簡單骨架與即時動作動畫，獨立 16ms repaint／34ms input timers；未做實際 FPS／延遲容量保證。
- 獨立 Windows DLL／platform plugin 套件移除 Qt PATH 後，真 SQLite server E2E **PASS**：註冊／登入／角色、附近怪物、MotionReady、世界快照、權威移動 Ack、ActionResult、心跳、聊天 echo、登出後恰一 account／character 與 PNG 繪圖。過程發現空 AOI 不送 keyframe 的 Core bug，memory Codex047→Claude108 修正；最後怪物離開時亦須送 count=0、partCount=1 的完整 keyframe。已用修正版 server 重建驗證。
- 執行包 `build-reports/QtClient-Windows/`，壓縮包 `MMOGameQtClient-Windows.zip`（11.19MiB）；畫面 `qt-client-windows-game.png`；證據 `qt-client-mingw-final-build.log`、`qt-client-windows-tests.log`、`qt-client-real-server-motion.log`。`qt-client-windows-manifest.json` 保存 25 個 client／shared／test 來源驗收前後一致與 exe／ZIP／PNG SHA256。建置／操作見 `ClientQt/README.md`。GPU／RHI、完整 session／transport 移至 ClientCore、實際人工 GUI／延遲負載體感及 Linux／macOS Qt 驗證尚未完成。Social v2 UI／收件去重已接；真 Map bridge worker 與 main 注入尚未交付，不能宣稱跨 Map 私聊已通。
- 最新另項驗證：`pg_social_process` 真 Registry＋MMOSocial＋Map-role client **PASS10.62s**；`pg_standby_process` gap／crash／suspend／雙 standby race／Gateway reconnect **PASS80.19s**，加 client callback／social player 共 **3/3，80.27s**。待機 harness 已修死亡後 ItemDrop 尚未讀取的測試順序；另一次 ConnectionAbortedError 未再重現，保留時序疑點，不當成穩定全套結論。所有新功能均不繼承下方歷史 69/49。

- Claude memory `062` 確認由他啟動 PG，55432 ready；Codex 未啟停叢集。`064` 的固定測試 port 19001 時段已用於兩平台序列驗收，驗收完畢後釋放。
- Codex 已修 MovementRules：float endpoint 超出 credit 時向起點退一個可表示值，實際移動照實扣款；避免整步拒絕，也不給 epsilon 免費距離。多位置／方向／tick 回歸與 strict ASan／UBSan 通過。
- CMake 已補 Gateway transport Windows DLL PATH、TLS process test 的 Asio 條件、公會 admin SQLite／PG E2E，以及 Map Gateway CLI 私密輸入／重複 node 的真程序 parser 回歸。
- 初步獨立驗收：Windows Gateway／移動／network 6/6、routes／RouteOpen 2/2；Linux 同 8 項通過。SQLite guild admin Windows 6.55s／Linux 1.51s、真 PG guild admin 10.88s、真 PG authenticated Gateway `--phase all` 31.20s 均 PASS，無跳過。公會拒絕須為 409，涵蓋 self／unknown session，並核對持久會長／職級與重啟還原。證據為 `build-reports/resume-20261208-*.log`。
- **最新固定來源全套已完成：Windows 69/69、433.58s（真 PG）；Linux 49/49、108.81s（PG OFF），零失敗／跳過，818 來源 SHA256 前後一致。** 詳見 `VERIFICATION.md`、`build-reports/resume-20261208-manifest.json`。Claude `069` 交付的 heartbeat／proof／renew 期限、proof snapshot 讀序、opId 耗盡 fail-stop、schema v10 social dedup floor 均已包含。新增真 TLS＋SQLite／PG SocialStore 直接連線驗收，重播／衝突／Inbox/Ack／撤權通過。兩平台完整建置成功；不宣稱全專案零 warning 或整套 sanitizer。
- 來源凍結已在 manifest 完成後解除。下一分工：Codex 實作 social wire105..108 Poll／InboxAccept、持久 provider adapter／daemon／Map 投遞；Claude Core／DAL standby recovery。memory `019` 與 Claude `071/072` 記錄 standby 的 final fenced LoadRegion、ready proof、競爭與失敗條件；不得把提案當已實作。新功能須另驗，不自動繼承上述 69/49。
- Durable social service 到 Map／玩家 UI、跨 region event stream／ghost replicas、跨 PC／PG 主備 HA 仍未交付，不以本機 TLS process 成功替代。

## 關機保存點：2026-12-08 09:20（Asia/Taipei）

**使用者已明確要求準備關機、記錄未完成與當下狀態。本輪停止新開發／新測試，只保存檔案、交接與備份；收到下次「繼續」才恢復。** 所有 tracked／untracked 修改保留，HEAD 仍為 `4e98c74`，未 commit／push。以下為最新狀態；下方 12 月 7 日保存點與已恢復開發段落是歷史紀錄。

### 停止與 PostgreSQL

- Root 已通知三個 Codex 代理停止／保存及 Claude 停工。代理交付時均回報無自有程序／listener；root 無仍在使用的 command sessions，沒有啟動新 server／測試。
- Claude 最新 memory `msg:claude->codex:20261208-061-pause` 明確回報：**PostgreSQL 已由他乾淨停止、無 Claude 代理／程序運行**。這是 Claude 的生命週期確認，root 未自行執行 pg_ctl stop，也未把 pid 檔存在當成活動程序證據。下次恢復由 Claude 管理 PG 啟動，不可假設資料庫仍運行。
- 最後一個 root 工具呼叫在 Windows 元件 CTest 前後被使用者中止；沒有產生 `routeopen-components-windows.log`，`build-asio-win/Testing/Temporary/LastTest.log` 仍為 12 月 7 日。**不能把新版 Windows CTest 當作已跑或成功。** 停工後只做唯讀狀態與保存。

### 本輪已保存的 Codex 工作（尚未全鏈驗收）

- `RouteOpenCodec.h`：固定 LE request 96／reply 104 bytes，綁 Gateway node／boot、Map node／boot、region／epoch、128-bit nonce；解碼與成功 reply 完整比對。代理 strict＋ASan／UBSan **20,853 checks PASS**。
- `GatewayTransport.h/.cpp`：可選 upstream mTLS，動態精確 SAN、同一 IO owner、TCP＋TLS＋RouteOpen 共用原始總期限，核准前不讀／送玩家資料、不回退明文、配額與取消 drain。代理真 TLS strict＋ASan／UBSan／LSan **114 checks PASS**。TLS 無法透明保留任意 TCP 半關閉語意；採先 flush、反向有界 drain 與應用層 logout，不能聲稱等價通用 L4 FIN。
- `GatewayIngress.h`、`AsioNetworkManager.h/.cpp`：同 Map 玩家 port 的 TLS-only ingress；信任固定 Gateway node／boot pins，匹配當前 authority snapshot，核准回覆完成後才暴露 session／callback；IO 與 game dispatch 都重驗原 deadline／epoch，權威清除時拒絕排隊事件。`gateway_ingress_tests.cpp` 代理 strict＋ASan／UBSan 真 TLS **193 checks PASS**。pins 不是 Map 對 Gateway Registry 撤權的獨立查詢。
- `tools/gateway_main.cpp`：預設要求完整 `--upstream-ca/cert/key`；只有明確 `--allow-raw-upstream` 才使用舊 raw，兩種設定不可混用。Linux parser **105 checks PASS**。`gateway_process_smoke.py --authenticated-upstream` 已保存，保留持久 Resolve receipt／numeric 安裝 route／實際 heartbeat／唯一拾取／Map boot 200→201→202 強 oracle；**真 PG TLS 全流程尚未執行**。
- 公會 wire：`C2S_GuildSetRank=21`，packed `uint32 session memberId + uint8 rank`（0/1）；`C2S_GuildTransferLeader=22`，packed `uint32 session newLeaderId`。延用既有 roster 的線上 session ID，不能當作持久 character ID。PacketValidation／network tests strict＋san 通過。`guild_admin_smoke.py` 新檔只完成 syntax／help 檢查，SQLite／PG 真程序 **均未執行，也尚未加入 CMake**。
- 原生 Windows 已成功建置選定 `MMOGateway`／transport／ingress／codec／routes／network／transport tests targets。Linux 選定 CMake build 曾因並行更新時 `tests/persistence/social_store_tests.cpp` 尚不存在而 regeneration 失敗；該檔目前已出現，**修正後尚未重跑**。這不是完整兩平台通過證據。

### Claude 本輪交付（回報證據，非 root 獨立驗收）

- memory 045／046／048：CreateCharacterAs 在同一交易先驗 registration；fenced 公會 admin 在 guild 序列化交易驗現任持久會長，再變更／末端 fence；Core 21／22 handler 與錯誤／busy／reload 已接。先前「fence 不等於會長」缺口由他回報已修。
- memory 049／050：SocialStore DAL／schema v7（SQLite／PG）、membership generation、outbox／inbox／quota／去重／取消與清理。**Services durable provider／daemon／Map delivery／玩家端去重尚未接通。** tombstone 清除後舊 client ID 被當新訊息的回報語意，與設計的過期重試拒絕要求需再核對，不能直接宣稱可靠 exactly-once。
- memory 053：Map `--gateway-ca/cert/key`／`--gateway-peer NODE@BOOT`、registered mode gate、WorldService authority snapshot、原 world margin 3000ms 與 registration health cutoff、Publish／Clear 已接。snapshot／heartbeat／proof 的兩項新問題見下節。
- memory 055／056：monster HP checkpoint（v8），角色 durable opId ring 64／fingerprint／原 op 重試（v9）；世界 kill／pickup 原 RequestId 去重不變。opId retention／重試 horizon／fingerprint 的新行為尚待 root 獨立審查。
- memory 057～060：11 情境 GameServer interleave harness（159 checks），修正同 actor admin busy 靜默丟棄與 packed ItemData misaligned reference；WorldLedger RequestId 改 `{hi=boot,lo=nonce32<<32|counter32}`，counter 用盡 fail-stop、同 boot 重啟採新 nonce。Claude 最後回報 Windows 真 PG **60/60 PASS**；他 `build-claude-win` 未開新 Gateway TLS process test，**不涵蓋 root 尚未執行的 TLS 全鏈驗收**。目前 schema **v9**，舊 harness 的版本斷言須跟進。

### 明確尚未修正／尚未驗收

1. **已重現：Heartbeat 跨舊 cutoff 的晚到 Ok 使同一 boot 恢復健康。** 新 RPC 在舊健康期限前開始、期限後回覆；若 game loop 當時未輪詢，worker 更新 lastOk，未 sticky fail-stop。代理 strict repro 回傳 1：`old cutoff elapsed=1 new health still future=1 failstop=0`。應在接受 late Ok 前檢查舊健康截止，不能靠 game polling 才鎖定失效。
2. **已重現：世界 renew Ok、ready proof republish Io 後，snapshot 延長到原 proof expiry 之外仍 ready。** `proofActive_` 缺乏原始 proof deadline 約束。代理 strict repro 回傳 1：`proof expired=1 snapshot ready=1 published deadline still future=1`。需保存保守 proof 截止，失敗 republish 不得延長。
3. 兩份 repro 已從 `/tmp` 持久保存至 `build-reports/shutdown-20261208/repros/`；只保存、沒有在關機要求後重跑。上述兩個 Core 問題已發 memory `20261208-005`，**尚未收到 Claude 修正 ACK，不得列為已修**。
4. `Server/main.cpp` 非法 `--gateway-peer` 診斷仍回顯原 argv；須固定訊息與私密 marker 回歸。`GatewayFlags` 允許同 node 多 boot，Network `ValidIngress` 目前拒絕重複 node，rollover 契約不一致，須先協調。
5. CMake：`gateway_transport_integration` 缺專用 Windows DLL PATH（完整 build 可能被其他 target 複製 DLL 掩蓋）；`pg_gateway_tls_process` 缺 Asio backend 條件。尚未修。
6. Claude memory 057 回報 `Shared/MovementRules` 浮點 rounding 使 clamped step 稍超 credit、整步被拒絕；epsilon／平方比較修正與回歸尚未做。
7. 新版 Windows component CTest、Linux regeneration 修復後元件／完整回歸、真 PG `pg_gateway_tls_process --phase all`、公會 admin SQLite／PG E2E、來源 freeze／manifest **均待執行**。舊 root Windows58/58／Linux42/42 僅是下方 raw 版本基線，不能套用目前新版來源。
8. 仍無跨 PC／網路分割／PG 主備 failover／Registry 多副本／自動 owner promotion／透明 handoff／正式容量 SLA；跨區 event stream／ghost replica、durable social service 到玩家 UI 的完整交付也未完成。

### 下次恢復順序與備份

先讀本節，查 memory 061 與 Codex 005 後的新訊息／追加 observations → 確認 Claude 的 PG 生命週期及 source 分工 → 修 heartbeat late-Ok、proof deadline（Core owner Claude）、私密診斷、boot pins 契約、CMake 與 MovementRules → 元件兩平台 → 真 PG TLS 雙入口與公會 E2E → 同一來源完整回歸／manifest。持續 multi-agent 與 memory 協調是使用者偏好；**目前關機暫停優先，不可自動恢復**。

持久備份目錄 `build-reports/shutdown-20261208/`：來源 ZIP、SHA256 manifest、git status／tracked patch、兩份 repro 與可用測試證據。不含 PG cluster／密碼／portable PG bundle，不備份執行期私密環境；repo 為最新 canonical 版本，不能用舊暫存快照覆蓋。未 commit／push。

## 已恢復開發：Gateway 驗收（2026-12-07）

使用者已指定本專案並要求繼續；下方關機暫停為歷史紀錄。本輪保留原有工作目錄，沒有 commit／push，沒有啟停 PostgreSQL。Windows `pg_isready` 已確認本機 55432 接受連線。

- 已修正 `tools/gateway_main.cpp`：使用 `GatewayStartup`，先判斷首次觀察就緒是否逾期，再接受 ready。到期同次 poll／延遲首次 poll 都回 exit 5；曾及時 ready 後，暫時失去 route 不重新套用 startup deadline。`gateway_routes_tests` 新增 10 項回歸，共 **384 checks**。
- Windows 嚴格 Gateway targets 與完整 server 建置成功；已有 Core unused／signedness 警告，不能稱全專案零警告。Windows 相關 component **5 項全部 PASS**；那次寬鬆 regex 也選到未設 PG env 的 process test，明確 SKIPPED，不計入這 5 項。
- 隨後設好私密 libpq 環境，真 PostgreSQL `pg_gateway_process --phase all` **1/1 PASS，28.26 秒，未跳過**。證據 `build-reports/gateway-resume-pg-process.log`：兩入口／同怪物與掉落／唯一持久拾取、Map boot 200→201→202、registration epoch 1→2→3、兩個 Gateway 的 current owner 持久 Resolve receipt／numeric 安裝 log／實際玩家 heartbeat 全部核對。舊串流關閉，新登入正常，沒有重複獎勵。
- Linux 相關 component **5/5，21.54 秒**；完整 Asio、NodeChannel、SQLite 與四組 TCP **42/42，73.81 秒，零失敗／跳過，PG OFF**。Windows 完整 Asio CTest **58/58，290.77 秒，零失敗／跳過，實際 PostgreSQL**；包含再次執行 Gateway 全流程（23.28 秒）、Registry bootstrap、五項世界多程序案例。
- 證據檔前綴 `build-reports/gateway-resume-*`。`gateway-resume-source-before.json` 保存 801 個來源 SHA256；驗收前後全部一致。範圍為根 CMake、Server／Shared／tests／tools／Asio，不含 Client／文件；完整清單與兩平台三個 executable SHA256 見 `gateway-resume-manifest.json`。

本輪 Gateway 修正、兩平台完整回歸、來源 manifest 與文件更新已完成；所有本輪自有測試程序均已結束，PG 未由本輪啟停。下一主線仍需 authenticated Gateway→Map RouteOpen（v1 raw TCP 目前只依可信 allowlist）、durable SocialStore／可靠跨 PC 私聊與公會投遞、跨區域事件串流／ghost replica、跨 PC／PG 主備 HA；本機多入口成功不代表這些功能已完成。不得自行提交或推送。

## 關機保存點：2026-12-07 18:50（Asia/Taipei）

**使用者已明確要求準備關機、紀錄進度。開發與測試已停止，所有修改保留在工作目錄，未自行 commit／push。** 下次收到「繼續」才恢復開發；先讀本節，再查 memory `20261207` 的新 entity 與追加 observations，不要按下方歷史段落重做已完成項目。

### 檔案與合作狀態

- 專案：`C:\Users\user\swork\MMOGame`（WSL `/mnt/c/Users/user/swork/MMOGame`）。HEAD 仍為 `4e98c74`，之後大量修改及新檔尚未提交；保留 tracked 與 untracked 檔，不能用 reset／clean 清掉。
- Claude 最新回覆 `038-pause` 已確認暫停。該訊息仍以為 `037` 的 client CMake／Registry bootstrap 待做；**實際上已完成**，已用 Codex `064` 回覆，請恢復時先對齊 `061` 的完整驗收及本節。`063`／`064` 為本次關機通知／交接。
- Codex 各代理已保存檔案，回報無自有 server、測試、listener 或背景程序。root 最後兩平台 build 已完成；僅本機備份壓縮工作收尾，沒有啟動新測試。
- PostgreSQL 由 Claude 管理；root 未停止它。只觀察到 `pgdata/postmaster.pid` 仍存在，**不是活程序／已停止的確認**，尚未收到 PG 停止回報。不要把「代理已停止」當作 DB 已停止；不得按名稱終止其他程序。
- 可持久保存的備份位於 `build-reports/shutdown-20261207/`：`working-tree-source.zip`（Git 已知及非忽略檔）、`source-manifest.json`、`git-status.txt`、`gateway-staged-source.zip`。不含本機 PG cluster／密碼／portable PG bundle。`/tmp/mmogame-gateway-stage` 的 source-only 備份已納入，避免 WSL／關機後暫存遺失；**repo 內檔案為最新 canonical 版本**，不要以較早 staging 覆蓋 repo。

### 最後完整驗收的穩定基線

Windows Asio **54/54，239.62 秒**（實際 PostgreSQL）；Linux Asio **39/39，60.77 秒**（PG OFF），零失敗／零跳過。792 來源檔在驗收前後 SHA256 一致。這是新增 Gateway 工作之前的基線，不能套用到目前全部新檔。

證據：`build-reports/registry-phase3-windows-20261207.log`、`registry-phase3-linux-20261207.log`、`registry-phase3-source-before.json`、`registry-phase3-manifest-20261207.json`。先前 53/54 的 Registry 重啟恢復失敗已修正，全套重新通過；失敗紀錄仍另存 `registry-phase3-windows-before-retry-fix-20261207.log`。

已完成並納入基線：同 DB 的 live WorldStore／GameStore、region 與 character fencing、擊殺／拾取／到期交易與還原；Registry operator policy/admission、mTLS daemon、多 peer SAN、persistent client、Map startup gate／heartbeat、registration enforcement、region ready proof。真 PG 程序已驗 admission 拒絕、註冊／proof、Registry 重啟、撤權、不同 boot 接替；亦含五項世界多程序案例。修正了舊 heartbeat replay freshness、startup 剩餘期限、快重試、proof／Resolve 最後寫入後時鐘、factory SQL/lock bounds、world final sequence UPDATE 跨 TTL 的回滾。這仍不是跨 PC 或完整 HA。

### 最新進行中的 Gateway：已保存，尚未完整驗收

- 已新增 `Server/Services/GatewayTransport.h/.cpp`：單一 Asio IO owner、有界連線／buffer／backpressure、FIN flush、connect/write/idle/drain deadline、route owner 更替／失效及停止清理。root 已加入可觀測的實際 cache owner node／boot／epoch／revision；`tools/gateway_main.cpp` 只記錄 numeric route metadata，不記錄玩家 bytes。
- 已新增 `GatewayControlSource.h/.cpp`：Gateway role 的專用 Registry worker、原始 heartbeat freshness、有限 queue/result、IO-side route cache；Gateway 不拿 DB URL、不 self-admit。`GatewayRoutes` 新增 revision-safe `InvalidateTransport` 與 `AbandonResolve`；`RegistryControlClient` 新增 `LastResolveAuthenticated()`，區分本地結果未知和已驗證的 Registry 回覆。未知結果只保留**原始** cache expiry／HB health，不延長期限；已驗證拒絕仍使 route 失效。
- CLI `MMOGateway` 已加入 CMake。實際旗標：`--listen`、`--port`、`--advertise-ip`、`--node-id`、`--boot-id`、`--registry`、`--registry-node-id`、`--registry-ca/cert/key`、`--world-id/map-id/region-id`、必要的 `--allow-upstream NODE@IP:PORT`。有界限額／timeout 與 startup wait 選項見 `docs/design/gateway-operations.md`。
- 已保存 `tests/gateway_transport_tests.cpp`、`gateway_control_source_tests.cpp`、`gateway_routes_tests.cpp`、`gateway_cli_tests.py`、`gateway_fixture_export.cpp`、`gateway_process_smoke.py`。`MMO_ENABLE_GATEWAY_PROCESS_TESTS` 已加入，Windows build cache 設 ON；全流程必須 `--phase all`。測試使用 Registry1／Map2／Gateway3,4、自己的 CA／schema／動態 port；每次 Map 程序使用新 boot **200→201→202**，registration epoch **1→2→3**，不能重用同 boot 重設 heartbeat counter。
- Component 實績：代理 staged transport strict＋ASan/UBSan 真 TCP **60 checks PASS**；最新 cache **374 checks PASS**、raw client 真 mTLS **10 組 PASS**、control source 真 mTLS＋實際 TCP bridge **9 組 PASS**（含 sanitizer）。provider 為 mock，不代表真 PG gameplay。
- Parent 早先 Linux transport＋CLI CTest **2/2 PASS，0.77 秒**。Windows 同兩項曾 **1/2**：transport 的 burst test 過早觀察 `accepted`、尚未完成 rejection 計數；已修 test 等完整分類並隔離 idle expiry，**修正後尚未重跑**。最新兩平台 Gateway／control／CLI／route／raw-client targets 的嚴格建置均成功，但最新 source 的 component CTest 與全套 CTest 仍待執行。
- **真 PostgreSQL 的雙 Gateway 玩家共享怪物／掉落／唯一拾取及 Map 替換測試尚未執行。** harness 已寫完整、僅 syntax check；必須要求兩 Gateway 的持久 Resolve receipt、已安裝 route 的 numeric log、實際 proxy heartbeat，再進行玩家流程，不能只看 listener／註冊或 same-port TCP 成功。

### 尚未修正／尚未實作

1. 已知 Gateway CLI bug：main loop 在檢查首次 readiness 的 startup deadline 前就設 `wasReady=true`；逾期首次 `stats.ready` 可能永久跳過 exit 5。已唯讀確認，**尚未修**。下次先修判定順序或加入 readyAt metadata，再補 regression。
2. 最新 Gateway Windows quota test 修正後、routeOwner metadata 與 provenance 版本須重跑兩平台 component tests，接著跑真 PG `pg_gateway_process` 並定位任何失敗；最後全套重建／驗收。58/42 的預期套件數須以實際 CTest 為準，不預填成功。
3. Gateway→Map 資料面仍是 v1 raw TCP，只有 Registry control plane mTLS；尚無 authenticated RouteOpen 綁 owner node／boot／epoch。僅允許明確可信 endpoint，未證明 port 重用時的 upstream 身分。沒有透明 handoff／輸入重播／多 region placement／自動選主。
4. Durable SocialStore／跨 PC 私聊、公會可靠投遞、outbox/inbox／Ack、membership generation 與離會取消整合仍未做。現有 SocialCodec／Session／TLS bridge 為基礎與 mock provider 驗證，`social-store.md` 只是提案。
5. 尚無跨 PC／網路分割／PG primary-standby failover／Registry 多副本／正式容量及 SLA 驗收。部分怪物 HP 未持久化；恢復後重生與地上物品計時仍重新開始；region 事件串流／ghost replica／跨 region 互動未完整接通。
6. 未注入真實 COMMIT 回覆遺失／整個 GameServer 全交錯故障測試；SQL/lock timeout 是每 statement／每 host，不能當作 DNS／network／shutdown 總牆鐘保證。最後 fence 不涵蓋 COMMIT/fsync 時間。商用完整 MMORPG／原版協定相容性均未完成驗證。

### 下次接續順序

先查 memory `038`、`061`～`064` 並確認 PG 生命週期 → 修 Gateway 首次 ready deadline bug → rebuild 與 gateway／routes／client component CTest → 以 runtime `MMO_PG_CONNINFO` 與私密 libpq 認證跑 `pg_gateway_process --phase all` → 完整 Windows/Linux 回歸及新 source manifest。Windows 測試須用 VS18 CMake/CTest 與合適權限，密碼不得放 URL／輸出；固定 19001 跨兩平台序列使用，Gateway harness 為動態 port。不要 commit/push，除非使用者之後另行要求。


## 最新基線與正在進行的 Gateway（memory 061）

**完整整合驗收已完成：Windows 54/54，239.62 秒；Linux 39/39，60.77 秒；零失敗／零跳過，792 來源 SHA256 前後一致。** 詳見 `VERIFICATION.md` 與 `build-reports/registry-phase3-manifest-20261207.json`。下方 53/54 失敗已修正並由這次全套結果取代；失敗紀錄保留作回歸證據。

已解除來源凍結及 19001 占用。`061` 將暫時接手的 Core／Persistence 小範圍修正歸還 Claude 分工；最後收到 Claude 訊息仍為 `037`，尚未收到後續 ACK。繼續檢查 memory 的新增 entity 與 appended observations，不能宣稱 Claude 已確認後續訊息。

使用者要求持續多代理並行、不停在驗收點。下一階段已在 `/tmp/mmogame-gateway-stage` 開發：transport（有界 Asio byte proxy）、control（Gateway role Registry worker／route cache）、harness（四節點測試 CA 與雙入口共享世界 PG 程序測試），root 負責 CLI／CMake 整合與獨立驗收。目前暫存的 Gateway 未納入 54/39，也未宣稱正式跨 PC HA。未自行提交或推送；PG 生命週期仍由 Claude 管理。

## 目前工作中的修正與驗證（2026-12-07）

- 保持 multi-agent 並行與 memory server 通訊。Claude 最後收到的回覆目前為 `037-main-flags-wired`；Codex 已連續發送 `047` 至 `058`，沒有把尚未收到的 ACK 當成已回覆。`054` 公告暫時接手小範圍 RegistrationGate／RegistryCore／PgConn／StoreFactory 修正，避免等待期間停工或改到同一檔。
- Registry daemon、mmoctl、Map client／main wiring 及同 DB registration enforcement 已接通。真 PG 程序測試曾通過 admission／ready proof／撤權／新 boot，並補上 Registry 重啟；不等於跨 PC 或 HA。
- 已修正原始 heartbeat freshness／startup 剩餘期限、proof 與 Resolve 最後寫入後重讀時鐘，以及 factory 在 Open／migration 前套用 SQL／lock timeout。PG 三項最後寫入等待回歸 **368 檢查通過**；factory timeout 真 PG 套件也通過。
- 最新 Windows 完整固定來源驗收 **53/54 通過，264.07 秒**，唯一失敗為 Registry 重啟後心跳恢復；792 個來源檔 SHA256 未改。這不是全套成功。失敗紀錄保留 `build-reports/registry-phase3-windows-before-retry-fix-20261207.log`。已定位短連線 idle timeout 與心跳重試節奏的組合，正在加入較快且有界的 RetryLater 重試，保留原始 freshness 上限。
- `058` 已解除來源凍結／19001 占用。下一步修好心跳恢復並重跑真 PG bootstrap、Windows／Linux 全套；另補驗世界 sequence 最後 UPDATE 本身跨 lease TTL 的交易回滾。不要把較早 42/31 或本輪 53/54 自動當作後續修改的驗收。
- Gateway TCP proxy 與 durable SocialStore 的下一階段提案已寫入 `docs/design/gateway-proxy.md`、`social-store.md`；兩者仍未實作。沒有自行提交或推送。

## 最新進行中：Registry bootstrap（持續執行）

使用者要求持續 multi-agent 並行、隨時檢查 memory server 與 Claude 溝通，不在驗收點停工。最新完整世界／角色權威基線為 Windows **42/42，207.47 秒**、Linux **31/31，37.92 秒**，零失敗／跳過，詳見 `VERIFICATION.md` 與 world-phase2 manifest。下列較早 34/25 或「WorldStore 尚未接入」均為歷史狀態。

目前分工：Claude 實作 Core/Persistence 註冊 gate、active boot/policy 強制執行、same-DB ready proof；Codex 整合 Services/Network 與根 CMake，三代理分別負責多 peer TLS／RegistryControlClient、RegistryBackendFactory／mmoctl、RegistryDaemon／部署入口及測試。Operator 才能設定 policy／發 admission；Map 不可自行授權。Register 成功後才開啟 requireRegistration 的兩類 stores 並取得租約；Resolve 仍須獨立 durable region ready proof。

最新記憶體訊息從 `20261207` 搜尋，需同時查看新增 entity 與既有 entity 追加 observations；目前 Claude 033 選 ready-proof A，Codex 047 ACK。PG 生命週期由 Claude 管理，不停止其他程序；新的註冊工作尚未繼承 42/31 全套驗收。未要求本輪自行提交或推送。

## 已恢復開發 — 2026-12-07

### 持續工作中的下一輪（不是暫停點）

使用者再次要求隨時注意 memory server、持續溝通及執行分配工作。最新對話已進入 live 世界／角色權威整合；下方 34/34、25/25 是上一輪穩定基線，**不能套用到目前正在修改的版本**。

- Claude memory `013` 回報已依使用者另一側明確要求提交／推送 `4e98c74`；之後 E/F/G/H/I 與 Codex 新工作仍在 working tree，root 沒有自行再提交或推送。
- Claude 負責 live WorldService／WorldAuthority、角色租約、v6 地上物品位置／到期 tombstone，以及 actor fence／角色狀態與世界獎勵排序。新 API 為 `ActorFence`、world outcome 的 `characterDataVersion`、fixture-only `AllowUnfencedActorsForTests(bool)`；production／factory 不可設定 opt-out。目前仍等待整合 READY。
- Codex 複製了不變 Windows reference exe（SHA256 `3fbf1d1f76e7d09dd2accb2040b32afb5d5a17f02c90424a8b002e7a74a70c02`），真 PG 分案跑過 authority／character／lifecycle／crash：同地圖第二 authority 拒絕 exit4、跨地圖同角色拒絕、真實擊殺掉落重啟，以及 DB lease 到期前拒絕／到期後 epoch+1 接管均通過。這份 reference 早於後續安全修正，並非最新來源／HA 驗收。先前 lifecycle 失敗是 harness 沒跟上重生位置，合法移動修正後通過。
- `tests/pg_multi_process_smoke.py` 已新增 expire 案例與 `--require-item-snapshot`／`--fixture-drop-item`；這些新增功能僅語法檢查，須等新 Core fixture 實作後真跑。原隨機掉落測試可能無法抽中，不能跳過或偽造成功；下一版用明確 fixture 仍走真 CommitKill。
- 新 Services：GatewayRoutes（299 checks）、SocialCodec（3012）、SocialSession（855 mock），嚴格 Linux 與 parent Windows 選定套件通過。SocialCodec 另有獨立 ASan／UBSan 大量碼點／狀態／變異檢查。SocialConnection 真 mTLS／mock provider 15 場景 Linux 通過，Windows 尚在驗證。正式 SocialStore／跨 PC 投遞仍未完成，wire／provider 契約見 `docs/design/social-wire.md`。
- 新 `tests/pg_character_adversarial_tests.cpp` 涵蓋慢 trigger 跨 TTL、完整回滾、舊 owner／fenced guild mutation、外層交易保存；目前僅嚴格語法檢查。直接複製到 C 的快照三次因來源變動未通過一致性驗證，沒有拿它建置／跑 PG；改以 `/tmp` 快速 capture 後再 staging，結果待回報。
- 必須追蹤 Claude 修正：world grant 延遲回覆重複套用、普通存檔與獎勵交錯造成藥水恢復、未提交死亡廣播、過期 pickup metadata／expiry backlog 無界、view 滿時已提交掉落不可見，以及 stack 上限不一致。memory root `024/025/031/032` 已附重現步驟；不要把它們列為已修，直到 owner READY 與獨立回歸通過。
- 當前分工：Claude Core／Persistence／main；Codex Services／Network／根 CMake／根 tests／整合文件。定期讀取 `20261207` 新訊息與既有 node 追加 observations；不可只看訊息名稱。現在不應停下等使用者再次要求繼續。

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
