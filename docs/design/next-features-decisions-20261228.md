# 設計草案摘要 r2（2026-12-28，依 commit 6804efb）

檔案：`cross-map-party.md`、`dungeon-instances.md`（r2，已依 Codex 審查修訂；尚未放入 docs/）。未改原始碼、未建置、未 commit。

## 修訂紀錄（Revision Log）
| 來源 | 發現 | 處理 |
|---|---|---|
| cross-map-party-review 1 | 過時本地名單授權經濟 | 擊殺交易內 DB 驗證 partyId/generation/membershipEpoch；不符 → solo 結算（cross-map-party §5） |
| cross-map-party-review 2 | ReleasePresence＋Issue 非原子 | Issue 不動 presence；Finalize 組合交易改綁（§6.1） |
| cross-map-party-review 3 | 固定功能表、配號 | 綁 exact-build profile；1059 PartyMemberLocationV4、PartyResult 1042（§7） |
| cross-map-party-review 4 | 聊天授權含重連／世代 | 每次 delivery 授權，鍵含 membershipEpoch（§4.1） |
| dungeon-review B1 | entity 主鍵 | 複合鍵＋持久單調 instance_seq（不重用、耗盡拒絕）（dungeon §2.1、§7.3） |
| dungeon-review B2 | 只存 mapId | WorldLocation 全鏈；先修 RegionOf 四呼叫點（§2.2） |
| dungeon-review B3/B4/B5 | 分配／入場／Closing | 逐步協議、原子入場、Closing fence、單次使用 worker（§3.2、§4.2、§4.3） |
| dungeon-review B6 | Gateway 1024 水位不淘汰 | region slot 池重用＋epoch；實體身分與 slot 脫鉤（§2.3） |
| next-release-opcodes | 號碼重疊；EnterDungeon 是 11 | 全部改用配號表 |
| 藍圖 R-39 | 斷線／傳送立即離隊 | Phase 0 同圖寬限＋P1；登出同寬限；隊長離線仍是隊長（cross-map-party §6.2–6.4） |
| 風險編號 | 與藍圖 R-37～R-40 衝突 | 新提案自 R-41 起 |

## 重要發現（更新）
1. 跨 Map 隊伍資料層（v14/v15 DAL、Bound RPC 208..215）存在但無服務與接線；傳送門／斷線離隊（GameServer.h:8442、:2787、:9110）= R-39。
2. 經濟授權不可來自 PartyMirror；需在擊殺提交交易內確認。
3. 副本：動態 region 不能當實體主鍵；角色無永久 region；Gateway 歷史水位有上限——三者皆須先修身分層（ADR）。

## 需使用者決定（建議，非已核准）
| # | 問題 | 建議 |
|---|---|---|
| P-Q1 | PartyAuthority 放 MMOSocial 或新程序 | MMOSocial |
| P-Q2 | 他圖隊員算掉落 30 s 獨享 | 算（經確認名單） |
| P-Q3 | 他圖隊員分 EXP／金錢 | 不分 |
| P-Q4 | 轉移中收聊天 | Finalize 後重新授權投遞 |
| P-Q5 | 第一階段顯示他圖 HP | 不顯示 |
| P-Q6 | Social 故障退回只發同圖 | 不允許 |
| P-Q7 | 一般登出也 5 分鐘寬限 | 是 |
| P-Q8 | 隊長離線仍是隊長 | 是 |
| P-Q9 | 隊伍無法確認時 | solo 結算 |
| D-Q1..Q8 | 鎖定、次數、離隊送出、擲骰、崩潰退次、一程序一實例、難度、內容 | 見 dungeon §14（Q5 改為「首領已擊殺者不退」） |

## 工作量（粗估，未實測，不作排期承諾）
- 跨 Map 隊伍：Claude 22.5–29 天（r1 16–20）；Codex 5.5 天。
- 副本：Claude 30–36 天（r1 17–20）；Codex 7.5 天。
- 共用一次 schema 18 升級（副本部分含多表 PK 遷移，風險上升）。

## 提案風險列
跨 Map R-41～R-45、副本 R-46～R-51（接在藍圖已登記 R-37～R-40 之後；整合時依 §14.6 實際最後編號調整）。
# 地形碰撞與延遲補償設計摘要 r2（2026-12-28，基準 6804efb）

文件：`terrain-collision.md`、`lag-compensation.md`（r2，依 `resume-20261228/terrain-lag-review.md` 修訂）。只讀原始碼，未建置、未改程式、未 commit。

## 修訂紀錄（Revision Log）
| 審查 | 發現 | 處理 |
|---|---|---|
| T1 | mmomap header 實為 80 B | headerBytes=80＋offset 表＋golden fixture；碰撞開啟時 `--map-size>4096` 拒絕啟動 |
| T1 | 不在 MapData 尾巴加欄位 | 地圖身分用 S2C 1066 MapDescriptorV2；只支援預先打包地圖 |
| T2 | 點檢查／DDA 不是 swept-circle | 定點擴張 AABB 連續掃掠，半寬 0.3125；首接觸＋二段滑動；角落停 |
| T2 | GM 速度上界 | gm::kMaxSpeed=10 → 7.5 格；256 格訪問上限，耗盡拒絕不移動 |
| T2 | 被擋時 credit 扣款 | Plan → Sweep → Commit，扣實際路徑總長；上限仍 speed×0.25 |
| T2 | 舊移動入口 | HandleMove 與 ApplyMotionInputs 同一 AuthoritativeMove；enforce 同時套用 |
| T3 | 放置／A* | 身體整體可站＋連通區 BFS、無解拒入；A* 禁切角、cache key、上限非完整性 |
| L1 | nonce 不防故意延遲 Pong（30→10×300 ms ⇒ EWMA 228.97） | 撤回宣稱；只有硬上限界定收益；cap 視為全員可得 allowance（技能 0.75、普攻 0.5 格；RTT 夾 300 ms） |
| L1 | SelfAck 非可信 RTT | 刪除；只作客戶端遙測 |
| L2 | §1 ≈RTT vs 公式 RTT/2 | 時間線＋公式改用整個 RTT＋相位＋伺服器設定插值 |
| L2 | 無樣本≠今天、0.25 下限 | base（今天值）＋extra；無樣本 extra=0；移除下限 |
| 號 | Ping/Pong | S2C 1060 ServerProbePing、C2S 59 ServerProbePong；H1：1061 MotionReadyV2 在 1066 之後 |

## 待決定事項（建議答案）
| # | 問題 | 建議 |
|---|---|---|
| T1 | Water 可否通行 | 不可 |
| T2 | 飛行怪穿地形 | v1 不行 |
| T3 | 舊客戶端遇 enforce | 強制更新 |
| T4 | /unstuck | 要，60 s，同連通區 |
| T5 | 公式地圖出生點不合法 | 依 mapgen 報告開路或移點 |
| T6 | 身體半寬 0.3125 格 | 接受 |
| T7 | 攻擊需 LOS | 要（enforce 時） |
| L1 | PvP | v1 不做 |
| L2 | 接受有界額外距離（含假延遲者可得）及數值 | 接受；技能 0.75、普攻 0.5 |
| L3–L5 | 自動走近／怪物打人補償／拾取補償 | 要／不要／不要 |
| X1 | Windows 延遲注入 | bot 內建延遲佇列（clumsy 需管理員權限，須先問） |

## 工作量（未實測，不作承諾）
碰撞：Claude 12 天（r1 9）、Codex 7 天（r1 5.5）。延遲補償第一階段：Claude 8.5 天（r1 6）、Codex 3 天。
