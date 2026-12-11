#!/usr/bin/env python3
"""Owned PG schema: two Maps, TLS Gateway, real Qt handoff and replay fencing.

No PG lifecycle operations. Failures expose only a fixed stage and exception
type, never commands, connection strings, SQL errors, tokens or child logs.
"""
import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import secrets
import struct
import sys
import tempfile
import time

from pg_smoke_support import PostgresFixture, PostgresNotConfigured, add_postgres_arguments, sql_literal
from pg_multi_process_smoke import free_port, wait_for, barrier
from persistence_smoke import credentials, login, create, logout
from registry_bootstrap_smoke import Child, run_checked
from server_smoke import check, listening, packet, text32
from client_release import MAGIC, RELEASE, BUILD, hello_body
from portal_support import gateway_peer, capabilities, identity, TRANSFER, claim, transfer_result, barrier_until

NOW = '(extract(epoch FROM clock_timestamp())*1000)::bigint'
# RegionOf currently assigns one region (1) per Map. Map is part of the
# authority key, so the two tuples remain distinct without a region-id flag.
SOURCE, TARGET = (1, 1, 1), (1, 2, 1)
STAGE = 'arguments'
PROGRESS = {name: False for name in ('source_ticket_received', 'source_closed',
    'source_lease_released', 'issued_row_confirmed', 'target_route_ready',
    'target_claim_received', 'same_socket_receipt_confirmed', 'other_route_ready',
    'other_refused', 'other_barrier_passed', 'finalize_complete_received',
    'target_world_barrier_passed', 'target_finalized_db', 'post_finalize_refused',
    'post_finalize_barrier_passed', 'target_logged_out', 'target_lease_released')}
DB_PREDICATES = {}


class PrivateParser(argparse.ArgumentParser):
    def error(self, message):
        # argparse's default error can echo an invalid private argv value.
        print('FAIL portal process stage=arguments exception=ValueError', file=sys.stderr)
        raise SystemExit(2)


def stage(value):
    global STAGE
    STAGE = value  # callers use only fixed literals


def character_id(db, who):
    return int(db.scalar('SELECT id FROM characters WHERE name=' + sql_literal(who['character'])))


def no_lease(db, identifier):
    return db.scalar('SELECT count(*) FROM character_leases WHERE character_id=%d AND expires_db_ms>' % identifier + NOW) == '0'


def offline_position(db, identifier, x):
    check(no_lease(db, identifier), 'fixture character is not offline')
    db.execute('UPDATE characters SET map_id=1,x=%s,y=504,data_version=data_version+1 WHERE id=%d' % (x, identifier))
    return int(db.scalar('SELECT data_version FROM characters WHERE id=%d' % identifier))


def finalized(db, identifier, seed_version):
    if STAGE not in DB_PREDICATES:
        # Preserve the very first snapshot: a later idle close/lease release
        # must not overwrite the predicates observed immediately after Complete.
        predicates = {
            'rowFinalized': 't.state=2',
            'sourceNodeBoot': 't.source_node=2 AND t.source_boot=200 AND t.source_epoch>0',
            'destMapRegion': 't.dest_world=1 AND t.dest_map=2 AND t.dest_region=1',
            'claimNodeBoot': 't.claim_node=4 AND t.claim_boot=400',
            'leaseNodeBoot': 'l.owner_node=4 AND l.owner_boot=400',
            'claimEpochMatchesLease': 't.claim_epoch=l.epoch',
            'claimEpochAdvancedBeyondSource': 'l.epoch>t.source_epoch',
            'leaseLive': 'l.expires_db_ms>'+NOW,
            'charMapTarget': 'c.map_id=2',
            'charVersionNonregression': 'c.data_version>=%d' % seed_version,
            'receiptVersionNonregression': 't.result_data_version>=%d' % seed_version,
            'charVersionMeetsReceipt': 'c.data_version>=t.result_data_version',
            'endedAfterClaim': 't.claimed_db_ms>0 AND t.ended_db_ms>=t.claimed_db_ms',
        }
        flags = {'captured': False, 'rowPresent': False}
        flags.update({key: False for key in predicates})
        DB_PREDICATES[STAGE] = flags
        rows = db.query('SELECT '+','.join('CASE WHEN ('+expression+') THEN 1 ELSE 0 END'
            for expression in predicates.values())+' FROM transfer_tickets t '
            'LEFT JOIN characters c ON c.id=t.character_id '
            'LEFT JOIN character_leases l ON l.character_id=t.character_id '
            'WHERE t.character_id=%d ORDER BY t.issued_db_ms DESC LIMIT 1' % identifier)
        flags['captured'] = True
        if rows:
            check(len(rows) == 1 and len(rows[0]) == len(predicates), 'invalid predicate snapshot shape')
            flags['rowPresent'] = True
            flags.update({key: value == '1' for key, value in zip(predicates, rows[0])})
    return db.scalar('SELECT count(*) FROM transfer_tickets t JOIN characters c ON c.id=t.character_id '
        'JOIN character_leases l ON l.character_id=c.id WHERE c.id=%d AND t.state=2 '
        'AND t.source_node=2 AND t.source_boot=200 AND t.source_epoch>0 '
        'AND t.dest_world=1 AND t.dest_map=2 AND t.dest_region=1 '
        'AND t.claimed_db_ms>0 AND t.ended_db_ms>=t.claimed_db_ms '
        'AND t.claim_node=4 AND t.claim_boot=400 AND t.claim_epoch=l.epoch '
        'AND l.owner_node=4 AND l.owner_boot=400 AND l.epoch>t.source_epoch AND l.expires_db_ms>' % identifier + NOW +
        ' AND c.map_id=2 AND c.data_version>=%d AND t.result_data_version>=%d '
        'AND c.data_version>=t.result_data_version' % (seed_version, seed_version)) == '1'


