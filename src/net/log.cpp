#include "hammurabi/net/log.h"

#include <chrono>
#include <cstdio>
#include <print>
#include <string>
#include <string_view>
#include <utility>

namespace hammurabi::net::log {

namespace {

// One server is one thread (section 5.4), so plain globals are enough.
std::string name_;
level threshold_ = level::info;

std::string_view label(level l) {
    switch (l) {
        case level::debug:
            return "debug";
        case level::info:
            return "info";
        case level::warning:
            return "warn";
        case level::error:
            return "error";
    }
    return "?";
}

} // namespace

void set_name(std::string name) {
    name_ = std::move(name);
}

void set_level(level threshold) {
    threshold_ = threshold;
}

bool enabled(level l) {
    return l >= threshold_;
}

void write(level l, std::string_view message) {
    const auto now = std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now());
    std::println(stderr, "{:%H:%M:%S} {} {:<5} {}", now, name_, label(l), message); // UTC
}

} // namespace hammurabi::net::log
