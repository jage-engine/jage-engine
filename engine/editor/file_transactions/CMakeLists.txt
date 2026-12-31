# Shared with headless document migrations in every profile: the server closure sees these headers and no other editor header.
add_library(jage_file_transactions STATIC src/kept_store.cpp src/file_transaction.cpp)
add_library(jage::file_transactions ALIAS jage_file_transactions)
target_include_directories(jage_file_transactions PUBLIC include)
target_link_libraries(jage_file_transactions PUBLIC jage::core jage::platform)
jage_apply_warnings(jage_file_transactions)
