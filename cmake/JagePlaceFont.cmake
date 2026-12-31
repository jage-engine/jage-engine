# cmake -DFROM=<file> -DTO=<file> -P JagePlaceFont.cmake
# Places a font of the source tree into the build tree's share/jage/fonts atomically (temporary copy then rename),
# never mutating JAGE_DEPS_DIR; an existing symlink at TO is unlinked first so its target is never modified.
function(jage_place_font from to)
    if(IS_SYMLINK "${to}")
        file(REMOVE "${to}")
    endif()
    set(_old "")
    if(EXISTS "${to}")
        file(SHA256 "${to}" _old)
    endif()
    file(SHA256 "${from}" _new)
    if(_new STREQUAL _old)
        file(TOUCH_NOCREATE "${to}")
        return()
    endif()
    string(RANDOM LENGTH 12 _tag)
    get_filename_component(_folder "${to}" DIRECTORY)
    file(MAKE_DIRECTORY "${_folder}")
    file(COPY_FILE "${from}" "${to}.${_tag}.tmp")
    file(RENAME "${to}.${_tag}.tmp" "${to}")
endfunction()

jage_place_font("${FROM}" "${TO}")
