# Built only with -DHAMMURABI_FUZZ=ON (Clang with libFuzzer; see the root CMakeLists.txt).
add_executable(decode_fuzzer decode_fuzzer.cpp)
target_link_libraries(decode_fuzzer PRIVATE hammurabi_raft hammurabi_kv)
hammurabi_target_warnings(decode_fuzzer)
hammurabi_target_sanitizers(decode_fuzzer)
# libFuzzer brings its own main(), which calls LLVMFuzzerTestOneInput.
target_link_options(decode_fuzzer PRIVATE -fsanitize=fuzzer)

add_executable(make_corpus make_corpus.cpp)
target_link_libraries(make_corpus PRIVATE hammurabi_raft hammurabi_kv)
hammurabi_target_warnings(make_corpus)
hammurabi_target_sanitizers(make_corpus)
