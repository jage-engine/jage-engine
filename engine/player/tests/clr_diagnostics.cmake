# player.clr_diagnostics: jage serve's CoreCLR opens no debugger pipe and no diagnostic port unless --debug asks, whatever the parent's
# environment says; jage play keeps both (cmake -DJAGE=<jage> -DPROJECT=<dir> -DASSEMBLY=<dll> -P; manual 22, "Diagnostics"). The test
# game's hook "clr-endpoints" lists the runtime's endpoints of its own pid: the files in the temp folder on macOS and Linux, the named pipes on Windows.

function(run_game)
    set(ENV{JAGE_TESTGAME_HOOK} clr-endpoints)
    execute_process(COMMAND "${JAGE}" ${ARGN} "${PROJECT}" --assembly "${ASSEMBLY}" --frames 3 --fixed-hz 60
        OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
    unset(ENV{JAGE_TESTGAME_HOOK})
    if(NOT _rc EQUAL 0 OR NOT _out MATCHES "testgame clr endpoints: ([^\n]*)")
        message(FATAL_ERROR "jage ${ARGN} did not run the game's hook: exit ${_rc}\n${_out}${_err}")
    endif()
    set(_endpoints "${CMAKE_MATCH_1}" PARENT_SCOPE)
    set(_err "${_err}" PARENT_SCOPE)
endfunction()

# the debugger's transport is a pipe pair on macOS and Linux; Windows debugs through the system and has no pipe for it
set(_debugger TRUE)
if(CMAKE_HOST_WIN32)
    set(_debugger FALSE)
endif()
function(expect_open what)
    if(NOT _endpoints MATCHES "dotnet-diagnostic-<pid>" OR (_debugger AND NOT _endpoints MATCHES "clr-debug-pipe-<pid>-[0-9]+-in"))
        message(FATAL_ERROR "${what} has no diagnostic port or debugger pipe: ${_endpoints}")
    endif()
    message("${what}: ${_endpoints}")
endfunction()

run_game(serve)
if(NOT _endpoints STREQUAL "none")
    message(FATAL_ERROR "jage serve opened the runtime's endpoints without --debug: ${_endpoints}")
endif()
message("jage serve: no endpoint of its pid")

# the runtime's own switches in the parent's environment, under both prefixes, do not open a server that was not started with --debug
set(_parent DOTNET_EnableDiagnostics COMPlus_EnableDiagnostics DOTNET_EnableDiagnostics_IPC DOTNET_EnableDiagnostics_Debugger)
foreach(_v IN LISTS _parent)
    set(ENV{${_v}} 1)
endforeach()
run_game(serve)
foreach(_v IN LISTS _parent)
    unset(ENV{${_v}})
endforeach()
if(NOT _endpoints STREQUAL "none")
    message(FATAL_ERROR "jage serve opened the runtime's endpoints when the parent's environment set ${_parent} to 1: ${_endpoints}")
endif()
message("jage serve with ${_parent} at 1 in the parent's environment: no endpoint of its pid")

run_game(serve --debug)
expect_open("jage serve --debug")
if(NOT _err MATCHES "--debug: the runtime's debugger and diagnostic port are open")
    message(FATAL_ERROR "jage serve --debug did not warn that the runtime's endpoints are open:\n${_err}")
endif()

run_game(play --headless)
expect_open("jage play")
