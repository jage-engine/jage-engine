# cli.bench_refusals: refused scene parameters and unknown parameters exit 2 without repeating the scene name
# (cmake -DJAGE=<jage> -DWORK=<folder> -P bench_refusals.cmake)
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

function(jage)
    execute_process(COMMAND "${JAGE}" ${ARGN} WORKING_DIRECTORY "${WORK}" OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
    set(RC ${_rc} PARENT_SCOPE)
    set(OUT "${_out}" PARENT_SCOPE)
    set(ERR "${_err}" PARENT_SCOPE)
endfunction()

jage(bench run ecs/scenario --param entities=0)
if(NOT RC EQUAL 2)
    message(FATAL_ERROR "entities=0: expected exit 2, got ${RC}\n${OUT}${ERR}")
endif()
if(NOT ERR MATCHES "bench: ecs/scenario: entities is 1 to 10000000")
    message(FATAL_ERROR "entities=0: missing expected error message:\n${OUT}${ERR}")
endif()
if(ERR MATCHES "ecs/scenario: ecs/scenario")
    message(FATAL_ERROR "entities=0: scene name repeated in error output:\n${OUT}${ERR}")
endif()

jage(bench run ecs/scenario --param scenario=none)
if(NOT RC EQUAL 2)
    message(FATAL_ERROR "scenario=none: expected exit 2, got ${RC}\n${OUT}${ERR}")
endif()

jage(bench run ecs/scenario --param nothing=1)
if(NOT RC EQUAL 2)
    message(FATAL_ERROR "nothing=1: expected exit 2, got ${RC}\n${OUT}${ERR}")
endif()

file(REMOVE_RECURSE "${WORK}")
