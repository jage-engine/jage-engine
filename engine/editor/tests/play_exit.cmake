# editor.play_exit: `jage editor --play` with the test game's networked worlds for 30 frames exits 0
# (cmake -DJAGE=<jage> -DPROJECT=<dir> -DASSEMBLY=<dll> -DOUT=<dir> -P); the project is copied, the editor writes its asset database.
include("${CMAKE_CURRENT_LIST_DIR}/../../../cmake/JageSyncProject.cmake")
file(REMOVE_RECURSE "${OUT}")
file(MAKE_DIRECTORY "${OUT}")
jage_copy_project("${PROJECT}" "${OUT}/project")
execute_process(COMMAND "${JAGE}" editor "${OUT}/project" --headless --play --assembly "${ASSEMBLY}" --frames 30
    OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
message("${_out}${_err}")
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "jage editor --play exited with ${_rc}")
endif()
