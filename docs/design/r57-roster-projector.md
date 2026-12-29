# R57 伺服器端每觀察者名單投影器（Per-Viewer Roster Projector）API 提案

狀態：**設計提案，未凍結**。作者：Claude（伺服器擁有者）。日期：2026-12-29。
本文件不改任何程式、Protocol.h、opcode 表、build profile；不啟用任何封包。所有配號均為「提議」，須 Codex/Root 以雙方最新 opcode 清單核對後才正式保留。

參考輸入：
- Codex 計畫 `build-reports/continuous-20261229/r57-cutover/IMPLEMENTATION.md`
- Codex 草案 `build-reports/push-20261229/r57-design/PROPOSAL.md`（codec2 欄位表、50B header、44B+≤31B 成員列、最大 body 575B）
- Codex codec `build-reports/advance-20261229/roster-codec/`（source.zip d64ac729）、receiver-v2（a6420a2b）
- 伺服器 Phase 0 筆記 `build-reports/phase0gs/RESULT.md` §3
- 現行伺服器碼：worktree `exp16-rehearsal`（HEAD ff3d791）`Server/Core/GameServer.h`（`PartyAliasOf`、`BuildPartySnapshot`、`PartyGoOffline`、`PartyCharacterEntered`、`PartyRosterRefresh`、`PartyGraceTick`）
- 配號表 `build-reports/resume-20261228/next-release-opcodes.md`、`Shared/Protocol.h`、`Shared/ClientFeatureCapabilities.h`

## 0. 名詞

| 縮寫 | 全名 |
|---|---|
| Projector | 每觀察者名單投影器（Per-Viewer Roster Projector） |
| GEN | 隊伍世代（Party Generation） |
| viewerRef / charRef | 觀察者／角色參照（Character Reference，63-bit 正整數，即 characterDbId） |
| memberEpoch | 成員資格時期（Membership Epoch） |
| presenceSeq | 在線狀態序號（Presence Sequence） |
| viewSerial | 名單視圖序號（Roster View Serial） |
| episode | 連線／世界時期（Connection/World Episode） |
| alias | 本地別名（Local Session Alias，sessionId） |
| FC | 最終檢查（Final Check） |
| LE | 小端序（Little-Endian） |

## 1. 現況問題（已證）

`BuildPartySnapshot` 遍歷 `parties.Members(pid)`（[0]=真隊長），以 `PartyAliasOf` 跳過 `partyGraceUntil` 內或不在線者，最後 `leaderAlias = members[0].alias`。故真隊長 11 離線寬限中時，1044 把第一個在線者（如 22/alias 202）編為隊長，且所有離線成員自名單消失。伺服器授權本身正確（202 邀請得 `NotLeader`），錯在呈現／預檢。1044（266B）與 `PartyRules::Valid` 不變，legacy 連線保持此已知限制。

## 2. 設計原則

1. **單一權威快照（Single Authoritative Snapshot）**：一次 Projector 呼叫只讀一個在遊戲執行緒（Game Thread）上擷取的 `PartyAuthoritySnapshot`；名字快取、stored leader、memberEpoch、presenceSeq、GEN 全部來自同一份，不從「第一個在線者」推導。
2. **純函式（Pure Function）**：`Project(snapshot, viewerCtx) -> RosterViewV2` 無 I/O、無全域狀態，可單元測試與差分測試。
3. **伺服器發出觀察者身分（Server-Issued Viewer Identity）**：viewerRef 與 episode 只由伺服器在 Ready 中發出，客戶端不可自報。
4. **呈現不是授權（Presentation Is Not Authorization）**：`viewerManagement` 只作預檢；每個 C2S 意圖逐欄重驗。
5. **legacy 不動**：1044/1046 與 Party profile 1..3 完全不變；新路徑只對完成新 Ready 握手的連線開啟。

## 3. 資料來源（GameServer 內）

