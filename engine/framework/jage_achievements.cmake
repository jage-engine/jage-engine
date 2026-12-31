target_sources(jage_framework PRIVATE
    src/achievement_catalog.cpp
    src/achievements.cpp
    src/achievement_records.cpp
    src/achievement_sync.cpp)
target_link_libraries(jage_framework PRIVATE jage::persist)
