# 驗證紀錄

## 2026-12-10 PartyAuthority STORE schema14 獨立驗收

- 原immutable30fe0a2經23檔hash核對，Windows fresh VS18／MSVC Debug全build成功，SQLite／Core selected11/11 PASS67.09s、PG selected12/12 PASS121.76s／0skip（pg_world9456）。Linux C/CXX ASan／UBSan原priority10/10 PASS50.13s／Store8956，最終整套有意hold至修正。
- 獨立SQLite與PG publicAPI重現P2：silent-zero-row trigger略過必要receipt／presence寫入仍回Ok，使重送變RequestExpired或後續合法request變StaleSession。Claude059修正d65477f1，6檔變／17同，mandatorysingleton恰1與成員批次delete原有N驗證；固定23hash全符。Windows增量全build成功，affected SQLiteAuthority＋PGWorld2/2 PASS44.19s（9426／9926），獨立同trigger原repro也全過Io、確定失敗回滾、同identity retry／replay；原FAIL證據保留。
- Fixed Linux增量全build30.726s，serial完整91初輪90PASS／1FAIL／0skip，213.75s。唯一server_cli_social誤把argv0 buildpath的-3當badarg洩漏；維持source與test/server binary SHA，改自有symlink argv0定向CTest1/1 PASS1.912s／native38/0，alias自清。保留初輪exit8／raw37+1與JUnit，不冒稱同次91/91。305來源前後不變、942tracked source bytes全符fixedgit；Store9426、四類race各25輪、3000op／947compare零mismatch通過。19001已釋放。
- 聚合`build-reports/authstore-20261210-acceptance-status.json`標accepted_party_authority_store；Linuxmanifest、original/fixed sourcefreeze、review-fresh／fixed-review、獨立PG原／fixed程式與logs、初輪及alias JUnit皆同前綴。root074已交Claude接受與解除mergehold，保留Follow WIP。本批為DAL／schema14，沒有service／wire／GameServer或ticket消耗＋presence原子整合；各階段不相加為同次最新server／PG／Qt全回歸。
- Unknown COMMIT之Io為未確認，需同identity收斂；FinalizePresence無receipt須PresenceOf確認。僅契約註解澄清，沒有新networkfault驗證。17個silent cases只有5類能區分原實作，29個反證（其餘12原FK/check已拒絕）。非blocking後續：silent忽略obsolete sessionDELETE可留空舊session列超出2，但舊receipt已刪、舊request實測StaleSession18／replayedfalse；另留CLI privacy oracle的argv0敏感改善。
- PG依Claude060已停，root獨立Windows程序盤點0postgres／專案exe；AppData候選0、刪除0bytes，SDK／其他app未動。Linux無active服務／command，暫存build留供review。只有專責memory monitor持續運行，兩驗收代理已完成。

## 2026-12-10 每人獨立隊員 Follow

- ClientCore／Qt獨立worktree base d761a62實作，server／wire未改。每人獨立選同Map可見存活隊員，100ms普通Motion v1經prediction，約1.5停距等待，手動意圖與party／AOI／death／transfer／logout取消；面板可見狀態／原因。
- 獨立純geometry property找到浮點停距zero-progress，修容差與guard後Linux strict ASan／UBSan26,248 checks通過。Windows strict Qt6.5.1／MinGW11.2完整freshTLS13/13 PASS104.84s、0skip，45個runtime/test來源前後相同。八JUnit baseline27／TLS32／portal18／portalUI3／party29／partyProcess3／follow27／followProcess3均零failure/error/skip。較早targeted2/2 PASS16.63s（Follow23cases）另存，不混稱最終27cases快照。
- 真QTcpServer驗普通MoveInput／SelfAck路徑、停距／恢復、兩session不同目標互不影響、未知HP／Vitals gap、19取消rows（含無效manual intent及selfVitals0）、nonleader可見UI／按鈕。面板PNG已看，Follow／Stop／狀態與HP欄完整可見。
- 真owned SQLite server＋雙Qt process驗真建隊、正常walk分離、非leader跟進／停步、手動取消、兩人各自選擇、目標再走恢復、離隊停止／quiet ACK window，拒絕moveACK0／errors0、兩角色移動持久化。無DB teleport或假Snapshot。新transfer case僅plain profile拒絕handoff清理；合法TLS跟隨期間轉圖未另實測，不冒稱跨Map跟隨。
- 新打包runtime11hash／ZIP14files完整，保留舊Vitals ZIP；主程式cleanPATH v1／v2真server smoke過motion/action/chat/heartbeat/logout存檔。彙整`build-reports/follow-20261210-final-manifest.json`，同前綴含logs／八JUnit／source-before/after／PNG。最後AppData candidates0、專案程序0、刪除0bytes，owned TemporaryDirectory自行清除；PG由Claude的隔離schema14工作持有，不宣稱本方已停PG。

## 2026-12-10 GroundOwner schema13與Authority純模組獨立驗收

- Claude040交23檔freeze後，獨立審查／Windows／Linux驗收啟動。初始Windows全build成功，SQLite／Core16/16 PASS88.06s。
- SQLite trigger故障注入發現沿用CAS分支將SQL錯誤回AlreadyTaken，Core當Gone隱藏仍ground物品。Claude044四檔修正Step失敗回Io、changes0才AlreadyTaken，新增SQLite／PG regression。最終23檔freeze測後全符；原故障獨立複驗確認Io保留物品／序號／背包，解除trigger後同request重試及重播只取得一件。
- P2後Windows增量全build成功，受影響SQLite／Core5/5 PASS40.76s；獨立PG12/12 PASS82.96s、0skip（pg_world503checks）。Linux fresh GCC15.2 C/CXX ASan／UBSan89/89 PASS195.34s、0skip，明確不含PG。初始與最終階段分開記錄，不相加為同次最新全專案回歸。
- 新`tests/loot_process_smoke.py`用自有SQLite／動態port、既有deterministic item1 fixture，真TCP12checks PASS2.359s。驗合法移動／擊殺、三observer同一death/drop、永久CharacterId owner、不可變kill-time eligible、正式30／60秒DB窗口、late join不變、兩次NotLootEligible409、owner唯一consume與重播不多發。初跑fixture錯把HP checkpoint清零而恢復滿血；修為generation-matched 1HP checkpoint及觀測spawn ID，無產品修改／預插kill/drop／縮窗口。初失敗log保留。
- 彙整`build-reports/ground-owner-20261210-acceptance-status.json`，狀態accepted_ground_owner；細節為同前綴windows／linux／fixed-review／tcp報告。root060已交Claude接受並解除freeze及Authority merge hold；後續整合另立快照。Claude046確認PG55432停止且0postgres.exe，55442與firewall未動；本批server-only，Vitals客戶端包維持。
- 純PartyAuthority原5976400另找出空session cache保留過久及Invite極值時間溢位，退修後immutable c9b76d9獨立Linux strict ASan／UBSan1,560,050 checks、overflow11與review76 checks全通過；Windows隔離MSVC /W4 /WX suite1/1 PASS16.32s。`authority-20261210-acceptance-status.json`標accepted_pure_module，未驗DB／RPC／lease／跨Map整合，不等同跨Map功能交付。

