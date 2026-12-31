# player.pointer: a click and a touch press, drag and release of the input script, in window points, through the test game's button at a
# display scale of 1 and of 2
# (cmake -DJAGE=<jage> -DPROJECT=<dir> -DASSEMBLY=<dll> -DOUT=<dir> -P). The button ends the run with 7 (tests/testgame/csharp/Presentation.cs), and the run's end leaves no message about an uncollected load context.
file(MAKE_DIRECTORY "${OUT}")
file(WRITE "${OUT}/click.json" "[{\"frame\": 10, \"click\": [320, 180]}]")
file(WRITE "${OUT}/touch.json" "[{\"frame\": 10, \"press\": {\"id\": 3, \"position\": [300, 170]}}, {\"frame\": 11, \"drag\": {\"id\": 3, \"from\": [300, 170], \"to\": [320, 180], \"frames\": 2}}, {\"frame\": 14, \"release\": {\"id\": 3, \"position\": [320, 180]}}]")
foreach(scale 1 2)
    foreach(script click touch)
        execute_process(COMMAND "${JAGE}" play "${PROJECT}" --assembly "${ASSEMBLY}" --offscreen --frames 60 --fixed-hz 60 --size 640x360 --dpi-scale ${scale}
            --input "${OUT}/${script}.json" --json -- --click-quit OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
        if("${_out}${_err}" MATCHES "no native graphics device")  # the player reports it on stderr
            message("skipped: no native graphics device")
            return()
        endif()
        math(EXPR _width "640 * ${scale}")
        if(NOT _rc EQUAL 7 OR NOT _out MATCHES "\"width\": *${_width}[,}]")
            message(FATAL_ERROR "at scale ${scale} the ${script} did not reach the button: exit ${_rc} (7: clicked, 8: the pointer was elsewhere, 0: no click)\n${_out}${_err}")
        endif()
        # no reused UI event object still names the clicked button, whose handler is the game's code
        if(_err MATCHES "collectible context")
            message(FATAL_ERROR "at scale ${scale} the ${script} left the game's load context alive after the run:\n${_err}")
        endif()
        message("scale ${scale}, ${script}: the button ended the run with ${_rc} at ${_width} pixels")
    endforeach()
endforeach()