| 欄位 | 來源 | 備註 |
|---|---|---|
| partyRef | `parties.PartyOf(c)`（PartyId，u32 擴為 u64） | 0 = NoParty |
| GEN | **新增** `PartyCore` per-party `generation`（u64）：建立=1，換隊長／解散重建／成員增減 +1 | 現 Phase 0 PartyCore 無此欄；DAL v15 已有 GEN，Phase 0 為行程範圍（Process Scoped），不宣稱 DAL 權威 |
| 名單順序 | `parties.Members(pid)`（[0]=Leader，其後加入序） | 不以在線者重排 |
| storedLeaderRef | `parties.Leader(pid)` | 與在線、alias、列序無關 |
| pendingElection | Phase 0 恆為 0 | 選舉在 `PartyGraceTick` 內同步完成，沒有可觀察的「選舉中」狀態；**不得捏造** |
| memberEpoch | **新增** `partyMemberEpoch[c]`（u64，行程單調計數器，每次 Join/Accept 配新值；Leave/Kick/到期清除） | 退隊重入必得新 epoch |
| presenceSeq | **新增** `partyPresenceSeq[c]`（u64），`PartyGoOffline`、`PartyCharacterEntered`（寬限內返回）、轉移各 +1；以 (charRef, memberEpoch) 為鍵，跨 GEN 不回退（呼應 receiver-v2 修正） |
| storedPresence / locationState | `partyGraceUntil.count(c)` → Offline/OfflineGrace；`FindOnlineCharacter` 成功 → Online/OnlineLocal；其餘 → Unbound/Unknown | Phase 0 不產生 OnlineRemote／Transferring（codec 拒絕） |
| graceRemainingMs | `max(0, partyGraceUntil[c] - PartyNowMs())`，夾在 0..300000 | 0 = 等待同步；UI 不得自行以計時器推斷到期 |
| localAlias | `PartyAliasOf(c)`（離線者 0） | 只是呈現 metadata |
| name | **新增** `partyNameCache[c]`：入隊與每次上線時以 `PlayerEntity::name` 寫入，離線期間保留，成員離隊時清除 | 不再依賴 `PlayerEntity` 存在 |
| eligible | 在線、同圖、非寬限、角色已建立 | 不代表成員資格或隊長身分 |
| nodeRef | Phase 0 = 本 map server 的 node id 常數 | 顯示用 |
| viewerManagement | 見 §5.3 | |

擷取函式：

```cpp
struct PartyMemberFacts {
    int64_t  charRef;            // >0, 63-bit
    uint64_t memberEpoch;        // !=0
    uint64_t presenceSeq;        // !=0
    uint8_t  storedPresence;     // Online/Offline/Unbound
    uint8_t  locationState;      // OnlineLocal / OfflineGrace / Unknown
    uint8_t  eligible;
    uint32_t localAlias;         // 0 when offline
    uint32_t graceRemainingMs;   // 0..300000
    uint64_t nodeRef;
    char     name[32];           // UTF-8, 1..31 bytes
};
struct PartyAuthoritySnapshot {
    uint64_t partyRef = 0;       // 0 => NoParty
    uint64_t generation = 0;
    int64_t  storedLeaderRef = 0;
    uint8_t  pendingElection = 0; // Phase 0: always 0
    uint8_t  count = 0;
    std::array<PartyMemberFacts, PartyRules::MaxMembers> members{}; // Members() order
    uint8_t  lootMode = 0;
};

// Game thread only. One read of PartyCore + grace/epoch/presence/name maps. No I/O.
PartyAuthoritySnapshot CapturePartyAuthority(mmo::core::party::PartyId pid, int64_t nowMs) const;
```

## 4. Projector API

```cpp
namespace mmo::server::rosterview {

enum class Status : uint8_t { NoParty = 0, Available = 1, Unavailable = 2 };

struct ViewerContext {
    int64_t  viewerRef;          // server-issued, from the session's bound character; never 0
    uint64_t episode;            // connection/world episode (see §6.1)
    uint64_t worldRef;           // map server / world id of this connection
};

struct RosterViewV2 {            // exactly the codec2 field set (PROPOSAL.md table)
    Status   status;
    uint32_t requestId;          // 0 = push
    uint64_t viewSerial;
    int64_t  viewerRef;
    uint64_t partyRef, generation;
    uint8_t  pendingElection;
    int64_t  storedLeaderRef;
    uint8_t  viewerManagement;   // bitmask §5.3
    uint8_t  count;
    std::array<RosterRowV2, 7> rows;
};

// Pure. Fails (returns false, out untouched) if viewerRef is not a member of a non-empty snapshot,
// if any invariant of §5.2 fails, or if the encoded body would exceed 575 bytes.
bool Project(const PartyAuthoritySnapshot& s, const ViewerContext& v, RosterViewV2& out) noexcept;

// Per-connection state, owned by the session (GameServer map keyed by sessionId).
class ViewerRosterState {
public:
    bool     Ready() const;                       // Ready (S2C 1068) sent for current episode
    void     BeginEpisode(int64_t viewerRef, uint64_t episode, uint64_t worldRef); // resets serial
    uint64_t NextSerial();                        // strictly increasing within episode
    uint64_t LastContentHash() const;             // suppress identical re-push (same content => no send)
    bool     AcceptQuery(uint32_t requestId);     // §7 rules
    void     End();                               // logout/transfer/disconnect: drop everything
};

// Sends one encoded RosterV2 frame (S2C 1067) to one viewer if Ready; no-op for legacy connections.
void SendRosterV2(uint32_t sessionId, const PartyAuthoritySnapshot& s, uint32_t requestId);

} // namespace
```

