# 跨 Map 隊伍設計草案

2026-12-10，Codex／Claude memory021、028、024起草。schema14 的獨立 PartyAuthority Core／DAL 已完成驗收；內部 RPC 基礎見 [party-authority-rpc.md](party-authority-rpc.md)。正式 peer 授權 DAL、GameServer 接線、scope3 聊天與新玩家協定仍未完成；目前已交付的同Map隊伍仍維持轉圖離隊。

## 權威與識別

隊伍membership由單一邏輯PartyAuthority擁有，Map僅快取。初期採模組化服務與既有DAL，不把Registry控制平面變成高頻狀態廣播中心；是否與Social部署在同一程序，待服務契約與測試確定。

跨Map的PartyId需持久且全域唯一，不能沿用每個Map程序各自分配的u32。候選為正值i64 DB sequence，耗盡時明確拒絕。此項需要後續玩家協定版本，不能默默改動目前Party v1／v2的u32欄位。

權威資料至少包含：PartyId、leaderCharacterId、有序成員、partyGeneration，以及每位成員的membershipEpoch。角色離隊後再加入同一Party，也必須取得新membershipEpoch，防止舊訊息或授權復活。成員／隊長變更以交易更新generation；過期expectedGeneration的操作拒絕，不能因Map快取自洽就視為最新。

在線session另綁Map node／boot、sessionGeneration、角色lease及presence。傳送門改變presence／session，不改membershipEpoch；目的地入場成功後才能取得新session的收件授權，舊Map不能繼續代表角色投遞。這與目前同Map轉圖離隊的實作不同，必須另有驗收。

權威儲存初期使用PostgreSQL；generation CAS採party row lock或SERIALIZABLE交易，request identity去重與結果同交易保存。重送回既存結果，不重做變更；隔離等級、鎖順序與既有角色／票據交易須在接線前共同檢查，不能只用記憶體快取代替。

## 變更、邀請與傳送

- 建隊、邀請、接受、拒絕、踢人、轉讓與離隊都送權威，攜帶request identity及expectedGeneration；權威以有界、持久的去重契約確保重送不重複變更。
- 邀請以持久CharacterId為對象，名稱只作解析／顯示；精確inviteId與TTL仍必要，舊邀請不得接受替代邀請。
- Map快取只作顯示與節省查詢，不是變更授權。權威不可達或授權過期時回Unavailable，不能在本地先修改membership再補帳。
- 傳送門過渡期間保留隊伍，位置顯示為轉移中；角色的實際目標session完成准入後更新presence。中止／斷線依明訂在線策略處理，不憑舊session繼續發送。
- Finalize的presence更新與transfer-ticket消耗必須同交易提交／回滾，綁新Map node／boot及sessionGeneration。初期要求相關權威資料位於可共用交易的PG後端，提供組合DAL操作；若分離儲存，不能宣稱兩次獨立寫入具有相同原子性，必須另設恢復協定與故障驗收。

## 聊天授權與網路分割

不能採「權威不可達時依舊快取繼續聊天」：MapA保有generation g，MapB隊長已成功踢人並升為g+1時，MapA會將新聊天洩漏給已離隊者。只檢查本地generation無法證明最新。

初期建議保守fail-closed：Social scope3在發佈與實際投遞（含重試／重連）都驗sender／recipient的目前party、partyGeneration、membershipEpoch與sessionGeneration。驗證不可用時停止投遞並保留有界待辦或明確拒絕，不無期限使用快取授權。授權查詢使用權威一致讀，不能以延遲replica當最新membership。

若後續採authority-issued lease降低成本，lease必須綁上述身分及到期時間，sender與每個recipient都須有效；一個仍有效的舊lease也只能界定撤銷延遲，不能證明立即踢人語意。不得把lease freshness當成「總能知道最新generation」。

需要先固定的玩家語意：踢人成功至少禁止其後的新投遞授權。已在踢人交易前獲准並進入網路的訊息可能稍後抵達，不能宣稱能收回。如果要求所有Map在成功回覆前停止新入隊，權威必須等待撤銷ACK／舊lease到期；網路分割時會降低變更可用性。這個界線需寫進測試與UI狀態，不能讓成功回覆掩蓋待撤銷狀態。

持久outbox／inbox的去重鍵要帶membershipEpoch與適當的訊息識別；離隊再加入不能使舊授權訊息重新合法。無法投遞的訊息需有TTL與容量上限，不因長期分割無限累積。

## 狀態與範圍

使用者於2026-12-10確認後續離線語意：當機／斷線保留普通成員資格最多約五分鐘；登出與主動離隊立即離隊；隊長斷線時失去隊長資格，隨機由合格在線隊員接任。全員離線時需明確的待選舉狀態，不授予離線者隊長權限。計時使用持久 DB 時間，不由延遲 sweep 發現時間重新起算；重連、遷移、轉圖票據與選舉需在 DAL 設計中共同保證。這是後續設計要求，尚未改變目前同Map程式或既有 v2 封包。

第一階段跨Map只同步membership／presence／隊伍聊天。HP狀態先維持同Map，外地成員顯示位置與未提供狀態；不得用0顯示為死亡。跨Map HP一致性、隊伍經濟分配與EXP公式另行設計。

既有同MapPartyCore可保留為測試模型，但正式membership只能有一個權威來源；不得在Map與Authority各自維護可寫隊伍、再以「最後寫入」合併。

## 必要故障驗收

1. 雙Map建隊／邀請／轉讓／離隊的併發與重送；generation陳舊拒絕，角色不能同屬兩隊。
2. A分割、B踢人：禁止A依舊cache發出新授權；明確區分Unavailable、待撤銷與已完成。
3. 聊天已發佈後離隊／踢人、離隊再入同Party、重連或alias重用；投遞端重新授權，不投舊session。
4. 傳送Claim／Finalize成功、拒絕與中斷；membership保留，presence與收件授權只有一個目前session。
5. Authority重啟／持久化失敗與Social重啟／重送；pending有界、去重持久、不產生雙隊伍或雙投遞。
6. v1／v2客戶端與新協定的能力隔離；不支援者明確拒絕，不送其無法理解的封包。

上列是尚未實作的驗收要求，不是本輪Party v2 HP面板的已通過證據。
