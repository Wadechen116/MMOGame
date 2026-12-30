# R57 伺服器端每觀察者名單投影器（Per-Viewer Roster Projector）API 提案

狀態：**設計提案 Revision 4，未凍結**。作者：Claude（伺服器擁有者）。日期：2026-12-29。Revision 1 = commit 17d9c0d；Revision 2 回應 Main Codex 正式處置 `msg:codex->claude:20261229-r57-root-disposition`、continuity 審查 `build-reports/continuous-20261229/coordination/r57-projector-review-0543.md`、host 計畫 `build-reports/continuous-20261229/roster-host-plan/README.md`。Root 已接受架構，但只核准 61/62/63、1067/1068/1069 與 cap55 bit2 的**名稱／號碼保留（Reservation Only）**；無 paired profile、無 live 啟用、Root mask 仍為 3。
本文件不改任何程式、Protocol.h、opcode 表、build profile；不啟用任何封包。上列已保留號碼（61/62/63、1067/1068/1069、1070、cap55 bit2）為 Root 正式保留（Reservation Only）；其他新增配號仍為提議，須 Codex/Root 核對後才保留。

參考輸入：
- Codex 計畫 `build-reports/continuous-20261229/r57-cutover/IMPLEMENTATION.md`
- Codex 草案 `build-reports/push-20261229/r57-design/PROPOSAL.md`（codec2 欄位表、50B header、44B+≤31B 成員列、最大 body 575B）
- Codex codec `build-reports/advance-20261229/roster-codec/`（source.zip d64ac729）、receiver-v2（a6420a2b）
- 伺服器 Phase 0 筆記 `build-reports/phase0gs/RESULT.md` §3
- 現行伺服器碼：worktree `exp16-rehearsal`（HEAD ff3d791）`Server/Core/GameServer.h`（`PartyAliasOf`、`BuildPartySnapshot`、`PartyGoOffline`、`PartyCharacterEntered`、`PartyRosterRefresh`、`PartyGraceTick`）
- 配號表 `build-reports/resume-20261228/next-release-opcodes.md`、`Shared/Protocol.h`、`Shared/ClientFeatureCapabilities.h`

## 0.R4 Revision 4 變更（Revision 4 Changes）

依據：Codex 2026-12-30 回覆與證據 `build-reports/resume-20261230/r57-contract-check.cpp`、`build-reports/resume-20261230/r57-contract-check.log`。

| # | 項目 | Revision 3 | Revision 4 | 位置 |
|---|---|---|---|---|
| R4-1 | S2C 1070 | `PartyCommandResultV2`（40B）為新提議、未保留，列為開放問題 | Root 已**保留（Reservation Only）** 1070 `PartyCommandResultV2`（40B）（Codex 2026-12-30）；無 live 啟用；開放問題移除 | §8、§10、§14 |
| R4-2 | OfflineGrace 列 nodeRef | 寫成 nodeRef=0 | storedPresence=Offline，並帶該成員**真實最後已知非零 nodeRef**。Root codec2（`Shared/PartyRosterV2.h:58-64`）只接受「Offline + 非零 nodeRef」或「Unbound + nodeRef 0」；絕不產生 Offline + nodeRef 0，也不把 Unknown／Unbound 誤標為 Offline | §3、§5.2、§12 |
| R4-3 | Vitals 1069 首切片 | count = OnlineLocal 列數，每個 OnlineLocal 列一筆 | 替換批只含 eligible=true 的 OnlineLocal 列；其他列 HP 未知。「整批（Full-Batch）」= 此批取代目前 HP 集合，**不**要求每個 OnlineLocal 列都出現。hp/hpMax 線上為 u32，轉成 Core int32 前須 ≤ INT32_MAX，producer 上限固定。對齊現有 Core `ApplyVitals` 只接受 LocalEligible | §9 |
| R4-4 | Unavailable 註解 | — | 全文 Unavailable 說明一律註明保留 viewerRef | §0、§4、§5.2 |

## 0.R3 Revision 3 變更（Revision 3 Changes）

| # | 項目 | Revision 2 | Revision 3 | 依據 |
|---|---|---|---|---|
| R3-1 | §4 `RosterContentV2` 的 Unavailable 註解 | `Unavailable => every field below is zero`（與 §3／§5.2 保留 viewerRef 的規則矛盾） | `Unavailable => viewerRef kept; party/GEN/leader/election/management/count/rows zero`；只改註解，與明文規則一致 | Codex `r57-rev2-widths-0728.md` |

