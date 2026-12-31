# player.cursor: the test game locks the cursor; a script's moves are relative motion while it is locked, a position while the focus is
# lost, and motion again after it returns, at a display scale of 1 and of 2 (cmake -DJAGE=<jage> -DPROJECT=<dir> -DASSEMBLY=<dll> -DOUT=<dir> -P).
file(MAKE_DIRECTORY "${OUT}")
file(WRITE "${OUT}/cursor.json" "[{\"frame\": 10, \"move\": [10, 5]}, {\"frame\": 12, \"move\": [-4, 2]}, {\"frame\": 20, \"blur\": true}, {\"frame\": 22, \"move\": [100, 100]}, {\"frame\": 30, \"focus\": true}, {\"frame\": 32, \"move\": [1, 1]}]")
foreach(scale 1 2)
    execute_process(COMMAND "${JAGE}" play "${PROJECT}" --assembly "${ASSEMBLY}" --offscreen --frames 80 --fixed-hz 60 --size 640x360 --dpi-scale ${scale}
        --input "${OUT}/cursor.json" -- --cursor-quit OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
    if("${_out}${_err}" MATCHES "no native graphics device")  # the player reports it on stderr
        message("skipped: no native graphics device")
        return()
    endif()
    if(NOT _rc EQUAL 7)
        message(FATAL_ERROR "at scale ${scale} the locked cursor's motion or position was not as scripted: exit ${_rc} (7: as expected, 9: not)\n${_out}${_err}")
    endif()
    message("scale ${scale}: motion 7, 8 points and position 100, 100 in the target's pixels: exit ${_rc}")
endforeach()
