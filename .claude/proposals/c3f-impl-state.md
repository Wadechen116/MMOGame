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
