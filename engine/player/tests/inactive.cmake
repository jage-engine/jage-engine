# player.inactive_run: a focus loss in the middle of a run is counted as inactive frames and left out of the timings (cmake -DJAGE=<jage> -DPROJECT=<dir> -DASSEMBLY=<dll> -DOUT=<dir> -P).
file(MAKE_DIRECTORY "${OUT}")
file(WRITE "${OUT}/inactive.json" "[{\"frame\": 150, \"blur\": true}, {\"frame\": 200, \"focus\": true}]")
execute_process(COMMAND "${JAGE}" play "${PROJECT}" --assembly "${ASSEMBLY}" --offscreen --frames 300 --fixed-hz 60 --size 320x180 --low-dpi --frame-summary --input "${OUT}/inactive.json"
    OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
message("${_out}")
if("${_out}${_err}" MATCHES "no native graphics device")
    message("skipped: no native graphics device")
    return()
endif()
if(NOT _rc EQUAL 0 OR NOT _out MATCHES "\nframe times: 190 frames after 60, " OR NOT _out MATCHES "\nsteps per frame: 0: 0, 1: 190, 2: 0, 3 or more: 0\n"
   OR NOT _out MATCHES "\ninactive: 50 frames in 1 stretch, first at frame 150\n")
    message(FATAL_ERROR "the 50 frames without focus are not counted apart from the 190 timed ones: exit ${_rc}\n${_out}${_err}")
endif()
