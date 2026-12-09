# Windows host / WSL2 rehearsal contract

Status: command templates plus a completed NodeChannel boundary probe; the
Registry/PG/Map topology has not been deployed and accepted. This is
one physical PC running two operating-system/network stacks. It is not a
multi-PC, host-loss or database-HA validation. No service, PostgreSQL setting,
firewall rule, system certificate store or port proxy is changed by this document.

## Parameters and identities

Discover the current Windows host address reachable from WSL (`WIN_IP`) and
the guest address reachable from Windows (`WSL_IP`) for each run. Do not bake
in the addresses from an earlier WSL session. Use explicitly allocated,
currently unused nonzero ports and record them in the run manifest:
`PG_PORT`, `REG_PORT`, `MAP_A_PORT`, `MAP_B_PORT`, `GATE_PORT`.
The existing development cluster at 127.0.0.1:55432 is outside this rehearsal.

| Service | Host | Node | Initial boot | World/map/region | Required node DNS SAN |
| --- | --- | ---: | ---: | --- | --- |
| Registry | Windows | 1 | 100 | control plane | node1.mmo.internal |
| Map A | Windows | 2 | 200 | 1/1/1 | node2.mmo.internal |
| Gateway | Windows | 3 | 300 | default 1/1/1; allow 1/2/1 | node3.mmo.internal |
| Map B | WSL | 4 | 400 | 1/2/1 | node4.mmo.internal |

These numeric identities mirror the existing portal harness. `win1-boot` and
`wsl1-boot` are labels, not accepted `--boot-id` values. New boots require new
positive integer IDs and a matching operator admission with the actual current
expected registration epoch. Do not reuse a retired boot or guess an epoch.

NodeChannel constructs the identity as `node<ID>.mmo.internal`. A certificate
containing only `win1.mmo.test` or `wsl1.mmo.test` will fail. Verification uses
the exact DNS SAN, excludes CN fallback and wildcards, and binds the first
authenticated service-frame source boot for the connection. Each leaf should
identify just its own node: a certificate matching two allowed node SANs is
ambiguous and is rejected. Transport endpoints remain numeric IP addresses;
the fixed certificate name is a separate identity and does not need DNS lookup.

Use an owned rehearsal CA and per-node certificates/keys, without adding the
CA to system trust. `TLS_WIN` and `TLS_WSL` below refer to each OS's path to the
same CA and the appropriate leaf files. A Gateway frontend may use a separate
player-facing certificate (`frontend.crt/key`) with a named SAN, for example
`gateway.rehearsal.test`. Qt must verify that exact name with
`--tls-peer-name`; it does not replace node3's inter-node identity.
The rehearsal certificate helper uses a separate `frontend-ca.crt` for this
certificate; Qt trusts that file, while services trust `ca.crt`.
Node leaves used in both directions need the appropriate TLS client/server
purposes, as in the existing fixture certificates; the frontend leaf needs the
server purpose. Keep private keys out of source control and sanitized reports.

## Isolated PostgreSQL prerequisite

Prefer a separate, owned test cluster and database rather than widening the
listener or HBA of the existing development cluster. Its process lifecycle and
configuration belong to Claude's test harness. The proposed cluster binds only
127.0.0.1 and the current `WIN_IP`, on `PG_PORT`, and has a test-only role/database.
For guest access, prefer an exact guest `/32` rule, not a NAT-subnet `/20` grant:

```text
listen_addresses = '127.0.0.1,<WIN_IP>'
port = <PG_PORT>
ssl = on
# owned cluster-local SSL certificate/key paths are supplied by the harness
```

```text
# pg_hba.conf proposal for the separate cluster only
hostssl <TEST_DB> <TEST_ROLE> 127.0.0.1/32 scram-sha-256
hostssl <TEST_DB> <TEST_ROLE> <WSL_IP>/32 scram-sha-256
```

The cluster certificate and libpq trust configuration are separate from the
NodeChannel connection. A verified libpq connection can use a certificate DNS
name together with a numeric routing address, for example:

```text
host=pg.rehearsal.test hostaddr=<WIN_IP> port=<PG_PORT>
dbname=<TEST_DB> user=<TEST_ROLE> sslmode=verify-full sslrootcert=<PG_CA_FILE>
```

Use a matching PG certificate SAN and an OS-correct CA path. Keep the complete
keyword connection string in one argument; do not include a password. Supply
credentials through a private process environment or pgpass file and never
print them. `DB_WIN` and `DB_WSL` below are complete backend URLs beginning with
`postgres:`; they address the same isolated database/schema, with OS-correct
CA paths and routing addresses. WSL requires its own native libpq build.

Existing PG 55432 remains untouched. If its loopback-only state prevents guest
connections, that is a prerequisite failure rather than a reason to fall back
silently to an independent SQLite world. Any actual cluster/configuration
creation and network exposure must be reviewed as the concrete harness action.

## Source-compatible service commands

