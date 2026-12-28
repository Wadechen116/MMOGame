> 狀態（Status）：2026-12-28 r2 設計稿，產品問題已由使用者核准全部建議答案；已經 Codex 複審，實作依 PROJECT_BLUEPRINT §14.6 與順序進行。

# 戰鬥命中／距離驗證的延遲補償（Lag Compensation）設計 — 修訂版 r2

基準：commit `6804efb`（只讀原始碼，未建置、未執行）。數字標「實測」才是量測值，其餘為估算或算術。

## 修訂紀錄（Revision Log）

r2，2026-12-28，依 `build-reports/resume-20261228/terrain-lag-review.md`（TL 審查 L1/L2）、`next-release-opcodes.md`、`h1-proposal-review.md`（只取與 motion／封包相關部分）修訂。

| # | 審查發現 | 處理 | 位置 |
|---|---|---|---|
| L1-a | 「nonce 讓故意延遲不會增加補償」不成立：客戶端可從第一個樣本起延遲每個 Pong；30 ms → 10×300 ms 得 EWMA 228.97、window-min 300 | **撤回該宣稱**。明寫：伺服器無法區分網路延遲與故意等待；只有硬上限界定收益；上限值即「任何玩家都可取得的 gameplay allowance」，並依此訂上限 | §3.2、§3.3 |
| L1-b | nonce 只防預先回覆／重放／亂配 | 保留此有限用途；規格化 ping 狀態（每 session／world generation 一個未過期 nonce、固定間隔與逾時、exact length、一次消耗） | §3.2 |
| L1-c | SelfAck 不是伺服器可信的獨立 RTT 樣本 | 刪除「SelfAck 交叉檢查」；SelfAck 往返只是客戶端遙測 | §3.2 |
| L1-d | 採樣起點含伺服器排隊延遲 | 起點定在 Outbox 真正入列點（`h1-proposal-review.md` 指出的 `QueueSendImpl` 同步插入點）；明列包含 server queue | §3.2 |
| L2-1 | §1 時間模型（≈ RTT：快照下行＋攻擊上行）與 §3 公式（RTT/2）不一致 | 畫時間線；公式改用**整個 RTT**；並註明 RTT 只是觀測值，不證成真實單程延遲 | §1.1、§3.1 |
| L2-2 | 「無樣本補償=0 等同今天」不成立；0.25 下限與無樣本 0 衝突 | 改成 `base + extra`：base 保留今天值（普攻 +1.0、技能 0），extra 只在有樣本且目標移動時 > 0；無樣本＝今天行為 | §3.1 |
| L2-3 | 靜止目標下限 0.25 仍是放寬；不同 range 共用 1.5 cap；AOE/LOS/安全區不可放寬；隔牆打需 LOS 規則 | 移除 0.25 下限；extra cap 為絕對格數並列出相對影響；容忍只作用於距離檢查；LOS 列為與碰撞同步的規則 | §3.1、§3.4 |
| L2-4 | 0.5 s 速度估計需路徑歷史；teleport/respawn 不算高速；snapshot/interp 不由客戶端填 | 伺服器每 tick 路徑長環形緩衝、事件 reset、合法速度上限；snapshot 間隔與 interp 皆伺服器設定 | §3.1 |
| L2-5 | 不能以「沒有 PvP」涵蓋搶怪／團隊輸出公平性 | 改寫：高 RTT（或假裝高 RTT）者可打得更遠是規則差異，需產品接受 | §1.2、§9 |
| L2-6 | 第二階段只回溯目標、用當前攻擊者，可能產生從未存在的合法配對；window 內可挑有利瞬間 | 寫入限制與專門 oracle；死亡／life generation／傳送／換圖斷開歷史；PvP 另定契約 | §3.5 |
| H1 | 沒有 snapshot transport ACK、沒有可信 render time；resync／partial／reconnect 不能增加補償 | RTT 只來自 probe；重連歸零；H1 encoder tick 不作客戶端已見 tick | §4 |
| 號 | Ping/Pong 封包號 | 用配號表：**S2C 1060 ServerProbePing、C2S 59 ServerProbePong** | §3.2、§10 |
| 估 | 估算未實測 | 標明；工作量上修 | §5、§10 |

剩餘開放問題：§9（產品決策，尤其 L2「是否接受 delay-Pong 收益與上限值」）。

## 1. 現況

