# Syncs a project or fixture folder into DST through jage_copy_project (cmake -DSRC=<dir> -DDST=<dir> [-DFILE_LIST=<file>] [-DLAYOUT=ON] -P).
# Removes any file or empty directory in DST that is not in the wanted list, then copies wanted files when changed.
if(NOT DEFINED SRC OR "${SRC}" STREQUAL "" OR NOT DEFINED DST OR "${DST}" STREQUAL "")
    message(FATAL_ERROR "sync_project.cmake requires -DSRC=<dir> and -DDST=<dir>")
endif()
include("${CMAKE_CURRENT_LIST_DIR}/JageSyncProject.cmake")
if(LAYOUT)
    jage_copy_project("${SRC}" "${DST}" LAYOUT)
elseif(DEFINED FILE_LIST AND NOT "${FILE_LIST}" STREQUAL "")
    jage_copy_project("${SRC}" "${DST}" FILE_LIST "${FILE_LIST}")
else()
    jage_copy_project("${SRC}" "${DST}")
endif()