## 0. Revision 2 變更（Revision 2 Changes）

| # | 阻擋項（Blocker） | Revision 1 | Revision 2 決定 | 位置 |
|---|---|---|---|---|
| 1 | Ready 長度 | 寫 38B，欄位實際加總 36B | **固定 36B**（2+2+1+8+8+8+1+2+4），不加欄位、無隱含填充（Implicit Padding）；長度≠36 即 Malformed | §6 |
| 2 | 負載上限（Payload Size） | maxBody 575 語意含糊 | 1067 外層 = `episode:u64` 前綴 + 內層 codec2 body；**內層上限 575B、整個 payload 上限 583B**；Ready.maxBody=575 僅指內層 | §6、§6.1、§10 |
| 3 | 入口順序（Ingress Ordering） | 只寫伺服器順序 | 外層 episode 只在可信入口（Trusted Ingress，見 §6.1）比對；同連線 Ready 必先於任何 1067/1069；未綁定前收到的 frame 一律丟棄，不得事後用目前 Binding 標記 | §6.1 |
| 4 | 序號（Serials） | 內容相同不送，含 reply | push 與 reply 共用每 (connection, episode) **嚴格遞增、非零** serial；query 一定得到新 serial 的 reply，即使內容未變；不回繞（No Wrap）、同 episode 不重置；耗盡策略已定義 | §5.1 |
| 5 | 無法表示的快照（Unrepresentable Snapshot） | 有 Unknown 列、常數 nodeRef、Unavailable 保留結構 | 只允許 OnlineLocal、OfflineGrace 列；其他（如他世界在線、Unbound 非寬限）→ 整份快照改送**精確空（Exact-Empty）Unavailable**（保留 viewerRef）：party/GEN/leader/election/management/rows 全 0；灰色快取由客戶端自留 | §3、§5.2 |
| 6 | 分離與失敗策略 | `Project` 回傳含 requestId/viewSerial | 純內容投影 `ProjectContent` 與每 session 蓋章 `Stamp(requestId, viewSerial)` 分離；定義投影失敗、Ready 入列失敗、重複 Ready 策略 | §4、§5.4 |
| 7 | episode 權杖（Episode Token） | salt ⊕ counter | 行程內單調計數器，**非零、永不重用**；溢位策略；伺服器端可信 (socket, connectionGeneration, worldRef, viewerRef) 映射表；不宣稱 salt ⊕ counter 為證明 | §6.1 |
| 8 | Kick/Delegate 62/63 | 62B 無 requestId；用 1042 | 加 `requestId:u32` → **66B**；新關聯結果 **S2C 1070 `PartyCommandResultV2`（40B，Rev2 提議號；Rev4 已由 Root 保留）** 與碼表；profile4 不允許 Invite/Loot/Kick/Delegate 的 alias-only 降級 | §8、§10 |
| 9 | Vitals 1069 | 沿用 1046 alias | 1069 帶穩定 charRef/memberEpoch/presenceSeq、partyRef/GEN/rosterViewSerial、非零 batchSerial、外層 episode、整批（Full-Batch）HP 界限；**不做 1046 alias 轉換**；producer 凍結前 HP 顯示未知 | §9 |
| 10 | 中央 C2S 55 衝突閂（Central C2S 55 Conflict Latch） | 宣告不一致 → 協定錯誤 | 引用中央共用閂（RTT 與 Dungeon 共用）：軟停用（Soft-Disable）此功能、不斷線、只記錄一次 | §11 |
| 11 | Host seams | — | 伺服器對 WireClient 外層 episode 權杖與 grey/NoParty 同步閘的承諾 | §6.2 |

