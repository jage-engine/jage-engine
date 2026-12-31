# player.offscreen_input: an input script runs without a window, its key, click, screenshot, ui and low-memory steps applied
# (cmake -DJAGE=<jage> -DPROJECT=<dir> -DASSEMBLY=<dll> -DOUT=<dir> -P).
file(MAKE_DIRECTORY "${OUT}")
set(_shot "${OUT}/offscreen-input.png")
set(_ui "${OUT}/offscreen-ui.txt")
file(REMOVE "${_shot}" "${_ui}")
file(WRITE "${OUT}/offscreen-input.json" "[{\"frame\": 10, \"key\": \"Space\"}, {\"frame\": 12, \"click\": [20, 20]}, {\"frame\": 20, \"screenshot\": \"${_shot}\"}, {\"frame\": 20, \"ui\": \"${_ui}\"}, {\"frame\": 25, \"low-memory\": true}]")
execute_process(COMMAND "${JAGE}" play "${PROJECT}" --assembly "${ASSEMBLY}" --offscreen --frames 40 --fixed-hz 60 --size 320x180
    --input "${OUT}/offscreen-input.json" --frame-times "${OUT}/frame-times.csv" --json OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
message("${_out}${_err}")
if("${_out}${_err}" MATCHES "no native graphics device")  # the player reports it on stderr
    message("skipped: no native graphics device")
    return()
endif()
if(NOT _rc EQUAL 0 OR NOT _out MATCHES "\"input_steps\": *5" OR NOT EXISTS "${_shot}" OR NOT EXISTS "${_ui}")
    message(FATAL_ERROR "the input script did not run offscreen: exit ${_rc}")
endif()
# the system's low memory warning releases what no scene uses, once per warning
if(NOT _out MATCHES "\"low_memory\": *1,")
    message(FATAL_ERROR "the low-memory step reached no release: ${_out}")
endif()
# --frame-times: a header and one row per frame, wall-clock and CPU milliseconds then the store's counters
file(STRINGS "${OUT}/frame-times.csv" _times)
list(LENGTH _times _rows)
list(GET _times 0 _head)
list(GET _times 40 _last)
if(NOT _rows EQUAL 41 OR NOT _head STREQUAL "frame,ms,frame_cpu_ms,render_cpu_ms,store_bytes,asset_bytes,store_entered,store_left,store_waiting,store_carried,store_remade,store_compacted,read_packages,background_chunks,wait_render_ms,open_frame_ms,drawable_ms,serial_present_ms,pace_ms"
   OR NOT _last MATCHES "^39(,[0-9]+\\.[0-9]+)(,[0-9]+\\.[0-9]+)(,[0-9]+\\.[0-9]+)(,[0-9]+)(,[0-9]+)(,[0-9]+)(,[0-9]+)(,[0-9]+)(,[0-9]+)(,[0-9]+)(,[0-9]+)(,[0-9]+)(,[0-9]+)(,[0-9]+\\.[0-9]+)(,[0-9]+\\.[0-9]+)(,[0-9]+\\.[0-9]+)(,[0-9]+\\.[0-9]+)(,[0-9]+\\.[0-9]+)$")
    message(FATAL_ERROR "the frame times have ${_rows} rows, the header ${_head}, the last ${_last}")
endif()
# the ui step: the test game's HUD document with its rects and styles
file(READ "${_ui}" _tree)
if(NOT _tree MATCHES "document [0-9]+ " OR NOT _tree MATCHES "\\] pad [0-9.]+/")
    message(FATAL_ERROR "the ui step wrote no document tree:\n${_tree}")
endif()
