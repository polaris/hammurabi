#ifndef HAMMURABI_SIM_STRING_MAKERS_H
#define HAMMURABI_SIM_STRING_MAKERS_H

#include "sim/history.h"

#include <catch2/catch_tostring.hpp>

#include <format>
#include <string>

// Lets Catch2 print recorded operations in failed assertions, using the formatter from sim/history.h.
//
// Every test file that puts a recorded_op into an assertion must include this header: otherwise that file
// instantiates Catch's default StringMaker for the same type (an ODR violation), and the output silently falls back
// to "{?}". Hence "IWYU pragma: keep" at the include sites.
template<>
struct Catch::StringMaker<hammurabi::sim::recorded_op> {
    static std::string convert(const hammurabi::sim::recorded_op& op) { return std::format("{}", op); }
};

#endif // HAMMURABI_SIM_STRING_MAKERS_H
