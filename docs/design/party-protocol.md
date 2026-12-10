# Party v1：同 Map 隊伍封包提案

> 2026-12-09 經典 PC Dekaron 修訂：可單人成隊；無隊伍時邀請即建隊，拒絕／逾時後仍保留；最後一人離隊才刪除。補 Create／Delegate，七人上限。

狀態：2026-12-10；Shared／Core／Qt 已接同 Map Party v1。本方真 TCP 八階段、Core六項與Qt完整十項（含真雙session）已通過，證據見 `docs/VERIFICATION.md` 與 `build-reports/party-20261210-final-manifest.json`。下列內容為目前協定契約，後續跨Map與隊員狀態更新另行設計。
範圍：同一權威 Map、1–7 位在線角色，可自行建隊或在無隊伍時邀請即建隊，隊長可踢人，離線／轉圖離隊，隊長離隊按加入順序交接，最後一人離隊才刪除。沒有跨 Map、持久隊伍、經驗／掉落分配；支援手動轉讓隊長。

沿用目前 packed little-endian 玩家協定與 6-byte PacketHeader；下表大小皆為 body，不含 header。整數為無號固定寬度；所有名稱為 UTF-8 char[32]，必須 NUL 結尾、尾端補零，不可截斷 UTF-8 字元。
別名 alias 為現有在線 session/player uint32 ID，不是 DB characterId；0 表示無。Core 解析當前角色並以 characterDbId 判斷 membership，不能用玩家提交的別名直接授權。PartyId／inviteId 皆為非零 uint32，本次 Map 程序內不重用；程序重啟會關閉舊連線，客戶端清除全部隊伍狀態。

## C2S

| ID | 名稱 | 依 wire 順序排列的欄位 | bytes |
|---|---|---|---:|
| 35 | PartyCapabilities | version:u16 = 1 | 2 |
| 36 | PartyInvite | requestId:u32, expectedPartyId:u32, targetAlias:u32 | 12 |
| 37 | PartyRespond | requestId:u32, inviteId:u32, accept:u8 (0/1) | 9 |
| 38 | PartyLeave | requestId:u32, expectedPartyId:u32 | 8 |
| 39 | PartyKick | requestId:u32, expectedPartyId:u32, targetAlias:u32 | 12 |
| 40 | PartySync | requestId:u32 | 4 |
| 41 | PartyCreate | requestId:u32, expectedPartyId:u32 = 0 | 8 |
| 42 | PartyDelegate | requestId:u32, expectedPartyId:u32, targetAlias:u32 | 12 |

每個 requestId 必須非零，單一連線嚴格遞增，不回繞；Capabilities 不帶 requestId。Invite 的 expectedPartyId 可為 0（無隊伍），且必須等於 actor 當前 PartyId；Leave／Kick／Delegate 的 expectedPartyId 必須非零且等於 actor 當前 PartyId，避免舊隊伍操作影響新隊伍。Create 的 expectedPartyId 必須為 0，已有隊伍時回 AlreadyInParty。Respond 只能操作此連線角色自己的、完全符合 inviteId 的邀請；不符時保留當前邀請。

## S2C

| ID | 名稱 | 依 wire 順序排列的欄位 | bytes |
|---|---|---|---:|
| 1041 | PartyReady | version:u16 = 1, maxMembers:u8 = 7, inviteTtlMs:u32 | 7 |
| 1042 | PartyResult | requestId:u32, operation:u8, result:u8, partyId:u32, inviteId:u32 | 14 |
| 1043 | PartyInvite | inviteId:u32, inviterAlias:u32, inviterName:char[32], partyId:u32, expiresInMs:u32 | 48 |
| 1044 | PartySnapshot | partyId:u32, leaderAlias:u32, memberCount:u8, reason:u8, subjectAlias:u32, members:PartyMember[7] | 266 |
| 1045 | PartyInviteClosed | inviteId:u32, reason:u8 | 5 |