| 項目 | 現況 | 出處 |
|---|---|---|
| 普攻距離 | 伺服器當下位置，`> ATTACK_RANGE + 1.0`（3.0 格）→ Range | `Server/Core/GameServer.h:5313-5330`；`Shared/Constants.h:15` |
| 技能距離 | `> c.data.range` → Range，無容忍 | `Server/Core/GameServer.h:5356-5384` |
| AOI 檢查 | `CheckAttack/CheckSkill` 函式內**沒有**查 observer view | 同上（TL 審查來源觀察） |
| 拾取 | `InReach(..., ATTACK_RANGE, now)` | `Server/Core/GameServer.h:6705` |
| 怪物速度 | 追擊 3.0、巡邏 1.5 格/s | `Server/Core/GameData.h:473` |
| 時間同步 | 只回聲客戶端時間，伺服器不量 RTT | `Shared/Protocol.h:280, 334`；`Server/Core/GameServer.h:5815-5816`；`Server/Core/MotionCore.cpp:437-440` |
| 快照 | 30 Hz；`--motion-snapshot-interval 1..4` | `Server/Core/GameServer.h:848, 175-176`；`Server/Core/MotionCore.h:92-93` |

已登記 `docs/PROJECT_BLUEPRINT.md` §14.6 **R-38**（`claude/exp16-rehearsal` 版本第 698 行）。

### 1.1 時間線（修正：與公式一致）

```
server t0：產生含目標位置 S(t0) 的快照（等相位最多 (N-1)×33.3 ms 才輪到該觀察者）
client t0 + d_down + phase：收到
client + I（插值緩衝 interpolation buffer）：畫面顯示 S(t0)；玩家按攻擊（反應時間不補）
server t2 = t1 + d_up：收到攻擊；此時目標已在 S(t2)
落後 = t2 − t0 ≈ d_down + d_up + phase + I = RTT + phase + I
```
因此要補的是**整個 RTT**加快照相位與插值，不是 RTT/2。RTT 是伺服器觀測值（含雙方排隊），不能拆成「真正的單程延遲」。

例：RTT 100、N=2（相位最多 33）、I=100 → 233 ms；追擊 3 格/s → 0.7 格。

### 1.2 影響與公平性（修正）
- 普攻固定 +1.0 約吸收 333 ms；技能 0 容忍，任何延遲下對移動目標邊緣施放都可能被拒。
- 目前是 PvE，但**仍有競爭**：搶怪、隊伍內輸出、掉落 30 s 獨享。任何延遲補償都讓高 RTT（含假裝高 RTT）的玩家取得更遠的有效距離——這是規則差異，需要產品明確接受（§9 L2）。

## 2. 方案比較
同 r1：A 伺服器回溯（Server Rewind）、B 客戶端命中宣告＋容忍窗、C 不回溯＋容忍。建議 C 先行，A 僅在有證據時。

## 3. 建議設計

### 3.1 第一階段公式（修正）
```
lagMs   = min(rttCompMs, 300) + (N − 1) × 33.3 + I_server
extra   = min( vTarget × lagMs / 1000 , extraCap[kind] )      // vTarget = 0 → extra = 0
allow   = range + base[kind] + extra
base    = { 普攻: 1.0, 技能: 0.0 }      // 與今天相同（GameServer.h:5328、:5384）
接受：  dist(attacker_now, target_now) ≤ allow
```
- **無 RTT 樣本或 `--lag-comp off`** → extra = 0 → 與今天逐位元相同。移除 r1 的 0.25 下限（那是對靜止目標的新放寬）。
- `N`：伺服器設定的 `--motion-snapshot-interval`（每觀察者相位，取最差）；`I_server`：伺服器常數（建議 100 ms，與客戶端插值設定一致由 release profile 固定），**不由客戶端回報**。
- `vTarget`：伺服器每實體保存最近 16 tick 的每 tick 位移長度（環形緩衝），取最近 0.5 s（15 tick）**路徑總長 / 0.5 s**，再夾在該實體合法最大速度（怪物 3.0，`GameData.h:473`）。傳送、復活、world reload、怪物 life generation 改變 → 緩衝清零（不當成高速）。
- 容忍**只**作用於「距離」判定；AOE 形狀、LOS（§3.4）、安全區、目標存活、AOI 資格都不放寬。

