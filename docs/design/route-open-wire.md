# Gateway→Map RouteOpen v1

RouteOpen 在同一條持續使用的 mTLS 資料串流上，先確認 Gateway 連到預期 Map node／boot／region／owner epoch，再放行玩家協定 bytes。它不使用每位玩家一條同步 NodeChannel worker，也不改變玩家封包格式。

本文件對照 `Server/Services/RouteOpenCodec.h`、`GatewayTransport` 與 `AsioNetworkManager` 的 gateway ingress。2026-12-08 的 codec、async TLS／preface 與 Map gate 已有 component 證據，Core authority 接線與新模式的原生 Windows／真 PG 整合仍由 root 驗收，不能沿用較早 raw 版本的 Windows 58／Linux 42。codec 沒有憑證、Registry、資料庫、時鐘或背景工作，不把編解碼成功當作目前權威已成立。

## 交換順序與身分

1. Gateway 先取得尚未到期、通過部署 endpoint allowlist 的 Registry route。
2. 建立 mTLS；Gateway 驗 CA 與 Map 的精確 node DNS SAN，Map 驗 CA 與允許的 Gateway node。node 身分來自憑證，不能以 RouteOpen 自述欄位代替。
3. Gateway 產生這次串流專用、非全零的 128-bit nonce，發送恰好 96 bytes 的 RouteOpen request。
4. Map 將 request 的 Gateway node 與憑證身分比對，再與部署者配置的精確 `--gateway-peer NODE@BOOT` pins 比對 Gateway boot。Map node／boot、region／epoch 與目前有效性來自 Core 的 authority snapshot。這些檢查不能由 codec 或 request 的自述完成；每次 admission 不做同步 DB／Registry I/O。
5. Map 僅在合法時回覆 `Ok`，其他可解碼 request 回覆明確拒絕或關閉。所有 reply 都完整回顯原 request binding 與 nonce，不用目前 owner 值改寫拒絕回覆。無法解碼的 request 直接關閉；不為湊齊 reply 而信任非法欄位。Map 在 reply 寫入後再次驗權，成功才發布玩家 session／callbacks；未通過 admission 的連線不產生玩家 connect／receive／disconnect 通知。
6. Gateway 必須驗 Map 憑證身分、成功 status 與 reply 的全部 binding／nonce 與原 request 完全相同。驗證前不向 Map 傳送玩家 bytes，也不向玩家暴露 RouteOpen record。任一失敗關閉，不降級裸 TCP、不重播玩家輸入。
7. 成功後繼續在原 TLS stream 上傳送玩家原始協定 bytes；不可拆下 socket 改成裸 TCP。串流期間仍須處理 route 失效／authority 失效與有界資源清理，RouteOpen 不授予永久權威。

nonce 不作長期識別或資料庫冪等鍵；亂數品質與每次新串流的新 nonce 由呼叫方保證。TLS 0-RTT 不用於 RouteOpen 或玩家資料；不能以重播的先前成功 reply 授權新串流。nonce 與 mTLS 並不替代 Map 端權威檢查，也不證明 Gateway boot 已獲 Registry admission。

Gateway pins 是靜態部署授權，不是 Map 向 Registry 即時驗證 Gateway registration。Gateway 自身的 Registry 控制 worker 仍處理 heartbeat freshness／撤權 fail-stop；Map 不會因一份 admission 更新自動接受新 Gateway boot，也不提供 pins 熱更新。需要獨立 live revocation 查詢時須新增有界、明確的授權機制，不能把現有 pin 說成已實現該能力。

Gateway 的單一 `connectTimeoutMs` 絕對預算涵蓋 TCP connect、TLS handshake、request write 與 reply read；進入下一階段不重設預算。Map TLS 與 preface 共用有界 pending 配額與從 accept 起算的 handshake deadline。Map authority snapshot 沿用成功 Acquire／Renew 原始開始時間與 DB 剩餘租期導出的本機期限，扣除租約安全邊界並受 registration health 截止時間限制；發布 snapshot 不延長既有期限。region recovery／首個 ready proof 與未 fail-stop 也是 ready gate。IO 與 game callback 均再次驗 tuple／期限，停止或失效會關閉舊串流。

成功後仍使用同一 TLS stream。secure 模式 flush 已接受 writes 後，只保證反方向在有界 drain 期限內繼續，沒有透明重現裸 TCP FIN half-close 的所有語意；玩家使用協定 logout 結束 session。外部玩家→Gateway 連線不因 upstream mTLS 而自動加密。明確 `--allow-raw-upstream` 的舊模式不參與本協定，也不能作為 secure 連線失敗時的 fallback。