## 2026-12-10 Party v2 HP同步與面板交付

- Shared1046固定153B／每member21B，版本1／2顯式協商，無400回退、禁止2→1降級；v1不得收1046。GCC strict ASan／UBSan rules **21,141 checks**、stream **18,990 checks**通過；Windows三項pure **3/3 PASS1.97s**。
- Claude030交CORE READY後，本方重建最新Windows Debug並獨立跑 **7/7 PASS22.91s**：vitals接線7,980／wire911／combat327／motion1,041／portal80／vitals pure55／loot pure120，零失敗。Claude另回報WSL ASan／UBSan81/81，並非本方重跑Linux全套。
- 真TCP v1八階段 **PASS7.76s**，包括重送／七人／權限／交接且零1046。真雙Qt v2驗CurrentSnapshot→Full、自己與對方HP／MaxHP、ShieldUnavailable、離隊清理與多Snapshot合併；完整freshTLS Qt **10/10 PASS74.08s，0skip**。JUnit baseline27／TLS32／portal18／portalUI3／party29／realprocess3均零failure/error/skip。
- 87個受驗runtime／test來源在上述完整驗收前後相同。隨後僅`GameWindow.cpp`兩行Party表格欄寬修正，避免Not provided裁切；另建主程式／party target，targetedparty **1/1 PASS12.06s**，最終新包v2／顯式v1主程式cleanPATH smoke皆通過。v2實建單人隊／Full，HP100/100=local、ShieldUnavailable，motion／action／chat／heartbeat與logout後各DB1帳號1角色通過。最終PNG已看；此布局修正與先前全套快照差異明記manifest。
- Full由每次Snapshot標FullDue（含空Full），retry不重做OnJoined；recipient dirty最多7人並跨tick保留到250ms可發時讀最新權威值，Full優先。相關rate／invalid／death／retry案例為in-process server harness；真Qt流程不冒稱實測所有damage delta故障。
- 正式ZIP已更新v2，舊v1 `MMOGameQtClient-Windows-before-vitals-20261210.zip`保留；11runtime hashes、14file ZIP integrity通過，無私鑰。證據 `build-reports/vitals-20261210-final-manifest.json` 與同前綴logs／source snapshots。freshTLS owned scratch正常移除。
- 跨Map草案已共識但未實作；LootCore純模組不代表拾取或金錢分配已接。沒有新PG／cross-PC／HA或人工遊玩驗收，PG保持stopped。AppData最終盤點候選0、刪除0files／0bytes，見`appdata-cleanup-vitals-20261210.json`。

## 2026-12-10 同 Map 七人隊伍整合交付

- 補建昨日舊 Qt framing binary，Windows `client_packet_stream_integrity` **1/1 PASS 3.16s**。
- Party unknown-version ingress／client Encode 分離後，GCC strict ASan／UBSan rules **3,075 checks PASS**、packet stream **18,990 checks PASS**；Windows network／rules／framing **3/3 PASS 7.67s**。
- Qt 邀請 timer 改 PreciseTimer＋deadline 重排，early-wakeup 回歸已加入；獨立 party **1/1 PASS 7.06s**。隨後 fresh TLS 全套 **9 PASS、1 SKIP、0 FAIL，58.40s**；唯一 skip 是尚未設定 server 的 `qt_client_party_process`。Qt JUnit baseline27／TLS32／portal18／portalUI3／party8 均零 failure／error／skip。
- Claude013 CORE READY 後，本方重建 `build-asio-win`；native Core六項 **6/6 PASS12.60s**，wire911／combat327／motion1041／portal80／party276／vitals55均零失敗。真 TCP 八階段 **PASS6.27s**，包含能力隔離、版本拒絕後保留連線、精確重送、七人／第八拒絕、權限／stale party、Delegate／Kick／聊天隔離、單人隊與登出／斷線交接。
- 真 Qt 雙 session fixture 修正測試角色名16字元超限後，獨立 **1/1 PASS2.20s**；保留登入／流程斷言，新增持久JUnit與防止skip假綠。最後 freshTLS 完整 **10/10 PASS53.88s，零skip**；六份JUnit含realprocess3cases全部零failure/error/skip。80來源在最終測試前後雜湊相同，八檔Core freeze亦未變。
- 新版正式包以乾淨PATH跑主程式smoke，motion／action／chat／heartbeat與logout後SQLite恰1帳號1角色通過，PNG已檢查。不是人工GUI遊玩、跨Map party、PG／HA或效能驗收；PartyVitalsCore仍未wire，Shield權威狀態／隊伍分配尚未實作。
- 首次Qt fixture角色名失敗與最後全套第一次exit143中斷的紀錄均保留，不算通過；完整成功log為 `build-reports/party-20261210-final-ten-complete-ctest.log`，最終證據 `party-20261210-final-manifest.json`。正式 `MMOGameQtClient-Windows.zip` 已更新，舊包 `MMOGameQtClient-Windows-before-party-20261210.zip` 保留；11runtime hashes／ZIP14files integrity通過，沒有私鑰。freshTLS scratch已清。

## 2026-12-09 關機保存：隊伍 wire／Qt 初版

