# editor.play_end: the end of play mode raises Application.Ending for the game once, as a player's end does, and the editor goes on
# (cmake -DJAGE=<jage> -DPROJECT=<dir> -DASSEMBLY=<dll> -DOUT=<dir> -P); the test game's hook "quit-*" prints what its handlers hear.
include("${CMAKE_CURRENT_LIST_DIR}/../../../cmake/JageSyncProject.cmake")
file(REMOVE_RECURSE "${OUT}")
file(MAKE_DIRECTORY "${OUT}")
jage_copy_project("${PROJECT}" "${OUT}/project")

function(edit_play hook)
    set(ENV{JAGE_TESTGAME_HOOK} "${hook}")
    execute_process(COMMAND "${JAGE}" editor "${OUT}/project" --headless --play --assembly "${ASSEMBLY}" --frames 30
        OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
    unset(ENV{JAGE_TESTGAME_HOOK})
    set(_out "${_out}${_err}" PARENT_SCOPE)
    set(_rc "${_rc}" PARENT_SCOPE)
endfunction()

# a play mode that is stopped: Ending once, with the reason PlayModeEnded, and CloseRequested is not asked
edit_play(quit-refuse)
string(REGEX MATCHALL "testgame ending PlayModeEnded 1" _ended "${_out}")
string(REGEX MATCHALL "testgame close-requested" _asked "${_out}")
list(LENGTH _ended _ended_count)
list(LENGTH _asked _asked_count)
if(NOT (_rc EQUAL 0 AND _ended_count EQUAL 1 AND _asked_count EQUAL 0))
    message(FATAL_ERROR "stopping play mode did not raise Ending once, unasked: exit ${_rc}\n${_out}")
endif()
message("play mode stopped: Ending once with the reason PlayModeEnded, exit ${_rc}")

# a game that quit itself heard its end then: stopping play mode does not raise it a second time
edit_play(quit-first)
string(REGEX MATCHALL "testgame ending Code 1" _code "${_out}")
string(REGEX MATCHALL "testgame ending PlayModeEnded" _again "${_out}")
list(LENGTH _code _code_count)
list(LENGTH _again _again_count)
if(NOT (_rc EQUAL 0 AND _code_count EQUAL 1 AND _again_count EQUAL 0))
    message(FATAL_ERROR "Application.Quit in play mode did not raise Ending exactly once: exit ${_rc}\n${_out}")
endif()
message("Application.Quit in play mode: Ending once with the reason Code, exit ${_rc}")