def register_character(db, gateway_port, ca, who, timeout):
    with gateway_peer(gateway_port, ca, SOURCE, timeout) as client:
        check(credentials(client, 2, who['account'], who['password'])[0] == 1, 'fixture registration failed')
        login(client, who['account'], who['password'])
        create(client, who['character'], 0)
        logout(client)
    identifier = character_id(db, who)
    wait_for(lambda: no_lease(db, identifier), timeout, 'fixture logout lease release')
    return identifier


def replay_case(db, gateway_port, ca, who, identifier, timeout):
    stage('replay-source-transfer')
    version = offline_position(db, identifier, '902')
    with gateway_peer(gateway_port, ca, SOURCE, timeout) as source:
        login(source, who['account'], who['password']); capabilities(source)
        create(source, who['character'], 0)
        deadline = time.monotonic() + timeout
        body = None
        while body is None:
            check(time.monotonic() < deadline, 'source portal issue deadline')
            # Selecting/loading can briefly leave SaveCoordinator busy. Repeat
            # only the idempotent UsePortal operation at a bounded cadence.
            source.send(packet(30, struct.pack('<I', 101)))
            until = min(deadline, time.monotonic() + .3)
            try:
                while True:
                    opcode, received = source.receive(until)
                    if opcode == 1036:
                        body = received
                        break
            except TimeoutError:
                pass
        check(len(body) == TRANSFER.size, 'invalid MapTransfer size')
        wire_version, transfer_id, world, map_id, region, ticket, ttl = TRANSFER.unpack(body)
        check(wire_version == 1 and (world, map_id, region) == TARGET and any(transfer_id) and any(ticket)
              and 0 < ttl <= 60000, 'MapTransfer binding mismatch')
        PROGRESS['source_ticket_received'] = True
        source.expect_closed()
        PROGRESS['source_closed'] = True
    wait_for(lambda: no_lease(db, identifier), timeout, 'committed source lease release')
    PROGRESS['source_lease_released'] = True
    check(db.scalar('SELECT count(*) FROM transfer_tickets WHERE character_id=%d AND state=0' % identifier) == '1',
          'source did not issue one ticket')
    PROGRESS['issued_row_confirmed'] = True
    attempt = secrets.token_bytes(16)
    stage('target-route')
    with gateway_peer(gateway_port, ca, TARGET, timeout) as target:
        PROGRESS['target_route_ready'] = True
        stage('target-first-claim')
        first = claim(target, ticket, attempt, timeout)
        check(first[0] == 0 and first[1] == transfer_id and first[3] > 0 and first[4] == 0,
              'target claim failed')
        PROGRESS['target_claim_received'] = True
        stage('same-socket-claim-replay')
        target.send(packet(31, ticket + attempt))
        check(transfer_result(target, attempt) == first, 'same-socket claim receipt changed')
        check(not target.created, 'claim entered world before finalize')
        PROGRESS['same_socket_receipt_confirmed'] = True
        stage('other-socket-route')
        with gateway_peer(gateway_port, ca, TARGET, timeout) as duplicate:
            PROGRESS['other_route_ready'] = True
            stage('other-socket-claim')
            duplicate.send(packet(31, ticket + attempt))
            check(transfer_result(duplicate, attempt)[0] == 6, 'another socket reused live admission')
            PROGRESS['other_refused'] = True
            stage('other-socket-barrier')
            barrier(duplicate, forbidden=(1003,))
            check(not duplicate.created, 'duplicate socket created an actor')
            PROGRESS['other_barrier_passed'] = True
        stage('target-finalize')
        target.send(packet(33, transfer_id + attempt))
        complete = transfer_result(target, attempt)
        check(complete[:4] == (1, transfer_id, attempt, first[3]), 'finalize receipt changed identity')
        check(not target.created, 'world entry preceded Complete receipt')
        PROGRESS['finalize_complete_received'] = True
        # The agreed contract sends Complete before world packets. Count every
        # CharacterCreated while consuming a bounded heartbeat barrier.
        stage('target-world-barrier')
        barrier(target)
        check(target.created == [first[3]], 'finalize created zero or multiple actors')
        PROGRESS['target_world_barrier_passed'] = True
        stage('target-finalized-db')
        oracle_deadline = time.monotonic() + timeout
        next_heartbeat = time.monotonic() + 1
        while True:
            if time.monotonic() >= oracle_deadline:
                raise TimeoutError('finalized durable fence deadline')
            if finalized(db, identifier, version):
                break
            if time.monotonic() >= next_heartbeat:
                barrier_until(target, oracle_deadline, forbidden=(1003,))
                next_heartbeat = time.monotonic() + 1
            time.sleep(min(.05, max(0, oracle_deadline-time.monotonic())))
        PROGRESS['target_finalized_db'] = True
        stage('post-finalize-replay')
        target.send(packet(33, transfer_id + attempt))
        check(transfer_result(target, attempt)[0] == 6, 'finalized session accepted another finalize')
        PROGRESS['post_finalize_refused'] = True
        stage('post-finalize-barrier')
        barrier(target, forbidden=(1003,))
        check(target.created == [first[3]], 'replayed finalize created another actor')
        PROGRESS['post_finalize_barrier_passed'] = True
        stage('target-logout')
        logout(target)
        PROGRESS['target_logged_out'] = True
    stage('target-logout-lease-release')
    wait_for(lambda: no_lease(db, identifier), timeout, 'replay target logout release')
    PROGRESS['target_lease_released'] = True
    # Tokens stay only in this scope and are never included in a report/log.