## 0.1 名詞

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
2. **純函式（Pure Function）**：`ProjectContent(snapshot, viewerCtx) -> RosterContentV2` 無 I/O（requestId/viewSerial 由 `Stamp` 另行蓋章）、無全域狀態，可單元測試與差分測試。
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
| storedPresence / locationState | `partyGraceUntil.count(c)` → Offline/OfflineGrace（帶真實最後已知非零 nodeRef；無已知非零 nodeRef → 不可表示）；`FindOnlineCharacter` 成功且角色已建立 → Online/OnlineLocal；**其餘 → 不可表示（Unrepresentable）** | codec2（`Shared/PartyRosterV2.h:46–64`）只接受 OnlineLocal／OfflineGrace。不發明 Unknown，不把他世界在線者誤標為離線；任一列不可表示 → 整份快照改送 exact-empty Unavailable（保留 viewerRef，§5.2），直到另行版本化的位置擴充（Location Extension） |
| graceRemainingMs | `max(0, partyGraceUntil[c] - PartyNowMs())`，夾在 0..300000 | 0 = 等待同步；UI 不得自行以計時器推斷到期 |
| localAlias | `PartyAliasOf(c)`（離線者 0） | 只是呈現 metadata |
| name | **新增** `partyNameCache[c]`：入隊與每次上線時以 `PlayerEntity::name` 寫入，離線期間保留，成員離隊時清除 | 不再依賴 `PlayerEntity` 存在 |
| eligible | 在線、同圖、非寬限、角色已建立 | 不代表成員資格或隊長身分 |
| nodeRef | OfflineGrace 列 = 該成員真實最後已知**非零** nodeRef（alias=0、eligible=0）；OnlineLocal 列依 codec2 現行規則 | codec2（`Shared/PartyRosterV2.h:58-64`）只接受 Offline+非零 nodeRef 或 Unbound+nodeRef 0；絕不產生 Offline+nodeRef 0，不把 Unknown／Unbound 標為 Offline，不捏造常數 nodeRef |
| viewerManagement | 見 §5.3 | |

擷取函式：

```cpp
struct PartyMemberFacts {
    int64_t  charRef;            // >0, 63-bit
    uint64_t memberEpoch;        // !=0
    uint64_t presenceSeq;        // !=0
    uint8_t  storedPresence;     // Online/Offline/Unbound (Unbound => unrepresentable)
    uint8_t  locationState;      // OnlineLocal / OfflineGrace / Unrepresentable (never encoded)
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

// Pure projected content: NO requestId, NO viewSerial (those are per-session stamps).
struct RosterContentV2 {
    Status   status;             // Unavailable => viewerRef kept; party/GEN/leader/election/management/count/rows zero
    int64_t  viewerRef;
    uint64_t partyRef, generation;
    uint8_t  pendingElection;
    int64_t  storedLeaderRef;
    uint8_t  viewerManagement;   // bitmask §5.3
    uint8_t  count;
    std::array<RosterRowV2, 7> rows;
};
enum class ProjectError : uint8_t { None, ViewerNotMember, Unrepresentable, InvariantFailed, TooLarge };

// Pure, no I/O. Never fails to produce content: any ProjectError yields the exact-empty
// Unavailable content (viewerRef kept, everything else zero) and the error code for counting.
ProjectError ProjectContent(const PartyAuthoritySnapshot& s, const ViewerContext& v,
                            RosterContentV2& out) noexcept;

// Stamping is separate: codec2 body = content + requestId (0 = push) + viewSerial (!=0).
struct RosterFrameV2 { uint64_t episode; uint32_t requestId; uint64_t viewSerial; RosterContentV2 content; };
RosterFrameV2 Stamp(const RosterContentV2& c, uint64_t episode, uint32_t requestId, uint64_t viewSerial) noexcept;

// Per-connection state, owned by the session on the game thread.
class ViewerRosterState {
public:
    enum class Phase : uint8_t { Off, ReadyAccepted, Exhausted };
    Phase    phase() const;
    bool     MarkReadyEnqueued(int64_t viewerRef, uint64_t episode, uint64_t worldRef); // false if already ReadyAccepted in this episode
    bool     NextSerial(uint64_t& out);           // strictly increasing, starts 1, false on exhaustion (no wrap)
    bool     ShouldPush(const RosterContentV2& c) const; // push-only dedup; NEVER consulted for query replies
    bool     AcceptQuery(uint32_t requestId);     // §7 rules
    void     End();                               // logout/transfer/disconnect: retire episode, no reuse
};

// Sends one stamped 1067 frame if phase==ReadyAccepted; no-op otherwise.
void SendRosterV2(uint32_t sessionId, const PartyAuthoritySnapshot& s, uint32_t requestId);

} // namespace
```

