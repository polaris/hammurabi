#include "hammurabi/wire/crc32.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace hammurabi::wire {

namespace {

// Bit-reversed form of the polynomial 0x04C11DB7: the reflected CRC shifts right instead of left.
constexpr std::uint32_t polynomial = 0xEDB88320U;

// The CRC of every possible byte, so the main loop handles eight bits per step instead of one.
constexpr std::array<std::uint32_t, 256> make_crc_table() {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t byte = 0; byte < table.size(); ++byte) {
        std::uint32_t crc = byte;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1U) != 0 ? polynomial ^ (crc >> 1U) : crc >> 1U;
        }
        table[byte] = crc;
    }
    return table;
}

constexpr auto crc_table = make_crc_table();

static_assert(crc_table[1] == 0x77073096U, "the second entry of the well-known table");
static_assert(crc_table[255] == 0x2D02EF8DU, "the last entry of the well-known table");

} // namespace

std::uint32_t crc32(std::span<const std::byte> data, std::uint32_t previous) {
    std::uint32_t crc = previous ^ 0xFFFFFFFFU; // undoes the final inversion, so the computation goes on from there
    for (const auto b : data) {
        crc = crc_table[(crc ^ std::to_integer<std::uint32_t>(b)) & 0xFFU] ^ (crc >> 8U);
    }
    return crc ^ 0xFFFFFFFFU;
}

} // namespace hammurabi::wire