def wrong_map_cases(db, gateway_port, ca, owner, stranger, timeout):
    stage('owned-wrong-map-hint')
    with gateway_peer(gateway_port, ca, SOURCE, timeout) as client:
        login(client, owner['account'], owner['password']); capabilities(client)
        client.send(packet(3, text32(owner['character']) + b'\0'))
        error = client.wait(1026)
        check(len(error) == 132 and struct.unpack_from('<I', error)[0] == 421, 'owned WrongMap not 421')
        check(client.hints == [TARGET] and not client.created, 'authorized destination hint mismatch')
        logout(client)
    stage('foreign-character-hint-privacy')
    with gateway_peer(gateway_port, ca, SOURCE, timeout) as client:
        check(credentials(client, 2, stranger['account'], stranger['password'])[0] == 1, 'stranger registration failed')
        login(client, stranger['account'], stranger['password']); capabilities(client)
        client.send(packet(3, text32(owner['character']) + b'\0'))
        error = client.wait(1026)
        check(len(error) == 132 and struct.unpack_from('<I', error)[0] != 421, 'foreign select disclosed WrongMap')
        barrier(client, forbidden=(1003, 1037))
        check(not client.hints and not client.created, 'foreign character leaked destination/actor')
        logout(client)


def qt_case(args, db, work, stack, gateway_port, ca, who, identifier, pulse):
    stage('qt-portal-transfer')
    version = offline_position(db, identifier, '899.95')
    environment = os.environ.copy()
    environment['MMO_QT_PORTAL_PASSWORD'] = who['password']
    environment['QT_QPA_PLATFORM'] = 'offscreen'
    environment.pop('QT_PLUGIN_PATH', None); environment.pop('QT_QPA_PLATFORM_PLUGIN_PATH', None)
    if os.name == 'nt':
        import ctypes
        buffer = ctypes.create_unicode_buffer(32768)
        check(ctypes.windll.kernel32.GetWindowsDirectoryW(buffer, len(buffer)) > 0, 'Windows directory unavailable')
        environment['PATH'] = os.pathsep.join((str(Path(buffer.value) / 'System32'), buffer.value))
        environment['SystemRoot'] = buffer.value
    release = work / 'qt-portal-release'
    render = args.render if args.render else work / 'qt-portal.png'
    render.parent.mkdir(parents=True, exist_ok=True)
    command = [str(args.qt_client), '--smoke', '--host', '127.0.0.1', '--port', str(gateway_port),
        '--account', who['account'], '--character', who['character'], '--password-env', 'MMO_QT_PORTAL_PASSWORD',
        '--tls', '--tls-ca', str(ca), '--tls-peer-name', 'node3.mmo.internal',
        '--gateway-world', '1', '--gateway-map', '1', '--gateway-region', '1',
        '--require-portal', '--portal-target-map', '2', '--portal-id', '101', '--require-motion',
        '--smoke-release-file', str(release), '--timeout-ms', '60000', '--render', str(render)]
    qt = stack.enter_context(Child(command, work, 'qt_portal', args.timeout, env=environment))
    def live():
        pulse(); qt.live()
    wait_for(lambda: finalized(db, identifier, version), min(args.timeout, 55), 'Qt finalized target authority', pulse=live)
    check(db.scalar('SELECT count(*) FROM character_leases WHERE character_id=%d AND expires_db_ms>' % identifier + NOW) == '1',
          'target does not own exactly one live lease')
    release.write_text('durable target finalize observed\n', encoding='ascii')
    qt.wait_code(0)
    reports = []
    for line in qt.log_path.read_bytes().decode('utf-8', errors='replace').splitlines():
        if line.startswith('{'):
            try:
                reports.append(json.loads(line))
            except ValueError:
                pass
    check(reports, 'Qt fixed summary missing')
    report = reports[-1]
    check(report.get('ok') and report.get('portalCompleted') and report.get('portalTransfers') == 1
          and report.get('portalSourceMap') == 1 and report.get('portalMap') == 2
          and report.get('inGame') and report.get('motionReady') and report.get('motionAcks', 0) > 0
          and report.get('motionSnapshots', 0) > 0 and report.get('heartbeatAcks', 0) > 0,
          'Qt target portal/motion/heartbeat summary failed')
    check(render.is_file() and render.stat().st_size > 1000, 'Qt portal render missing')
    wait_for(lambda: no_lease(db, identifier), args.timeout, 'Qt target logout lease release', pulse=pulse)


