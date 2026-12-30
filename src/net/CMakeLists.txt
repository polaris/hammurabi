add_library(hammurabi_net STATIC address.cpp
                                 client.cpp
                                 frame_stream.cpp
                                 host.cpp
                                 log.cpp
                                 udp_transport.cpp)

target_include_directories(hammurabi_net PUBLIC ${PROJECT_SOURCE_DIR}/include)
# The only library that may use Asio: the others do not even have it on their include path (section 5.3).
target_link_libraries(hammurabi_net PUBLIC hammurabi_replica hammurabi_storage asio::asio)

hammurabi_target_warnings(hammurabi_net)
hammurabi_target_sanitizers(hammurabi_net)
hammurabi_target_clang_tidy(hammurabi_net)
