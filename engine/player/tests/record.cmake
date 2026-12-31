# player.record: fixed-rate offscreen recordings of the test game through macOS's encoder, read back with AVFoundation (manual 26, "Photos
# and recordings"): frame count, duration, size, one sync frame a second and the sound track (cmake -DJAGE= -DPROBE= -DPROJECT= -DASSEMBLY= -DOUT=<dir> -P).
file(MAKE_DIRECTORY "${OUT}")

# Records `file` with the options in ARGN, a photo of frame 60 beside it (`hud` with the panels), and puts the probe's output for the
# frames 0 and `last` decoded against that photo into `out_var`.
function(record_and_probe file out_var hud last)
    set(_args ${ARGN})
    list(REMOVE_ITEM _args allow-failure)
    file(REMOVE "${OUT}/${file}" "${OUT}/${file}.png")
    file(WRITE "${OUT}/${file}.json" "[{\"frame\": 60, \"photo\": \"${OUT}/${file}.png\", \"hud\": ${hud}}]")
    execute_process(COMMAND "${JAGE}" play "${PROJECT}" --assembly "${ASSEMBLY}" --offscreen --frames 150 --fixed-hz 60 --size 640x360 --low-dpi --input "${OUT}/${file}.json"
        --record "${OUT}/${file}" ${_args} OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
    set(_run "${_out}${_err}" PARENT_SCOPE)
    if(NOT EXISTS "${OUT}/${file}" OR NOT EXISTS "${OUT}/${file}.png" OR (NOT _rc EQUAL 0 AND NOT "${ARGN}" MATCHES "allow-failure"))
        message(FATAL_ERROR "the recording ${file} did not write: exit ${_rc}\n${_out}${_err}")
    endif()
    execute_process(COMMAND "${PROBE}" "${OUT}/${file}" "${OUT}/${file}.png" 0 ${last} OUTPUT_VARIABLE _probe RESULT_VARIABLE _prc)
    message("${file}: ${_probe}")
    if(NOT _prc EQUAL 0)
        message(FATAL_ERROR "${file} does not read back through AVFoundation: ${_probe}")
    endif()
    set(${out_var} "${_probe}" PARENT_SCOPE)
endfunction()

function(expect probe key value)
    if(NOT "${probe}" MATCHES "(^|[ \n])${key}=([^ \n]+)" OR NOT CMAKE_MATCH_2 STREQUAL "${value}")
        message(FATAL_ERROR "${key} is ${CMAKE_MATCH_2}, not ${value}: ${probe}")
    endif()
endfunction()

# The still regions of the first and last frame within 10 steps of the photo's: drawn frames, the panels as asked, red and blue in place.
function(expect_pixels probe)
    if(NOT "${probe}" MATCHES "diff=([0-9.]+)" OR CMAKE_MATCH_1 GREATER 10)
        message(FATAL_ERROR "the decoded frames differ from the photo by ${CMAKE_MATCH_1} steps: ${probe}")
    endif()
endfunction()

# 30 a second from 60 Hz frames with sound, without the panels: every second frame for 2 s, a sync frame at 0 and 1 s
record_and_probe(thirty.mp4 _thirty false 59 --record-size 640x360 --record-fps 30 --record-seconds 2 --record-audio)
expect_pixels("${_thirty}")
expect("${_thirty}" frames 60)
expect("${_thirty}" sync 2)
expect("${_thirty}" sync_at 0,30)
expect("${_thirty}" width 640)
expect("${_thirty}" height 360)
expect("${_thirty}" duration_us 2000000)
expect("${_thirty}" video_us 2000000)
expect("${_thirty}" audio_tracks 1)
expect("${_thirty}" codec avc1)
if(NOT _thirty MATCHES "audio_us=([0-9]+)" OR CMAKE_MATCH_1 LESS 1900000)
    message(FATAL_ERROR "the sound track is not as long as the video: ${_thirty}")
endif()

# NTSC's 60000/1001 from 60 Hz frames at another size, with the panels: 60 frames of 1001/60000 s, no sound track
record_and_probe(ntsc.mp4 _ntsc true 59 --record-size 320x180 --record-fps 60000/1001 --record-seconds 1 --record-hud)
expect_pixels("${_ntsc}")
expect("${_ntsc}" frames 60)
expect("${_ntsc}" sync 1)
expect("${_ntsc}" sync_at 0)
expect("${_ntsc}" width 320)
expect("${_ntsc}" height 180)
expect("${_ntsc}" duration_us 1001000)
expect("${_ntsc}" audio_tracks 0)

# A writer failure after 30 frames keeps the file up to it, as Android's muxer does, and the run says the recording failed
set(ENV{JAGE_PLAYER_RECORD_FAIL_AFTER} 30)
record_and_probe(failed.mp4 _failed false 29 --record-size 640x360 --record-fps 30 --record-seconds 2 --record-audio allow-failure)
unset(ENV{JAGE_PLAYER_RECORD_FAIL_AFTER})
expect("${_failed}" frames 30)
expect("${_failed}" duration_us 1000000)
expect_pixels("${_failed}")
if(NOT _run MATCHES "recording [^\n]*failed: the fault switch JAGE_PLAYER_RECORD_FAIL_AFTER")
    message(FATAL_ERROR "the run did not report the failed recording:\n${_run}")
endif()