def release_gate_cases(db, gateway_port, ca, timeout):
    """The real Gateway must relay the Map's result before any auth writes."""
    stage('gateway-release-gate')
    tables = ('accounts', 'characters', 'character_leases', 'party_auth_presence')
    # Compare complete actor tables; Registry's independent ready/TTL writes
    # are intentionally outside this gate's no-account-write assertion.
    signature_sql = "SELECT jsonb_build_array(" + ','.join(
        "COALESCE((SELECT jsonb_agg(to_jsonb(t)) FROM (SELECT * FROM " + table +
        " ORDER BY 1) t),'[]'::jsonb)" for table in tables) + ")::text"
    before = db.scalar(signature_sql)
    registration = text32('version_probe') + text32('fixture-secret') + b'probe@example.invalid'.ljust(64, b'\0')
    with gateway_peer(gateway_port, ca, SOURCE, timeout, release_handshake=False) as client:
        client.send(packet(1, text32('legacy_probe') + text32('fixture-secret')))
        opcode, body = client.receive(time.monotonic() + timeout)
        check(opcode == 1026 and len(body) == 132 and struct.unpack_from('<I', body)[0] == 426,
              'Gateway legacy Login-first did not relay Map426')
        client.expect_closed(forbidden=(1001, 1002, 1003))
    check(db.scalar(signature_sql) == before, 'Gateway legacy refusal changed actor tables')
    for magic, release, build, expected in ((0, RELEASE, BUILD, 2), (MAGIC, RELEASE + 1, BUILD, 1),
                                           (MAGIC, RELEASE, BUILD + 1, 1), (MAGIC, RELEASE, 0, 2)):
        with gateway_peer(gateway_port, ca, SOURCE, timeout, release_handshake=False) as client:
            client.send(packet(44, struct.pack('<III', magic, release, build)) + packet(2, registration))
            opcode, body = client.receive(time.monotonic() + timeout)
            check(opcode == 1048 and len(body) == 9 and struct.unpack('<BII', body) == (expected, RELEASE, BUILD),
                  'Gateway did not relay exact Map HelloResult')
            client.expect_closed(forbidden=(1001, 1002, 1003))
        check(db.scalar(signature_sql) == before, 'Gateway Hello refusal changed actor tables')
    with gateway_peer(gateway_port, ca, SOURCE, timeout, release_handshake=False) as client:
        client.send(packet(44, hello_body()))
        opcode, body = client.receive(time.monotonic() + timeout)
        check(opcode == 1048 and len(body) == 9 and struct.unpack('<BII', body) == (0, RELEASE, BUILD), 'Gateway exact Hello refused')
        barrier(client)
    check(db.scalar(signature_sql) == before, 'Gateway Hello alone created actor authority')
    print('PASS real Gateway: 6 release-gate controls, exact Map replies, no actor-table writes', flush=True)


