#ifndef BITCASK_CRC32_HPP
#define BITCASK_CRC32_HPP

#include <cstddef>
#include <cstdint>

namespace bitcask {

/// Computes standard IEEE 802.3 CRC32 (polynomial 0xEDB88320).
/// Returns 0 when len == 0 or data == nullptr.
std::uint32_t ComputeCrc32(const std::uint8_t* data, std::size_t len);

}  // namespace bitcask

#endif  // BITCASK_CRC32_HPP
