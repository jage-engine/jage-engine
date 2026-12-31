# One jage_download under the setting given with -D, for download_retry_test.cmake's refused-setting cases
cmake_minimum_required(VERSION 4.0)
# the policy set the tree is built and tested with; 4.0 is the oldest CMake that generates it
cmake_policy(VERSION 3.28)
include("${JAGE_ROOT}/cmake/JageDownload.cmake")
jage_download("${URL}" "${FILE}" SHA256 ${HASH} st)