def exercise(args, db, work):
    stage('fixture-certificates')
    tls = work / 'tls'; tls.mkdir()
    run_checked([str(args.fixture), str(tls), '--nodes', '4'], args.timeout)
    ports = set()
    while len(ports) < 4:
        ports.add(free_port())
    registry_port, first_port, second_port, gateway_port = sorted(ports)
    stage('operator-admission')
    for node, boot, role in ((2, 200, 'map'), (3, 300, 'gateway'), (4, 400, 'map')):
        run_checked([str(args.mmoctl), 'policy', '--db', db.db_url, '--node', str(node), '--role', role, '--enabled', 'true'], args.timeout)
        run_checked([str(args.mmoctl), 'admit', '--db', db.db_url, '--node', str(node), '--role', role,
            '--boot', str(boot), '--grant-id', str(node), '--expected-epoch', '0', '--ttl-ms', '60000'], args.timeout)
    def node_tls(node, prefix):
        return [prefix+'ca', str(tls/'ca.crt'), prefix+'cert', str(tls/('node%d.crt' % node)), prefix+'key', str(tls/('node%d.key' % node))]
    registry = [str(args.registry), '--db', db.db_url, '--listen', '127.0.0.1', '--port', str(registry_port),
        '--node-id', '1', '--boot-id', '100', '--peer', '2:Map', '--peer', '3:Gateway', '--peer', '4:Map',
        '--max-workers', '6', '--max-requests', '4096', '--timeout-ms', '1000'] + node_tls(1, '--')
    def map_command(node, boot, map_id, port):
        return [str(args.spawn), '--db', db.db_url, '--port', str(port), '--map-id', str(map_id),
            '--node-id', str(node), '--boot-id', str(boot), '--map-size', '1000', '--monsters', '0', '--seed', '43',
            '--kdf-iterations', '1000', '--portals', str(args.portals), '--enable-portals', '--advertise-ip', '127.0.0.1',
            '--registry', '127.0.0.1:'+str(registry_port), '--registry-node-id', '1', '--gateway-peer', '3@300'] + node_tls(node, '--registry-') + node_tls(node, '--gateway-')
    gateway = [str(args.gateway), '--listen', '127.0.0.1', '--port', str(gateway_port), '--advertise-ip', '127.0.0.1',
        '--node-id', '3', '--boot-id', '300', '--registry', '127.0.0.1:'+str(registry_port), '--registry-node-id', '1',
        '--world-id', '1', '--map-id', '1', '--region-id', '1', '--allow-upstream', '2@127.0.0.1:'+str(first_port),
        '--allow-upstream', '4@127.0.0.1:'+str(second_port), '--route-preface', '--allow-region', '1:1:1',
        '--allow-region', '1:2:1', '--frontend-cert', str(tls/'node3.crt'), '--frontend-key', str(tls/'node3.key'),
        '--connect-timeout-ms', '5000'] + node_tls(3, '--registry-') + node_tls(3, '--upstream-')
    with ExitStack() as stack:
        children = []
        def start(command, label, port):
            stage(label)
            child = stack.enter_context(Child(command, work, label, args.timeout))
            children.append(child)
            wait_for(lambda: child.live() and listening('127.0.0.1', port), args.timeout, label+' listener')
            return child
        start(registry, 'registry-start', registry_port)
        start(map_command(2, 200, 1, first_port), 'source-map-start', first_port)
        start(map_command(4, 400, 2, second_port), 'target-map-start', second_port)
        stage('two-map-ready-proofs')
        wait_for(lambda: db.scalar('SELECT count(*) FROM region_ready_proof WHERE world_id=1 '
            'AND ((map_id=1 AND region_id=1 AND owner_node=2 AND owner_boot=200) OR '
            '(map_id=2 AND region_id=1 AND owner_node=4 AND owner_boot=400)) AND expires_db_ms>'+NOW) == '2',
            args.timeout, 'both exact region ready proofs')
        start(gateway, 'gateway-start', gateway_port)
        def pulse():
            for child in children:
                child.live()
        who, replay, stranger = identity('QtGate'), identity('Replay'), identity('Other')
        release_gate_cases(db, gateway_port, tls/'ca.crt', args.timeout)
        stage('authenticated-fixture-registration')
        identifier = register_character(db, gateway_port, tls/'ca.crt', who, args.timeout)
        replay_id = register_character(db, gateway_port, tls/'ca.crt', replay, args.timeout)
        replay_case(db, gateway_port, tls/'ca.crt', replay, replay_id, args.timeout)
        qt_case(args, db, work, stack, gateway_port, tls/'ca.crt', who, identifier, pulse)
        wrong_map_cases(db, gateway_port, tls/'ca.crt', who, stranger, args.timeout)
        check(db.scalar('SELECT count(*) FROM transfer_tickets WHERE state=2') == '2',
              'expected exactly two finalized fixture transfers')
        stage('owned-process-stop')
        for child in reversed(children):
            child.stop()
    print('PASS real PG: two Maps, TLS Gateway, Qt portal/motion, finalized fence, replay and hint privacy', flush=True)


