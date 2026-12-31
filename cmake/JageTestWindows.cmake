# Whether a test may open a window (manual 01, "Test windows"): only a run that sets JAGE_GUI_TESTS=1, which the GUI job alone does.
# jage_test_window_mode(<var>): <var> is empty for a windowed run, else --offscreen; either way one line says which and names the switch.
# the switch's name: read here only, never set (tools/ci/check_ci_coverage.py)
set(JAGE_TEST_WINDOW_VARIABLE JAGE_GUI_TESTS)
function(jage_test_window_mode out_var)
    if("$ENV{${JAGE_TEST_WINDOW_VARIABLE}}" STREQUAL "1")
        message("windows: JAGE_GUI_TESTS=1 declares that this run may open windows: the player opens its game window")
        set(${out_var} "" PARENT_SCOPE)
    else()
        message("windows: offscreen, no window opens: JAGE_GUI_TESTS is not 1 (only the GUI job sets it)")
        set(${out_var} --offscreen PARENT_SCOPE)
    endif()
endfunction()
