#ifndef HAMMURABI_NET_LOG_H
#define HAMMURABI_NET_LOG_H

#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <utility>

// Logging for the server and the CLI: one line per event on stderr, with time, process name and level. The Raft core
// never logs, because it has no I/O; the host logs what it sees from outside, such as role changes.
namespace hammurabi::net::log {

enum class level : std::uint8_t { debug, info, warning, error };

void set_name(std::string name); // shown in every line, e.g. "node 2"
void set_level(level threshold); // lines below it are dropped; the default is info
[[nodiscard]] bool enabled(level l);
void write(level l, std::string_view message);

// std::format_string keeps the compile-time check of the format string, although the call goes through a wrapper.
template<typename... Args>
void debug(std::format_string<Args...> fmt, Args&&... args) {
    if (enabled(level::debug)) {
        write(level::debug, std::format(fmt, std::forward<Args>(args)...));
    }
}

template<typename... Args>
void info(std::format_string<Args...> fmt, Args&&... args) {
    if (enabled(level::info)) {
        write(level::info, std::format(fmt, std::forward<Args>(args)...));
    }
}

template<typename... Args>
void warning(std::format_string<Args...> fmt, Args&&... args) {
    if (enabled(level::warning)) {
        write(level::warning, std::format(fmt, std::forward<Args>(args)...));
    }
}

template<typename... Args>
void error(std::format_string<Args...> fmt, Args&&... args) {
    write(level::error, std::format(fmt, std::forward<Args>(args)...));
}

} // namespace hammurabi::net::log

#endif // HAMMURABI_NET_LOG_H
