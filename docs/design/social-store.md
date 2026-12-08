# SocialStore 持久聊天提案

2026-12-07。本文是下一階段 DAL／服務設計，尚未實作 schema、SocialStore、Social daemon、Map inbox 或跨 PC 持久聊天。現有 `SocialCodec.h`、`SocialSession.h`、`SocialConnection.*` 已提供 payload 驗證、可信 Map peer dispatcher 與同步專用 worker 連線處理；測試 provider 不代表以下持久交易已存在。本文須由共同 DAL owner 確認鎖序與公會 mutation 整合後，才能進入實作。

## 範圍與現有契約

第一階段只支援 Whisper 與 Guild。Party 維持 `Unsupported`，不得以 Guild、廣播或記憶體路徑代替。沿用 [social-wire.md](social-wire.md) 的 100..104 訊息與 UTF-8／512-byte text／1024-byte payload 上限，不另改 wire。4096 recipients 是 codec 上限，部署可設更小 fanout 配額。

跨 PC 的 Map、Social、Registry 使用同一權威 PostgreSQL DB 與 schema；SQLite 只作單機語意對照，不能把每台 PC 各自的 SQLite 當共享 mailbox。生產 factory 保留顯式 search_path，沿用共用 bounded conninfo（connect_timeout=5 秒／每 host、statement_timeout=5000 ms、lock_timeout=3000 ms）；這不是 DNS、網路或多 statement 的總時間保證。每 worker 自有連線；不在 tick／socket IO thread 執行 DB 工作。

Social 服務必須由可信部署者核發 Social role policy／boot admission，完成目前 registration；Map peer 必須是可信 mTLS 身分及 Map role，且其 node／boot 仍是 DB 的 active registration。Social 本地身分與 Map peer 身分不可互換；Hello 及 payload 都不能建立權限。每一個 Publish、Ack、取件、InboxAccept，包含完全相同的 retry，都重新驗證相關註冊及角色租約。生產模式不允許以 requireRegistration=false 繞過此檢查。

Map 從本機已登入角色取得 sender／recipient；provider 仍把 wire ID 當成 claim，檢查 characters 與 character_leases 的 character／node／boot／epoch，並用取得鎖之後的 DB clock 驗證 expiry。租約 epoch 不代表角色資料版本，不能混用。DB world 與角色可用範圍須另有明確對應；目前角色表若尚無 world 歸屬，實作前必須約定可信部署 world mapping，不能僅相信 payload.world。

## 提議的 DAL API

以下為語意簽章，尚非已發布 C++ 介面；錯誤使用現有 SocialStatus，DB 結果未知回 RetryLater，Party 回 Unsupported。

| 操作 | 輸入及結果 | 權威與提交點 |
| --- | --- | --- |
| Publish | 現有 ISocialBackend::Publish(peer, requestId, SocialPublish) → SocialReceipt | 驗 Social 自身、Map sender lease、guild membership；完整 outbox 提交後才回 Ok |
| Ack | 現有 ISocialBackend::Ack(peer, requestId, SocialAck) → SocialAckResult | 驗目前 recipient Map lease、完整 server ID／sequence／recipient；持久標記 Ack 後回 Ok |
| PollPending | 可信 Social identity、recipient、目前 Map identity／lease epoch、limit、byte budget → 有界 delivery batch | 每次重查目前路由與角色權威；只是可重試的傳送候選，不是永久授權票據 |
| InboxAccept | 可信 Social identity、接收 Map identity／character fence、SocialDelivery → Accepted／Duplicate／Cancelled／拒絕 | 同 DB 交易重新驗權與 membership generation，持久 inbox 去重；提交後才供 Map 顯示／Ack |
| CancelExpired | 可信 Social identity、有界 limit → terminal entry 數 | DB clock 判斷到期，持久取消並回收配額，不更改既有 sequence |

`PollPending`／`InboxAccept` 尚無對應 wire request 或現成 daemon RPC；第一版可由專用 DAL worker 呼叫。跨節點 delivery 的 channel policy、Social peer 身分及 Deliver 驗證須另行接入，不能宣稱現有只接 Map Publish／Ack 的 SocialSession 已支援。每個操作擁有一筆完整交易；caller 已有交易時拒絕或使用明確 savepoint 契約，不能悄悄 commit／rollback caller 的交易。

## 邏輯資料與去重

