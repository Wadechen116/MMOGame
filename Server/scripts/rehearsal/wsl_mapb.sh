#!/usr/bin/env bash
# Windows host + WSL2 two-node REHEARSAL (single physical PC). This is NOT a multi-PC or HA test.
# Starts / stops Map server B (world 1, map 2, region 1) inside WSL2.
#
# Usage:
#   wsl_mapb.sh start --server PATH --host-ip WIN_IP --pg-port 55442 --pg-db mmo_rehearsal --pg-user mmo_rh \
#                     --pg-ca PG_CA_FILE --pwfile PATH --port MAP_B_PORT --reg-port REG_PORT --tls-dir TLS_WSL \
#                     --portals FILE [--extra "ARGS..."]
# Exact contract: docs/design/windows-wsl-rehearsal.md (Map B = node 4, boot 400, map 2; Registry node 1;
# Gateway peer 3@300; service certs ca.crt/node4.crt/node4.key in TLS_WSL; PG verify-full via pg.rehearsal.test).
#   wsl_mapb.sh stop
#
# The WSL IP changes on every WSL restart, so it is never hard-coded: it is read from eth0 at start
# and passed as --advertise-ip. The PG password is read from --pwfile into PGPASSWORD for the child
# process only. It is never echoed, logged or put on the command line (libpq reads PGPASSWORD).
set -euo pipefail

STATE_DIR="${MMO_REHEARSAL_DIR:-/tmp/claude-1000/s/676838778499/scratchpad/rehearsal}"
PID_FILE="$STATE_DIR/mapb.pid"
LOG_FILE="$STATE_DIR/mapb.log"

cmd="${1:-}"; shift || true

if [[ "$cmd" == "stop" ]]; then
    if [[ -f "$PID_FILE" ]]; then
        pid=$(cat "$PID_FILE")
        if kill -0 "$pid" 2>/dev/null; then
            kill "$pid"
            for _ in $(seq 1 50); do kill -0 "$pid" 2>/dev/null || break; sleep 0.1; done
            kill -0 "$pid" 2>/dev/null && { echo "mapb: still running after 5 s; leaving pid $pid" >&2; exit 1; }
        fi
        rm -f "$PID_FILE"
    fi
    echo "mapb: stopped"
    exit 0
fi

[[ "$cmd" == "start" ]] || { echo "usage: $0 start|stop ..." >&2; exit 2; }

server="" hostip="" pgport="55442" pgdb="mmo_rehearsal" pguser="mmo_rh" pgca="" pwfile="" port="" regport="" tlsdir="" portals="" extra=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --server) server="$2"; shift 2;;
        --host-ip) hostip="$2"; shift 2;;
        --pg-port) pgport="$2"; shift 2;;
        --pg-db) pgdb="$2"; shift 2;;
        --pg-user) pguser="$2"; shift 2;;
        --pwfile) pwfile="$2"; shift 2;;
        --pg-ca) pgca="$2"; shift 2;;
        --reg-port) regport="$2"; shift 2;;
        --tls-dir) tlsdir="$2"; shift 2;;
        --port) port="$2"; shift 2;;
        --portals) portals="$2"; shift 2;;
        --extra) extra="$2"; shift 2;;
        *) echo "mapb: unknown argument" >&2; exit 2;;
    esac
done
for v in server hostip pgdb pguser pgca pwfile port regport tlsdir portals; do
    [[ -n "${!v}" ]] || { echo "mapb: missing value for ${v} (see usage)" >&2; exit 2; }
done
for f in "$pgca" "$tlsdir/ca.crt" "$tlsdir/node4.crt" "$tlsdir/node4.key" "$portals"; do
    [[ -r "$f" ]] || { echo "mapb: required file not readable: $(basename "$f")" >&2; exit 2; }
done
[[ "$port" != "19001" ]] || { echo "mapb: port 19001 is reserved (uncoordinated)" >&2; exit 2; }
[[ -x "$server" ]] || { echo "mapb: server binary not executable" >&2; exit 2; }
[[ -r "$pwfile" ]] || { echo "mapb: pwfile not readable" >&2; exit 2; }

mkdir -p "$STATE_DIR"
if [[ -f "$PID_FILE" ]] && kill -0 "$(cat "$PID_FILE")" 2>/dev/null; then
    echo "mapb: already running" >&2; exit 1
fi

wslip=$(ip -4 -o addr show eth0 | awk '{print $4}' | cut -d/ -f1)
[[ -n "$wslip" ]] || { echo "mapb: cannot read WSL eth0 IP" >&2; exit 1; }

db="postgres:host=pg.rehearsal.test hostaddr=$hostip port=$pgport dbname=$pgdb user=$pguser sslmode=verify-full sslrootcert=$pgca"
args=(--db "$db" --port "$port"
      --node-id 4 --boot-id 400 --map-id 2 --advertise-ip "$wslip"
      --registry "$hostip:$regport" --registry-node-id 1
      --registry-ca "$tlsdir/ca.crt" --registry-cert "$tlsdir/node4.crt" --registry-key "$tlsdir/node4.key"
      --gateway-ca "$tlsdir/ca.crt" --gateway-cert "$tlsdir/node4.crt" --gateway-key "$tlsdir/node4.key"
      --gateway-peer 3@300 --portals "$portals" --enable-portals --chat-scope aoi)
# shellcheck disable=SC2206
[[ -n "$extra" ]] && args+=($extra)

# The password goes only into the child's environment.
(
    IFS= read -r PGPASSWORD < "$pwfile"
    export PGPASSWORD
    exec "$server" "${args[@]}" >"$LOG_FILE" 2>&1
) &
echo $! > "$PID_FILE"
echo "mapb: started pid $(cat "$PID_FILE") on $wslip:$port (log $LOG_FILE)"
