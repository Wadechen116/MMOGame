# 跨服務聊天 payload 與權威契約

2026-12-07，Codex 提案；Claude memory `026/020` 已確認訊息代碼與主要語意，`027` 補充 social-only Unsupported。2026-12-08 已有 SQLite／PostgreSQL 持久 SocialStore、mailbox／outbox／inbox，以及真 TLS Publish／Ack 直接呼叫持久 provider 的測試。正式 Social daemon、Map 投遞、玩家 UI 去重與跨 PC 聊天驗收仍未完成。

## 編碼與欄位

使用既有 48-byte MMOI envelope，獨立於玩家 v1 協定。服務訊息 100..104 用於本契約，105..119 保留。payload 開頭為 little-endian uint16 schema=1、uint16 reserved=0；後接下表依序排列的欄位。這個 schema 採固定欄位，不採 ControlCodec TLV；缺欄位、尾端資料、保留位或未知版本皆拒絕。未來擴充需明確升版本。

所有 ID／epoch／sequence 為 uint64，皆非零；128-bit message ID 為 `(hi:uint64,lo:uint64)`，兩半不能同時為零。scope:uint8 為 Whisper=1、Guild=2、Party=3；Party 暫保留，provider 必須回 Unsupported，不假稱已有隊伍功能。target 為收件 CharacterId、GuildId 或 PartyId。

| type | payload header 後的欄位 | 大小 |
| --- | --- | --- |
| 100 PublishChat | world、sender、senderLeaseEpoch、clientMessageId、scope、target、textLength:uint16、text | 55 + text bytes |
| 101 PublishChatResult | status:uint16、world、sender、clientMessageId；僅 Ok 加 serverMessageId、recipientCount:uint32 | 38 或 58 |
| 102 DeliverChat | world、sender、recipient、recipientLeaseEpoch、clientMessageId、serverMessageId、scope、target、recipientSequence、textLength:uint16、text | 87 + text bytes |
| 103 AckChat | world、recipient、recipientLeaseEpoch、serverMessageId、recipientSequence | 52 |
| 104 AckChatResult | status:uint16，加 AckChat 的相同欄位（不重複 payload header） | 54 |

text 為 1..512 bytes 的完整 UTF-8，拒絕 NUL、所有 C0/C1 控制字元（含 tab／換行）、overlong、surrogate、截斷與 >U+10FFFF。長度計 bytes；payload 硬上限 1024 bytes。Whisper 的 Deliver.target 必須等於 recipient。recipientCount 上限 4096，可為 0；實際 fanout／mailbox 可用量仍須在 provider 交易內驗證，不能靠 codec 數值當配額授權。

`SocialStatus` 0..14 的代碼與 control wire 一致，另有 social-only Unsupported=15。ControlCodec 狀態範圍不變。拒絕的 PublishChatResult 不帶成功 server ID／recipientCount。Ack 結果即使拒絕仍回顯被確認的訊息身分，讓呼叫者比對 request／recipient／sequence。

## 身分、冪等與持久化

Map 端從已登入的權威 session 取得 sender，不接受玩家自行指定 sender／群組成員身分。mTLS 驗證節點／boot 與 Map 角色；provider 還必須在資料庫驗證目前角色租約及公會／隊伍權限。codec 只驗語法，不證明這些權限。

publish 在同一交易中驗權、套用 per-character rate limit、檢查 mailbox 配額、保存 canonical 邏輯內容 fingerprint、配置 serverMessageId、擷取允許的 recipient 集合、增加各 recipient sequence 並寫 durable outbox。clientMessageId 的去重作用域是 `(world,sender,clientMessageId)`；邏輯 fingerprint 包含 world／sender／scope／target／text，**不包含可隨重試改變的 senderLeaseEpoch／transport RequestId**。新 lease 的同角色可重試同一邏輯訊息，但每次仍先核對目前角色權威。不同邏輯內容回 Conflict，Io 表示結果未知，只能以相同 client ID／內容重試。

成功回覆及 delivery 僅在持久提交後送出。原 publish 重播回覆原始 receipt，不再擴展 recipient 集合或重複入列。全體多收件者入列採同交易全成功或全拒絕；不能半送後回 Overloaded。rate limit 不放在 wire 欄位，provider 以可信時間與可配置限額執行。

