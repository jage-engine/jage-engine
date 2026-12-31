# player.output_paths: jage play and its MCP twin cli.play refuse unusable output paths before the first frame (manual 26).
# (cmake -DJAGE= -DPROJECT= -DOUT=<dir> -DRECORDS=<ON|OFF> -DHAS_MCP=<ON|OFF> -P)
file(MAKE_DIRECTORY "${OUT}")
set(_blocker "${OUT}/blocker")
file(WRITE "${_blocker}" "occupied\n")

function(expect_refused label expected)
    set(_args ${ARGN})
    execute_process(COMMAND "${JAGE}" play "${PROJECT}" --offscreen --frames 2 ${_args}
        OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
    set(_all "${_out}${_err}")
    if(_rc EQUAL 0)
        message(FATAL_ERROR "${label}: expected non-zero exit, got 0\n${_all}")
    endif()
    if(_all MATCHES "played [1-9][0-9]* frames")
        message(FATAL_ERROR "${label}: ran frames before refusing:\n${_all}")
    endif()
    if(NOT _all MATCHES "${expected}")
        message(FATAL_ERROR "${label}: output did not match /${expected}/ (exit ${_rc}):\n${_all}")
    endif()
endfunction()

# --record with .. refuses before the first frame and explains what to write instead
expect_refused("record parent segment" "--record \.\./runs/s1\.mp4:.*\.\..*absolute path" --record "../runs/s1.mp4")

# --record with an unknown ending refuses before the first frame
expect_refused("record unknown ending" "--record .*s1\.avi:.*\.avi.*\.mp4" --record "${OUT}/s1.avi")

# --record whose folder cannot be created refuses before the first frame when an encoder is present
if(RECORDS)
    expect_refused("record uncreatable folder" "--record .*blocker/sub/s1\.mp4:.*cannot be created" --record "${_blocker}/sub/s1.mp4")
endif()

# --screenshot, --write-reference, --compare, --audio-capture, --frame-times and --annotate-dir refuse before the first frame
expect_refused("screenshot uncreatable folder" "--screenshot .*blocker/sub/shot\.png:.*cannot be created" --screenshot "${_blocker}/sub/shot.png")
expect_refused("screenshot unknown ending" "--screenshot .*shot\.bmp:.*\.bmp.*\.png" --screenshot "${OUT}/shot.bmp")
expect_refused("write-reference unknown ending" "--write-reference .*ref\.jpg:.*\.jpg.*\.png" --write-reference "${OUT}/ref.jpg")
expect_refused("compare missing reference" "--compare .*missing\.png:.*does not exist" --compare "${OUT}/missing.png")
expect_refused("compare unknown ending" "--compare .*ref\.jpg:.*\.jpg.*\.png" --compare "${OUT}/ref.jpg")
expect_refused("audio-capture unknown ending" "--audio-capture .*sound\.ogg:.*\.ogg.*\.wav" --audio-capture "${OUT}/sound.ogg")
expect_refused("frame-times uncreatable folder" "--frame-times .*blocker/sub/ft\.csv:.*cannot be created" --frame-times "${_blocker}/sub/ft.csv")
expect_refused("annotate-dir file blocker" "--annotate-dir .*blocker:.*not a folder" --annotate-dir "${_blocker}")

# MCP twin cli.play refuses unusable output paths before the first frame as well
if(HAS_MCP)
    set(_mcp_in "${OUT}/mcp.jsonl")
    string(REPLACE "\\" "/" _proj_json "${PROJECT}")
    string(REPLACE "\\" "/" _out_json "${OUT}")
    string(REPLACE "\\" "/" _blk_json "${_blocker}")
    file(WRITE "${_mcp_in}"
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{},\"clientInfo\":{\"name\":\"test\",\"version\":\"1\"}}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"cli.play\",\"arguments\":{\"args\":\"--project ${_proj_json} --offscreen --frames 2 --record ../runs/s1.mp4\"}}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"cli.play\",\"arguments\":{\"args\":\"--project ${_proj_json} --offscreen --frames 2 --record ${_out_json}/s1.avi\"}}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"cli.play\",\"arguments\":{\"args\":\"--project ${_proj_json} --offscreen --frames 2 --screenshot ${_blk_json}/sub/shot.png\"}}}\n")
    execute_process(COMMAND "${JAGE}" mcp --project "${PROJECT}" --allow "${OUT}" WORKING_DIRECTORY "${PROJECT}" INPUT_FILE "${_mcp_in}"
        OUTPUT_VARIABLE _mout ERROR_VARIABLE _merr RESULT_VARIABLE _mrc)
    if(NOT _mrc EQUAL 0)
        message(FATAL_ERROR "jage mcp exited ${_mrc}:\n${_mout}${_merr}")
    endif()
    if(_mout MATCHES "played [1-9][0-9]* frames")
        message(FATAL_ERROR "MCP cli.play ran frames before refusing:\n${_mout}")
    endif()
    if(NOT _mout MATCHES "\"id\":2.*\"isError\":true")
        message(FATAL_ERROR "MCP cli.play did not refuse --record ../runs/s1.mp4:\n${_mout}")
    endif()
    if(NOT _mout MATCHES "\"id\":3.*\.avi.*\"isError\":true")
        message(FATAL_ERROR "MCP cli.play did not refuse --record .avi ending:\n${_mout}")
    endif()
    if(NOT _mout MATCHES "\"id\":4.*cannot be created.*\"isError\":true")
        message(FATAL_ERROR "MCP cli.play did not refuse uncreatable --screenshot folder:\n${_mout}")
    endif()
endif()