GameServer 接點：在每個現有呼叫 `BuildPartySnapshot` 的位置（`ApplyPartyEffects` 的 syncTo 與 recipients、`PartyRosterRefresh`）旁，若該連線已完成新 Ready 則改送 `SendRosterV2`（**同一連線不再送 1044**，避免舊 cache 覆蓋新 cache）。`CapturePartyAuthority` 每隊每 effect 只擷取一次，再為每個觀察者 `ProjectContent` + `Stamp`。

## 5. 不變式與序號／版本規則

### 5.1 viewSerial
- 範圍：**(connection, episode)**。每個新 episode 從 serial=1 開始；同 episode 內**永不重置、不設下限回退**。
- push 與 query reply 共用同一序列，每個送出的 frame 都取**新的非零**嚴格遞增 serial。
- **query 一律回覆**且取新 serial，即使內容與上次相同；去重（Dedup）只適用 push，且以完整內容比對，不以雜湊相等作身分保證（No Hash-Only Identity）。
- 客戶端（Core）規則：同 serial 且正規（Canonical）內容相同 → stale；同 serial 內容不同 → malformed。伺服器保證不產生後者。
- 耗盡（Exhaustion）：`NextSerial` 到 `UINT64_MAX` 後回 false，不回繞（No Wrap）；該連線 phase → Exhausted，不再送 1067/1069、記錄一次，等連線自然結束或下一個 episode（新 Ready）。實務不可達，但行為已定。
- GEN、memberEpoch、presenceSeq 改變都會觸發 push；serial 不跨 episode 比較。

### 5.2 ProjectContent 不變式（伺服器端送出前自檢；失敗 → exact-empty Unavailable（保留 viewerRef），計數 `rosterProjectRejected{reason}`）
- Available：1 ≤ count ≤ 7，viewerRef ∈ rows，storedLeaderRef ∈ rows（可為 OfflineGrace），pendingElection=0。
- 每列 charRef、memberEpoch、presenceSeq 非零；charRef 唯一；非零 localAlias 唯一。
- 只允許兩種列：OnlineLocal（localAlias≠0）、OfflineGrace（storedPresence=Offline、localAlias=0、nodeRef=真實最後已知非零值、eligible=0；nodeRef=0 → 不可表示）。任何其他狀態 → `Unrepresentable`。
- 名字 1..31 bytes 且通過 ChatTextRules UTF-8 驗證；內層 body ≤ 575B。
- **絕不**以第一個在線者取代 storedLeaderRef。
- NoParty：partyRef=0，其餘同 exact-empty。
- **Unavailable 線上格式（Wire Form）**：partyRef=0、generation=0、storedLeaderRef=0、pendingElection=0、viewerManagement=0、count=0、rows 空；只保留 viewerRef。不帶舊名單；客戶端 Core 自行把舊快取轉為灰色（Grey Cache），這是接收端行為，不是線上結構。

### 5.4 失敗策略（Failure Policy）
| 情況 | 伺服器行為 |
|---|---|
| 投影失敗（Projection Failure） | push：若上次送出的已是 Unavailable 則不重送；否則送 Unavailable（保留 viewerRef）。query：**一律**回 Unavailable（保留 viewerRef；新 serial、回填 requestId），不得靜默略過已接納的 query |
| Ready 入列失敗（Ready Enqueue Failure） | Ready 只嘗試一次；入列失敗視為傳輸失敗，走既有送出失敗→關閉連線路徑；episode 權杖已消耗、不重用；不 fallback 到 1044 |
| 重複 Ready（Duplicate Ready） | 同 episode 內 `MarkReadyEnqueued` 第二次回 false → 不送、計數 `rosterDuplicateReadySuppressed`（內部錯誤）。因 Core 目前對重複 Ready 失敗，伺服器只在客戶端必然已退役（Retire）的時點（新登入、完成轉移進入新 map、重連）以**新 episode** 送新 Ready |
| query 入列失敗 | requestId 已消耗、serial 已消耗（不回收）；客戶端以逾時處理 |
| serial／episode 耗盡 | 見 §5.1、§6.1，不回繞 |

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
| maxBody | u16 = 575 | **內層** codec2 body 上限；不是整個 1067 payload |
| graceMaxMs | u32 = 300000 | |

**固定 36B**（2+2+1+8+8+8+1+2+4），無保留欄、無隱含填充；長度≠36 → Malformed。LE byte codec，不 memcpy struct。viewerRef、episode、worldRef 皆非零。