- Shared Party v1：C2S35..42／S2C1041..1045，Snapshot266B；GCC strict ASan/UBSan3072checks PASS，Windows party_rules_integrity1/1 PASS2.27s。
- Qt MinGW buildPASS；fullCTest8/9、66.94s。新Qt party PASS5.32s，JUnit7tests零failure/error/skip；唯一fail為舊client_packet_stream binary的unknown1041斷言。來源已改1046且LinuxstrictSan18990checksPASS，**未重建Qt該binary補驗**。
- logs：`build-reports/party-20261209-{shared-windows-build,shared-windows-tests,qt-build,qt-tests}.log`，Qtfixturewrapper已刪scratch。
- Claude046：Core wireagent已停止且尚未寫handlers，CORE NOT READY；新party_process_smoke未跑。不能把上述結果稱隊伍端對端／全專案全綠。
- 使用者要求關機，沒有為追綠續開測試；接續與未解oracle見RESUME_CHECKPOINT頂部，備份在build-reports/shutdown-20261209。

## 2026-12-09 後續：可選快照插值與 Windows／WSL NodeChannel

- Windows Qt **8/8 PASS51.86s**，JUnit baseline27／TLS32／portal18／portalUI3均零failure/error/skip。
  純SnapshotTiming **7,820 strictASan/UBSan checks PASS**；前後47受驗來源一致。
- 可選 `--adaptive-interpolation` 保留default100ms。完整remote metadata才取樣，估計cadence、
  64筆p95與250ms targetcap；不是端到端延遲保證，synthetic replay顯示delay/error取捨，未宣稱全面改善。
- 真server＋本機RTT100/jitter15 relay的default smoke通過；最終opt-in smoke加一個真moving player，
  31moves/31ACK、maxdistance1tile、0rejected/1clamped，Qt13snapshots、CadenceKnown=true、delay101ms，
  action/chat/heartbeat及兩人logout後DB恰2accounts/2chars。PNG已視看。此為功能驗證，非真WAN品質/容量測量。
- 舊Qt RSA fixture在12/09 07:34UTC過期，初跑TLS與portal兩項逾時（6/8）保存；新init有效期fast-fail，
  `tools/run_qt_tests.py` 每次freshRSA，測後清理privatefixture。generator9Linux測試與Windows真生成通過。
  沒有略過SSL錯誤、調時鐘或放寬TIMEOUT。原靜止monster-only smoke維持unknownfallback的失敗亦保留，
  後續只補真remote測試fixture，沒有改弱學習oracle。
- NodeChannel probe Windows/Linux各 **35 parser/realtransport checks PASS**。Claude020另回報真Windowsclient→
  WSLlistener **6/6 controls符合預期**：正確node/boot、錯expectedboot、錯senderboot、錯SAN/CA/clientcert。
  public JSON已讀取核對，scope僅cert-derived node＋首框boot，不是Registry admission/世界一致性/HA。
- 最新正式QtZIP已更新；舊包 `MMOGameQtClient-Windows-before-adaptive.zip`保留，11runtime hashes與受驗包相同，
  ZIP不含私鑰／testexe。AppData本批相關暫存自動清理，final audit結果記入adaptive manifest。

Registry55501／隔離PG55442入站與WSL libpq仍待使用者已被提出的操作答覆；沒有擅改防火牆／systemtrust／原PG55432。
本批不是新全server/PG suite、Linux/macQt仍未建置、MFC未編譯。詳見 `docs/design/snapshot-timing.md` 與
`docs/design/windows-wsl-rehearsal.md`；證據前綴 `build-reports/adaptive-20261209-*`。

## 2026-12-09 ItemLeave、AOI聊天與延遲中繼整合

- Claude006 Core交付後統一native build：`gameserver_combat_tests` **150 checks／0fail，1/1 PASS2.90s**，含item leave/re-entry與Normal AOI sender/observer範圍。
- Windows Qt **7/7 PASS48.26s**；新增1040正常離場／重入／重複／畸形回歸。初次30秒逾時的根因為PacketStream仍拒絕1039以上封包，已修1040正向分段接收、1041維持拒絕；Linux純PacketStream strictASan/UBSan **18,990 checks PASS**、wire10checks PASS。
- 新server＋打包Qt經本機TCP relay **100ms RTT／15ms jitter smoke PASS**：MotionReady、snapshot2、moveack1、action1、heartbeat/chat、logout恰1帳號1角色持久化。PNG已檢查，direct SQLite endpoint，不是Gateway／真WAN。
- Native協定／工具選定 **5/5 PASS12.26s**；報告工具17cases，relay Linux8cases、Windows7pass1項POSIX-only skip。最後299來源在Qt／整合測前後SHA256一致；後置package helper僅README文案變更另記於manifest。
- PRE-FIX Debug bot矩陣12組皆完整就緒、零斷線；200人crowd的負載器自身有242..349ms p99排程延遲，不能宣稱server容量。舊render metrics不採用。Claude後續WAN-v2 Release20組回報為獨立證據，詳見`docs/design/wan-validation.md`。
- 依使用者要求，通過後清理AppData確認歸屬MMOGame且未占用的93檔，100,699,186bytes，清單目標remaining空。沒有刪其他app資料或PG。證據 `build-reports/appdata-cleanup-20261209.json`。

本批不是新的全server／PG驗收，MFC未編譯、真跨PC／HA未驗。正式QtZIP已更新，舊包保留。主要日誌／manifest：`build-reports/wan-20261209-*`；先前失敗輸出保留。

## 2026-12-08 Qt 自動轉圖：真雙 Map／TLS Gateway／PostgreSQL 通過

收到Claude156的Core／Persistence一致來源點後，root重建原生Windows `MMOGameServer`、Registry、Gateway、mmoctl與fixture工具，再用獨立打包的Qt執行新 `pg_portal_qt_process`：**1/1 PASS10.78s**（CTest共10.79s，未skip）。真PG自有schema、Registry、TLS Gateway、map1/region1與map2/region1；不是mock authority，也沒有測試端替Qt送Claim／Finalize。