此處是提議的表格職責，並非 migration SQL。ID 儲存須沿用既有 uint64 bit-cast 規則；計數、epoch、sequence 上限明確限制為 INT64_MAX，溢位拒絕，不能 wrap。

| 資料 | 唯一鍵／重要欄位 |
| --- | --- |
| social_messages | `(world,sender,client_hi,client_lo)` 唯一；server ID 唯一、canonical logical bytes、固定 receipt、DB 建立／到期時間 |
| social_mailboxes | `(world,recipient)`；next sequence、未完成 entry／bytes、配額與回收計數 |
| social_outbox | `(world,recipient,server_id)` 唯一，recipient sequence 另有唯一約束；Pending／Acked／Cancelled、scope／guild、publish-time membership generation |
| social_inbox | `(world,recipient,server_id)` 唯一；recipient sequence、logical fingerprint、durable accepted 狀態；不以暫時 session ID 作鍵 |
| social_sender_limits | `(world,sender,DB-time window)`；唯一 publish 的 rate／bytes 消耗 |
| social_sender_dedup_floor | `(world,sender)` 主鍵（PK, primary key）；floor_hi／floor_lo＝該 sender 曾被清除（purge）之 client ID 的字典序（lexicographic）最大值，只升不降；schema v10 |
| guild membership generation | `(guild,character)` 的持久世代或等價 tombstone，離會／踢除／解散使舊世代失效，重入不能復用 |

Publish fingerprint 為 world／sender／scope／target／text 的 canonical bytes，排除 senderLeaseEpoch、transport node／boot／RequestId。命中去重後仍先完成目前 sender 授權；同內容回原 receipt，不配置新 server ID、不再扣 rate、不重新展開 recipients。改內容回 Conflict。重試只可使用原 client ID／內容；無法確認 COMMIT 結果時不可換 ID 補發。

Inbox fingerprint 包含 world／sender／recipient／client ID／server ID／scope／target／sequence／text，排除 recipientLeaseEpoch 及 transport identity／RequestId。相同訊息新 owner 可用新 lease epoch 重送；每次仍驗目前授權。相同 server ID 改內容或 sequence 回 Conflict，不可更新舊內容。Ack 必須精確命中 world／recipient／server ID／sequence；不能累積 Ack 所有較小 sequence，也不能把 lease epoch 當訊息身分。

Dedup tombstone 保留時間必須至少涵蓋允許重試與訊息保留期；超過重試期限回 ResyncRequired，不能清掉 tombstone 後把舊 client ID 當新訊息。DB 永久 tombstone 與 mailbox 不能無界增長，實作前須約定可驗證的重試 horizon／清理水位及配額。

已實作規則（schema v10，與 Codex 約定）：

- Client ID 契約：client_hi＝訊息「建立時」sender 的 character lease epoch；client_lo＝每個 (sender, epoch) 嚴格遞增的正整數序號。Publish 驗證 0 < client_hi ≤ sender 目前已授權（通過 fence）的 lease epoch 且 client_lo > 0，否則 InvalidInput。新 owner 重送舊訊息保留原本的舊 hi；publish fingerprint 不含 lease epoch，故新 owner 重送命中原 receipt。
- ID 由 Map adapter 擁有，絕不是玩家原始輸入；Map provider 必須在 live epoch 內保存其計數器，重連時不得歸零。不對任意 client UUID 做任何承諾。
- 清除（purge）：CancelExpired 在同一交易內刪除過期 tombstone（social_messages 列，無 Pending entry），連同其 Acked／Cancelled outbox 列與這些 entry 的 social_inbox 列，並原子地把該 sender 的 dedup floor 提升到被清除 ID 的字典序最大 (hi, lo)（永不降低）。
- Publish：該 client ID 仍有列 → 原有去重／horizon 規則不變（過 horizon 回 ResyncRequired）；無列且 (hi, lo) ≤ floor（字典序）→ ResyncRequired，永不重建、不扣 rate。floor 查詢為主鍵單列查找（有界、有索引）。
- 已知限制：floor 前進後，從未出現過且較小的亂序 ID 也可能被拒絕（ResyncRequired）。v9 → v10 升級不回填 floor：升級前已被清除的 ID 不受保護（升級前的 purge 本來就允許重建）。
- 鎖序新增：social_mailboxes → social_sender_dedup_floor（(world, sender) 排序）→ social_messages。Publish 在鎖住 mailboxes 後建立（insert-on-conflict）並 FOR SHARE 鎖住 floor 列再檢查一次（另有無鎖的早期檢查，讓狀態不受配額影響）；purge 先依 (world, sender) 排序 FOR UPDATE 鎖住所有相關 floor 列，再 FOR UPDATE SKIP LOCKED 鎖訊息列。併發的 purge 不是已提交（publish 看得到提高的 floor），就是等待該 publish 提交。
- Inbox 有界：social_inbox 列隨其訊息 tombstone 一起清除。被清除 entry 的重送（InboxAccept）或 Ack 一律 NotFound（outbox 列先查，已不存在）；server ID 不重用（SQLite AUTOINCREMENT／PG BIGSERIAL），故不需要每 recipient 的 accepted floor。
- 仍然無界（只隨角色數成長）：social_sender_dedup_floor（每 sender 一列）、social_mailboxes（每 recipient 一列）；兩者都不隨訊息量成長，角色刪除時目前也不清除。