七人版取代尚未發布的四人草案，opcode 不變；若未來發布後變更固定陣列容量，須升級協定版本，不能以 Ready 值改變封包長度。Ready.maxMembers 在本版固定為 7，六人隊伍以 memberCount=6 表示，尾槽補零。

Ready.inviteTtlMs 範圍 1..600000（預設 30000）；Invite.expiresInMs 範圍 1..Ready.inviteTtlMs，客戶端只用於顯示倒數。PartyMember 固定 36 bytes：alias:u32, name:char[32]。Snapshot 使用固定七槽，未用槽全零，使用槽第一位為隊長，其餘依原加入順序（跳過隊長），alias 唯一。memberCount 為 1..7，leaderAlias 必須是第一位成員；收件角色必須在成員中。無隊伍快照 partyId/leaderAlias/memberCount 為 0，七槽全零；reason 和 subjectAlias 仍可描述剛離隊／被踢／解散。

operation：1 Invite、2 Respond、3 Leave、4 Kick、5 Sync、6 Create、7 Delegate。

result 明確固定 wire 值，不直接序列化 C++ enum：

| 值 | 名稱 | 說明 |
|---:|---|---|
| 0 | Ok | 操作完成 |
| 1 | InvalidTarget | 無此有效同 Map 在線角色／別名無效 |
| 2 | SelfTarget | 邀請或踢除自己 |
| 3 | NotLeader | 操作者不是隊長 |
| 4 | NotMember | 操作者或目標不屬於該隊伍 |
| 5 | TargetInParty | 目標已有隊伍 |
| 6 | PartyFull | 已達七人 |
| 7 | InvitePending | 目標已有有效邀請 |
| 8 | NoInvite | 無待回應邀請 |
| 9 | Expired | 邀請逾時 |
| 10 | InviteStale | 邀請者隊伍／權限已改變 |
| 11 | CapReached | 伺服器隊伍／邀請容量上限 |
| 12 | IdsExhausted | ID 已耗盡，禁止回繞 |
| 13 | InviteMismatch | 回覆的 inviteId 不符目前邀請 |
| 14 | PartyMismatch | expectedPartyId 不符目前隊伍 |
| 15 | RateLimited | 受限流限制，沒有狀態變更 |
| 16 | RequestExpired | 舊 requestId 已離開重送快取，沒有狀態變更 |
| 17 | RequestConflict | 相同 requestId 帶不同操作／body，沒有狀態變更 |
| 18 | Unavailable | 角色／服務目前不能處理，沒有狀態變更 |
| 19 | AlreadyInParty | 已有隊伍，不能再次建立 |

Invite 已成功建立時 PartyId 必須非零，後續拒絕／逾時不刪除隊長的單人隊伍；PartyCore Invite 的容量／target 檢查失敗是否先建隊須在 Core 回報中明確固定。PartyCore InvalidId 映射 InvalidTarget；其餘同名值明確轉換。PartyResult.partyId 為 requester 操作後的當前隊伍（可為 0）；Invite 成功時 inviteId 為新 ID，Respond 回應時為請求 ID（包含失敗），其他情況為 0。Result 只給 requester，不洩漏其他玩家內部資料。

Snapshot.reason：0 Sync、1 MembershipChanged、2 Left、3 Kicked、4 Disbanded。subjectAlias 為引發變動的角色；Sync 為 0。一次 Outcome 對每位相關收件者最多發一個最終快照，不逐條廣播 PartyCore events；因此允許新建單人隊伍；Create、Invite 自動建隊及 Delegate 使用 MembershipChanged。隊長交接直接反映在新 leaderAlias；踢人／離隊者收到空快照，剩餘成員收到最終快照，最後一人離開收到空快照；其餘一人仍保留隊伍及完整單人成員快照。

InviteClosed.reason：0 Accepted、1 Declined、2 Expired、3 Invalidated、4 Offline。發給當時邀請者與受邀者中仍在線且支援 Party v1 的角色；相同 inviteId 重複關閉可忽略。Accepted 不代表 inviter 必然仍是 partyless，最後狀態以 Snapshot 為準。UI membership 只能由 Snapshot 更新；重送的 PartyResult.partyId 是歷史回覆，不得用來覆蓋最新名單。逾時有效區間為 now < expiresAt；伺服器主動清理到期邀請，不能依客戶端時鐘授權。