Python控制角色先驗：1036→來源連線關閉／租約釋放→同socket穩定attempt Claim回覆重播→另一socket Refused且無CharacterCreated→Finalize的Complete先於唯一CharacterCreated／世界資料→精確finalized ticket、角色目的地與node4/boot400活躍lease／較高epoch→再Finalize不產生第二actor。Qt角色再經同Gateway輸入跨過真portal101，自己重連目的地、Claim／Finalize，在Map2收到新snapshot／移動Ack／heartbeat／聊天echo；控制器等DB確認後才建立release file，讓Qt正常logout並確認lease釋放。最後恰2筆finalized tickets、Qt1次完整轉圖、WrongMap421＋1037僅回已驗證且擁有該角色的帳號，foreign不洩hint。Map2 PNG已視覺檢查，自有程序／schema已清理。

原生Windows客戶端全 **7/7 PASS49.48s**。JUnit分開為portal真TLS mock **18 cases**、fallback UI **3**、TLS／preface **32**、既有state／death UI **21**，全部zero failures／errors／skips；純Transfer **949 strict ASan／UBSan checks PASS**，PacketStream **18,930**，PortalRules **262,879**。Linux最新共用核心選定2/2亦通過，不是Linux Qt驗證。

Client在secure profile的登入成功後先協商cap32，僅在已入世界且驗證有效1036時保留固定記憶體ticket、一次隨機attempt與不延長的≤30秒原始期限。維持原Gateway／CA／peer，改邏輯目的地重連；Claim後只在同socket按RetryLater重播，Complete FIRST→CharacterCreated才啟用目標世界。斷流／失敗回正常登入，保留目的地並清密碼；不把ticket移交另一claimed socket。修正重試timer晚到、轉圖合法heartbeat、來源map/counter殘留、fresh login沿用上次portal成果。自有transient ticket buffer逐路徑擦除，validator直接查byte span避免typed stack副本；不承諾控制TLS／OS內部副本。

審查另找到same-owner normal Acquire重用claimed epoch、舊claim清理釋放新角色lease的ABA。Claude已加Core account/character reservation、PostReleaseFenced與兩DAL live unfinalized claim LeaseHeld／30秒後higher-epoch takeover；SQLite最小repro與兩引擎回歸由雙方交接。正式程序驗證使用修正版，沒有修改PG生命週期。

前兩程序run失敗均保存：第一次stage過粗；第二次定位DBoracle錯誤地要求`data_version>seed`。該版本只由external economy/authority grant遞增，Save／Transfer／Claim／Finalize可保持相等。經兩份獨立source review及Claude157確認後，oracle改驗character≥seed、receipt≥seed、character≥receipt，保留所有owner／epoch／state／map／時間條件。新增SQLite in-memory九種predicate情境，涵蓋合法相等與各類倒退／錯owner/map；未修改Core來配合測試。

**273個受驗code／test／sample來源在一致建置及成功run前後SHA256相同**，清單另存before/after；source freeze已以Codex098釋放。證據：`build-reports/portal-process-windows-{build,tests,details}.log`、`portal-final-*.xml`、`portal-process-source-{before,after}.json`、`portal-integration-manifest.json`、`qt-portal-two-maps.png`；前兩failure logs/XML亦保留。新版QtZIP沿用`MMOGameQtClient-Windows.zip`，舊版另存before-portal ZIP。

這是單機loopback、offscreen與指定流程；尚未驗WAN／跨PC／PG HA／人工GUI體感，也不代表新全server suite。Claude158另在自己的build執行全配置Windows PG測試並持有19001；本批不占用，也不借用尚未完成的結果。Linux/macOS Qt仍延後；未commit/push。

## 2026-12-08 與 Claude 分工：Gateway 玩家 TLS、多地圖選路與 Qt 復活

Claude memory138確認檔案ownership及無來源／19001凍結：Claude處理Core／Persistence／Server main，Codex root＋3 agents處理Gateway／Shared／Network／Qt。memory140確認協定，082已交付正式保留；Claude依此接Core handlers，非僅傳遞候選設計。

Windows正式選定 **9/9 PASS35.63s**；Linux同範圍（無legacy Windows lifecycle）**8/8 PASS20.42s**。包含Gateway真TLS proxy／多region authority隔離、ControlSource **13個實際mTLS場景**、CLI **141項parser/privacy checks**、route preface codec **94,417 checks**、portal rules **262,879 checks**、封包 **18,930 checks**、Network move／實際capacity上限與釋放、legacy lifecycle。Windows Gateway測試224 checks／Linux229，執行路徑的檢查數不同，均以各自log為準。純規則／agent sanitizer紀錄另存，不把選定數量加成全案suite。

正式Gateway新增frontend cert/key（獨立於node證書）令既有port成為TLS1.2+ only；握手成功才可在RouteOpen v2 attestation true。可選32B TLS內route preface、12B result，先驗operator region allowlist與上游policy，Map mTLS／RouteOpen核准後才回Ok並轉發login；原始setup deadline／配額涵蓋全部階段。各Bridge只驗自己的region。bounded cache預設64regions、32pending，逐region singleflight／失效隔離。修正多region defaultMap缺席時誤觸CLI startup期限：preface用registration＋heartbeat controlReady，fixed仍用default route。TLS／preface失敗不降級，沒有自動重試或任意endpoint選擇。

Network rvalue QueueSend移轉vector allocation；預算按實際capacity計算且涵蓋in-flight，防止size小capacity大繞過。拒絕保留caller，completion／Close釋放對應capacity。指標API及legacy路徑保留。

Windows Qt正式 **4/4 PASS34.83s**；TLS／route preface JUnit **32 tests，0 failures／errors／skips，14.217s**。加密＋routeOk前不能login；分段result、coalesced frame、拒絕／畸形／期限、callback重連皆實測。Qt死亡overlay、3秒復活按鈕、單次empty34、5秒無回覆後手動重試、死亡停止移動／戰鬥而保留聊天均通過offscreen測試；1039合法回覆重定位並保留move seq、丟棄舊multipart pending。純Motion **208 checks**；與Core145/146約定1039前排完舊snapshot parts，下一份為新keyframe，不虛構不存在的respawn tick欄位。

最新Qt套件另通過clean-PATH缺TLSplugin隔離副本probe（零TCP accepts，原套件不變），以及連既有受驗server binary的動態port／SQLite真登入、Motion／action／heartbeat／chat／logout相容性smoke；這是plaintext endpoint，不等同完整Gateway前端TLS程序E2E。新版ZIP已更新。

