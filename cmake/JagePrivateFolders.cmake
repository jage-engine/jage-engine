# The folders below `parent` that are ours alone and no installed engine holds (manual 01, "Folders an install leaves out"): their lines of
# tools/internal/private.txt, a file only our own tree has.
function(jage_private_folders root parent out)
    set(_folders "")
    if(EXISTS "${root}/tools/internal/private.txt")
        file(STRINGS "${root}/tools/internal/private.txt" _lines REGEX "^${parent}/[A-Za-z0-9_/-]+ ")
        foreach(_line IN LISTS _lines)
            string(REGEX REPLACE "^${parent}/([A-Za-z0-9_/-]+) .*$" "\\1" _folder "${_line}")
            list(APPEND _folders "${_folder}")
        endforeach()
    endif()
    set(${out} "${_folders}" PARENT_SCOPE)
endfunction()
