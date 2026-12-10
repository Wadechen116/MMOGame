# 經典 PC Dekaron 實作基準

決策：2026-12-09，使用者要求「請儘量以DeKaron為目前專案實作的第一標準」，並明確選擇「經典 PC 版」。本決策優先於先前僅作類型／架構參考的描述。

## 決策規則

- 玩法規則、玩家操作流程與遊戲介面配置，優先對照經典 PC Dekaron。遇到新系統，先記錄參考行為、目前差距與驗收案例，再固定協定／Core／UI。
- 經典版本未指定 Action 年代或地區；有差異的規則列為待確認，不混用現代國際版或私人伺服器數值。使用者已明確指定的七人隊伍與隊伍頻道優先採納。
- 現有 C++／Qt、服務權威、資料持久化與自有協定是本專案實作方式；本決策未新增原版客戶端或原版封包相容需求。
- 功能分期可先做同 Map，但文件與 UI 要準確表達限制；階段限制不能反過來定義最終參考玩法。

## 當前隊伍與聊天對照

| 項目 | 實作方向 | 目前狀態／驗收 |
|---|---|---|
| 隊伍容量 | 依使用者決定最多七人，六人隊伍同樣有效 | 規格已改；Core／Shared／Qt 必須以七人版測試，不能借用四人版通過數字。 |
| 邀請與接受 | 允許單人成隊；無隊伍者發出邀請時建隊，拒絕後仍保留；選中玩家邀請並明確接受／拒絕；非隊長不可邀請 | PartyCore／Shared／Core wire／Qt 已接；2026-12-10 真TCP八階段與真Qt雙session通過，包括單人保留、auto-create、邀請失效／重送和權限隔離。 |
| 隊伍面板 | P 鍵開啟；成員清單、隊長識別、可用名額、離隊與踢人 | Qt 已實作七人面板、邀請倒數、P 鍵及操作；假伺服器 Qt 測試有證據，真伺服器與人工 GUI 驗收分開記錄。 |
| 隊伍頻道 | 頻道選擇器與 `;` 前綴；只對成員發送，不受 AOI 距離限制 | Core／Qt 已接同Map路由；七人真TCP隔離與兩個真GameSession聊天流程通過，跨Map仍後續。 |
| 成員狀態 | 顯示 HP；Shield、增益／減益需先有對應權威狀態再接 UI | Party v2已用1046另送HP／MaxHP完整與部分更新，recipient有250ms合併預算；Qt顯示自己與隊員HP。Shield未提供，buffs未接。指定真Qt／in-process驗收已過，見Vitals紀錄；未宣稱已核實經典版本所有欄位。 |
| 隊長轉讓 | 對照 Delegate 行為，提供手動轉讓；斷線／離隊自動交接保留 | PartyCore／Shared／Core wire／Qt 已接 Delegate（C2S42）；真程序驗收通過leader-first名單、失效邀請、登出／斷線交接。 |
| 跨 Map 隊伍與聊天 | 最終目標不能受 AOI／地點限制；伺服器必須有權威 membership | 本階段仍為同 Map，轉圖離隊。跨 Map 要先補持久 membership、generation 與 Social scope3。 |
| 招募、跟隨、分配 | 分別研究招募條件、Accompany 距離／尋路及 EXP／掉落規則 | 尚未實作；不可僅憑畫面或非官方資料推定數值。 |

## 後續系統的驗收方式

戰鬥、職業／技能、裝備／背包、地圖／副本、公會與交易，逐項建立「經典參考行為 → 本專案權威規則 → 玩家操作 → 封包 → 驗收」對照。優先完成可玩閉環，避免只有同名 UI 而缺少伺服器規則。

## 參考來源與證據限制

- [Papaya Play 官方隊伍指南](https://wiki.papayaplay.com/dekaron/doku.php?id=parties)：搜尋索引載有 P 面板、邀請、隊長 Delegate、HP／PVP Shield／buffs 與 Accompany。
- [Papaya Play 官方社交指南](https://wiki.papayaplay.com/dekaron/doku.php?id=social)：搜尋索引載有近距 Normal、同 Map Shout，以及 `;` 隊伍聊天不受地點限制。
- 2026-12-09 直接讀取上述頁面時，parties 轉往維護頁，social 無法讀取；目前僅取得搜尋索引內容，並非已凍結的經典版本規格。容量七人以本專案使用者決定為準；未核實的公式、版本或跨 channel 細節不寫成定論。
- 2026-12-10 重查 Papaya parties 仍轉維護頁；[VALOFE 隊伍指南](https://dekaron.valofe.com/guide/game_guide_view?id=19) 無法直接讀取。Claude 的研究摘要僅有搜尋摘錄與較弱來源，尚不能確定經典版 EXP 比例、金錢分配、拾取模式、狀態欄位或遠距限制；私人伺服器數表不納入本專案規則。HP／Shield 訂閱模組為待整合設計，現有角色沒有權威 Shield 資源，不能以 0 或 MP 替代已實作的 Shield。

本文件是開發基準與差距清單，不是完成功能清單。當下 wire 詳見 [party-protocol.md](party-protocol.md)。
