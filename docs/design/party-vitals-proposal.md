# Party v2 Vitals 協定

2026-12-10：Shared／Core／Qt已接線並完成指定範圍驗收：Qt10/10、Windows Core7/7、v1真TCP八階段與v1／v2打包主程式smoke。證據見`build-reports/vitals-20261210-final-manifest.json`。HP面板已完成；權威Shield、跨Map與分配不屬本批。

## 能力協商

沿用C2S35的固定2-byte版本欄位，以 **Party版本2** 明確表示客戶端接受Vitals；版本1維持既有行為與1041..1045。伺服器不能向只協商v1的連線發1046，因為舊PacketStream會拒絕它，新GameSession也會依版本拒絕。

- 新伺服器接受1／2，Ready回覆該連線實際協商版本。兩者的Ready／Result／Invite／Snapshot／InviteClosed欄位與長度不變；七人上限不變。
- 新客戶端使用顯式設定的版本；完成1046支援後預設2，測試分別固定1／2。沒有隱式400回退或重送登入／角色建立的路徑，舊伺服器不被假設可提供v2。
- 重複交握不重設requestId／快取／membership／限流。已成功協商2的連線收到後續版本1請求時回400、保留版本2；未知版本仍400且保留既有狀態。
- v1對新伺服器仍收到Ready1及既有封包；v2僅在Ready2之後處理1046。現有「未知版本2」測試須改用未支援值3，並新增v1相容／v2／未知版本／禁止降級回歸。

目前正式包預設v2，可用`--party-version 1`顯式指定舊流程；舊v1包備份於`MMOGameQtClient-Windows-before-vitals-20261210.zip`。沒有隱式協商回退。

## S2C1046（packed little-endian）

固定七槽，body **153 bytes**，不含既有6-byte PacketHeader：

| 欄位 | 型別 | bytes |
| --- | --- | ---: |
| partyId | u32 | 4 |
| flags | u8，bit0為Full，其餘0 | 1 |
| count | u8，0..7 | 1 |
| members | PartyMemberVitals[7] | 147 |

每個PartyMemberVitals固定21 bytes：`alias:u32, hp:i32, hpMax:i32, shield:i32, shieldMax:i32, fields:u8`。fields的bit0表示ShieldAvailable，其餘位元固定0；HP始終存在。HP滿足`0 <= hp <= hpMax`及`hpMax > 0`。Shield不可用時兩值皆0且bit0清除，UI顯示未提供；可用時才驗`0 <= shield <= shieldMax`及`shieldMax > 0`。不得把MP當Shield，也不能以不可用時的0宣稱已實作Shield。

使用槽alias必須非零、唯一且為收件者當前隊伍成員；其餘槽全零。有效成員名稱仍只從Snapshot取得，Vitals不改membership。一般更新count為1..7，partyId須符合收件者當前隊伍；Full需恰含所有當前成員並依Snapshot順序。離隊的空Full為partyId0/count0/其餘全零。

flags=0為部分成員狀態更新；Full=1替換該隊伍全部狀態。每次Snapshot後，v2收件者先清掉舊狀態，再收到Full；在Full前不沿用先前隊伍／成員的數字。v1收件者只有Snapshot。

## 權威與發送預算

- 只從當前權威角色資料讀取HP／MaxHP。初期ShieldAvailable固定false，直到真正的權威資源實作。
- 沿用同Map、在線且有效session／characterDbId／lease門檻；包含本人、不受AOI影響。v1也可以是被描述的隊員，但只有v2收件者接收1046。
- 純PartyVitalsCore仍由遊戲執行緒擁有。收集後、排入outbox之前重新核對目前party／member／session，避免離隊、轉圖或alias重用誤投。若改為非同步佇列，必須帶membership／session generation再檢查。
- 純模組的subject使用min250ms／max2000ms及HP變更門檻；max只對dirty狀態補發，不是固定心跳。另有recipient級250ms節流：保留最多七人的dirty最新值到可發時合併，不能每tick清除未發資料。加入／membership變更的Full獨立處理，不把舊隊伍數據帶入新隊伍；Full後重設recipient的delta發送時間，不重設pure subject timers。
- 同一收件者／tick將更新合併為有界七槽封包，不逐條無界排隊。Full與後續delta維持同一TCP串流順序；沒有跨Map一致性承諾。
- 每位收件者每tick最多一個1046，Full優先於同tick的delta；Snapshot→Full在同tick依序入隊，Full之前不發delta。藉recipient級250ms最小間隔，持續delta約每秒最多四次，membership變更另發Full；只有subject級節流時七人交錯可達約28次／秒，不能冒稱四次。
- 每次Snapshot（包括空隊伍、Sync、Delegate、重握及版本升級）獨立標記recipient FullDue。Full失敗保留FullDue重試，不重新OnJoined或改動pureCore membership／subject計時；多個同tick Snapshot只需在最後一個後發一次Full。
- 純模組u32狀態轉wire i32時先驗範圍；一般delta的無效hpMax成員暫不編碼。Full必須完整含目前所有成員，不能用省略成員的部分資料冒充Full；異常值處理須有負向測試。

## 驗收要求

1. v1完全不收到1046；v2未Ready前不得收到；未知版本拒絕不重設既有狀態。
2. 精確長度、所有split、尾槽、重複／陌生alias、錯party、無效fields／flags／HP／Shield。
3. Snapshot→Full→delta；Delegate／join／kick／leave／disconnect／transfer後正確清理，遲到更新不能更新其他隊伍。
4. 七人且遠距AOI外，受傷／治療／死亡／復活／MaxHP改變皆能得到有效狀態；不可用Shield保持未提供。
5. token／更新頻率／queue上限、clock回退與min／max邊界；真server＋兩個GameSession的接收與UI更新。

此提案不包含跨Mapmembership、EXP／金錢／拾取分配，也不將未核實的經典Dekaron面板欄位寫成已驗證事實。