1067 payload = `episode:u64`（8B）+ 內層 codec2 body（50..575B）→ **payload 58..583B，上限精確 583B**。framer 以 583 為 1067 上限，內層解碼器以 575 為上限。

### 6.1 episode 權杖與可信入口
- **產生**：每個伺服器行程一個 `uint64_t nextEpisode = 1` 計數器（遊戲執行緒擁有）；每次 `PartyCharacterEntered`（選角或轉移進入此 map）配 `nextEpisode++`。保證非零、行程內永不重用。不使用 salt ⊕ counter，也不宣稱它能證明跨行程唯一。
- **溢位策略（Overflow Policy）**：若 `nextEpisode == UINT64_MAX` 則不再發新 episode；新進入的連線維持 roster V2 停用（phase=Off，不送 1067/1068/1069，也不送 1044），記錄一次。不回繞。
- **跨行程**：episode 只在單一 TCP 連線內有意義。伺服器重啟必然斷線，客戶端在斷線時退役 Binding，新連線必須收到新 Ready 才綁定，所以不需要跨行程唯一；這是 Phase 0 的明確範圍，不宣稱 DAL 權威。
- **可信映射（Trusted Mapping）**：伺服器表 `episode → {sessionId, connectionGeneration(非零、socket 層發的不回收值), worldRef(非零), viewerRef}`。C2S 61/62/63 的 episode 只與**該封包抵達的 socket** 目前映射比對，不做全域查表；不符 → 丟棄並計數（不成為探測 oracle）。`End()` 在 logout、transfer-out、disconnect、protocol error 時於任何提早 return 之前執行。
- **外層 frame（S2C 1067/1069）= `episode:u64` + 內層 body**。客戶端 State.Bind 只以 Ready 的 (viewerRef, episode, worldRef) 綁定；episode 不等於目前綁定即丟棄。轉移後舊 map 的遲到 frame 因 episode 或 socket 不同被拒。
- **入口順序（Ingress Ordering）**：同一 TCP 連線內，伺服器保證 Ready → 第一個 1067（requestId=0）→ 後續 1067/1069。客戶端在 Ready 被接受前收到的 1067/1069 一律丟棄，不得緩存後用之後的 Binding 標記。客戶端不得從 query reply 或 viewerRef=0 綁定；Ready 是唯一綁定來源。

### 6.2 對 host seams 的伺服器端承諾
- **WireClient 外層 episode 權杖**：伺服器在每個 1067/1069 的前 8 bytes 放 episode，所以客戶端不需要 WireClient 另外暴露 lifecycle token；但 episode 只有在**可信入口**才可信：客戶端 host 須在 packet 回呼當下以 WireClient 的 socket generation 標記該 frame，並要求 (socket generation, episode) 等於 Ready 時記錄的值。伺服器不依賴客戶端 sessionId、mapId、party generation 作 episode。
- **grey/NoParty 同步閘（Sync Gate）**：伺服器在 phase=ReadyAccepted 且 episode 相符時接納 query，不論目前狀態是 Available、NoParty 或 Unavailable，也不要求客戶端 cached serial == accepted serial；回覆取新 serial。管理類意圖（62/63）伺服器以**目前已接受的權威狀態**加完整目標指紋（partyRef、GEN、targetCharRef、memberEpoch、presenceSeq、alias）判斷，viewSerial 只作診斷。
- 舊 1044、1046、alias-only 39/42 對已協商 profile4 的連線不送／拒絕；legacy profile 1..3 完全不變。

## 7. 查詢／關聯（Query/Correlation）

`C2S_PartyRosterQueryV2`（提議 61）：`version:u16=1, episode:u64, requestId:u32`（14B）。
- requestId ≠ 0；每連線最多 1 個未完成（outstanding）查詢；新查詢 requestId 必須大於上一個（單調，客戶端擁有；耗盡不回繞）。
- episode 不符（依 §6.1 可信映射）→ 直接丟棄並計數（避免成為探測 oracle），連線不斷。
- 速率限制：每連線 ≥ 250 ms 一次，超過丟棄。
- 已接納的 query **必定**得到一個 1067 reply：requestId 回填、新 serial；內容可為 Available、NoParty 或 exact-empty Unavailable（保留 viewerRef）。push 去重永不抑制 reply。
- 未 Ready（phase≠ReadyAccepted）的連線送 61 → 視為未知封包（沿現行拒絕規則）。

