# player.ui_native: the interface over a frame is its native image under every anti-aliasing choice, render scale and upscaler (manual 15, "The fly-through")
# (cmake -DJAGE= -DTEMPLATE= -DOUT= -P)
include("${CMAKE_CURRENT_LIST_DIR}/../../../cmake/JageSyncProject.cmake")
file(REMOVE_RECURSE ${OUT})
jage_copy_project("${TEMPLATE}" "${OUT}/project")
# an opaque plate with text from 11 to 40 pixels, a plate of two thirds beside it; the scene is seen around both
file(WRITE ${OUT}/project/assets/ui/hud.xml "<UI>
  <VisualElement name=\"root\" class=\"root\" picking=\"ignore\">
    <VisualElement class=\"plate\">
      <Label class=\"t11\" text=\"Wire, mast and rope 0123456789 fi fl WWW iii 11\"/>
      <Label class=\"t14\" text=\"The quick brown fox jumps over the lazy dog 14\"/>
      <Label class=\"t20\" text=\"Settings Graphics Anti-aliasing 20\"/>
      <Label class=\"t40\" text=\"Round 12:34\"/>
    </VisualElement>
    <VisualElement class=\"glass\"><Label class=\"t20\" text=\"Over the scene\"/></VisualElement>
  </VisualElement>
</UI>
")
file(WRITE ${OUT}/project/assets/ui/hud.uss ".root { position: absolute; left: 0; top: 0; right: 0; bottom: 0; }
.plate { position: absolute; left: 40px; top: 40px; width: 560px; height: 240px; padding: 20px; background-color: #101226ff; }
.glass { position: absolute; left: 40px; top: 320px; width: 560px; height: 80px; padding: 20px; background-color: #101226aa; }
.t11 { color: #f3f0ff; font-size: 11px; }
.t14 { color: #9aa0e8; font-size: 14px; }
.t20 { color: #ffe2aa; font-size: 20px; }
.t40 { color: #ffffff; font-size: 40px; }
")
function(_shot _name)
    execute_process(COMMAND "${JAGE}" play "${OUT}/project" --offscreen --frames 24 --fixed-hz 60 --size 1280x720 --low-dpi ${ARGN} --screenshot ${OUT}/${_name}.png
        OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
    if("${_out}${_err}" MATCHES "no native graphics device")
        message("skipped: no native graphics device")
        set(_skipped TRUE PARENT_SCOPE)
        return()
    endif()
    if(NOT _rc EQUAL 0 OR NOT EXISTS ${OUT}/${_name}.png)
        message(FATAL_ERROR "the run ${_name} failed: exit ${_rc}\n${_out}${_err}")
    endif()
    set(_said "${_out}${_err}" PARENT_SCOPE)
endfunction()
function(_compare _a _b _region _json)
    execute_process(COMMAND "${JAGE}" image compare ${OUT}/${_a}.png ${OUT}/${_b}.png --region ${_region} --json OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
    if(NOT _out MATCHES "\"delta_e_mean\"")
        message(FATAL_ERROR "${_a} against ${_b} did not compare: exit ${_rc}\n${_out}${_err}")
    endif()
    string(JSON _mean GET "${_out}" delta_e_mean)
    set(${_json} "${_mean}" PARENT_SCOPE)
endfunction()
set(_skipped FALSE)
_shot(none --set aa.method=none --set aa.msaa=1)
if(_skipped)
    return()
endif()
foreach(_case "fxaa;aa.method=fxaa;aa.msaa=1" "msaa4;aa.method=none;aa.msaa=4" "temporal;aa.method=temporal;aa.sharpness=1" "temporal-scaled;aa.method=temporal;render.scale=0.5" "scaled;aa.method=none;render.scale=0.5" "fsr;render.upscaler=fsr;render.upscaler_mode=performance")
    list(POP_FRONT _case _name)
    set(_sets "")
    foreach(_one IN LISTS _case)
        list(APPEND _sets --set ${_one})
    endforeach()
    _shot(${_name} ${_sets})
    _compare(none ${_name} 40,40,560,240 _plate)
    _compare(none ${_name} 640,40,600,640 _scene)
    message("${_name}: the plate's mean delta E ${_plate}, the scene's ${_scene}")
    if(_plate GREATER 0)
        message(FATAL_ERROR "${_name}: the opaque plate and its text are not their native image: mean delta E ${_plate}")
    endif()
    if(NOT _scene GREATER 0)
        message(FATAL_ERROR "${_name}: the scene beside the plate is the frame without it, so the choice did nothing")
    endif()
endforeach()