發送端依 recipient sequence 取出 outbox。送出前再驗目前 recipient 角色 lease／路由及適用的社交權限；已離會／被移除者不得收到後續不再允許的公會訊息。過期、失去成員資格等 entry 以持久 terminal 狀態取消，可能產生 sequence 缺號；已投遞訊息仍依各 recipient 的 sequence 排序，不承諾跨 recipient 全域順序。

跨節點 delivery 可重送；目的端持久 inbox 以 `(world,recipient,serverMessageId)` 去重，再確認邏輯內容／sequence 一致。inbox fingerprint 明確排除可隨重送改變的 recipientLeaseEpoch、transport node／boot／RequestId；這些欄位仍須在每次 delivery／Ack 前驗證目前權威，不能因命中 inbox 就跳過授權。Ack 附目前 recipientLeaseEpoch，provider 在同交易驗證目前持有者並持久更新 outbox 後才回成功。重播 Ack 不重複顯示或推進不同訊息。網路 exactly-once 不在承諾內；UI 端的重複顯示防護仍要保留。

handoff 期間 mailbox 鍵為 CharacterId，不能用臨時 session ID。新 owner 重送 delivery 時可更新 recipientLeaseEpoch；serverMessageId／sequence／邏輯內容保持不變。DB clock 決定保留／到期，所有佇列、pending publish、fanout、每收件 mailbox 都要有界。多表鎖順序與 schema 由共同 DAL 設計並與角色 lease／guild mutation 一致，不能另建不受現有鎖序保護的授權快照。

## 授權邊界與驗收

目前 `SocialSession.h` 提供 `ISocialBackend::Publish/Poll/Accept/Ack` 與單一 owner dispatcher。可信 TLS peer 必須是部署授權的 Map，先經 Hello；payload sender／recipient 仍只是 claim，每次呼叫都交由 provider 重新驗 node registration、角色租約與成員資格，包含相同 RequestId 重試。Party 在 dispatcher 明確回 Unsupported。provider 回覆必須匹配原請求所有相關 ID／epoch／sequence，例外／錯誤回覆清理為 RetryLater。單一角色權限錯誤不關閉整個 Map channel。上述邊界已由 mock 與真持久 provider 驗證；具體程序／Qt UI 證據及限制見下方 Map worker 與 `../VERIFICATION.md`。

- codec golden bytes、所有截斷點、保留位、狀態／scope、UTF-8 與長度上限先獨立驗證。
- 真 provider：併發同 client ID 只一個提交；改內容 Conflict；晚期 trigger 全回滾；重開後 outbox/inbox 不重送給 UI。
- 真雙 Map／Social：跨地圖私聊／公會訊息、handoff 緩存、recipient lease 更替、離會後取消、收件端 Ack／publish 回覆遺失重試。
- Social replica 重啟／DB 故障時不得無界積壓，不能把 mock／記憶體測試當作持久投遞或 HA 驗收。

## 取件與 InboxAccept 傳輸擴充

2026-12-08 memory `Codex 020` 設計已加入 codec／dispatcher、StoreSocialBackend、SocialDaemon、MMOSocial 與正式 MapSocialWorker／main 注入。真 Registry＋MMOSocial＋兩個 Map 的玩家協定，以及 Windows Qt 收件 UI，均已完成同機 PG 程序驗證。既有 100..104 不變，新操作使用保留的 105..108；新舊端點須協調部署，不能把舊端拒絕新操作解讀為可退回未驗權投遞。

| type | schema header 後欄位 | 含 4-byte header 的大小 |
| --- | --- | --- |
| 105 Poll | world、recipient、recipientLeaseEpoch | 28 |
| 106 PollResult | status:uint16、Poll 的三個 ID、hasCandidate:uint8；若為 1，接 Delivery 的欄位（不重複 schema header） | 31 或 114 + text bytes |
| 107 InboxAccept | 同 102 DeliverChat 的欄位，訊息 type 不同 | 87 + text bytes |
| 108 InboxResult | status:uint16、AckChat 欄位（不重複 schema header）、outcome:uint8 | 55 |

每次 Poll 最多回一筆候選，固定呼叫 DAL `PollPending(limit=1, byteBudget=512)`，保留現有 1024-byte payload 上限。掃描到已取消／過期的 entry 可以回 Ok 且無候選；Map 在有界排程中再取，不能把空結果當成永久沒有訊息。非 Ok 結果不得附候選。候選的 world／recipient／lease epoch 必須完整匹配 Poll，所有 Delivery 語法規則照常適用。

