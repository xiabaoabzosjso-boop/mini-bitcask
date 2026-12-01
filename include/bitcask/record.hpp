#ifndef BITCASK_RECORD_HPP
#define BITCASK_RECORD_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace bitcask {

/// Fixed binary header size: CRC32(4B) + Flags(1B) + KeySize(4B) + ValueSize(4B).
inline constexpr std::size_t kRecordHeaderSize = 13;

/// Fixed Hint header size: CRC32(4B) + KeySize(4B) + RecordOffset(8B) + RecordSize(4B).
inline constexpr std::size_t kHintHeaderSize = 20;

enum class RecordFlags : std::uint8_t {
    Normal = 0x00,
    Tombstone = 0x01,
    BatchPut = 0x02,
    BatchDel = 0x03,
    BatchCommit = 0x04,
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

struct HintRecord {
    std::uint64_t record_offset = 0;
    std::uint32_t record_size = 0;
    std::string key;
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

/// Encodes a hint record into little-endian wire format:
/// CRC32(4B) | KeySize(4B) | RecordOffset(8B) | RecordSize(4B) | Key.
std::vector<std::uint8_t> EncodeHintRecord(const HintRecord& hint);

/// Decodes one hint record from [data, data + len).
/// On Ok, populates out_hint and sets bytes_consumed to the hint byte length.
/// On failure, sets bytes_consumed to 0 and leaves out_hint unmodified.
DecodeStatus DecodeHintRecord(const std::uint8_t* data,
                              std::size_t len,
                              HintRecord& out_hint,
                              std::size_t& bytes_consumed);

}  // namespace bitcask

#endif  // BITCASK_RECORD_HPP