## 固定 record

所有數字以顯式 little endian 編解碼，沒有 native struct memcpy；record 無可變 payload。版本為 1；未知版本、大小、status、非零保留欄位均拒絕。兩種 record 上限 104 bytes；呼叫方在配置／讀取前使用固定大小，不依不可信 size 欄位配置記憶體。

| Offset | Request（96 bytes） | Reply（104 bytes） |
| --- | --- | --- |
| 0 | 4 bytes magic `MMOR` | 4 bytes magic `MMOA` |
| 4 | u16 version = 1 | u16 version = 1 |
| 6 | u16 record bytes = 96 | u16 record bytes = 104 |
| 8 | 8 bytes reserved = 0 | u16 status |
| 10 | 包含在上列 reserved | 6 bytes reserved = 0 |
| 16 | u64 Gateway node | 原 request Gateway node |
| 24 | u64 Gateway boot | 原 request Gateway boot |
| 32 | u64 Map owner node | 原 request Map owner node |
| 40 | u64 Map owner boot | 原 request Map owner boot |
| 48 | u64 world | 原 request world |
| 56 | u64 map | 原 request map |
| 64 | u64 region | 原 request region |
| 72 | u64 owner epoch | 原 request owner epoch |
| 80 | u64 nonce hi | 原 request nonce hi |
| 88 | u64 nonce lo | 原 request nonce lo |
| 96 | 不存在 | 8 bytes reserved = 0 |

node、boot、world／map／region、owner epoch 都必須非零；兩個 boot 必須在 1..INT64_MAX，與 Registry boot 契約一致。其他 u64 欄位保留完整 uint64 範圍。nonce 的 hi／lo 可個別為零，但不能同時為零。這些是語法限制，不驗 token、ownership 或 heartbeat freshness。

| Status | 值 | 語意 |
| --- | --- | --- |
| Ok | 0 | Map admission 接受此串流；Gateway 仍須驗完整 binding |
| Refused | 1 | 身分／部署授權拒絕 |
| NotOwner | 2 | 此 Map 不持有 request 的 owner binding |
| Unavailable | 3 | 目前無法完成有界 admission，不可放行 |

這些回覆不是 Registry status，也不修改 Registry／route cache；transport 需依自己的 revision-qualified failure 規則處理。拒絕細節不能包含憑證私鑰、玩家內容或 DB conninfo。

## C++ API

`RouteOpenRequest` 含 `gatewayNode`、`gatewayBoot`、`ownerNode`、`ownerBoot`、`ControlRegion region`、`ownerEpoch`、`nonceHi`、`nonceLo`。`RouteOpenReply` 含 `request` 與 `RouteOpenStatus status`，預設為 `Refused`。

`EncodeRouteOpenRequest`／`EncodeRouteOpenReply` 回傳固定 `std::array<uint8_t,96/104>`；非法物件拋 `std::invalid_argument`。`DecodeRouteOpenRequest`／`DecodeRouteOpenReply` 接受 pointer＋精確 size，亦有固定 array overload；失敗不改 output，沒有配置或讀取 record 之外 bytes。對於完整輸入後另外提供的玩家 bytes，codec 會以額外長度拒絕；transport 必須恰好讀取固定 record，將其後 bytes 留給原 TLS stream。

`ValidRouteOpenRequest` 只驗語法；`SameRouteOpenRequest` 比對全部欄位；`MatchesRouteOpenReply(expected,reply)` 同時要求合法 expected／reply、`Ok` 與全部欄位相同。回覆由不受信任連線提供時，即使該 helper 成功仍不構成授權。

## 獨立驗證範圍

`tests/route_open_codec_tests.cpp` 包含明確 golden bytes、LE 與邊界、全部截斷長度、超長／錯型 record、逐一保留欄位、零／越界 boot 與 nonce、未知 status、完整十個 binding 欄位不匹配，以及固定 seed 的大量 record 變異與失敗不改 output 檢查。嚴格 C++17 與 ASan／UBSan 均通過 **20,853 checks**。這些 codec 測試不證明 mTLS、port reuse 防護、Map 實際權威或跨 PC HA。

新增 transport 元件目前另有 Gateway **114 checks**、Map ingress **193 checks** 的代理嚴格／sanitizer 證據，CLI parser／privacy **105 checks**；各自範圍與限制見 [操作文件](gateway-operations.md)。`pg_gateway_tls_process` 才是新 mTLS 模式的真 PG 雙入口遊戲／Map 替換整合目標；截至本次文件更新，root 原生 Windows 與真 PG 新模式結果仍待驗收，不能預填 PASS。
