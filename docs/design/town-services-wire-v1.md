# DevelopmentTownV1：城鎮服務共用 body codec

狀態：Root 認領的離線 codec／profile 契約，protocol **1**、client build **5**，只有明確選擇 `TownFeatureProfile::Profile::DevelopmentTownV1` 才准入額外語法。預設關閉，不繼承 build 3 RTT、build 4 Dungeon 或 Party 功能。`TownServicesWire.h`、`TownFeatureProfile.h` 不改動舊 packed structs、`MAX_EQUIP_SLOTS=6`、既有 opcode 或 C2S55 的 known mask。

只有下列已實作 body 可准入。C2S85–95 與 S2C1108–1114 保留但全部拒絕，沒有空殼 codec。外層仍用既有 PacketHeader；表列大小**只計 body**。每個 body 的 byte 0 是版本 `01`；後續整數皆明確 little-endian、float 為 IEEE-754 binary32，讀寫支援不對齊指標。

## Caller 必須保留的權威

`LocalEnabled` 只選語法；`SessionAccepted` 必須使用實際成功 Hello 記錄的 protocol/build，不能使用 client 自報值。兩者都不等於授權。整合者另外維護已接收 capabilities、角色與 active-world、NPC map／距離／存活／服務權限、對話 context、request 去重、revision 單調性、交易與發布順序。換圖、死亡、斷線、NPC 關閉或退役時使 context 失效。不可只憑 body 中的 requestId／contextId 判定身份。

新 profile 只保留以下額外語法；既有 baseline body 是否繼承仍需整合者的明確 reviewed table。伺服器持久化成功後才發出成功結果；所有金額／物品 metadata 來自伺服器 catalog，C2S 不包含價格。

## ID、文字與數值

- requestId、contextId 與 revision 是非零 `u64`；維持重送語意與去重是 caller 的工作。
- NPC id 與 map id 為 `u32`，有效域 1–65535。
- NPC x/y：有限 `f32`、`0 <= coordinate < 65536`；負零拒絕，以保留唯一零值編碼。NPC facing：`u16` 0–359 度；radius：有限 `f32` 1–8。這與當前 NpcRegistry 的資料域對齊；UI 半徑是提示，不取代伺服器距離判定。
- `Text33`：最多 **32 個 printable ASCII bytes** 加 NUL，NUL 後所有 bytes 必須為 0；不接受控制字元、未終止文字或 UTF-8 多位元字元。這是 v1 的明確限制，並不宣稱支援繁體中文 wire 名稱。32 字元的既有 NpcRegistry 名稱可以完整表達。
- Currency：Gold=0、Points=1；各餘額／價格上限 `INT64_MAX`。quantity 1–1,000,000，inventory slot 0–49。伺服器仍必須檢查乘價溢位與 catalog stack limit。
- 服務 mask：Shop=1、Enhance=2、Socket=4、Mount=8、Teleport=16、Warehouse=32；0 與未知 bit 拒絕。Shop bit 必須對應非零 shopTableId；沒有 Shop bit 則 table 必須為 0。Mask 只描述服務，不啟用保留的請求。
- Server-local `NpcKind` 是單值 discriminant，**不能 raw-cast 成 mask**。`ServicesFromNpcKind()` 明確映射 kind1..4→Shop，5→Enhance，6→Socket，7→Mount，8→Teleport，9→Warehouse，其他→0。NPC 商店 table id 由 caller 的 catalog 提供，不能從 NPC id 推導。
- 新 class id4 為 Sniper；舊0..3不變。WeaponClass0..13、ItemType0..20 由 Shared/TownItemRules 驗證。Offer 的 hands 從武器子類唯一推導，classMask 必須符合該 metadata；不允許把槍類 metadata 標成 Archer。

## Capabilities

C2S80 body：`version:u8 features:u32`，共5B。已知 bits：NPC=1、Shop=2、Wallet=4、Equipment=8、Sniper=16，mask 0x1f；宣告必須非零且不能含未知 bit。`HasFeature` 只查詢一個已定義 bit。能力宣告不授予 NPC／交易／角色權限。

## 請求

| Opcode | C++型別 | body大小 | version 後依序欄位 |
| --- | --- | --- | --- |
| 81 | `Interact` | 13 | requestId:u64, npcId:u32 |
| 82 | `CloseRequest` | 21 | requestId:u64, npcId:u32, contextId:u64 |
| 83 | `Buy` | 30 | requestId:u64, npcId:u32, contextId:u64, itemId:u32, quantity:u32, currency:u8 |
| 84 | `Sell` | 35 | requestId:u64, npcId:u32, contextId:u64, inventorySlot:u8, expectedInstanceUid:u64, quantity:u32, currency:u8 |

Buy 的 itemId 必須屬於 active NPC 的已發佈 offer；Sell 的 expectedInstanceUid 必須匹配當前 inventory slot，不能拿過期 UI 的 slot index 賣掉已被換入的新物品。Sell.currency 僅是 client 預期結算幣別，adapter 必須與 server catalog 的實際售出幣別核對，不符即拒絕；當前 ShopService::Sell 無 currency 參數、只將收入加入 wallet.gold，TxResult.currency 預設 Gold；handler 現階段必須拒絕 requested currency != Gold，UI OwnedItem.currencies 應為1，直到 owner 明確擴充 points sell。此 byte 保留未來協定相容性，不能把 requested currency 改為結算權威。價格、背包、職業／等級及扣款權威仍在 server。

## 發佈

