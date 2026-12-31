# Qt 遊戲用戶端

介面預設為繁體中文（zh-TW），使用 `--language en` 可切換英文。翻譯字庫隨程式內嵌，Windows 優先使用系統的微軟正黑體，不需安裝字型。玩家名稱、聊天內容、物品名稱與自訂 GM 公告保留原文；已知伺服器錯誤訊息以完整字串比對翻譯，未知訊息保留原文。

執行封裝資料夾的 `啟動遊戲.cmd`，輸入伺服器位址、連接埠、帳號、密碼與角色名稱後登入；新帳號先按「建立帳號」。整個資料夾須一起保留。英文介面可使用 `Start-English.cmd`。

WASD／方向鍵依鏡頭方向移動，左鍵點擊地面或按住持續前進；R 切換行走／跑步，右鍵拖曳調整鏡頭角度，滾輪縮放；選取怪物後按空白鍵或雙擊怪物攻擊；E 拾取附近物品，1–4 施放技能。B／I 開背包，P 開隊伍，G 開公會，Enter 輸入聊天，Esc 回到地圖。打字或編輯欄位時不會觸發遊戲快捷鍵。雷達顯示已接收的附近實體，點擊雷達不會移動或攻擊。死亡及轉圖期間停用戰鬥操作。

這是開發測試用戶端；GM 測試伺服器、帳號及連接埠依後端交付說明設定。

## Technical reference

`MMOGameQtClient` uses C++17, Qt 6 Widgets and Qt Network. It builds separately from the server and needs neither MFC nor PostgreSQL libraries. `Client/` remains the legacy regression client.

The client includes account registration/sign-in, saved character selection, a map view, movement, attacks and four class skills, inventory/equipment, guild administration, rankings and chat. WASD/arrows move relative to the camera; click/hold the ground to move. R toggles walk/run, right-drag rotates the camera, and the wheel zooms. Double-click a monster or press Space to attack, E picks up the nearest item, and 1–4 use skills. Select a monster before attacking. Server-side features that are still incomplete, including terrain collision and dungeons, remain incomplete here.

## Gameplay controls

The main HUD shows character HP/MP/EXP and the selected monster's name, level, HP and distance. The combat dock labels the four skills for the current class. Attack is available for a live selected target; pickup is available when an item is within reach. The dock is disabled during death and map handoff. Costs and cooldown decisions remain with the server.

Use **B** or **I** for the bag, **P** for the party, **G** for the guild, **Enter** to focus chat, and **Escape** to return focus to the world. Letter and number shortcuts do not interrupt text entry. The nearby radar shows currently received entities within 18 tiles, centered on the local character. Clicking or double-clicking it does not move or attack.

Death shows an overlay and stops movement and combat input; chat and logout remain available. The **Respawn** button becomes available after a three-second local cooldown and sends an empty `C2S_Respawn` request. It remains disabled while a reply is pending. After five seconds without a reply, the UI permits a manual retry; it does not retry automatically. The server remains authoritative for respawn eligibility and position. An accepted respawn clears stale prediction while preserving the connection's monotonically increasing movement sequence.

`../ClientCore/Motion.h` contains pure C++ movement prediction, acknowledgement replay, remote interpolation and bounded multipart snapshot assembly. `../ClientCore/PacketStream.h` now also owns incremental server framing and validated client frame encoding (1 MiB body / 2 MiB buffered limit), with no Qt dependency. Qt handles sockets, the current session model and UI. Further extraction of the session/transport model into ClientCore is pending. Motion v1 is negotiated after character entry; servers that explicitly decline it with version 0 retain legacy movement. Servers predating capability negotiation must be upgraded with the shared protocol changes. Social v2 is also negotiated, with bounded in-memory delivery deduplication and receipts after chat display. This is not a durable client inbox across restarts. The Map bridge worker/main injection is implemented and tested with two real Map processes, a Social service and PostgreSQL. A standalone Windows Qt recipient has also passed display-once plus durable UI-receipt verification. Maps must enable their complete registered Social configuration; see ../docs/design/social-wire.md.

Rendering currently uses QPainter with procedural terrain and placeholder skeleton figures. A 16 ms repaint timer is independent of the 34 ms movement-input timer; these are scheduling targets, not a measured frame-rate guarantee. Motion v1 predicts self movement using the shared movement rules, replays pending inputs after acknowledgements, smooths small corrections, and snaps large corrections. Remote entities interpolate with a 100 ms buffer and at most 100 ms of extrapolation. Complete keyframes remove monsters outside the current AOI. GPU/RHI rendering, full animation assets and latency/load playtesting are future work.

