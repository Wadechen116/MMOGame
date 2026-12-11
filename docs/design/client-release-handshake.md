# Client release handshake

Every player connection checks its release and exact published build before
registration, sign-in or transfer admission. `Shared/ClientReleaseRules.h` is
the source of the compiled release/build identifiers and capability profile.
The current release is 1, build 1, with Party 2, Motion 1, Portal 1 and Social
player protocol 1. Loot v3 remains disabled by default.

With a Gateway, the order is TLS, successful Gateway route preface, player
Hello, target Map HelloResult, then authentication or transfer. The Gateway
forwards this exchange; the target GameServer checks the version.

| Packet | Body | Encoding |
| --- | --- | --- |
| C2S 44 `ClientHello` | magic, releaseProtocolVersion, clientBuild | Three little-endian u32 values; 12 bytes |
| S2C 1048 `HelloResult` | result, serverReleaseProtocolVersion, requiredClientBuild | u8 followed by two little-endian u32 values; 9 bytes |

Magic is `0x314f4d4d` (bytes `MMO1`). Release/build must be nonzero. Result 0
means both identifiers match; result 1 requires a client update; result 2
means malformed identifiers. A nonzero build above or below the configured
build is a mismatch. The Qt client also checks both identifiers in an Ok
reply; it cannot accept a false Ok naming a different release/build.

Each connection starts with a fresh five-second deadline, including every
transfer reconnect. The server checks expiry both when receiving a frame and
during its periodic pump. The Qt client withholds credentials, transfer claims,
logout and heartbeats until acceptance. A failed handshake closes the
connection without a version fallback.

Legacy Login-first or other pre-Hello gameplay receives bounded Error 426
(`Update required`). Expiry receives 408, duplicate Hello receives 400, and
exceeding the pre-Hello heartbeat budget receives 429. Up to four pre-Hello
heartbeats/256 framed bytes are ignored without acknowledgement. Refusal
replies drain before disconnect, subject to a two-second close bound. Actual
GameServer drain verification currently covers Asio; the legacy adapter has
a locked queue-size accessor and native lifecycle regression coverage.

Configure `--required-client-build N` when publishing build N; zero refuses
startup before opening the database. Build the client with the same manifest
build, then package that executable. `MMOGameQtClient --build-info` prints its
compiled identifiers. `tools/package_qt_client.py` queries the executable and
writes `release.json` plus its hash, so source metadata cannot relabel an old
binary. Updating the server setting does not rebuild or automatically update
clients. Existing clients must install the corresponding published package.

Repository Python probes and the network bot perform the same exchange. The
low-level negative fixtures explicitly omit or alter Hello to test refusals.
Unpinned capability profiles are available only in server test builds; there
is no client Hello bypass flag.

Validation evidence is in `build-reports/client-release-hello-client-result.json`,
`client-release-hello-real-server-result.json`,
`client-release-hello-real-linux-server-result.json` and
`client-release-hello-real-qt-refusal-result.json`. The packaged Qt positive
smoke also checks motion, heartbeat, chat, Party v2 HP and logout persistence.
The TLS portal suite uses protocol fixtures; a new full Registry/Gateway/Map
portal-process run is still pending. This change does not enable PartyAuthority
v15 or sequential/random item and gold allocation.
