# gmctl CLI checks (cmake -P). Inputs: GMCTL (binary), WORK (scratch dir, recreated).
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")
set(DB "${WORK}/gm.db")
set(FAILS 0)

function(expect code)
  execute_process(COMMAND "${GMCTL}" ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  if(NOT rc EQUAL code)
    message(SEND_ERROR "gmctl ${ARGN}: exit ${rc}, expected ${code}\n${out}${err}")
  else()
    message(STATUS "ok: gmctl ${ARGN} -> ${rc}")
  endif()
  set(LAST_OUT "${out}" PARENT_SCOPE)
endfunction()

expect(2)                                            # no operation
expect(2 bogus --db "${DB}")
# Snapshot of the database for read-only proofs: main-file bytes (sha256) + existence of the main file and of every
# SQLite sidecar. `show` must leave it identical.
function(db_snapshot out)
  set(s "")
  foreach(sfx "" "-wal" "-shm" "-journal")
    if(EXISTS "${DB}${sfx}")
      file(SHA256 "${DB}${sfx}" h)
      string(APPEND s "${sfx}=present:${h};")
    else()
      string(APPEND s "${sfx}=absent;")
    endif()
  endforeach()
  set(${out} "${s}" PARENT_SCOPE)
endfunction()
# expect_show(<code> <stderr/stdout regex> args...): runs show and requires an identical snapshot before / after.
function(expect_show code pattern)
  db_snapshot(before)
  execute_process(COMMAND "${GMCTL}" show ${ARGN} --db "${DB}" RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
  db_snapshot(after)
  if(NOT rc EQUAL code OR NOT "${out}${err}" MATCHES "${pattern}")
    message(SEND_ERROR "gmctl show ${ARGN}: exit ${rc} (expected ${code}, /${pattern}/)\n${out}${err}")
  elseif(NOT before STREQUAL after)
    message(SEND_ERROR "gmctl show ${ARGN} changed the database: ${before} -> ${after}")
  else()
    message(STATUS "ok: gmctl show ${ARGN} -> ${rc}, files unchanged")
  endif()
  set(LAST_OUT "${out}" PARENT_SCOPE)
endfunction()

expect(1 provision --db "${DB}" --offline)           # missing file is never created
if(EXISTS "${DB}")
  message(SEND_ERROR "gmctl created a database file")
endif()
expect_show(1 "not found" 1)                         # show: missing file refused, never created
if(EXISTS "${DB}")
  message(SEND_ERROR "gmctl show created a database file")
endif()
file(WRITE "${DB}" "")                               # empty file: show never initializes it
expect_show(1 "empty file" 1)
file(SIZE "${DB}" sz)
if(NOT sz EQUAL 0)
  message(SEND_ERROR "gmctl show wrote to an empty file (${sz} bytes)")
endif()
file(WRITE "${DB}-journal" "x")                      # a sidecar means in use / needs recovery: refused, untouched
file(WRITE "${DB}" "SQLite format 3")
expect_show(1 "sidecar present" 1)
file(REMOVE "${DB}-journal")
file(WRITE "${DB}" "")
expect(2 provision --db "${DB}")                     # writes need --offline
expect(1 grant 1 1 --db "${DB}" --offline)           # extension absent -> NotFound
# Core schema only (the store initialized it, the GM extension is absent): show -> not provisioned, no change.
expect_show(1 "not provisioned" 1)
expect(0 provision --db "${DB}" --offline)
expect(0 provision --db "${DB}" --offline)           # idempotent
expect_show(0 "gm_level 0" 1)                         # provisioned: read-only success, files identical
foreach(sfx "-wal" "-shm" "-journal")
  if(EXISTS "${DB}${sfx}")
    message(SEND_ERROR "sidecar ${sfx} left after show")
  endif()
endforeach()
expect(1 grant 1 1 --db "${DB}" --offline)           # no such account -> ForeignKey
expect(2 grant 1 3 --db "${DB}" --offline)           # level out of range
expect(2 grant 0 1 --db "${DB}" --offline)           # account id must be > 0
expect(2 grant -5 1 --db "${DB}" --offline)
expect(2 grant 1 1 --db "${DB}")                     # no --offline
expect(1 revoke 1 --db "${DB}" --offline)            # no such account
expect(2 provision --db "${DB}" --offline --offline) # duplicate flag
