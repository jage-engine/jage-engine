# The player binary holds the texts of package verification and none of packing, installing or publishing.
file(STRINGS "${PLAYER}" verify REGEX "holds no signed manifest: install the package again")
if(NOT verify)
    message(FATAL_ERROR "${PLAYER} holds no text of package verification: this check reads nothing")
endif()
file(STRINGS "${PLAYER}" found REGEX "a folder feed installs a platform|jage-export-feeds-seen|index\\.sig\\.next|jage-feed-access|was made before the tool contract|another engine operation runs in")
if(found)
    message(FATAL_ERROR "${PLAYER} links package code it never runs: ${found}")
endif()
