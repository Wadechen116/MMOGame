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
expect(1 provision --db "${DB}" --offline)           # missing file is never created
if(EXISTS "${DB}")
  message(SEND_ERROR "gmctl created a database file")
endif()
file(WRITE "${DB}" "")                               # empty SQLite file: the store applies the core schema
expect(2 provision --db "${DB}")                     # writes need --offline
expect(0 show 1 --db "${DB}")                        # not provisioned: level 0, read-only
if(NOT LAST_OUT MATCHES "gm_level 0")
  message(SEND_ERROR "show before provision: ${LAST_OUT}")
endif()
expect(1 grant 1 1 --db "${DB}" --offline)           # extension absent -> NotFound
expect(0 provision --db "${DB}" --offline)
expect(0 provision --db "${DB}" --offline)           # idempotent
expect(1 grant 1 1 --db "${DB}" --offline)           # no such account -> ForeignKey
expect(2 grant 1 3 --db "${DB}" --offline)           # level out of range
expect(2 grant 0 1 --db "${DB}" --offline)           # account id must be > 0
expect(2 grant -5 1 --db "${DB}" --offline)
expect(2 grant 1 1 --db "${DB}")                     # no --offline
expect(1 revoke 1 --db "${DB}" --offline)            # no such account
expect(2 provision --db "${DB}" --offline --offline) # duplicate flag
