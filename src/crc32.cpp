#include "bitcask/crc32.hpp"

#include <array>

namespace bitcask {
namespace {

constexpr std::array<std::uint32_t, 256> MakeCrc32Table() {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256U; ++i) {
        std::uint32_t crc = i;
        for (int bit = 0; bit < 8; ++bit) {
            if ((crc & 1U) != 0U) {
                crc = (crc >> 1U) ^ 0xEDB88320U;
            } else {
                crc >>= 1U;
            }
        }
        table[i] = crc;
    }
    return table;
}

}  // namespace

std::uint32_t ComputeCrc32(const std::uint8_t* data, std::size_t len) {
    if (data == nullptr || len == 0) {
        return 0U;
    }

    static constexpr std::array<std::uint32_t, 256> kCrc32Table = MakeCrc32Table();
    std::uint32_t crc = 0xFFFFFFFFU;
    for (std::size_t i = 0; i < len; ++i) {
        const std::uint8_t index = static_cast<std::uint8_t>((crc ^ data[i]) & 0xFFU);
        crc = (crc >> 8U) ^ kCrc32Table[index];
    }
    return crc ^ 0xFFFFFFFFU;
}

}  // namespace bitcask