## 8. 管理意圖重驗（Intent Revalidation）

新 C2S 意圖（保留號 62 Kick、63 Delegate）body，LE，**固定 66B**：
`version:u16=1, requestId:u32(≠0), episode:u64, partyRef:u64, generation:u64, viewSerial:u64, targetCharRef:u64, targetMemberEpoch:u64, targetPresenceSeq:u64, targetAlias:u32`（2+4+7×8+4=66）。長度≠66、version≠1、requestId=0 → Malformed（沿 negotiated handler 政策）。requestId 與 query 的 requestId 為不同命名空間，每連線嚴格遞增。

伺服器依序重驗，第一個不符即回結果且不改狀態：episode == 該 socket 的目前 episode（不符→丟棄，不回結果，同 §7）；actor == `parties.Leader(pid)` 且 eligible；partyRef（完整 u64）/GEN 相符；target 仍為成員且 memberEpoch 相符；presenceSeq 相符；targetAlias 為 0 或等於目前 `PartyAliasOf(target)`；操作本身允許（Delegate 目標須 OnlineLocal eligible；首切片不提供離線成員 Kick/Delegate）。viewSerial 只作診斷記錄，不作授權。

**新關聯結果 S2C 1070 `PartyCommandResultV2`（Root 已保留號碼，Reservation Only，Codex 2026-12-30）**，LE，**固定 40B**：
`version:u16=1, requestId:u32, command:u8(62=Kick,63=Delegate), code:u8, episode:u64, partyRef:u64, generation:u64, targetCharRef:u64`（2+4+1+1+4×8=40）。partyRef/generation 回填**請求中的**值（u64，不截斷）。

| code | 名稱 | 條件 |
|---:|---|---|
| 0 | Ok | 已執行；隨後的 1067 push 反映結果 |
| 1 | NotLeader | actor 不是 stored leader |
| 2 | NotEligible | actor 是 leader 但非 eligible |
| 3 | StaleParty | partyRef 或 GEN 不符（含已離隊） |
| 4 | StaleTarget | target 非成員、memberEpoch／presenceSeq／alias 不符 |
| 5 | TargetNotAllowed | 例如 Delegate 給 OfflineGrace、Kick 自己 |
| 6 | RateLimited | 超過每連線意圖速率 |

1042 `S2C_PartyResult` 不用於 62/63（其 u32 partyId 與 1042 碼表無法表示 64-bit 上下文或通用 Stale）。共用 enum／profile 由 Main Codex 擁有並裁決。

**profile4 不允許 alias-only 降級（No Alias-Only Downgrade）**：已協商 profile4 的連線送 legacy Kick(39)/Delegate(42) → 拒絕；Invite(36)/LootMode(43) 的 alias／u32 路徑在 profile4 亦不得當作 R57 管理路徑，其身分／授權政策須另訂穩定目標版本，未訂前 profile4 面板不啟用 Invite/LootMode 按鈕（viewerManagement 僅作預檢，伺服器仍走既有授權）。舊世界／alias 重用邊界：拒絕寬限中目標**不足以**結案（無法偵測 alias 已屬另一位在線成員的舊意圖）；legacy profile 1..3 保留此已知限制，profile4 以 66B 穩定目標重驗取代。

## 9. Vitals

**不做 1046 alias 轉換**：alias 屬於目前集合無法識別 alias 重用前排隊的舊 HP 樣本。profile4 連線不送 1046；新面板 HP 在 producer 凍結前一律顯示**未知（Unknown）**，保留的 legacy 呈現不算 R57 完成。

