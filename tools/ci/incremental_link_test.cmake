# jage_without_incremental and, in an MSVC-style configure, the cached link flags it rewrote (manual 01, "Incremental links")
# Usage: cmake -DJAGE_ROOT=<repo> [-DLIVE=<flags>|<flags>...] -P incremental_link_test.cmake
cmake_minimum_required(VERSION 4.0)
include("${JAGE_ROOT}/cmake/JageIncrementalLink.cmake")
set(cases
    "/debug /INCREMENTAL|/debug /INCREMENTAL:NO"
    "/debug /INCREMENTAL:YES|/debug /INCREMENTAL:NO"
    "/debug|/debug /INCREMENTAL:NO"
    "/DEBUG /INCREMENTAL:NO|/DEBUG /INCREMENTAL:NO"
    "/debug /incremental /OPT:REF -INCREMENTAL|/debug /OPT:REF /INCREMENTAL:NO"
    "/INCREMENTAL:NO /debug|/debug /INCREMENTAL:NO"
    "/INCREMENTALX /debug|/INCREMENTALX /debug /INCREMENTAL:NO"
    "|/INCREMENTAL:NO")
foreach(c IN LISTS cases)
    string(REPLACE "|" ";" pair "${c}")
    list(GET pair 0 in)
    list(GET pair 1 want)
    jage_without_incremental(got "${in}")
    if(NOT got STREQUAL want)
        message(SEND_ERROR "jage_without_incremental(\"${in}\") gave \"${got}\", expected \"${want}\"")
    endif()
    jage_without_incremental(again "${got}")
    if(NOT again STREQUAL got)
        message(SEND_ERROR "jage_without_incremental is not idempotent on \"${got}\": \"${again}\"")
    endif()
endforeach()
string(REPLACE "|" ";" live "${LIVE}")
foreach(flags IN LISTS live)
    if(NOT flags MATCHES "(^| )/INCREMENTAL:NO$" OR flags MATCHES "[/-][Ii][Nn][Cc][Rr][Ee][Mm][Ee][Nn][Tt][Aa][Ll](:[Yy][Ee][Ss])?( |$)")
        message(SEND_ERROR "the configure links with \"${flags}\", which lets link.exe write .ilk files")
    endif()
endforeach()
