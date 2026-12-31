# cli.cache_server_timeouts: jage cache-server takes --head-timeout and --idle-timeout in milliseconds of at least 1
# (cmake -DJAGE=<jage> -DWORK=<folder> -P cache_server_timeouts.cmake)
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

foreach(option --head-timeout --idle-timeout)
    foreach(value 0 -5 12x "")
        execute_process(COMMAND "${JAGE}" cache-server --dir "${WORK}/refused" --port 0 ${option} ${value} WORKING_DIRECTORY "${WORK}" OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc TIMEOUT 30)
        if(NOT _rc EQUAL 2 OR NOT _out MATCHES "${option} takes milliseconds, at least 1")
            message(FATAL_ERROR "jage cache-server ${option} '${value}' was not refused: exit ${_rc}\n${_out}${_err}")
        endif()
    endforeach()
endforeach()

# both accepted: the run gets past the options and stops at the next check (a bucket without an endpoint) instead of serving
execute_process(COMMAND "${JAGE}" cache-server --dir "${WORK}/served" --port 0 --head-timeout 300 --idle-timeout 400 --s3-bucket none WORKING_DIRECTORY "${WORK}" OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc TIMEOUT 30)
if(NOT _rc EQUAL 2 OR NOT _out MATCHES "the S3 store needs --s3-endpoint and --s3-bucket" OR _out MATCHES "takes milliseconds")
    message(FATAL_ERROR "jage cache-server --head-timeout 300 --idle-timeout 400 was not accepted: exit ${_rc}\n${_out}${_err}")
endif()