The following are argument templates, not shell-specific runnable scripts.
`EXE_WIN` means a native Windows executable directory; `EXE_WSL` a native Linux
build. Angle-bracket values are explicit parameters. Paths containing spaces
and each database URL must remain one argument. Service launches below must
be separate owned processes; do not run them as a blocking script sequence.

On Windows, create policies and initial admissions against `DB_WIN` before
starting the corresponding nodes. `mmoctl` uses lowercase roles:

```text
<EXE_WIN>/mmoctl.exe policy --db <DB_WIN> --node 2 --role map --enabled true
<EXE_WIN>/mmoctl.exe admit --db <DB_WIN> --node 2 --boot 200 --grant-id 2 --role map --ttl-ms 60000 --expected-epoch 0
<EXE_WIN>/mmoctl.exe policy --db <DB_WIN> --node 3 --role gateway --enabled true
<EXE_WIN>/mmoctl.exe admit --db <DB_WIN> --node 3 --boot 300 --grant-id 3 --role gateway --ttl-ms 60000 --expected-epoch 0
<EXE_WIN>/mmoctl.exe policy --db <DB_WIN> --node 4 --role map --enabled true
<EXE_WIN>/mmoctl.exe admit --db <DB_WIN> --node 4 --boot 400 --grant-id 4 --role map --ttl-ms 60000 --expected-epoch 0
```

Epoch zero is for the fresh isolated schema only. Run promptly within the
60-second admission window, or deliberately issue a fresh admission according
to the current registration state. Do not blindly repeat the initial commands
after registration has advanced. Service startup must use actual exit/status
results and ready proofs rather than treating an open port as authority.

Registry's `--peer` roles are case-sensitive and capitalized:

```text
<EXE_WIN>/MMORegistry.exe --db <DB_WIN> --listen <WIN_IP> --port <REG_PORT>
  --node-id 1 --boot-id 100 --ca <TLS_WIN>/ca.crt
  --cert <TLS_WIN>/node1.crt --key <TLS_WIN>/node1.key
  --peer 2:Map --peer 3:Gateway --peer 4:Map
  --max-workers 6 --max-requests 4096 --timeout-ms 1000
```

Map A:

```text
<EXE_WIN>/MMOGameServer.exe --db <DB_WIN> --port <MAP_A_PORT>
  --node-id 2 --boot-id 200 --map-id 1 --advertise-ip <WIN_IP>
  --registry <WIN_IP>:<REG_PORT> --registry-node-id 1
  --registry-ca <TLS_WIN>/ca.crt --registry-cert <TLS_WIN>/node2.crt --registry-key <TLS_WIN>/node2.key
  --gateway-ca <TLS_WIN>/ca.crt --gateway-cert <TLS_WIN>/node2.crt --gateway-key <TLS_WIN>/node2.key
  --gateway-peer 3@300 --portals <PORTALS_WIN> --enable-portals --chat-scope aoi
```

Map B:

```text
<EXE_WSL>/MMOGameServer --db <DB_WSL> --port <MAP_B_PORT>
  --node-id 4 --boot-id 400 --map-id 2 --advertise-ip <WSL_IP>
  --registry <WIN_IP>:<REG_PORT> --registry-node-id 1
  --registry-ca <TLS_WSL>/ca.crt --registry-cert <TLS_WSL>/node4.crt --registry-key <TLS_WSL>/node4.key
  --gateway-ca <TLS_WSL>/ca.crt --gateway-cert <TLS_WSL>/node4.crt --gateway-key <TLS_WSL>/node4.key
  --gateway-peer 3@300 --portals <PORTALS_WSL> --enable-portals --chat-scope aoi
```

There is no Map `--listen` flag in the current CLI: the Asio listener binds
IPv4 any-address on `--port`. `--advertise-ip` selects the registered endpoint,
not the bind interface. Do not invent a bind-address switch in launch scripts.
World and region for the current Map CLI are 1 and 1; there is no Map
`--world-id`/`--region-id` switch. Both portal paths refer to the same contents
of `Server/Data/portals_two_maps.txt`, using each OS's filesystem path.

Gateway:

```text
<EXE_WIN>/MMOGateway.exe --listen 127.0.0.1 --port <GATE_PORT> --advertise-ip 127.0.0.1
  --node-id 3 --boot-id 300 --registry <WIN_IP>:<REG_PORT> --registry-node-id 1
  --registry-ca <TLS_WIN>/ca.crt --registry-cert <TLS_WIN>/node3.crt --registry-key <TLS_WIN>/node3.key
  --world-id 1 --map-id 1 --region-id 1
  --allow-upstream 2@<WIN_IP>:<MAP_A_PORT> --allow-upstream 4@<WSL_IP>:<MAP_B_PORT>
  --upstream-ca <TLS_WIN>/ca.crt --upstream-cert <TLS_WIN>/node3.crt --upstream-key <TLS_WIN>/node3.key
  --frontend-cert <TLS_WIN>/frontend.crt --frontend-key <TLS_WIN>/frontend.key
  --route-preface --allow-region 1:1:1 --allow-region 1:2:1 --connect-timeout-ms 5000
```

