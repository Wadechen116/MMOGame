# C3f implementation state (option c): COMPLETE

Production schema 15. A default open refuses an existing pre-v15 database before any write (pure-file probe:
main header read through the SQLite VFS, -wal parsed frame by frame); the only upgrade is the explicit, backed-up
`MMOGameServer --upgrade-schema <db> --backup-dir <dir>` (PG: `--confirm-pg-backup-taken`, operator statement only).
Schema gate only: NOT the ownership gate; C3d / C4 remain open.

Reviewer preliminary findings (build-reports/c3f-preliminary-review-20261212.md):
- P01: the upgrade refuses a source with any -wal/-shm/-journal under the exclusive lock, before any sqlite open
  (real-CLI tests with the reviewer's pending-WAL fixture, -shm present and absent: byte/existence identical).
- P02: backup directory held (POSIX open O_DIRECTORY|O_NOFOLLOW + openat O_EXCL; Windows handle without
  FILE_SHARE_DELETE, checks on the handle); dir identity re-verified after create, before/after VACUUM INTO, before
  migrate; swap negative control (test seam MMO_TEST_UPGRADE_SWAP_DIR).
- P03: streaming WAL parser; large (>40 MB) and sparse (256 MiB) WAL tests.
- Notes: invalid -wal ignored as SQLite ignores it (tested); backup verified on a READONLY immutable handle;
  above-latest stays Io (persistence_tests:243 contract, "newer build"); PG upgrade tested through the real process.

Follow-up (reviewer HIGH/MEDIUM, after 200aac0):
- The committed -wal is ALWAYS scanned (the "main header already at 15" shortcut is removed): a committed page-1
  frame with user_version 16 on a main file at 15 is refused before any RW open, main + sidecars byte/existence
  identical (-shm present and absent); main 15 + WAL page 1 at 15 opens. The scan stays streaming and bounded;
  its cost on the >40 MB WAL fixture is printed by c3f_schema_pin_tests ("TIMING:").
- OpenOfflineReadOnlyImmutable builds its file: URI from the held lock's canonical ABSOLUTE path (never from a
  relative argument, which file:/// would anchor at the root), then re-verifies the opened handle's filename against
  the lock (CheckLockAndHandle). Tested through the real process with a relative db + backup dir (success and an
  injected refusal with the source byte-identical).
- Operational prerequisite (P01): `--upgrade-schema` refuses a source with any -wal / -shm / -journal. The operator
  must stop the server and cleanly close (or checkpoint, e.g. `PRAGMA wal_checkpoint(TRUNCATE)` then close) the
  database before upgrading.