InboxResult outcome 為 Unknown=0、Accepted=1、Duplicate=2、Cancelled=3。非 Ok 必須為 Unknown；Ok 必須是其餘三者之一。回覆必須匹配原 Delivery 的 world／recipient／當前 lease epoch／server message ID／recipient sequence；Cancelled 代表不能送往 UI，不能只看 status=Ok 就顯示。

Poll／Accept 增加各自預設拒絕的 ACL，只有已驗 TLS peer、Map 部署角色及 Hello 的連線可呼叫。服務 worker 在每次操作重新驗自身與 Map registration、當前角色租約；Accept 另驗完整持久訊息與會員世代。Poll 回給可信 Map 的候選不代表已獲玩家顯示授權，必須先成功 Accept。不能把玩家 session ID 當 CharacterId，也不能從玩家輸入取得可信 epoch。

Map 收到 Accepted／Duplicate 後仍需以 server message ID 保留可重播 UI event，於排入與實際取出傳送佇列時各驗角色租約及本機 session generation。玩家端也以 message ID 去重；若仍使用沒有 message ID 的舊玩家聊天協定，就必須明列 crash 窗口，不能宣稱零遺失且零重複。Ack 僅確認持久收件／outbox 終態，不證明玩家已讀。

schema v10 的 client ID 由 Map 生成：hi 為訊息建立時的角色 lease epoch，lo 為該角色／epoch 內嚴格遞增正數。傳輸重連不得重設 lo；新 owner 重試原訊息仍保留舊 ID。DAL 持久水位拒絕已清理 ID，細節見 `social-store.md`，不能重新採隨機 UUID 後清掉唯一的去重證據。

## Map 執行設定與 worker

Map 的社交功能預設關閉。開啟時必須在已完整設定 `--registry ...` 的註冊模式，提供全部八個旗標：`--social-ip IPv4 --social-port PORT --social-node-id NODE --social-boot-id BOOT --social-ca CA --social-cert CERT --social-key KEY --social-world-id WORLD`。半套、無 Registry 或不含 worker 的建置回 exit2；診斷不回顯輸入值。Map certificate 必須對應本機 node 的精確 SAN。Social node／boot 固定 pin，不接受玩家給定端點，也沒有自動 Social replica 選主。

根 CMake 在 NodeChannel 開啟時連結 `mmo_map_social_worker` 並定義 `MMO_HAVE_MAP_SOCIAL_WORKER`。main 完成 Registry／world startup 後，才建立 bridge 並在 game thread 注入。health probe 只讀 registration heartbeat／world fail-stop／stop 的原子快照；shutdown 先 Forget 所有收件人並 Stop／join bridge，再停止 heartbeat／stores。

`MapSocialClient` 專用 worker 獨佔 mTLS channel；一個總 RPC deadline 涵蓋 reconnect、Map Hello、request 與 reply。驗證 node／boot、完整 transport request ID、回覆型別及邏輯訊息身分。不匹配、逾時及例外只回未知結果，不授權 UI 投遞。

`MapSocialWorker` 預設最多1024收件人、256個包含 in-flight 的 jobs、256個 completion，每次 Drain 最多64個；主迴圈不執行 I/O。訂閱以持久 character／lease epoch／Core sessionToken 對應；舊 Forget 不刪新訂閱。全程序正數 lo counter 不因 TLS 或 bridge 重建而重設，耗盡拒絕，未知 publish 結果以完全相同 client ID／內容重試。重試與取件有界且交替排程。

每次發布／取件／Accept 前後及 Drain 都檢查當前 target、租約截止和註冊健康；Core 在真正 Send 時再驗一次。Accept 僅 Accepted／Duplicate 可產生 UI event；Cancelled／錯誤不送 UI。worker 永遠不因 queue／Accept 成功就 Ack；只有玩家 wire23 對本 session 已 offered ID／sequence 的明確確認，才排入 durable Ack。撤權前已在網路上的 bytes 無法撤回。

驗收：worker strict ASan／UBSan 55 checks；真 mTLS＋SQLite／PG provider（錯誤 service boot 不發布、worker 重建回 Duplicate、明確 UI Ack 才移除 Pending）；兩張 Map 的 UTF-8 私聊、偽造 receipt、角色重連／新 lease、公會 create／join／fanout；真 Windows Qt 收件後，控制器等資料庫 Ack 才允許退出。這些均為同機程序驗證；跨 PC、DB HA、服務容量、client inbox 跨重啟的 exactly-once 不在結論內。