| Opcode | C++型別 | body大小 | version 後依序欄位 |
| --- | --- | --- | --- |
| 1100 | `NpcSpawn` | 64 | npcId:u32, mapId:u32, x:f32, y:f32, services:u32, shopTableId:u32, name:Text33, facing:u16, radius:f32 |
| 1101 | `NpcDespawn` | 5 | npcId:u32 |
| 1102 | `DialogOpen` | 29 | requestId:u64, npcId:u32, contextId:u64, services:u32, shopTableId:u32 |
| 1103 | `DialogClose` | 14 | npcId:u32, contextId:u64, reason:u8 |
| 1104 | `ShopList` | 22+66N | npcId:u32, contextId:u64, revision:u64, count:u8, offers[N] |
| 1105 | `ServiceResult` | 98 | 下節 |
| 1106 | `Wallet` | 25 | revision:u64, gold:u64, points:u64 |
| 1107 | `Equipment` | 849 | revision:u64, itemInstances[20] |

`NpcSpawn` 中 name 從 offset25 到57，facing offset58，radius offset60；沒有偷用舊 packed enum 或 `sizeof(ItemInstance)`。CloseReason：1 PlayerClosed、2 OutOfRange、3 WorldChanged、4 Dead、5 Disconnected、6 Replaced、7 Unavailable。

### Offer（66B）

`itemId:u32 name:Text33 itemType:u8 weaponClass:u8 requiredLevel:u16 classMask:u32 quantityLimit:u32 goldPrice:u64 pointPrice:u64 currencies:u8`。

ShopList 的 count 可0，最多64，總長最多4246B。itemId 不可重複，metadata 必須合法；未知類型、職業 mask、武器手數／職業不一致都拒絕。currencies 為非零 known mask：bit0=gold、bit1=points，未知 bit 拒絕；未啟用幣別的價格必須0。已啟用且價格0明確表示該幣別免費，因此能區別免費與不售。是否准買由 server catalog／權限決定。

### ItemInstance（42B）

`instanceUid:u64 itemId:u32 quantity:u32 enhance:u8 socketCount:u8 gems[4]:u32 expiresAt:u64`。

Empty instance 必須每一欄皆0；非空 instance 依 TownItemRules 驗證 UID／item／quantity、+0..12、0..4孔、未開孔 gem 為0、expiresAt不超signed64。Equipment 為17個有效槽加3個空保留槽，非空 equipment quantity 必須1、UID不可重複；slot和class/item metadata的匹配由額外 catalog 驗證，不能從 instance 猜 subtype。既有 legacy slot mapping 不能直接照 index 搬移。

### ServiceResult（98B）

`requestId:u64 npcId:u32 contextId:u64 operation:u8 code:u8 inventoryRevision:u64 walletRevision:u64 gold:u64 points:u64 inventorySlot:u8 item:ItemInstance`。

Operation：Buy=1、Sell=2。ResultCode：Ok=0、InvalidRequest=1、OutOfRange=2、Unavailable=3、InsufficientGold=4、InsufficientPoints=5、InventoryFull=6、Forbidden=7、Cooldown=8、Conflict=9、Stale=10、NotFound=11、LimitExceeded=12。

- 成功：兩個 revision 均非零，slot0..49，合法餘額與 ItemInstance；Buy 不能回空 item，Sell 可回空 item 表示該槽已賣完。這個原子回覆讓 client 同時套用 wallet 與單一 inventory slot 的已提交結果。
- 失敗：revision、gold、points、item 所有欄必須全0，slot必須255；只能顯示錯誤，不能把拒絕的回覆當成扣款／給物。恢復／校正使用另外的 authoritative snapshot，不覆載失敗欄位。
- Client 必須先匹配 pending request、active NPC context 及 revision，才套用成功 delta。Codec本身不建立此狀態機，也不替server提交交易。

## API 與失敗原子性

固定 body 使用 `TownServicesWire::Body<N>` 與具名 aliases（例如 `NpcSpawnBody`），`Encode(value, body)`／`Decode(data,size,value)` 以型別選擇 overload；ShopList 使用 `std::vector<uint8_t>`。任一 encode/decode 失敗都保留原 output，不清成可能被誤認有效的0值。所有 fixed bodies exact-size，ShopList exact-count，截短、尾隨、未知version、未知enum／bits、NaN/Inf都拒絕。

## Golden bytes

- Capabilities 全部features：`01 1f 00 00 00`。
- Interact request `0x0102030405060708`、npc `0x3344`：`01 08 07 06 05 04 03 02 01 44 33 00 00`。
- NpcSpawn npc3001/map3/x440/y460/servicesShop/table7 前25B：`01 b9 0b 00 00 03 00 00 00 00 00 dc 43 00 00 e6 43 01 00 00 00 07 00 00 00`；name欄後 facing359為 `67 01`，radius8為 `00 00 00 41`。

測試位於 `tests/town_services_wire_tests.cpp`，檢查已知 body/golden、所有 fixed truncations、unaligned decode、逐byte canonical mutations、out-unchanged、ShopList0/64/65／duplicates、wallet／instance bounds、NpcRegistry domains與每個profile方向／opcode／size門檻。這是離線 codec 測試，不是 server host／DB／real TCP 或 NPC UI 驗收。

Qt keyword 相容性：`Equipment.entries` 是20格 snapshot 儲存欄位，避免 Qt `slots` 巨集碰撞；僅 C++ member 名稱調整，wire layout 與849B長度不變。離線測試從第一個 include 起保持 Qt-style `slots` 巨集啟用，header 不使用 `#undef slots`。
