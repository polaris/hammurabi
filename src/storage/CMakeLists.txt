add_library(hammurabi_storage STATIC file.cpp
                                     file_storage.cpp)

target_include_directories(hammurabi_storage PUBLIC ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(hammurabi_storage PUBLIC hammurabi_raft hammurabi_wire)

hammurabi_target_warnings(hammurabi_storage)
hammurabi_target_sanitizers(hammurabi_storage)
hammurabi_target_clang_tidy(hammurabi_storage)
