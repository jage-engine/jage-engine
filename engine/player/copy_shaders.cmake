# The shader library a player ships (cmake -DSRC=<library> -DDST=<dir> -P): the engine's.
# A layout made earlier loses every file the library no longer has; splash/precompiled is made after this copy.
file(GLOB_RECURSE _shipped RELATIVE "${DST}" "${DST}/*")
foreach(_file IN LISTS _shipped)
    if(NOT _file MATCHES "^splash/precompiled/" AND NOT EXISTS "${SRC}/${_file}")
        file(REMOVE "${DST}/${_file}")
    endif()
endforeach()
file(COPY "${SRC}/" DESTINATION "${DST}")