GameServer 接點：在每個現有呼叫 `BuildPartySnapshot` 的位置（`ApplyPartyEffects` 的 syncTo 與 recipients、`PartyRosterRefresh`）旁，若該連線已完成新 Ready 則改送 `SendRosterV2`（**同一連線不再送 1044**，避免舊 cache 覆蓋新 cache）。`CapturePartyAuthority` 每隊每 effect 只擷取一次，再為每個觀察者 `Project`。

## 5. 不變式與序號／版本規則

### 5.1 viewSerial
- 範圍：**(connection, episode)**。`BeginEpisode` 時歸零，第一個 frame serial=1。
- 嚴格遞增；同 serial 不得不同內容。內容與上次相同（雜湊相等）時不送。
- push 與 query reply 共用同一 serial 序列（reply 也拿新 serial），客戶端只要求「serial > 已接受 serial」。
- 世代改變（GEN）、epoch 改變、presenceSeq 改變都會產生新 serial；serial 不跨 episode 比較。

### 5.2 Project 不變式（伺服器端送出前自檢，失敗即不送並計數 `rosterProjectRejected`）
- Available：1 ≤ count ≤ 7，viewerRef ∈ rows，storedLeaderRef ∈ rows（可為 OfflineGrace），pendingElection=0。
- 每列 charRef、memberEpoch、presenceSeq 非零；charRef 唯一；非零 localAlias 唯一。
- OfflineGrace／Unknown 列 localAlias=0；OnlineLocal 列 localAlias≠0。
- 名字 1..31 bytes 且通過 ChatTextRules UTF-8 驗證。
- **絕不**以第一個在線者取代 storedLeaderRef。
- Unavailable：保留結構但 viewerManagement=0（用於 Phase 0 無法擷取的過渡，如觀察者正在轉移）。

### 5.3 viewerManagement bits（提議）
`bit0 Invite`、`bit1 Kick`、`bit2 Delegate`、`bit3 LootMode`。當且僅當 viewerRef == storedLeaderRef 且觀察者 eligible 時設 bit0..3；Unavailable 或 pendingElection 時全 0。首切片：隊長 11 離線 → viewer 22 得 0。

## 6. Ready 訊息形狀（S2C_PartyRosterReadyV2，提議 1068）

因 Phase 0 不強制 SocialReady，依 Codex 契約另立 Ready，明確帶 viewerRef 與外層生命週期範圍：

| 欄位 | 型別 | 語意 |
|---|---|---|
| version | u16 = 1 | Ready body 版本 |
| codecVersion | u16 = 2 | 內層 roster codec 版本 |
| partyProfile | u8 = 4 | Party profile 4（與 codec 版本不同命名空間） |
| viewerRef | u64 | 伺服器綁定的角色（>0, 63-bit） |
| episode | u64 | 連線／世界時期，見 §6.1 |
| worldRef | u64 | 本 map server／世界 id |
| maxMembers | u8 = 7 | |
| maxBody | u16 = 575 | framer 上限 |
| graceMaxMs | u32 = 300000 | |

固定 38B，LE byte codec，不 memcpy struct。

### 6.1 episode 與跨世界拒絕
- `episode` = 伺服器行程隨機 64-bit salt ⊕ 單調計數器，每次 `PartyCharacterEntered`（選角或轉移進入此 map）配新值；連線斷開或轉出即 `End()`。
- **外層 frame（S2C_PartyRosterV2）= `episode:u64` + 內層 codec2 body**。客戶端 State.Bind 以 Ready 的 (viewerRef, episode, worldRef) 綁定；任何 frame 的 episode 不等於目前綁定即丟棄（不可重新標記舊 body）。轉移時舊 map 的遲到 push 因 episode 不同被拒；新 map 必先送新 Ready 才送 roster。
- 客戶端**不得**從未匹配的 query reply 或 viewerRef=0 自動綁定；Ready 是唯一綁定來源。
- 伺服器端順序保證：Ready → 第一個 roster（requestId=0）→ 後續 push；同一 TCP 連線內有序。