The local Windows Qt client uses the loopback Gateway frontend; only the
inter-node paths cross the host/guest boundary. Node IDs and endpoint triples
in the allowlist must match the Map ready proof exactly. `--allow-region` alone
does not permit a new upstream address or node. Do not use
`--allow-raw-upstream`: portal capability requires the authenticated TLS path.

```text
MMOGameQtClient.exe --host 127.0.0.1 --port <GATE_PORT>
  --tls --tls-ca <TLS_WIN>/frontend-ca.crt --tls-peer-name gateway.rehearsal.test
  --gateway-world 1 --gateway-map 1 --gateway-region 1
```

## Acceptance boundaries

1. First prove actual host/guest TCP and mTLS connections, with positive and
   wrong-CA/SAN/node/boot rejection controls. Record the real peer addresses.
   Do not change the firewall or system settings to hide an unexplained failure.
2. Map 1 and Map 2 plus the portal pair prove cross-OS routing/transfer, not two
   entries observing the same monster. For that test, use two entry connections
   routed to one authoritative world/map/region, with shared durable entity IDs.
3. Check player-wire and DB-fence oracles for shared HP, death, respawn,
   exactly-one pickup and idempotent kill rewards. Two independent standalone
   worlds cannot satisfy these checks by having superficially equal positions.
4. Restarting Map B is process recovery, not physical host failure. A same-boot
   process restart and an admitted replacement boot are different scenarios;
   explicitly record which is exercised and assert old-epoch writes fail.
5. Do not claim live portal continuity across a dead claimed transfer stream,
   partition tolerance, automatic standby promotion or cross-region replicas
   unless their actual implementation is exercised with a specific oracle.

Owned processes and scratch files must be cleaned after verification. Preserve
sanitized summaries and hashes in `build-reports`; never preserve credentials
or private keys in tracked documentation or source.

## Recorded boundary probe and remaining prerequisites

`tools/node_channel_probe.cpp` is a one-shot fixed request/reply over the real
NodeChannel. Its listener prints a ready record with the bound port, accepts
one connection and exits after the exchange. Both peers check the expected
certificate-derived node, first received boot, fixed message/correlation and
payload. This is not a Registry admission, active-boot attestation or authority
operation. The CLI is:

```text
node_channel_probe listen|connect --address <NUMERIC_IP> --port <PORT>
  --node <NODE> --boot <BOOT> --peer <NODE>@<BOOT>
  --ca <CA_FILE> --cert <CERT_FILE> --key <KEY_FILE> --timeout-ms 3000
```

Port zero is supported for listen only. Connect failure has no ChannelError
object in the current API, so its JSON reports a null error category instead
of guessing from a diagnostic string. Existing channel/listener errors retain
their actual enum. The tool never prints private file contents or argv values.

The loopback parser/transport checks passed 35 cases on Linux and Windows.
Claude separately ran the Windows connector against a WSL listener using fresh
connections for six boundary controls, recorded in
`build-reports/wsl-rehearsal-20261209/results/node-channel-boundary-20261209.json`:

| Control | Observed result |
| --- | --- |
| node3/boot300 to node4/boot400 | Both peers passed with exact identities |
| Connector expects server boot401 | Connector rejected; listener had already replied |
| Connector sends boot301 | Listener rejected; no success reply |
| Connector expects node2 SAN | TLS connection rejected |
| Connector trusts frontend CA | TLS connection rejected |
| Connector uses frontend certificate | Connection rejected |

Owned probe processes were stopped. No PG, Registry or firewall change was part
of that result. A connector-side expected-boot mismatch does not imply mutual
application rejection or Registry attestation.

The current topology needs guest-to-Windows inbound access for Registry 55501
and the isolated PG 55442, limited to the current guest IP and intended process.
Gateway player ingress remains loopback 55521, while Gateway-to-WSL Map traffic
is Windows-initiated outbound; it does not require a new guest-facing Windows
Gateway listener. A read-only survey reported PostgreSQL BLOCK rules. The
Registry/PG and native WSL libpq prerequisites remain pending user decisions;
do not change system settings or silently substitute an independent SQLite
world to claim completion. Rediscover addresses and free ports for each run.

## Source references

- `tools/gateway_main.cpp`: Usage at 128, argument parsing at 169, required
  options/allowlist setup at 222, frontend/route-preface constraints at 232.
- `tools/registry_main.cpp`: Usage at 99; parser and peer roles at 120.
- `tools/mmoctl.cpp`: command parser at 47; exact policy/admit usage at 82.
- `Server/Services/NodeChannel.cpp`: fixed SAN at 25, trust/local identity at 27,
  peer selection at 154, source/boot binding at 224 and 294.
- `Server/Network/AsioNetworkManager.cpp`: IPv4-any bind at 190.
- `Server/main.cpp`: actual Map flags at 212..278.
- `tests/portal_process_smoke.py`: initial admissions and service argument
  construction at 286..321; DB ready-proof checks at 329.