### 3.2 RTT 來源：伺服器 probe（修正）
- 封包（配號表）：**S2C 1060 `ServerProbePing{nonce:u64, seq:u32}`**、**C2S 59 `ServerProbePong{nonce:u64, seq:u32}`**（payload 待共同定案；exact length 12 B，不符即協定錯誤）。
- 狀態：每個 session（且綁 world generation）**同時只有一個**未過期 nonce；間隔 2 s、逾時 5 s；nonce 由 CSPRNG 產生；Pong 一次消耗；重複、過期、舊 session/generation 的 Pong 丟棄且不入樣本；未知 nonce 不觸發額外 ping（防放大）。
- 時鐘：伺服器 monotonic。起點＝ping 在 Outbox **同步入列成功**的時刻（`h1-proposal-review.md` 指出 Asio `QueueSendImpl` 在 sendMutex 下同步插入，可在此回報）；因此 RTT 觀測值**包含伺服器端排隊**，指標另列 queue 深度，不用 `clientTimeMs` 抵扣。
- 平滑：EWMA（Exponentially Weighted Moving Average）α=1/8，`rttCompMs = min(EWMA, 最近 10 樣本最小值)`。**這只是雜訊濾波，不是防作弊**。
- **SelfAck 不作 RTT 樣本**：input send→ack 是客戶端可量、伺服器無法驗證；只能作客戶端遙測顯示。
- 重連／換 world generation：樣本歸零（extra = 0），不沿用舊值。

### 3.3 防濫用的真實邊界（修正，取代 r1「取較小值即可防濫用」）
客戶端可以從第一個樣本起延遲每個 Pong。算術：初值 30 ms，之後 10 個樣本皆被延到 300 ms，α = 1/8：
`EWMA = 300 − 270 × (7/8)^10 = 300 − 270 × 0.2631 ≈ 228.97 ms`；window-min = 300 ms → `rttCompMs ≈ 229 ms`。延長窗口只會延後上升，無法阻止。

結論：**唯一的界限是硬上限**。設計把上限視為「全體玩家都可取得的 allowance」來定值：
- RTT 夾 300 ms；N=4、I=100 時 lagMs 最大 ≈ 300+100+100 = 500 ms → vTarget 3.0 時未夾 extra 最大 1.5 格。
- **extraCap 建議**：技能 0.75 格、普攻 0.5 格（普攻總容忍 ≤ 1.5，與 r1 總上限相同；技能從 0 變成最多 0.75）。
- 相對影響：range 2 的技能 +37.5%，range 8 的技能 +9.4%；靜止目標 0。
- 作弊者可得的最大收益＝上述 cap，對移動目標恆定可得；設計**不宣稱能辨識作弊**。替代方案：所有人固定 extra（不量 RTT）——同樣上界、更簡單，但低延遲玩家也被放寬。是否接受此收益與數值由產品決定（§9 L2）；在決定前只上 probe 遙測與 shadow。

### 3.4 與碰撞／LOS／AOI 的關係（新增）
- 碰撞 enforce 後若攻擊不查 LOS，玩家仍可隔牆打。建議：`--collision enforce` 時普攻與單體技能要求攻擊者到目標的線段不經過 LOS 阻擋格（bit6，`terrain-collision.md` §2.1），用同一定點格走訪；容忍不影響 LOS。屬產品決策 T7。
- 「目標必須在攻擊者 AOI 內」目前**沒有**在 `CheckAttack/CheckSkill` 實作，是待接的資格規則；距離 ≤ 16 格不等於可見授權（GM vanish、可見性過濾）。

### 3.5 第二階段回溯（僅在有證據時）
限制（r1）保留：窗口 200 ms、不採信客戶端時間戳、只判距離、結算用當下狀態。新增：
- 只回溯目標、攻擊者用當下位置 → 可能形成**當時從未同時存在**的配對；客戶端在窗口內挑時間也能選有利瞬間。需專門 oracle（比較同時刻重建 vs 本法的接受差），不因窗口有界就視為公平。
- 目標死亡、life generation、傳送、換圖 → 歷史斷開。
- PvP 上線前另訂攻守雙方公平契約，不預設一定是本方案。

## 4. 與 H1／H3／AOI／tick 的關係（修正）
- H1 沒有 snapshot parts 的 transport ACK，也沒有可信 client render time；**不能**把 encoder produced tick 當客戶端已見 tick。補償只用 probe RTT＋伺服器設定的 N 與 I。
- H1 壓縮可能改變排隊與送出時槽；客戶端請 resync（C2S 60 MotionResyncV2）、partial batch、重連都**不得**增加補償：resync/partial 不影響 probe；重連樣本歸零。
- H3 SharedFrame：方案 C 不改快照，零影響。
- 歷史緩衝 16 槽（2 的冪）。

