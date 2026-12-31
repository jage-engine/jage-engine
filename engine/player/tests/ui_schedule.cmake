# player.ui_schedule: under --fixed-hz 60 an element's StartingIn(500) runs at the 30th UI frame, timed by the host's dt (manual 13, "Element scheduler")
# (cmake -DJAGE -DPROJECT -DASSEMBLY -P)
set(ENV{JAGE_TESTGAME_HOOK} ui-schedule)
execute_process(COMMAND "${JAGE}" play "${PROJECT}" --assembly "${ASSEMBLY}" --headless --frames 60 --fixed-hz 60
    OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
unset(ENV{JAGE_TESTGAME_HOOK})
if(NOT _rc EQUAL 0 OR NOT "${_out}${_err}" MATCHES "testgame ui schedule: StartingIn\\(500\\) ran at UI frame 30\n")
    message(FATAL_ERROR "StartingIn(500) did not run at UI frame 30 (exit ${_rc}):\n${_out}\n${_err}")
endif()