## Required client release

Before sign-in, account creation, or a map transfer, the client checks its release
and build against the target Map server. Both must match exactly. An update
message shows the required release/build; install that server's current client
package and sign in again. The client does not switch versions or update itself.

`MMOGameQtClient --build-info` prints the identifiers compiled from
`Shared/ClientReleaseRules.h`. The packaging helper queries the executable and
writes `release.json`; it refuses an executable without valid build metadata.
The server's `--required-client-build` must name the published build. Gateway
routing completes before this exchange, and the target Map sends the reply.

## Windows build

The verified local toolkit is Qt 6.5.1 `mingw_64` with its matching MinGW 11.2 compiler. Use one matching compiler/Qt SDK pair. From PowerShell with CMake available:

```powershell
$env:Path = "C:\Qt\Tools\mingw1120_64\bin;C:\Qt\Tools\Ninja;$env:Path"
cmake -S ClientQt -B build-qt-client-mingw -G Ninja `
  -DCMAKE_CXX_COMPILER=C:/Qt/Tools/mingw1120_64/bin/g++.exe `
  -DCMAKE_PREFIX_PATH=C:/Qt/6.5.1/mingw_64 `
  -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build-qt-client-mingw --parallel
python tools/run_qt_tests.py --ctest ctest.exe `
  --openssl "C:/Program Files/Git/mingw64/bin/openssl.exe" `
  --build-dir build-qt-client-mingw --log build-reports/qt-tests.log
python tools/package_qt_client.py --client build-qt-client-mingw/MMOGameQtClient.exe `
  --qt C:/Qt/6.5.1/mingw_64 --output build-reports/QtClient-Windows
```

Run `build-reports/QtClient-Windows/MMOGameQtClient.exe`, enter the server address/port and account/character fields, and choose **Create account** or **Sign in**. The entire package directory must stay together. `qt.conf` selects the packaged platform plugins; Windows fonts are loaded from the system rather than redistributed. The packaging helper targets this MinGW Widgets configuration; other Qt modules/toolkits need their own matching deployment dependencies.

The Qt SDK's local `windeployqt` classified its MinGW platform plugins as debug and failed release selection. The packaging helper explicitly copies the matching Widgets/Network DLLs, compiler runtime, Windows/offscreen platform plugins and the Schannel TLS plugin and records SHA256 hashes. It does not modify the installed SDK.

The test runner generates fresh RSA TLS fixtures for each run and removes their
keys afterward. It writes only public certificate metadata beside the test log.
TLS and portal suites fail immediately when supplied certificates are outside
their validity period. Use a local OpenSSL executable and the matching CTest;
the example above uses the existing Git installation's OpenSSL.

The owned real-server smoke test starts a private SQLite server, launches the bundled client offscreen with Qt removed from PATH, verifies login/chat/heartbeat/logout persistence, and saves a PNG. `--require-motion` additionally prepares one nearby monster offline and requires a real snapshot, acknowledged movement and an action result:

```powershell
python tests/qt_client_smoke.py --server build-asio-win/Debug/MMOGameServer.exe `
  --client build-reports/QtClient-Windows/MMOGameQtClient.exe --require-motion `
  --render build-reports/qt-client-windows-game.png
```

Add `--relay-rtt-ms 100 --relay-jitter-ms 15` to run the same smoke through
`tests/wan_tcp_relay.py`. The relay delays ordered TCP read chunks in both
directions; it does not emulate packet loss or a real WAN. The smoke owns the
relay, server and private database and checks logout persistence after the
client exits. This direct-server smoke does not exercise Gateway TLS.

`S2C_ItemLeave` (1040, one nonzero `uint32_t itemEntityId`) removes a ground
item from the visible world without changing inventory. A later ItemDrop may
make that item visible again. The Qt handler rejects incorrect lengths and
zero IDs; repeated leaves are harmless.

## Optional snapshot timing

`--adaptive-interpolation` enables an experimental remote-entity presentation
policy. The default remains fixed 100ms. The option survives the login form and
portal re-authentication. For an owned real-server check, add the same option to
`tests/qt_client_smoke.py --require-motion`; the opt-in smoke requires learned
cadence before reporting success.

Only complete snapshots containing accepted remote metadata provide timing
samples. The client estimates cadence because Motion v1 supplies tick rate but
does not send snapshot interval. Empty or long sparse gaps break the sampling
pair. A bounded 64-sample jitter window selects the delay, capped at 250ms;
that cap does not bound network or end-to-end latency. Increasing delay can
briefly pause the monotonic presentation clock. Replay diagnostics show both
latency/error tradeoffs, so the policy remains opt-in. Details are in
`docs/design/snapshot-timing.md`.

