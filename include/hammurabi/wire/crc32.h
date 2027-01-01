#ifndef HAMMURABI_WIRE_CRC32_H
#define HAMMURABI_WIRE_CRC32_H

#include <cstddef>
#include <cstdint>
#include <span>

namespace hammurabi::wire {

// CRC-32 as in zlib, PNG and Ethernet (polynomial 0x04C11DB7, reflected). Detects torn and corrupted records on
// disk (steps 6.3 and 6.4) and tells snapshots apart in InstallSnapshot (step 10.3). The lookup table is computed at
// compile time.
[[nodiscard]] std::uint32_t crc32(std::span<const std::byte> data);

} // namespace hammurabi::wire

#endif // HAMMURABI_WIRE_CRC32_H
