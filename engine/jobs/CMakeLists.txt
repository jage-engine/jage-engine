# jage::jobs - the job system: workers, work stealing, counters, parallel-for,
# access-inferred scheduling of systems.
add_library(jage_jobs STATIC src/jobs.cpp src/bench.cpp src/load_room.cpp src/load_width.cpp src/jobs_commands.cpp)
add_library(jage::jobs ALIAS jage_jobs)
target_include_directories(jage_jobs PUBLIC include)
target_link_libraries(jage_jobs PUBLIC jage::core jage::platform PRIVATE jage::schema)
jage_apply_warnings(jage_jobs)