## Publish 與 recipient sequence

新 Whisper 驗 sender 權威與 target 存在／world mapping；offline recipient 可在 mailbox 配額內保留，不要求當下在線。Guild 驗 sender 目前 membership，在 guild serialization lock 下擷取固定 recipients 與其 membership generations；是否包含 sender 必須固定（建議包含，Map 避免額外本地 echo）。若任一 recipient 配額不足或 fanout 超限，整筆回 Overloaded，不寫部分 message／outbox／sequence，也不消耗 rate。

所有 recipient mailbox 按鍵序鎖住後，原子配置各自遞增 sequence、扣除配額、插入 entries 及固定 receipt。只有全部提交才可對外回 Ok／開始 delivery。重播回 receipt 的 recipientCount 是當時固定集合數，即使後來部分 entry 已取消也不重算。sender、fanout、每 recipient pending count／bytes、DB retained bytes、worker queue、batch count／bytes／inflight、retry 次數與時間均有明確部署上限；超限有界拒絕，不能堆在記憶體無限重試。

Sequence 是 recipient 的持久排序索引，不保證連號；取消／到期可以缺號。取件按 sequence 排序，不因缺號永久阻塞。重送保留 server ID 與 sequence；handoff 不重排。不同 recipient 沒有全域順序承諾。

## 鎖序與現有 DAL 的整合

依據目前 `RegistryStoreCommon.h`：registry_nodes → boot/admission → world/proof/entity（本操作通常不碰）→ characters → character_leases；各類多筆依主鍵排序。現有 fenced guild add/remove 採 characters → character_leases → guilds；Renew／Release／Registry revocation 可以只鎖 lease，但不得再回頭鎖 character。以下 extension 須共同 DAL owner 認可：

1. 在交易外用有界查詢取得 recipient／owner 提示；提示不授權、不發送。交易開始後先按 node ID 鎖 Social 與相關 Map registry_nodes，驗 policy／active boot；不得先鎖 mailbox 才回頭驗 registration。
2. 按 character ID 鎖所需 characters，再按相同排序鎖需驗權的 character_leases，之後讀新 DB clock。新增多 recipient outbox 若有 FK 會隱含鎖 character，必須預先涵蓋，不能在 guild/social 鎖後才補拿 character lock。
3. 鎖 guilds（多 guild 依 ID），再讀／鎖 membership generation；重讀完整 bounded recipient 集合。若與提示不符、需要新的較早鎖或新 owner，整筆 rollback 後用新提示重試，不能原交易追加反向鎖。Whisper 可略過 guild。
4. sender limit → mailbox（world,recipient 排序）→ sender dedup floor（world,sender 排序）→ message／outbox／inbox（固定完整鍵序）。缺少的 counter row 用唯一鍵與 insert-on-conflict 建立，仍按一致次序；併發第一筆不能繞過配額。
5. 在所有可能阻塞／觸發器之後、COMMIT 之前，重新用 DB clock 檢查所有 actor fences／membership 授權。COMMIT round trip 本身仍有時間窗，不能宣稱精確 TTL 瞬間保證。成功回覆在提交後；失敗／未知結果不送未確認 delivery。

PostgreSQL deadlock／serialization／lock timeout 使整筆失敗或結果未知，呼叫方使用原邏輯 ID 重試，不自行補償。SQLite 用 BEGIN IMMEDIATE 序列化 writer，仍沿用相同決策與終態。不得在持有 DB transaction／row lock 時等網路 Ack。