## 交握、授權與重送

1. 已登入且進入世界後送 Capabilities(1)，伺服器回 Ready，再發當前 Snapshot 與仍有效的入站邀請。重複交握可重送目前狀態，不改 membership、不重設 requestId high-water／快取／限流額度；版本不符回既有 S2C_Error 400，不發新隊伍封包、不關線或重設既有協商狀態。未完成交握的角色不能接受邀請、成為目標或收到 1041..1045。
2. Invite/Kick/Delegate 解析 alias 時核對同一 Map、已建立角色與目前有效 session／lease；actor 從當前連線取得。Invite 目標須支援 Party v1；名稱全部取伺服器資料。同步與聊天發送前再次核對收件 session 的 characterDbId，防止斷線或別名重用錯投。
3. requestId 用於有界同連線去重：保存最近 64 個已完成請求的完整 body 與 Result。完全相同重送只回原 Result，不重新變更 membership、建立邀請或廣播事件；相同 ID 不同 body 回 RequestConflict；低於最高已處理 ID 且不在快取回 RequestExpired。新 ID 在任何操作前先被記錄，包含拒絕結果。每個連線最多 1 個請求處理中；遊戲執行緒同步完成。重連清空快取，先交握／Sync，不自動重送前連線請求。
4. 新請求可採每連線 token bucket 5 次／秒、burst 10，拒絕結果仍記錄 requestId；精確重送只回快取、另受既有 transport 預算。requestId 到 UINT32_MAX 後須重新連線，不回繞。
5. 操作成功先給 requester PartyResult，再送最終 Snapshot／Invite／InviteClosed；失敗不廣播 membership。所有 client 狀態走同一 TCP 串流的順序；新的 Sync 回 Result + 當前完整 Snapshot；同 requestId 重送僅回原 Result，不發舊 Snapshot，欲再次同步須用新 requestId。不需要額外 revision 或部分增量合併。
6. Disconnect／正常登出／轉圖在釋放或移除 actor 前執行 OnCharacterOffline，移除成員及雙向邀請，通知仍在線對象。斷線客戶端立即清除隊伍與邀請 UI。死亡本身不離隊。

## 隊伍聊天

重用 C2S_Chat=9 的 channel=2（Party）與 S2C_ChatMessage=1019 的現有欄位，不新增聊天 opcode。只有 PartyCore membership 接通後才解除 channel 2 的 fail-closed。收件者是當前隊伍的同 Map 在線成員，包含 sender，不受 AOI 距離限制；無隊伍回 S2C_Error 403。Guild／Whisper 保留專用及可靠 Social 路徑；Normal 的 legacy/AOI 選項不改變 Party 範圍。

## 接續工作與驗收

- Claude：確認此提案；Core session gate、PartyCore 結果轉換、操作快取、邀請關閉通知、離線／轉圖清理與隔離回歸。
- Codex：確認後寫入 Shared packed structs／PartyRules／PacketValidation、ClientCore framing 上限、Qt 邀請與隊伍清單／聊天及整合驗收。
- 必測：封包長度／版本／UTF-8／零值與尾槽；舊 invite A 不能接受新 B；舊 party 的 Leave/Kick 不影響新 party；重送不重複邀請；非隊長拒絕；滿員、TTL 邊界、離線與轉圖；單人成隊／拒絕後保留／最後一人離開／Delegate 舊邀請失效；遠距成員可收 Party chat、非成員零封包；無 capability 客戶端不收新 opcode。
- 本輪同Map實作的驗收範圍與限制以 `docs/VERIFICATION.md` 為準；舊PartyCore／WSL數字為歷史快照，不能當作目前端對端驗收。跨Map、Vitals、EXP／拾取分配不在Party v1本輪完成範圍。