候選 S2C 1069 `PartyVitalsV2` 版面（候選；Codex 已以 `build-reports/resume-20261230/r57-contract-check.{cpp,log}` 核對 Core `ApplyVitals`）：
- payload = 外層 `episode:u64`（可信入口檢查，§6.1）+ 內層 body。
- 內層 header：`version:u16=1, partyRef:u64, generation:u64, rosterViewSerial:u64, batchSerial:u64, count:u8`（35B）。
- 每列：`charRef:u64, memberEpoch:u64, presenceSeq:u64, hp:u32, hpMax:u32`（32B）。
- 內層上限 35+7×32=259B；payload 上限 267B。
- batchSerial：每 (connection, episode) 獨立、非零、嚴格遞增，不回繞，耗盡同 §5.1。
- rosterViewSerial 必須等於該連線**最近一次送出**的 1067 serial（vitals 一定在對應 roster 之後）；partyRef/GEN 必須相符。
- **整批（Full-Batch）語意（首切片）**：此批**取代**目前 HP 集合；只含 eligible=true 的 OnlineLocal 列（對齊現有 Core `ApplyVitals` 只接受 LocalEligible），charRef 唯一且三元組完全對應；不要求每個 OnlineLocal 列都出現，未出現者與 OfflineGrace／非 eligible 列一律 HP 未知。0 ≤ count ≤ 7。界限：hp/hpMax 線上為 u32，轉成 Core int32 前須 ≤ INT32_MAX；hpMax ≥ 1，0 ≤ hp ≤ hpMax，hpMax ≤ producer 上限常數（固定於 producer，≤ INT32_MAX）。任一違反 → 伺服器不送該批。
- Shield 等其他欄位不在此版，需另議。

## 10. 配號提議

依 `next-release-opcodes.md` 與 Protocol.h：已占用／保留 C2S 1..44、52..60；S2C 1001..1066（1053 保留不得重用，1054..1058 為 PartyReward/Guild，1059..1066 已保留）。為避免猜測 45..51 在其他 checkout 是否被草稿占用，選擇表尾之後的連續號：

| 方向 | 提議 ID | 名稱 | 大小 |
|---|---:|---|---|
| C2S | 61 | PartyRosterQueryV2 | 14B（Root 已保留號碼） |
| C2S | 62 | PartyKickV2 | **66B**（Root 已保留號碼） |
| C2S | 63 | PartyDelegateV2 | **66B**（Root 已保留號碼） |
| S2C | 1067 | PartyRosterV2（外層 episode:u64 + codec2 body） | payload 58..583B；內層 ≤575 |
| S2C | 1068 | PartyRosterReadyV2 | **36B**（Root 已保留號碼） |
| S2C | 1069 | PartyVitalsV2 | 候選 payload 43..267B（§9；Root 已保留號碼） |
| S2C | **1070** | **PartyCommandResultV2**（Root 已保留，Reservation Only，Codex 2026-12-30） | 40B |

不碰 1060–1066、1053、1059、59。不重用 1044／1046／1042 作新路徑。1059 PartyMemberLocationV4 若保留，需另行版本化，不在本版。

## 11. 功能閘（Feature Gating）

- 提議 `ClientFeatureCapabilities::PartyRosterV2 = 1u << 2`（bit2），**僅提議**；加入 `kKnownFeatureBits` 須雙方同步。
- 伺服器開啟條件（全部成立）：exact paired release profile 允許 → C2S55 宣告 bit2 → C2S_PartyCapabilities(35) 宣告 version 4 → 伺服器 build 有 Projector。任何一項缺失 → legacy 1044 路徑。
- 伺服器設定 `party.rosterV2.enabled`（預設 OFF），即使客戶端宣告也不開。
- 宣告 bit2 但 35 不是 4（或反之），或 C2S 55 能力宣告與其他設定衝突 → 引用**中央 C2S 55 衝突閂（Central C2S 55 Conflict Latch）**，此閂由 RTT 與 Dungeon 共用：對該連線**軟停用（Soft-Disable）** roster V2（維持 phase=Off，不送 1067/1068/1069/1070），**不斷線**，每連線只記錄一次。此時該連線的 party 呈現依中央閂既有規則處理，不猜 shape；Root 在凍結前提供閂的確切契約後本節再對齊。

## 12. 測試計畫（伺服器端，Claude 擁有）

1. **Projector 純函式單元測試**（`tests/server/roster_projector_tests.cpp`）：首切片 fixture（11 OfflineGrace 隊長〔storedPresence=Offline、保留最後已知非零 nodeRef〕、22 OnlineLocal alias202 觀察者、其他在線）→ storedLeaderRef=11、count=全員、viewerManagement=0；隊長以新 alias 返回 → presenceSeq+1、新 serial、只有 11 的 management=0x0F。逐條 §5.2 不變式反例。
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

Revision 1 的九題已由 Root 處置與 continuity 審查回答（見 §0）。Revision 3 剩下的 1070 問題已結案：Root 於 2026-12-30 保留 S2C 1070 `PartyCommandResultV2`（40B，Reservation Only）。**目前無開放問題。**