現有 `guild_members` 尚無本提案的 generation／取消 hook。要達成離會後舊訊息取消，所有 leave／kick／leader dissolve／admin delete 與 cascade 入口都須在同一 guild lock 下，使該 recipient 舊世代的 Pending entries terminal Cancelled 並回收配額；或以 generation invalidation 加有界 lazy cancellation 達成相同可見性。mutation 不可為取消而反向取得 registry／character／lease 鎖；需要那些鎖時必須在起點預先取得。普通 guild mutation 與 Social DAL 不整合就不能宣稱已防止舊公會聊天外洩。

## 離會、接管與 delivery 邊界

Recipient 離會提交後、再次入會也不能收到前一 membership generation 尚未接受的公會訊息。PollPending 命中舊 entry 必須持久取消，不只從記憶體移除。已取出的傳送候選不代表永久授權：接收 Map 在 InboxAccept 交易再驗目前 guild／generation 與 lease，落後或舊 owner 無法靠 inbox dedup 命中跳過檢查。

InboxAccept 的提交是本提案的持久 delivery 授權點：leave 先提交則舊 generation 接受失敗；accept 先提交則屬於先前已授權的訊息，離會不保證撤回已到 UI 的內容。網路封包可能已在途；不承諾「離會提交後網路上絕無任何舊 bytes」。Map 在排入／取出本機 UI queue 時仍需 session generation 與角色 lease guard，防止傳給重用 session 或已被接管的角色。

Inbox durable commit 後重送可以回 Duplicate 並重新 Ack；不得再排入 UI。若在 durable inbox 與 UI 顯示之間當機，單靠 DB 無法同時保證零遺失和零重複顯示。第一版必須明確約定採可重播 UI event 與玩家端 message ID 去重，或接受該窗口限制；不宣稱 exactly-once UI。Ack Ok 只證明 durable outbox 狀態已提交，不證明玩家已讀。

## 必要驗收矩陣

以下全部屬未完成驗收，不能用既有 codec／mock provider PASS 代替。

| 類別 | 必須重現的情境及預期 |
| --- | --- |
| 真 DB 原子性 | 最後 recipient insert／sequence update trigger 失敗；message、全部 outbox、rate／quota／sequence 全回滾；非交易 sequence 證明 trigger 確實到達 |
| Publish 去重 | 兩連線同 client ID 併發只一個邏輯提交；相同／改內容、lost COMMIT reply、程序重開；receipt 不變，不新增 recipients |
| 每次驗權 | 已去重 publish／Ack／InboxAccept 遇 policy disable、boot rotation、過期 lease、舊 epoch 均拒絕；Social 自身遭撤銷也拒絕 |
| 租約邊界 | 持鎖等待及 pg_sleep trigger 跨越 TTL，最終 fence 檢查回滾；A 到 B handoff 後新 epoch 可重試原內容，舊 owner 不能 publish／Ack |
| 公會權限 | sender 非成員；recipient leave／kick／dissolve 在 Poll 前、Poll 後 Accept 前；leave 後 rejoin ABA；舊 generation 不接受，已 accept 的歷史不假稱可撤回 |
| 排序／配額 | 多 sender 對同 recipient sequence 唯一遞增；反向 fanout 交錯無鎖序循環；任一 mailbox 滿整筆拒絕；cancel 缺號不阻塞，配額只回收一次 |
| Inbox／Ack | 重送改 lease epoch 成功去重；改 body／sequence Conflict；錯 recipient／server ID／sequence Ack 不推進；Ack 回覆遺失原樣重試 |
| 恢復／保留 | 重啟後 Pending 可取、Acked／Cancelled 不復活；tombstone 到期拒絕舊重試；清理有界，跨 schema 不干擾 |
| 真跨 PC | 兩個不同 Map host 與 Social、同一 PG schema，真 mTLS／斷線／handoff／回覆遺失；process-only 同機測試另列，不等同跨 PC 驗收 |
| 故障與隔離 | PG configured-unreachable 為 FAIL、未設定為 SKIP；只清 own schema／own child，不操作 daemon；錯誤不含 conninfo／密碼／聊天原文 |

開發順序建議為 DAL/schema 與 guild cancellation 契約先確認，SQLite／PG 真 DB 對照，再接持久 provider，最後接 daemon／Map UI queue 與跨 PC 驗收。此順序不更動本輪已凍結的產品來源。