## Same-map parties

The Party tab (shortcut P) supports creating a solo party, inviting an online
player, accepting or declining an invitation, leaving, kicking a member and
delegating leadership. A party holds up to seven members. Select the Party
chat channel or prefix a message with `;`. Membership comes from server
snapshots; an operation result cannot replace the current member list.
This stage keeps parties on one map and leaves the party on transfer.

Every member can select a visible, living party member in the list and choose
Follow selected, independently of the leader and other followers. Following
uses normal movement inputs and waits about 1.5 units from the target; it
resumes when the target moves away. Stop following cancels it. Manual movement,
attack or skill, death, leaving the party or view, transfer and logout also
cancel it; the Party panel shows the reason. It does not follow through portals
or locate members outside the current view.

Party v2 adds authoritative member HP/MaxHP (including yourself). Every roster
snapshot clears old values and waits for a complete state before applying
partial updates. Shield is shown as Not provided while the server has no
authoritative Shield resource. Use `--party-version 1` explicitly for a v1
server; that version has no party HP display. The default is version 2, and
there is no implicit fallback on error 400. A version 1 connection must never
receive the new Vitals event.

Party v3 adds an optional loot-mode state and leader-only selector. It is a
test foundation: the server must explicitly enable it, and ordinary builds
keep the client default at v2 with these controls hidden. Use
`--party-version 3` only against a matching enabled test server. The mode shown
comes from the server; sending a request or receiving a successful operation
result does not invent a new mode. A roster change clears the mode until its
matching state arrives. V1/v2 packet layouts are unchanged, with no automatic
version downgrade. Applying the selected item owner and money split to both
world stores remains separate work; these UI tests do not prove loot allocation.

`qt_client_party` exercises the panel and session state with a test server.
For two real `GameSession` instances against an isolated, matching game server,
configure the Qt build with:

```powershell
cmake -S ClientQt -B build-qt-client-mingw `
  -DMMO_ENABLE_QT_PARTY_PROCESS_TESTS=ON `
  -DMMO_QT_PARTY_SERVER_EXE=C:/Users/user/swork/MMOGame/build-asio-win/Debug/MMOGameServer.exe
cmake --build build-qt-client-mingw --parallel 3
ctest --test-dir build-qt-client-mingw -R '^qt_client_party_process$' --output-on-failure
```

Use the CMake executable and generator from the existing Qt build. The Python
fixture owns its SQLite database, child process and dynamic loopback port.
It checks invitation, membership, delegation, party chat and leaving, then
requires exactly two accounts and characters in its database. Without a
configured server executable it reports an explicit skip (exit 77). This test
does not establish cross-map parties or manual GUI play.

## TLS connection profile

TLS is optional for endpoints that actually terminate player TLS. Launch with:

```powershell
MMOGameQtClient.exe --host gateway.example --port 9443 --tls `
  --tls-ca CA.pem --tls-peer-name gateway.example
```

Both the PEM CA file and expected certificate name are required with `--tls`. The non-secret profile survives the login form rebuilding its request. The client verifies the peer and requires TLS 1.2 or later. Gateway frontend TLS is implemented; its player-facing server authentication is separate from Gateway-to-Map mutual TLS. TLS-only fixed-route endpoints report connected and allow login/game packets after encryption completes.

For a Gateway configured with route prefaces, also supply all three positive destination fields:

```powershell
MMOGameQtClient.exe --host gateway.example --port 9443 --tls `
  --tls-ca CA.pem --tls-peer-name gateway.example `
  --gateway-world 1 --gateway-map 2 --gateway-region 1
