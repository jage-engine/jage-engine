# Every test has a limit, so one that stands fails by its name and the rest runs on (manual 01, "Test limits"): its own TIMEOUT, else twice the
# longest pass measured, and never less than the floor. A pass over 900 s is in the table: test, seconds elsewhere, seconds on Windows' software device.
set(JAGE_TEST_LIMIT_FLOOR 1800)
set(JAGE_TEST_LONGEST_PASSES
    "build.engine_parts 1294 0" "build.feed 1012 0" "build.player 1805 0" "cli.test_scene_headless 1796 0" "physics.seams 1771 0"
    "renderer.cli 0 1105" "renderer.clipmapgpu 1607 0" "renderer.decalsgpu 1337 0" "renderer.derivedtextures 1136 0" "renderer.environment 0 1023"
    "renderer.exposuregpu 0 1059" "renderer.floor 2681 0" "renderer.gigpu 1588 0" "renderer.gistart 1529 0" "renderer.impostorgpu 1185 0" "renderer.legacymaterials 1092 0"
    "renderer.legacymaterialsgpu 0 993" "renderer.lit 1180 0" "renderer.memory 5688 0" "renderer.runtime 907 0" "renderer.scene 1597 0"
    "renderer.shadergraphgpu 1193 0" "renderer.shadergraphrender 2443 2710" "renderer.shadows 4150 1853" "renderer.snow 1044 0" "renderer.streamedassets 1021 0"
    "renderer.urpshadersgpu 0 2717" "replication.ground 1480 0" "rhi.external_platform 3256 0" "services.ui 1611 0" "shadergraph.shadergraph 4949 0"
    "shaders.compile 3020 0" "shaders.gles 2114 0" "shaders.targets 2408 0" "shaders.uniformity 3181 0" "shaders.vulkan 6272 0" "terrain.render.cracks 1042 0"
    "terrain.render.surface_hook 924 0" "ui.first_update 1319 0" "water.render.surf 1882 0")

function(jage_test_limits dir)
    set(_column 1)
    if(WIN32)
        set(_column 2)
    endif()
    foreach(_row ${JAGE_TEST_LONGEST_PASSES})
        string(REPLACE " " ";" _row "${_row}")
        list(GET _row 0 _name)
        list(GET _row ${_column} _longest_${_name})
    endforeach()
    get_property(_tests DIRECTORY "${dir}" PROPERTY TESTS)
    foreach(_t ${_tests})
        get_property(_limit TEST "${_t}" DIRECTORY "${dir}" PROPERTY TIMEOUT)
        if(NOT _limit)
            set(_limit ${JAGE_TEST_LIMIT_FLOOR})
            if(_longest_${_t})
                math(EXPR _twice "2 * ${_longest_${_t}}")
                if(_twice GREATER _limit)
                    set(_limit ${_twice})
                endif()
            endif()
            set_property(TEST "${_t}" DIRECTORY "${dir}" PROPERTY TIMEOUT ${_limit})
        endif()
        # what a C++ test starts is ended before that, by name and with its output (manual 04, "Child deadline")
        set_property(TEST "${_t}" DIRECTORY "${dir}" APPEND PROPERTY ENVIRONMENT "JAGE_TEST_LIMIT_S=${_limit}")
    endforeach()
    get_property(_subs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    foreach(_s ${_subs})
        jage_test_limits("${_s}")
    endforeach()
endfunction()