51個指定受驗來源在上述測試前後SHA256一致（不含Claude可變Core來源，非全repo freeze）。證據 `build-reports/gateway-{parallel-windows-build,parallel-windows-tests,parallel-linux-tests,qt-windows-build,qt-windows-tests}.log`、`gateway-qt-tls-results.xml`、`gateway-parallel-source-before.json`、`gateway-parallel-manifest.json`。

限制：尚未在此批完成真PG Registry＋兩Map＋TLS Gateway＋Qt的portal E2E。Qt未自動協商portal／接MapTransfer／Claim／Finalize；Claude正接Core ticket handlers，故不能宣稱已可無縫轉圖。Linux／macOS Qt仍依使用者指示延後；未commit/push。

## 2026-12-08 Windows Qt TLS 與失敗後重連

正式 Qt 6.5.1 MinGW11.2 Release CTest **4/4 PASS，9.98 秒**；具真實 fixture 的 `qt_client_tls_profiles` JUnit **18 tests，0 failures／errors／skips，6.714 秒**。測試涵蓋可信 CA／peer name 的加密封包往返、錯名與不可信 issuer 拒絕、明文 peer 無回退、5秒 network setup 期限、9種錯誤設定不連線、TLS packet callback 換至新 stream，以及 TLS 失敗斷線 callback 立即重連。既有 UI／state suite 另加入保留 TLS profile、logout 後立即登入不得清掉新密碼的回歸。

正式 `WireClient` 使用 QSslSocket，可選 TLS profile；只有 encrypted 後才 ready／send，明確 VerifyPeer／TLS1.2+，合計 plaintext＋encrypted write queues 有界，失敗不回退。修正 SSL error handler 尚在退回時重用同 socket 的具體失敗：公開 disconnected／error 通知延後到事件佇列，按 generation 丟棄舊通知；open 替換舊 stream 不發布舊 disconnect。首輪 fixture backend 選擇順序問題與實際重入失敗的 XML 分開保留，沒有弱化原測試斷言。

最新 Windows bundle 以 clean PATH 執行：移除自有副本 TLS plugin 時，實際 Client 正確失敗、`inGame=false`、**零 TCP accepts**，原 bundle hash 不變並清除副本。另以最新套件連接既有受驗 server binary 的隔離 SQLite／動態 port 完成真登入、MotionReady／snapshot／move ack／action、heartbeat／chat／logout，DB恰一帳號／角色；PNG已視覺檢查。此相容性 smoke 使用 plaintext 測試 endpoint，不是正式 Gateway 玩家 TLS／傳送門 E2E。

Windows bundle 包含 Schannel plugin；CA file 不等於排除 Windows system trust 的 pin。Linux／macOS Qt 仍未驗，正式 Gateway 尚無玩家 TLS listener。證據 `build-reports/qt-tls-{windows-build,windows-tests,packaged-client-smoke}.log`、`qt-tls-results.xml`、`qt-tls-deployment-probe-result.json`、`qt-tls-ingress-manifest.json`；新版包 `MMOGameQtClient-Windows.zip`。manifest 是此次完成時的指定來源／artifact snapshot，並非全 repo 來源穩定或新一輪全 server suite 證明。

## 2026-12-08 RouteOpen v2 與 immutable ingress assurance

後續內部 admission 階段：Windows 正式選定 CTest **4/4 PASS，10.69 秒**，範圍為 RouteOpen codec、Gateway ingress、Gateway transport 與 network lifecycle。獨立 Linux `/tmp/mmogame-ingress-assurance-review` 嚴格建置通過：`gateway_ingress_integration` **255 checks PASS，1.56 秒**；`transport_integration` **PASS，0.50 秒**。codec agent 另回報 **23,770 strict ASan／UBSan checks PASS**。這些數量屬各自驗證範圍，不與下方全套基線相加。

RouteOpen 預設仍是 v1／false，保留既有 aggregate callsite／v1 bytes；v2 的 version／frontend TLS flag 納入精確 reply correlation。Asio 在發布 session 前只寫一次 `IngressSecurity`，公開僅有 `GetIngressSecurity() const`：raw、v1-false、v2-false 是 Plaintext，僅經驗證的 mTLS RouteOpen v2-true 是 FrontendTlsAttested；legacy 永遠 Plaintext。實際 loopback 測試驗證 metadata 不因帳號驗證、player traffic、authority 撤銷、斷線或 Shutdown 改變。

true 的語意是可信 Gateway 已在**這一條 routed player connection**完成 TLS1.2+；不是 client/account authentication，也不能由 upstream mTLS 或 player 自報 flag 推導。正式 Gateway 尚無玩家 TLS frontend，因此不設 true。候選 player wire、Gateway 多 region selector、Core portal／ticket admission handler 仍 off／未實作，不能把此結果稱作無縫傳送驗收。Qt TLS 的後續正式結果見上節，與本節 server 選定測試分開。

## 2026-12-08 schema v12 先前固定來源全套基線

外部 Core／DAL owner 的 memory129 回報：實際 configured Windows 全套 CTest **83/83 PASS，260.91 秒**，226 個受驗來源在測試前後一致。此設定排除8項 optional process tests 及 Qt UI，不能視作它們已驗收；舊 run1 已作廢。本節是 RouteOpen v2／immutable ingress assurance 後續變更之前的獨立基線，不能把83/83套用到新改動，亦不能以後續4/4代表重新跑過整套。

## 2026-12-08 多代理整合：封包核心、重連診斷與期限

使用者明確要求 multi-agent，root以三個互不重疊的任務並行開發／審查，再進行整合驗證。純 `ClientCore/PacketStream.h`＋安全 client encoder **18,930 strict ASan／UBSan checks PASS**；Qt adapter使用同一核心，包含真TCP callback重新連線、舊stream剩餘bytes不得污染新連線的回歸，Windows Qt **3/3 PASS3.13s**。仍未把全部 session／socket transport移出Qt。

Snapshot validator固定array排序去重取代二次掃描，**9,024 strict sanitizer checks PASS**，另有獨立代理1,239邊界檢查。隔離微測5000×200實體，quadratic48.189ms／sorted6.447ms；並行build時絕對時間不同，不推論game FPS或SLA。Wire／接受語意不變，另補null guard。