```

World and region IDs must be at most `INT64_MAX`; map IDs must be at most 65535. Partial, zero or out-of-range destinations are rejected before TCP connection. The Gateway must permit the destination in its operator allowlist. The two-map sample uses region 1 on both maps. `Shared/RoutePrefaceCodec.h` defines the credential-free 32-byte `MMRG` selection and 12-byte `MMRR` result shared by Qt and Gateway. The client sends the selection inside verified TLS and waits for route `Ok` before reporting connected, starting heartbeats or sending login/game packets. The Gateway returns `Ok` only after upstream mutual TLS and exact RouteOpen approval. Normal sign-in does not automatically retry failed routes; no profile falls back to plaintext.

TCP connection, TLS handshake and the optional route response share one five-second network setup deadline; loading the local CA file is synchronous and precedes that deadline. Omitting all three destination options preserves the existing fixed-route profile, including explicit plaintext endpoints.

Secure TLS-plus-route-preface profiles automatically send `C2S_PortalCapabilities` version 1 after successful account login and before character selection. On a valid in-game `MapTransfer`, the client retains the original Gateway host, port, CA and peer name, reconnects to that same Gateway with the target destination, then performs Claim and Finalize without resending account credentials. Target `Complete` must arrive first, followed by `CharacterCreated` and the normal world-entry sequence; the target session may have a different player identifier. Early world packets or mismatched results close the transition instead of entering twice.

Transfer tickets live only in a fixed in-memory buffer and are wiped on success, failure, logout, destruction or expiry; transient application buffers are also wiped where owned. This does not promise erasure of every Qt SSL or operating-system copy. A single random attempt and the original deadline govern the entire transition, bounded by the shorter of 30 seconds and the ticket's remaining lifetime. Claim/Finalize `RetryLater` replays use the same socket and attempt with 500–2000 ms backoff; only a valid Gateway route-cache miss before any Claim permits a bounded reconnect. Once Claim has been sent, a broken stream or a refused Finalize returns to normal sign-in, preserving the destination and clearing the UI password. It never replays a possibly claimed ticket on a new socket or silently resends a password.

The Windows bundle includes the matching Schannel TLS plugin and selects it before constructing SSL objects. Schannel also uses Windows system trust: supplying a CA bundle does **not** make it an exclusive certificate pin. No client certificate authentication is implied. The CA file is bounded to 1 MiB; private keys and login passwords are not part of the transport profile.

`qt_client_tls_profiles` uses actual loopback TLS sockets and `WireClient`. Set `MMO_QT_TLS_FIXTURE_DIR` to an owned test directory containing `ca.crt`, `node1.crt`, `node1.key` (RSA), and an unrelated `untrusted-ca.crt`; the leaf name is `node1.mmo.internal`. These certificates are never installed into system trust. Without a fixture directory this optional integration test reports an explicit skip. Deployment validation must provide the fixtures and require zero skips. The isolated feasibility probe under ignored build reports is separate evidence, not the production client test.

The Windows Qt suite passed 7/7 tests in 49.48 seconds. Its real TLS/preface fixture suite passed 32 cases, portal transfer suite 18 cases, and portal UI suite 3 cases, all with zero failures, errors or skips. Coverage includes fragmented/coalesced results, peer and destination rejection, deadlines, same-stream retries, cancellation of stale retry timers, duplicate/late packets, fresh target counters, password-free target admission and normal sign-in fallback. The shared route codec and pure client transfer state also have standalone tests.

The real PostgreSQL portal process test passed 1/1 in 10.78 seconds (CTest total 10.79 seconds), using Registry, two Maps, a TLS Gateway and Qt; the target Map 2 screenshot was checked. The 273 source files tracked for that validation had unchanged hashes before and after the test. This establishes the automatic Claim/Finalize path in a single-host offscreen run. WAN behavior, high availability and manual GUI play have not been validated by that run.

## Linux and macOS

Portable build files are provided. Linux/macOS Qt application builds and GUI operation have not been verified. Per the user's direction, Windows is completed first and Linux verification is deferred. Once a platform has Qt 6 Widgets/Network (and Qt Test for tests):

```sh
cmake -S ClientQt -B build-qt-client -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build-qt-client --parallel
ctest --test-dir build-qt-client --output-on-failure
```

The root server build can optionally add the client with `-DMMO_BUILD_QT_CLIENT=ON`. The default remains OFF so headless server builds do not require Qt.

## Cross-map Social integration test

The root build can opt into the real PostgreSQL/Qt process test without linking Qt into the server. Enable `MMO_ENABLE_SOCIAL_PROCESS_TESTS=ON`, set `MMO_QT_CLIENT_TEST_EXE` to the packaged executable, and configure the existing private PostgreSQL test environment. `pg_social_qt_process` owns Registry, Social and two Map children on dynamic local ports and an isolated schema. It tests whisper/reconnect/guild delivery, then starts QtCourier on the second map and sends UTF-8 chat from the first. The test only creates the smoke release file after PostgreSQL proves the Qt UI receipt was committed. No test-side Ack substitutes for the Qt receipt. The PNG is saved as `qt-social-cross-map.png` in the root build directory.

The `--require-social` and `--smoke-release-file` command-line options are test controls and do not affect the normal GUI login flow.

## GM 介面流程測試（選用）

`qt_client_gm_process` 使用獨立 SQLite 資料、動態本機連接埠與兩個真正的 Qt 視窗，從聊天欄輸入 GM 指令並檢查系統回覆、一般帳號拒絕與不廣播。金錢未包含在現行用戶端封包中，因此金錢結果由測試自己的資料庫在登出／重新登入後檢查，不能當作畫面金錢數字驗證。

提供同一固定版本的 GM 伺服器與 gmctl，再重新 configure Qt build：

```powershell
cmake -S ClientQt -B build-qt-client-mingw `
  -DMMO_QT_GM_SERVER_EXE=C:/path/to/MMOGameServer.exe `
  -DMMO_QT_GMCTL_EXE=C:/path/to/gmctl.exe