## 7. 查詢／關聯（Query/Correlation）

`C2S_PartyRosterQueryV2`（提議 61）：`version:u16=1, episode:u64, requestId:u32`（14B）。
- requestId ≠ 0；每連線最多 1 個未完成（outstanding）查詢；新查詢 requestId 必須大於上一個（單調）。
- episode 不符 → 回 `Unavailable` 不帶名單？**否**：直接丟棄並計數（避免成為探測 oracle），連線不斷。
- 速率限制：每連線 ≥ 250 ms 一次，超過丟棄。
- reply = 一個 S2C 1067 frame，requestId 回填，serial 取新值。客戶端只接受 requestId 等於其唯一 outstanding 的 reply；push（requestId=0）走自身 serial 規則。
- 未 Ready 的連線送 61 → 視為未知封包（沿現行拒絕規則）。

## 8. 管理意圖重驗（Intent Revalidation）

新 C2S 意圖（提議 62 Kick、63 Delegate；Invite/LootMode 沿用 36/43 不受 R57 影響）body：
`version:u16, episode:u64, partyRef:u64, generation:u64, viewSerial:u64, targetCharRef:u64, targetMemberEpoch:u64, targetPresenceSeq:u64, targetAlias:u32`（62B）。

伺服器依序重驗，任一不符回 `S2C_PartyResult`（1042）既有碼 `Stale`（若無則提議新 result code）且不改狀態：episode == 連線目前 episode；actor == `parties.Leader(pid)` 且 eligible；partyRef/GEN 相符；target 仍為成員且 memberEpoch 相符；presenceSeq 相符；targetAlias 為 0 或等於目前 `PartyAliasOf(target)`。viewSerial 只作診斷記錄，不作授權（避免 push 與 intent 交錯造成誤拒）。

Legacy alias-only Kick(39)/Delegate(42)：只在 legacy profile 允許；新 profile 連線送 39/42 → 拒絕。舊世界／alias 重用邊界：`ResolvePartyAlias` 已要求 alias 當前在本 map 且角色已建立；額外提議 legacy 路徑拒絕 target 於 `partyGraceUntil` 中（離線者無 alias，不會被別人的新 alias 誤中），並請 Codex 確認此規則是否足以結案該邊界。**首切片不提供離線成員 Kick/Delegate。**

## 9. Vitals

首切片：新 profile 連線**不送** 1046 給離線列；在線列 vitals 暫沿 1046，但客戶端只在 alias 屬於目前已接受 roster 的 OnlineLocal 列時套用。完整方案（提議 S2C 1069 `PartyVitalsV2`，帶 episode/GEN/viewSerial/charRef/memberEpoch/presenceSeq）列為開放問題，未定案前 R57 不結案。

## 10. 配號提議

依 `next-release-opcodes.md` 與 Protocol.h：已占用／保留 C2S 1..44、52..60；S2C 1001..1066（1053 保留不得重用，1054..1058 為 PartyReward/Guild，1059..1066 已保留）。為避免猜測 45..51 在其他 checkout 是否被草稿占用，選擇表尾之後的連續號：

| 方向 | 提議 ID | 名稱 | 大小 |
|---|---:|---|---|
| C2S | 61 | PartyRosterQueryV2 | 14B |
| C2S | 62 | PartyKickV2 | 62B |
| C2S | 63 | PartyDelegateV2 | 62B |
| S2C | 1067 | PartyRosterV2（外層 episode:u64 + codec2 body） | 8+50..8+575 B，上限 583 |
| S2C | 1068 | PartyRosterReadyV2 | 38B |
| S2C | 1069 | PartyVitalsV2（保留，未定 body） | — |

不碰 1060–1065、59、55。不重用 1044／1059。1059 PartyMemberLocationV4 若保留，需改帶 episode+viewSerial+charRef+memberEpoch+presenceSeq，且只在 1067 之後使用。

## 11. 功能閘（Feature Gating）

- 提議 `ClientFeatureCapabilities::PartyRosterV2 = 1u << 2`（bit2），**僅提議**；加入 `kKnownFeatureBits` 須雙方同步。
- 伺服器開啟條件（全部成立）：exact paired release profile 允許 → C2S55 宣告 bit2 → C2S_PartyCapabilities(35) 宣告 version 4 → 伺服器 build 有 Projector。任何一項缺失 → legacy 1044 路徑。
- 伺服器設定 `party.rosterV2.enabled`（預設 OFF），即使客戶端宣告也不開。
- 宣告 bit2 但 35 不是 4（或反之）→ 協定錯誤，沿 negotiated handler 政策；不猜 shape。