交叉審查以真mTLS重現MapSocialClient解碼後未重驗deadline：100ms budget卻在183ms回Ok。修正後以warm TLS普通Ok作positive control，再讓有效第二reply解碼暫停900ms、超過600ms budget，僅回RetryLater且無成功ID。永久測試 **22 strict ASan／UBSan checks PASS**；沒有生產test seam或PG需求。

待機harness新增lease到期後的即時route/proof/proxy recheck與精確靜態失敗階段，login／select仍各只做一次。五個stdlib／loopback TCP測試通過；真PG三案例 **PASS82.39s**（相關三項共82.51s），此程序驗證早於最後v12整批重建，歷史ConnectionAborted原因未被證明或掩蓋。

收到Core/DAL owner125的schema v12 coherent green point後，root一致重建Windows server／Registry／Social／mmoctl。選定 **6/6 PASS14.69s**，包含snapshot／harness／RPC deadline／worker／真PG provider **3.21s**／真PG兩Map＋Qt **8.98s**。Linux共用／伺服器選定 **7/7 PASS2.93s**；Linux Qt仍未驗。242個來源雜湊在選定測試前後一致，exe／ZIP／PNG hashes見 `build-reports/parallel-development-manifest.json`。這不是整個server的新全套驗收；來源凍結於Codex066解除。

傳送門審查與候選協定保存於 `design/map-transfer.md`，尚未實作player wire／Gateway多region／玩家前端TLS／Core交接handler。owner已修exact op receipt並交付v12 ticket DAL，不能把其單元測試當成完整無縫傳送驗收。後續已完成的內部 RouteOpen v2／Network metadata 與先前全套基線分別記於上方。

## 2026-12-08 Map Social worker 至真 Windows Qt 收件

新 `MapSocialClient`／`MapSocialWorker` 與 main 注入完成。worker **55 strict ASan／UBSan checks PASS**；Windows worker＋真 TLS／SQLite兩項 **2/2 PASS3.11s**、新 Social旗標 privacy27 cases PASS；Linux三項 **3/3 PASS1.44s**。真 TLS／PG provider／worker **PASS2.36s**：錯 service boot 不發布，Accept 不自動 Ack，worker重建後 Inbox回 Duplicate，明確 UI receipt 才把 Pending結案。這些 Linux結果不涵蓋 Qt GUI。

真程序 `pg_social_map_process` **PASS13.51s**：獨立 Registry、Social與Map701／702、隔離PG schema和動態port。真正玩家 wire驗證UTF-8私聊、持久sender name lookup、偽造receipt拒絕、收件角色logout／重新取得lease後重送原message ID／sequence、明確 UI Ack；再以離線gold fixture及真guild create／join，確認單一公會message跨 map fanout給兩人，最後2 messages／3 outbox／3 inbox，全數 Ack。與真PG provider測試合計 **2/2 PASS15.90s**。

最終 `pg_social_qt_process` **PASS8.50s**，包含同一組完整跨 map玩家案例，再啟動獨立Windows QtCourier（Qt從PATH移除）收件。Qt只顯示一筆UTF-8私聊並送receipt，測試控制器等資料庫達 **3 messages／4已Ack outbox／4 inbox** 才建立 release file允許Qt正常退出；不代替Qt發Ack，也不以固定sleep猜測成功。最終Qt CTest **2/2 PASS3.67s**；PNG已檢查中文與符號字型。

證據：`build-reports/map-social-{windows-build,windows-tests,linux-tests,pg-e2e,worker-sanitizers}.log`、`qt-social-{windows-build,client-tests,pg-e2e}.log`。獨立source／executable／ZIP／PNG hashes另存 `map-social-qt-windows-manifest.json`。仍是同機、offscreen、一般Debug伺服器＋Release Qt；不涵蓋跨PC／PG HA／容量SLA／人工互動GUI，亦不是整套新server regression。下方首版「bridge尚缺」等描述為歷史階段，已由本節進展取代。

## 2026-12-08 Windows Qt 客戶端首版

使用者指定先完成 Windows、Linux 稍後驗證。Qt 6.5.1 MinGW11.2 Release 客戶端建置成功；最終 CTest **2/2 PASS，3.51s，零跳過**：Qt 真 loopback TCP／登入模型／UTF-8 Social 收件去重與 Ack／offscreen UI，以及純 C++ 移動核心。後者另有 **193 checks strict ASan／UBSan PASS**，涵蓋預測重播、校正、tick wrap、過期快照、有界 queue、跨 part duplicate、原子 keyframe 與有界遠端外推。這不是 Linux Qt 應用程式通過的證據。

Windows 獨立 DLL／plugin 套件以 Qt 從 PATH 移除的環境連接自有隔離 SQLite server，**真程序 E2E PASS**：註冊／登入／角色載入、近距怪物 metadata、MotionReady1、1032 世界快照、27→1031 移動確認、28→1033 動作結果、心跳與聊天 echo；登出後資料庫恰一帳號／角色。PNG 已視覺檢查。固定私密環境變數提供測試密碼，沒有輸出密碼；只操作自有程序及臨時資料庫。證據 `build-reports/qt-client-{mingw-final-build,windows-tests,real-server-motion}.log` 與 `qt-client-windows-game.png`。

E2E 曾發現空 AOI keyframe 被伺服器略過，已由 Core owner 修正並重建後通過；空 keyframe 現為一個 count=0／partCount=1 的封包。Qt 目前使用 QPainter 骨架佔位，16ms repaint／34ms input 為計時目標，不代表經過 FPS 或延遲負載驗收。GPU／RHI、完整 session／transport 分離、人工互動 GUI 及 Linux／macOS Qt 驗證仍待完成；可靠跨 Map 社交仍缺具體 bridge worker／main 注入。

另項新增元件證據：真 PG Registry／MMOSocial／Map-role client `pg_social_process` **PASS10.62s**。待機接管 `pg_standby_process` **PASS80.19s**，涵蓋 event gap fail-stop、crash／suspend、雙 standby 只有一個 owner／epoch、Gateway 重新登入、已提交擊殺／拾取不重複；與兩個客戶端 wire 測試共 **3/3，80.27s**。曾有一次 ConnectionAbortedError 未重現，已保留無密碼 call-path 診斷，尚不能稱穩定全套。這些新元件不是下方固定來源 69/49 的一部分。

