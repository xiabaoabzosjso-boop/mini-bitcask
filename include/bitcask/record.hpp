#ifndef BITCASK_RECORD_HPP
#define BITCASK_RECORD_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace bitcask {

/// Fixed binary header size: CRC32(4B) + Flags(1B) + KeySize(4B) + ValueSize(4B).
inline constexpr std::size_t kRecordHeaderSize = 13;

enum class RecordFlags : std::uint8_t {
    Normal = 0x00,
    Tombstone = 0x01,
};

enum class DecodeStatus : std::uint8_t {
    Ok,
    Truncated,
    InvalidFlags,
    CrcMismatch,
};

struct Record {
    RecordFlags flags = RecordFlags::Normal;
    std::string key;
    std::string value;
};

/// Encodes a record into little-endian wire format:
/// CRC32(4B) | Flags(1B) | KeySize(4B) | ValueSize(4B) | Key | Value.
std::vector<std::uint8_t> EncodeRecord(const Record& record);

/// Decodes one record from [data, data + len).
/// On Ok, populates out_record and sets bytes_consumed to the record byte length.
/// On failure, sets bytes_consumed to 0 and leaves out_record unmodified.
DecodeStatus DecodeRecord(const std::uint8_t* data,
                          std::size_t len,
                          Record& out_record,
                          std::size_t& bytes_consumed);

}  // namespace bitcask

#endif  // BITCASK_RECORD_HPP