cmake --build build-qt-client-mingw --target qt_gm_process_tests
ctest --test-dir build-qt-client-mingw -R '^qt_client_gm_process$' --output-on-failure
```

沿用原 Qt build 的 compiler、generator 與 Python 設定；執行環境須能找到伺服器所需的 DLL。伺服器必須支援 `--gm-commands`、`--bind 127.0.0.1` 與對應 GM 擴充。未配置執行檔時不註冊此選用測試；明確啟用但缺設定時回報 skip，已提供的執行檔或流程出錯時測試失敗。測試會停止自有子程序，成功後清除自有暫存資料，失敗時保留證據於 build-reports。

## 傷害數字（Build 2 開發版）

新的 `S2C_HitEvent` 明確區分玩家與怪物：怪物傷害顯示紅字於頭上，玩家傷害顯示灰字於身旁，涵蓋自己與可見的其他玩家。暴擊較大且加粗，文字在 900ms 內上浮淡出；零傷害不顯示。最多同時保留 128 個標籤、每個目標 4 個，以不同高度疊放。這些效果只呈現伺服器提供的事件，不從 HP 差值猜測傷害，也不修改 HP。

Build 1 的 framing 不接受新 opcode，故須搭配精確 Hello Build 2 與已實作事件發送的伺服器。已交付的 r2／Build 1 包保持不變；Build 2 目前是獨立開發／fixture 驗證範圍，實際伺服器事件發送與容量驗證另行記錄。換圖、斷線及玩家離開視野會清除相關標籤，怪物擊殺標籤可保留到短 TTL 結束。

怪物身長使用共用的地圖格數設定：史萊姆 2、哥布林 3、骷髏 3、獸人 4、惡魔 5、巨龍 8、首領 10。Build 2 的暫用怪物圖形、選取範圍、生命條與傷害文字位置會按此尺寸縮放；伺服器的攻擊射程仍由權威資料計算，前端尺寸不會授予命中。怪物攻擊規則為中心前方 120 度且距離不超過半個身長，須等伺服器完成整合才能宣稱實際多人命中流程已驗收。

The angled QPainter scene is a 2.5D presentation with original figures, not a full 3D model/animation engine. Running uses the existing server speed ceiling; walking is slower. Camera controls never send movement by themselves.

`--interpolate-remote-facing` separately opts into remote-player visual facing
interpolation on the same complete Motion v1 snapshot timeline as position.
It derives cardinal facing from accepted displacement, holds facing while idle,
and never treats it as authoritative aim or combat state. Local-player facing,
legacy movement and the default rendering path keep their existing behavior.
Position and facing both snap on relocation or a snapshot gap above 2000 ms;
leave/re-entry, respawn, map/connection changes and missing keyframe actors retire
the optional history. This is presentation only and adds no wire capability.


The optional `MMO_BUILD_PARTY_ROSTER_PANEL_V2=ON` CMake target builds a standalone
next-profile roster component and its fake-data tests. It does not replace or
activate the legacy GameWindow party UI, negotiate a capability, assign an opcode
or send requests. The roster codec's inner version2 is a separate concept from
legacy party-version2 and any future paired profile.

The component copies typed Core state; it shows stored leader identity even
while offline, preserves stable character selections, greys unavailable cached
rows and leaves HP unknown for offline/stale bindings. Grace0 only shows waiting
for sync. Mutating controls use Core-computed permissions; read-only Refresh
separately uses CanQuery so a ready unavailable/NoParty view can recover. Every
signal is a rendered-copy intent: the host must revalidate current Core, profile
and binding before dispatch. Sync uses current paired readiness/CanQuery and
BeginQuery's single-pending/ID/deadline gate, without requiring Usable or equating
the unavailable control serial with the old cached roster serial. Management
requires Usable, the current roster tuple/permissions and exact current target
identity. Invite/Loot signals only ask the host to open dialogs.