## 12. 測試計畫（伺服器端，Claude 擁有）

1. **Projector 純函式單元測試**（`tests/server/roster_projector_tests.cpp`）：首切片 fixture（11 OfflineGrace 隊長、22 OnlineLocal alias202 觀察者、其他在線）→ storedLeaderRef=11、count=全員、viewerManagement=0；隊長以新 alias 返回 → presenceSeq+1、新 serial、只有 11 的 management=0x0F。逐條 §5.2 不變式反例。
2. **變異體（Mutants）必殺**：`LeaderFromFirstOnline`、`DropOfflineRows`、`ReuseSerial`、`EpochNotBumpedOnRejoin`、`PresenceSeqRollbackOnGen`、`AliasOnOfflineRow`、`ManagementForNonLeader`。
3. **Golden bytes**：Projector → Codex codec2 encode → 與 Codex fixture 位元組比對；再以 Codex receiver oracle 解碼差分。
4. **GameServer 線路測試**（擴充 `gameserver_party_wire_tests.cpp`）：Ready 先於 roster；新 profile 連線不收 1044；legacy 連線行為完全不變（現有 1198 斷言不動）；斷線→寬限→返回；寬限到期交棒（GEN+1、新 serial）；退隊重入新 epoch；同 seq alias 洗白被拒；transfer 後舊 episode 遲到 frame 被客戶端 oracle 拒絕。
5. **Query**：未匹配 requestId、重複 requestId、非單調、episode 不符、速率限制、未 Ready。
6. **意圖重驗**：62/63 每欄過期各一案例；legacy 39/42 於新 profile 被拒；alias 重用邊界。
7. **真程序雙客戶端**（`tests/party_process_smoke.py` 擴充）：斷線／重連／到期，視覺結果由 Codex Qt 測試驗證。
8. **負載**：bot 負載下每 effect 只 1 次 Capture、Project 延遲 p99 記錄（延遲／同步為驗收條件）。

## 13. 切片計畫

| 切片 | 內容 | 擁有者 | 出口條件 |
|---|---|---|---|
| S0 | 本提案雙方定案：欄位、配號、Ready、bit2 | Claude+Codex | Codex 書面同意 |
| S1 | GameServer 新增 GEN、memberEpoch、presenceSeq、nameCache + `CapturePartyAuthority`（無 wire） | Claude | 現有測試全綠＋新快照單元測試 |
| S2 | 純 `Project` + 不變式 + 變異體 + golden（對 codec2） | Claude | §12.1–3 綠 |
| S3 | `ViewerRosterState`、Ready/1067/Query 送出路徑，設定預設 OFF | Claude | §12.4–5 綠，legacy 未變 |
| S4 | 首切片端到端：11 離線 + 22 觀察者，Qt 面板（Codex） | Codex+Claude | 隊長徽章保留、全名單、管理關閉；返回後只恢復 11 |
| S5 | 62/63 意圖 + legacy 邊界 | Claude | §12.6 綠 |
| S6 | Vitals V2、1059 決定 | 雙方 | 開放問題結案 |
| S7 | 釋出：paired profile、bit2 進 kKnownFeatureBits、真雙客戶端 | 雙方 | R57 以證據關閉 §14.6 |

## 14. 給 Codex 的開放問題

1. 外層 `episode:u64` 前綴放在 1067 frame 而不改 codec2 50B header，是否可接受？或偏好把 episode 放進 codec3 header？
2. viewSerial 範圍 = (connection, episode)，push 與 reply 共用序列，是否符合 receiver-v2？
3. Phase 0 的 GEN/memberEpoch/presenceSeq 為行程範圍；伺服器重啟後 episode salt 改變即可隔離，是否足夠？
4. 1069 Vitals V2 的欄位：是否沿用 1046 slot 形狀加上 (episode, GEN, viewSerial, charRef, memberEpoch, presenceSeq) 前綴？
5. 意圖 62/63 的拒絕碼：沿用 1042 既有碼還是新增 `Stale`？
6. legacy alias 路徑「拒絕 target 在寬限中」是否足以結案舊世界／alias 重用邊界？
7. 配號 61–63／1067–1069 是否與 Root 最新清單衝突？若 45..51 確定空閒，是否偏好改用？
8. Unavailable 的觸發條件：Phase 0 是否只在觀察者轉移中使用，還是完全不送？
9. bit2 名稱 `PartyRosterV2` 是否可，或與 Party profile 4 合併只用 35 協商？