def main():
    parser = PrivateParser(description=__doc__)
    for name in ('spawn', 'registry', 'gateway', 'mmoctl', 'fixture', 'qt-client', 'portals'):
        parser.add_argument('--'+name, type=Path, required=True)
    parser.add_argument('--render', type=Path)
    parser.add_argument('--timeout', type=float, default=90)
    add_postgres_arguments(parser)
    args = parser.parse_args()
    try:
        check(1 <= args.timeout <= 120, 'invalid timeout')
        for name in ('spawn', 'registry', 'gateway', 'mmoctl', 'fixture', 'qt_client', 'portals'):
            setattr(args, name, getattr(args, name).resolve(strict=True))
        if args.render:
            args.render = args.render.resolve()
        stage('postgres-own-schema')
        with tempfile.TemporaryDirectory(prefix='mmo_portal_') as directory:
            with PostgresFixture(args.db_url, args.psql, prefix='mmo_portal', timeout=args.timeout) as db:
                exercise(args, db, Path(directory))
        print(json.dumps({'ok': True, 'frontendTls': True, 'sourceMap': 1, 'targetMap': 2,
            'targetRegion': 1, 'qtPortalTransfers': 1, 'finalizedTransfers': 2,
            'singleActorReplay': True, 'hintPrivacy': True, 'ownSchemaCleanup': True,
            'releaseGateChecks': 6, 'releaseGateActorTablesUnchanged': True}, sort_keys=True))
        return 0
    except PostgresNotConfigured:
        print('SKIP PostgreSQL portal fixture is not configured'); return 77
    except Exception as error:
        print('FAIL portal process stage=%s exception=%s' % (STAGE, type(error).__name__), file=sys.stderr)
        print(json.dumps({'portalProgress': PROGRESS, 'portalDbPredicates': DB_PREDICATES}, sort_keys=True), file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