## 2026-12-08 恢復後完整整合：TLS／公會／schema v10

**Windows Asio 全套 69/69，433.58 秒（真 PostgreSQL）；Linux Asio 全套 49/49，108.81 秒（PG OFF）；零失敗、零跳過。** 兩平台完整重建成功，原有 Core compiler warnings 仍存在。818 個根 CMake、Server／Shared／tests／tools、Asio include／SQLite 來源在驗收前後 SHA256 一致，無新增來源。證據 `build-reports/resume-20261208-{windows,linux}-full.log` 與 `resume-20261208-manifest.json`；manifest 包含來源清單與兩平台 server／Registry／Gateway executable SHA256，不含 Client／文件與私密 DB 設定。

新增或本輪完成獨立驗收：authenticated Gateway→Map RouteOpen 全流程（真 PG 20.21s），兩入口共享世界／唯一持久拾取與 boot 更替；SQLite／PG 公會 admin wire21/22，409 權限拒絕、session ID 與持久 CharacterId 區分、會長轉移／舊會長失權與重啟還原；Map Gateway CLI 私密 marker／同 node 多 boot 拒絕；MovementRules rounded endpoint 回退並照實扣款。

Core／DAL 修正已包含於上述固定來源：heartbeat 晚到 Ok 不跨舊截止復活；ready proof 截止不因失敗 republish 延長、late proof／renew Ok 鎖定 not-ready，首次 proof publication 的 snapshot 讀取順序固定；CharacterOp counter 不回繞，耗盡拒寫並 fail-stop；schema v10 持久 social sender dedup floor，清理後舊 ID 回 ResyncRequired，Inbox 隨 tombstone 有界清理。schema v10 無法回補升級前已刪除 ID，詳見 `design/social-store.md`。

新增 `social_store_connection_integration`／`pg_social_store_connection_integration` 使用真 mTLS＋真持久 provider，requireRegistration 開啟，確認新連線重播 receipt、改內容 Conflict、Inbox Accepted／Duplicate、精確 Ack 重試、Map／Social 撤權優先於去重。這不等於 Social daemon／Map 玩家投遞已完成；目前 Poll／InboxAccept 傳輸擴充仍為設計。

獨立 strict ASan／UBSan 原 heartbeat／proof expiry repro 均改為 rc0；late-proof-success 變體也回 rc0。完整 CTest 為一般 Debug 建置，不能稱整套 sanitizer 驗收。固定 19001 跨平台序列使用，自有測試均已結束；PG 未由 Codex 啟停。來源凍結於 manifest 完成後解除，後續功能不得直接沿用 69/49 結果。

以下 12 月 8 日關機保存與 12 月 7 日基線均為歷史紀錄。尚無跨 PC／網路分割／PG 主備、多 Registry、自動 standby 接管、跨 region event stream／ghost replicas 或透明 handoff 驗收。

## 2026-12-08 關機保存：新版 TLS 尚未全鏈驗收

使用者已要求停止開發／測試。最新保存與未完成清單見 `RESUME_CHECKPOINT.md` 最上方 2026-12-08 關機保存點。Claude memory 061 回報 PostgreSQL 已乾淨停止。

Codex 代理證據：RouteOpen codec 20,853 checks、Gateway mTLS 114 checks、Map ingress 193 checks（strict／sanitizer）；Linux CLI 105 checks。Root 原生 Windows 選定元件建置成功；新版 CTest 呼叫被中止，沒有取得執行結果。Linux component CMake 曾在並行來源更新時缺 social_store_tests.cpp 而失敗；檔案後來出現但尚未重跑。新版真 PG TLS process 與公會 admin E2E 未跑，不能沿用下方 raw58/42 成果。

獨立 review 已重現但未修：Heartbeat late Ok 可跨舊 cutoff 恢復；world lease renew＋proof republish Io 可讓 snapshot 超過原 proof expiry 仍 ready。repro sources 與觀測持久保存在 `build-reports/shutdown-20261208/repros/`。Claude 最新 Windows60/60（schema9／SocialStore／opId／HP／Core）是交付方回報，未包含 root 新 TLS process test；不等同 root 完整整合驗收。

## 2026-12-07 Gateway 接續驗收

已修正首次 ready 超過啟動期限仍被接受的 CLI bug；production 使用 `GatewayStartup` 判定，10 項新增邊界／狀態轉移回歸納入 `gateway_routes_tests`（384 checks）。Windows 完整建置成功；既有 Core compiler warnings 仍存在。

真 PostgreSQL `pg_gateway_process --phase all` **1/1 PASS，28.26 秒，未跳過**。兩個 Gateway 各自經 operator admission 註冊，玩家經不同入口觀察相同 monster／death／drop；競爭拾取只增發一份持久 inventory，兩端均收到相同 pickup winner。Map 使用新 boot 200→201→202 與 registration epoch 1→2→3，在相同 backend port 恢復已提交世界；舊串流關閉，兩入口重新登入且不重發獎勵。每次 ready 都核對兩個 Gateway 的持久 Resolve receipt、numeric route owner log 與實際 proxy heartbeat，不只判定 listener 或同 port TCP 成功。證據 `build-reports/gateway-resume-pg-process.log`。

Component：Windows 5 項相關測試全過；其中另有未設 PG env 的 process test 明確 skip，不算成功，之後才以私密 runtime 認證實跑上述 PG 流程。Linux 相關 component **5/5，21.54 秒**；完整 CTest **42/42，73.81 秒，零失敗／跳過，PG OFF**。Windows 完整 Asio CTest **58/58，290.77 秒，零失敗／跳過，實際 PostgreSQL**；其中再次執行 Gateway 全流程（23.28 秒）、Registry 重啟／撤權與五項世界多程序案例。

