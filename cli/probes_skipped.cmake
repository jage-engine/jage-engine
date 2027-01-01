# cli.probes_skipped: a probe whose test data is not there ends skipped in an installed engine and fails in a build tree (manual 04, "jage test-scene")
# (cmake -DJAGE=<the build tree's jage> -DINSTALLED=<the jage an install takes> -DREFERENCES=<engine/rhi/tests/ref> -DWORK=<folder> -P probes_skipped.cmake)
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}/no-references")
include("${CMAKE_CURRENT_LIST_DIR}/probe_report.cmake")
set(ENV{JAGE_RHI_NO_NATIVE_DEVICE} 1)

# an installed engine: the probe is named and counted by itself, and the run stays green
set(ENV{JAGE_RHI_REFERENCE_DIR} "${WORK}/no-references")
probes("${INSTALLED}")
if(NOT OUT MATCHES "\n  SKIPPED rhi/reference-set [0-9]+\\.[0-9]+ s: an installed engine does not hold the stored reference [^\n]+\n" OR NOT OUT MATCHES "\n3 probes, 0 failed, 1 not drawn, 1 skipped\n")
    message(FATAL_ERROR "an installed engine does not name and count the probe whose test data it lacks as skipped: exit ${RC}\n${OUT}${ERR}")
endif()
if(OK_reference-set OR NOT WHY_reference-set MATCHES "an installed engine does not hold" OR NOT RAN EQUAL 3 OR NOT FAILED EQUAL 0 OR NOT NOT_DRAWN EQUAL 1 OR NOT SKIPPED EQUAL 1)
    message(FATAL_ERROR "the report does not say what was skipped: ran ${RAN}, failed ${FAILED}, not drawn ${NOT_DRAWN}, skipped ${SKIPPED}, reference-set ${OK_reference-set} \"${WHY_reference-set}\"")
endif()
if(NOT RC EQUAL 0)
    message(FATAL_ERROR "exit ${RC} with a skipped probe, expected 0\n${OUT}${ERR}")
endif()

# a build tree without the same data: the build left it out
probes("${JAGE}")
if(NOT RC EQUAL 1 OR NOT FAILED EQUAL 1 OR NOT SKIPPED EQUAL 0 OR NOT OUT MATCHES "\n  FAIL rhi/reference-set " OR NOT ERR MATCHES "reference-set: this build tree lacks the stored reference ")
    message(FATAL_ERROR "a build tree without a probe's test data: exit ${RC}, failed ${FAILED}, skipped ${SKIPPED}, expected 1, 1 and 0 and an error that names the file\n${OUT}${ERR}")
endif()

# an installed engine that is given the data runs the probe
set(ENV{JAGE_RHI_REFERENCE_DIR} "${REFERENCES}")
probes("${INSTALLED}")
if(NOT RC EQUAL 0 OR NOT SKIPPED EQUAL 0 OR NOT OUT MATCHES "\n  NOT DRAWN rhi/reference-set ")
    message(FATAL_ERROR "an installed engine with the test data at hand: exit ${RC}, skipped ${SKIPPED}, expected 0 and 0\n${OUT}${ERR}")
endif()
file(REMOVE_RECURSE "${WORK}")
