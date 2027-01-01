include(Catch)

add_executable(integration_tests client_protocol_tests.cpp
                                 client_tests.cpp
                                 host_tests.cpp
                                 membership_tests.cpp
                                 udp_transport_tests.cpp)

target_link_libraries(integration_tests PRIVATE Catch2::Catch2WithMain hammurabi_net)
target_include_directories(integration_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests) # <support/…>
hammurabi_target_warnings(integration_tests)
hammurabi_target_sanitizers(integration_tests)
hammurabi_target_clang_tidy(integration_tests)

catch_discover_tests(integration_tests ADD_TAGS_AS_LABELS)