## 5. 成本估算（未實測）
| 項目 | C | A（16 槽） |
|---|---|---|
| 每實體 | 16 tick × 4 B 路徑長 ≈ 64 B | +16 × 12 B ≈ 256 B |
| 1000 人＋400 怪 | ≈ 90 KB | ≈ 450 KB |
| 每 tick | 每實體一次寫 | 同 |
| probe | 每人每 2 s 12 B 雙向 → 1000 人 ≈ 6 KB/s | 同 |
CPU 都遠低於 tick 預算，但需 bot 實測確認。

## 6. 測試計畫
1. 決定性注入：固定軌跡、RTT 0/50/100/200/400、N 1–4，斷言畫面內者接受、`> range + base + extraCap` 一律拒絕。
2. **濫用**：從第一個樣本起延遲**全部** Pong → extra 恰停在 cap（驗 228.97 算術）；長時間窗口替換；偽造／重放／過期／舊 session nonce 丟棄；未知 nonce 不引發 ping；重連後歸零；非對稱延遲；同 tick backlog。
3. **相容**：`off` 與「無樣本」時與今天逐位元相同（普攻 +1.0、技能 0）。
4. **事件**：怪物傳送／復活／world reload 後 vTarget = 0。
5. **H1 互動**：resync、partial、reconnect 不改 rttComp。
6. 突變：拿掉 cap；用 RTT/2；回到 0.25 下限；vTarget 用兩端點位移；接受客戶端 interp；SelfAck 入樣本；重連沿用舊 RTT。
7. bot 負載：`tests/persistence/net_bot_load.cpp` 加延遲佇列（無需管理員權限）與攻擊模式；clumsy（WinDivert）需管理員權限，**必須先問使用者**。

## 7. 旗標上線
- `--lag-comp off|probe|shadow|tolerance|rewind`（預設 off）。
- probe：只發 1060/收 59，TickMetrics 輸出 RTT 分佈與 queue 深度，不影響判定。
- shadow：計算 allow，記錄「新規則會改結果」的次數與方向。
- tolerance：產品決定 §9 L2 後才開。

## 8. 風險
| 風險 | 等級 | 處理 |
|---|---|---|
| 技能 0 容忍誤判（R-38） | Medium | 第一階段 |
| 假延遲取得 cap 內收益 | Medium | 承認、以 cap 定界、產品決策；不宣稱可防 |
| 容忍放大搶怪不公平 | Medium | cap、只對移動目標、shadow 量化 |
| 隔牆攻擊（碰撞上線後） | Medium | §3.4 LOS |
| 延遲注入需管理員權限 | Low | bot 內建延遲佇列 |

## 9. 開放產品問題（含建議）
| # | 問題 | 建議 |
|---|---|---|
| L1 | PvP？ | v1 不做；做時另定公平契約 |
| L2 | 是否接受「任何人都可取得的有界額外距離」？數值？ | 接受；技能 extraCap 0.75、普攻 0.5、RTT 夾 300 ms |
| L2b | 量 RTT 動態給，或全員固定 extra？ | 動態（低延遲玩家不被放寬） |
| L3 | Range 拒絕時自動走近？ | 要（客戶端） |
| L4 | 怪物打玩家補償？ | 不要 |
| L5 | 拾取補償？ | 不要 |
| T7 | 攻擊需 LOS？ | 要（碰撞 enforce 時） |

## 10. 工作分配（估算，未實測；r2 上修）
| 工作 | 擁有者 | r1 | r2 |
|---|---|---|---|
| 公式、路徑長速度估計與 reset、`--lag-comp`、shadow | Claude | 2 天 | 2.5 天 |
| probe 狀態機（nonce/session/逾時）、Outbox 起點、TickMetrics | Claude | 1 天 | 1.5 天 |
| LOS 檢查（依碰撞） | Claude | — | 1 天 |
| tests/**（含 delayed-all-Pongs 等） | Claude | 3 天 | 3.5 天 |
| 1060/59 封包、PacketValidation、exact-build feature table | Codex | 1 天 | 1 天 |
| 客戶端回 Pong、自動走近、Range 原因 | Codex | 2 天 | 2 天 |
| **第一階段合計** | | Claude 6／Codex 3 | **Claude 8.5／Codex 3** |
| 第二階段回溯（如需要，含 oracle） | Claude＋Codex | 3 天 | 4 天 |
