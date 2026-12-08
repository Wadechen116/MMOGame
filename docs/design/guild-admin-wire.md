# 公會職級與會長轉移玩家協定

2026-12-08。這是既有 packed 玩家協定的相容增量；現有封包編號及結構不變，並非內部服務的 LE／TLV 協定。此文件只記錄 wire／parser 契約；Core handler、持久化接線與真 TCP 行為須另行驗證。

| C2S 編號 | 結構 | Body bytes | 欄位 |
| --- | --- | --- | --- |
| 21 | `C2S_GuildSetRank` | 5 | `uint32_t memberId`、`uint8_t rank` |
| 22 | `C2S_GuildTransferLeader` | 4 | `uint32_t newLeaderId` |

`PacketHeader::size` 是 body 長度，不含 6-byte header。維持既有 packed/native 玩家格式；部署平台目前為 little endian，不宣稱新加入跨 endian 相容性。

## 目標與職級

`memberId`／`newLeaderId` 均為**線上 session ID**，對照既有 `S2C_GuildMemberUpdate.memberId` 與 `S2C_GuildInfo.masterId`，不是資料庫 `CharacterId`。持久 `CharacterId` 為 signed 64-bit，不能從這些 32-bit 欄位直接 cast 取得。本版只支援線上目標；客戶端尚無持久角色 ID 的公會名單，不提供離線目標變更。

Parser 拒絕零 ID；非零 uint32 包括 UINT32_MAX 在 wire 層合法，是否存在、是否同公會與是否可操作由 Core 決定。Core 必須在處理時從指定 session 取得當下角色，將該持久 ID 固定到工作請求；不得在延遲完成時重新用同一 session ID 尋找另一位角色。

`C2S_GuildSetRank.rank` 只允許 0（Member）或 1（Officer），與目前這兩個玩家／DAL rank 值一致。2、3 及其他值一律拒絕；`GuildRank::ViceMaster`／`Master` 等舊 UI 列舉不授予升任領袖的捷徑。會長轉移只能使用 code 22，由 DAL 同交易調整新舊會長職級；DAL 的 Leader=2 也不能直接當玩家 Master=3 傳送。

Parser 只驗格式。Core／DAL 仍必須驗證 actor 的當前登入角色、公會與管理權限、目標當前成員身分，以及有效 character fence。fence 只證明角色寫入權，不等於公會會長權限；管理授權須與公會變更序列化，避免舊會長的延遲命令越權。

## 結果與同步

沿用既有 S2C，不新增結果編號：

- 確認持久變更成功後，回傳權威 `S2C_GuildInfo` 與 `S2C_GuildMemberUpdate(action=0)`，以既有 upsert 語意更新目標職級。會長轉移應同步新會長資訊及新舊會長職級，通知 actor 與受影響的線上公會成員。
- 拒絕或失敗沿用 `S2C_Error`。既有 Core 的 lease loss 410／斷線與未知結果 503／權威重載流程仍適用；不得把未知 COMMIT 當成功或靠本地 rank 預先回覆。
- 這些封包沒有 client request ID／durable opId。第一版應序列化同 actor 的公會管理命令；不能宣稱透明重播或 exactly-once UI。快照是目前權威狀態，不是帶 request ID 的獨立收據。

舊 client 不會傳送 code 21／22，既有 S2C parser 可繼續處理公會快照。新 client 連到未升級 server 時，新 C2S 仍可能遭拒絕；此增量沒有另加版本握手或 feature negotiation。

## 驗證範圍

`tests/network_tests.cpp` 直接走 production `InspectClientPacket`，涵蓋兩結構的精確大小、有效職級、零／最大 session ID、非法 Leader／Master rank、所有不完整 prefix、錯誤宣告長度與連續封包解析。static assertions 固定舊／新編號及 packed 大小。這些是 parser／wire 驗證，不能替代 handler 權限與真 SQLite／PostgreSQL 交易測試。
