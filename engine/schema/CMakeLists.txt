# jage::schema - the component schema: declaration macros, registry, JSON serialisation with
# migrations and validation, generated component docs.
add_library(jage_schema STATIC src/schema.cpp src/keyed.cpp src/csharp.cpp)
add_library(jage::schema ALIAS jage_schema)
target_include_directories(jage_schema PUBLIC include)
target_link_libraries(jage_schema PUBLIC jage::core)
jage_apply_warnings(jage_schema)