證據前綴 `build-reports/gateway-resume-*`，完整 logs 為 `gateway-resume-windows-full.log`／`gateway-resume-linux-full.log`，詳細輸出另存 `*-details.log`。801 個根 CMake、Server／Shared／tests／tools／Asio 來源 SHA256 在完整驗收前後一致（不含 Client／文件）；完整清單與兩平台 server／Registry／Gateway executable SHA256 見 `gateway-resume-manifest.json`。這些是同機 loopback 驗證，沒有跨 PC 或 PG failover 結論；Gateway→Map 仍為 raw TCP，未綁定 authenticated RouteOpen，沒有透明 handoff、自動選主或 durable SocialStore。

## 2026-12-07 關機狀態（歷史）

此為恢復開發前的保存點：使用者當時要求關機，最後完整基線為下列 Registry 54/39；新增 Gateway 尚待驗收，quota test race 修正後未重跑，CLI 首次 ready 期限 bug 未修。這些項目的後續修正與結果以上方「Gateway 接續驗收」為準。原始備份與關機細節保留在 `RESUME_CHECKPOINT.md` 的歷史保存點。

2026-12-05，Codex 整合驗證。此處區分已執行結果與尚未完成的驗收；工作中的程式變更不自動繼承較早結果。

## 2026-12-07 Registry bootstrap 完整整合

**Windows Asio 完整 CTest 54/54，239.62 秒；Linux Asio 完整 CTest 39/39，60.77 秒。零失敗、零跳過。** Windows 實際使用 PostgreSQL，Linux PG OFF。792 個 CMake／Server／Shared／tests／tools 等來源檔在建置與驗收前後 SHA256 全部一致。固定 port 19001 在 Windows TCP 完成後交給 Linux，兩平台均已結束自有測試程序。

本輪新增實際 Registry daemon、operator `mmoctl`、多 peer 精確 SAN mTLS、持續 RegistryControlClient、Map 註冊 gate 與兩類 store 的 registration enforcement。真 PG 程序測試確認：無 admission 不建立世界權威／玩家 listener；註冊後相符 lease／heartbeat／region ready proof；Registry 重啟不改 registration epoch 且 counter 繼續增加；撤權立即讓 world／character lease 到期並刪 proof，Map exit 4；新 admission／boot 可接替、退休 boot 被拒。既有五項世界多程序案例也全數通過。

修正與新增回歸包含：舊 counter／未知 heartbeat 回覆使用原始請求時間，startup 剩餘 RPC 預算與逾時 Ok 拒絕；短 idle TLS 連線透過有界快速 RetryLater 重試恢復；proof／Resolve 最後寫入等待後重讀 DB clock；共用 factory 在連線／migration 前加入 SQL／lock 上限；world 最後 sequence UPDATE 的 trigger 跨 TTL 時完整回滾。PG 世界為 9 案例、Registry 最後寫入為 3 案例；SQLite trigger 回歸包含 kill 與 pickup。Heartbeat 真 TLS／真 Core worker 測試為 10 組，provider 為 mock；真 PG 程序測試另行證明持久註冊整合。

首次完整 run 曾為 53/54，264.07 秒，Registry 重啟後因重試節奏過慢而 fail-stop。已修正並完成上述獨立全套重跑；失敗紀錄保留 `build-reports/registry-phase3-windows-before-retry-fix-20261207.log`，不把它當成功結果。

最終本機證據：`build-reports/registry-phase3-windows-20261207.log`、`registry-phase3-linux-20261207.log`、`registry-phase3-source-before.json`、`registry-phase3-manifest-20261207.json`。Windows server SHA256 `01cf7cec6ed373dd8fadcf655cb45bb92b7a8e17bae4c22bd67b553d228970c6`；Linux `a187cddfff7f7a51d0b156ceaa1d7fabfc06f22818e6d8c5b64377ee441f20f0`。

仍未完成 Gateway 玩家代理、durable SocialStore、authenticated Gateway→Map 資料面、跨 PC／自動 handoff、區域事件串流與 PG 主備 HA。Gateway 的下一階段在暫存區開發，不能套用本輪 54/39 結果。DB timeout 為每 host／每 statement／lock 的限制，不是完整 DNS／網路斷線／shutdown 總牆鐘保證；最後 fence 不涵蓋 COMMIT／fsync 時間。其餘世界恢復／未持久化 HP 等限制沿用下列基線。

## 2026-12-07 世界與角色權威整合基線

**這一輪完整整合：Windows Asio CTest 42/42，207.47 秒；Linux Asio CTest 31/31，37.92 秒，兩者零失敗、零跳過。** Windows 實際連線 PostgreSQL，包含四組 PG TCP 與五項多程序案例；Linux PG OFF。這是後續 Registry bootstrap 開發之前的已驗證基線，不自動涵蓋仍在修改的新來源。

五項多程序案例使用自有 schema／動態 port：同地圖第二 owner 拒絕、跨地圖同一角色拒絕、真擊殺掉物跨程序重啟還原、只強制終止測試自身程序後等待 DB TTL 接管、真 30 秒地上物品到期後 durable tombstone 與重啟快照不再出現。固定測試掉物 item 1 走相同 CommitKill 路徑。PG 世界對抗 8 案例／384 檢查、角色對抗 294 檢查，包含慢交易跨 TTL 的完整回滾。TLS Social bridge 已測，但 provider 仍為 mock。

本機忽略追蹤的證據：`build-reports/world-phase2-windows-20261207.log`、`world-phase2-linux-20261207.log`、`world-phase2-manifest-20261207.json`。Windows server SHA256 `1d65260a0f2e1f0cf01ffa2088a65a039ef34b75bc914b7c52294a132dddd773`；Linux `fda9f974d56b0c1c3c7b913e28e2c5cd881ef31fe75f67e593331ac109e5878d`。兩平台序列使用 19001，完成已釋放。

已包含 live WorldStore 擊殺／拾取、角色 fencing、到期物品及客戶端快照；仍未完成跨 PC 部署、Gateway 代理、Social durable delivery、區域事件串流、PG 主備 HA。部分怪物 HP 未持久化，恢復後重生／物品計時仍重新開始。未注入真實 COMMIT 回覆遺失；不能把 helper 層驗證稱為完整 GameServer 故障交錯驗收。Registry daemon／部署工具／註冊強制執行正在進行獨立驗證。

以下保留先前基線，限制與數量依當時來源解讀。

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
