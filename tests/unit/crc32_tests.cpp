#include <catch2/catch_test_macros.hpp>
#include <hammurabi/wire/crc32.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace {

std::uint32_t crc_of(std::string_view text) {
    return hammurabi::wire::crc32(std::as_bytes(std::span{text}));
}

} // namespace

TEST_CASE("crc32: the standard check value", "[crc32]") {
    // The check value every CRC-32 implementation documents: CRC of the ASCII digits 1 to 9.
    CHECK(crc_of("123456789") == 0xCBF43926U);
}

TEST_CASE("crc32: empty input and single bytes", "[crc32]") {
    CHECK(crc_of("") == 0U);
    CHECK(crc_of("a") == 0xE8B7BE43U);
    CHECK(crc_of("The quick brown fox jumps over the lazy dog") == 0x414FA339U);
}

TEST_CASE("crc32: a single flipped bit changes the checksum", "[crc32]") {
    CHECK(crc_of("hammurabi") != crc_of("hammuraBi"));
}
