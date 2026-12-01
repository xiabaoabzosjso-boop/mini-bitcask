#include "bitcask/record.hpp"

#include <cstring>
#include <limits>
#include <stdexcept>

#include "bitcask/crc32.hpp"

namespace bitcask {
namespace {

void WriteUint32LE(std::uint8_t* dst, std::uint32_t value) {
    dst[0] = static_cast<std::uint8_t>(value & 0xFFU);
    dst[1] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    dst[2] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
    dst[3] = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
}

std::uint32_t ReadUint32LE(const std::uint8_t* src) {
    return static_cast<std::uint32_t>(src[0]) |
           (static_cast<std::uint32_t>(src[1]) << 8U) |
           (static_cast<std::uint32_t>(src[2]) << 16U) |
           (static_cast<std::uint32_t>(src[3]) << 24U);
}

void WriteUint64LE(std::uint8_t* dst, std::uint64_t value) {
    dst[0] = static_cast<std::uint8_t>(value & 0xFFULL);
    dst[1] = static_cast<std::uint8_t>((value >> 8U) & 0xFFULL);
    dst[2] = static_cast<std::uint8_t>((value >> 16U) & 0xFFULL);
    dst[3] = static_cast<std::uint8_t>((value >> 24U) & 0xFFULL);
    dst[4] = static_cast<std::uint8_t>((value >> 32U) & 0xFFULL);
    dst[5] = static_cast<std::uint8_t>((value >> 40U) & 0xFFULL);
    dst[6] = static_cast<std::uint8_t>((value >> 48U) & 0xFFULL);
    dst[7] = static_cast<std::uint8_t>((value >> 56U) & 0xFFULL);
}

std::uint64_t ReadUint64LE(const std::uint8_t* src) {
    return static_cast<std::uint64_t>(src[0]) |
           (static_cast<std::uint64_t>(src[1]) << 8U) |
           (static_cast<std::uint64_t>(src[2]) << 16U) |
           (static_cast<std::uint64_t>(src[3]) << 24U) |
           (static_cast<std::uint64_t>(src[4]) << 32U) |
           (static_cast<std::uint64_t>(src[5]) << 40U) |
           (static_cast<std::uint64_t>(src[6]) << 48U) |
           (static_cast<std::uint64_t>(src[7]) << 56U);
}

bool TryParseFlags(std::uint8_t raw_flags, RecordFlags& out_flags) {
    switch (raw_flags) {
        case static_cast<std::uint8_t>(RecordFlags::Normal):
            out_flags = RecordFlags::Normal;
            return true;
        case static_cast<std::uint8_t>(RecordFlags::Tombstone):
            out_flags = RecordFlags::Tombstone;
            return true;
        case static_cast<std::uint8_t>(RecordFlags::BatchPut):
            out_flags = RecordFlags::BatchPut;
            return true;
        case static_cast<std::uint8_t>(RecordFlags::BatchDel):
            out_flags = RecordFlags::BatchDel;
            return true;
        case static_cast<std::uint8_t>(RecordFlags::BatchCommit):
            out_flags = RecordFlags::BatchCommit;
            return true;
        default:
            return false;
    }
}

}  // namespace

std::vector<std::uint8_t> EncodeRecord(const Record& record) {
    const std::size_t max_u32 = static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max());
    if (record.key.size() > max_u32 || record.value.size() > max_u32) {
        throw std::length_error("Record key or value exceeds uint32_t size limit");
    }

    const std::size_t key_size = record.key.size();
    const std::size_t value_size = record.value.size();
    const std::size_t max_size = std::numeric_limits<std::size_t>::max();
    if (key_size > max_size - kRecordHeaderSize ||
        value_size > max_size - kRecordHeaderSize - key_size) {
        throw std::length_error("Encoded record size exceeds size_t limit");
    }

    const std::size_t total_size = kRecordHeaderSize + key_size + value_size;
    std::vector<std::uint8_t> buffer(total_size);

    buffer[4] = static_cast<std::uint8_t>(record.flags);
    WriteUint32LE(buffer.data() + 5, static_cast<std::uint32_t>(key_size));
    WriteUint32LE(buffer.data() + 9, static_cast<std::uint32_t>(value_size));

    if (key_size > 0) {
        std::memcpy(buffer.data() + kRecordHeaderSize, record.key.data(), key_size);
    }
    if (value_size > 0) {
        std::memcpy(buffer.data() + kRecordHeaderSize + key_size, record.value.data(), value_size);
    }

    // CRC covers everything after the 4-byte CRC field: Flags | KeySize | ValueSize | Key | Value.
    const std::uint32_t crc = ComputeCrc32(buffer.data() + 4, total_size - 4);
    WriteUint32LE(buffer.data(), crc);
    return buffer;
}

DecodeStatus DecodeRecord(const std::uint8_t* data,
                          std::size_t len,
                          Record& out_record,
                          std::size_t& bytes_consumed) {
    bytes_consumed = 0;

    if (data == nullptr || len < kRecordHeaderSize) {
        return DecodeStatus::Truncated;
    }

    const std::uint32_t expected_crc = ReadUint32LE(data);
    const std::uint8_t raw_flags = data[4];
    const std::uint32_t key_size_u32 = ReadUint32LE(data + 5);
    const std::uint32_t value_size_u32 = ReadUint32LE(data + 9);

    // Check payload length without overflowing key_size + value_size.
    const std::size_t remaining = len - kRecordHeaderSize;
    const std::size_t key_size = static_cast<std::size_t>(key_size_u32);
    const std::size_t value_size = static_cast<std::size_t>(value_size_u32);
    if (key_size > remaining || value_size > (remaining - key_size)) {
        return DecodeStatus::Truncated;
    }

    const std::size_t total_size = kRecordHeaderSize + key_size + value_size;
    const std::uint32_t actual_crc = ComputeCrc32(data + 4, total_size - 4);
    if (actual_crc != expected_crc) {
        return DecodeStatus::CrcMismatch;
    }

    RecordFlags flags = RecordFlags::Normal;
    if (!TryParseFlags(raw_flags, flags)) {
        return DecodeStatus::InvalidFlags;
    }

    out_record.flags = flags;
    if (key_size > 0) {
        out_record.key.assign(reinterpret_cast<const char*>(data + kRecordHeaderSize), key_size);
    } else {
        out_record.key.clear();
    }

    if (value_size > 0) {
        out_record.value.assign(reinterpret_cast<const char*>(data + kRecordHeaderSize + key_size),
                                value_size);
    } else {
        out_record.value.clear();
    }

    bytes_consumed = total_size;
    return DecodeStatus::Ok;
}

std::vector<std::uint8_t> EncodeHintRecord(const HintRecord& hint) {
    const std::size_t max_u32 = static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max());
    if (hint.key.size() > max_u32) {
        throw std::length_error("Hint key exceeds uint32_t size limit");
    }

    const std::size_t key_size = hint.key.size();
    if (key_size > std::numeric_limits<std::size_t>::max() - kHintHeaderSize) {
        throw std::length_error("Encoded hint record size exceeds size_t limit");
    }

    const std::size_t total_size = kHintHeaderSize + key_size;
    std::vector<std::uint8_t> buffer(total_size);

    WriteUint32LE(buffer.data() + 4, static_cast<std::uint32_t>(key_size));
    WriteUint64LE(buffer.data() + 8, hint.record_offset);
    WriteUint32LE(buffer.data() + 16, hint.record_size);

    if (key_size > 0) {
        std::memcpy(buffer.data() + kHintHeaderSize, hint.key.data(), key_size);
    }

    // CRC covers everything after the 4-byte CRC field: KeySize | RecordOffset | RecordSize | Key.
    const std::uint32_t crc = ComputeCrc32(buffer.data() + 4, total_size - 4);
    WriteUint32LE(buffer.data(), crc);
    return buffer;
}

DecodeStatus DecodeHintRecord(const std::uint8_t* data,
                              std::size_t len,
                              HintRecord& out_hint,
                              std::size_t& bytes_consumed) {
    bytes_consumed = 0;

    if (data == nullptr || len < kHintHeaderSize) {
        return DecodeStatus::Truncated;
    }

    const std::uint32_t expected_crc = ReadUint32LE(data);
    const std::uint32_t key_size_u32 = ReadUint32LE(data + 4);
    const std::uint64_t record_offset = ReadUint64LE(data + 8);
    const std::uint32_t record_size = ReadUint32LE(data + 16);

    const std::size_t remaining = len - kHintHeaderSize;
    if (static_cast<std::uint64_t>(key_size_u32) > static_cast<std::uint64_t>(remaining)) {
        return DecodeStatus::Truncated;
    }

    const std::size_t key_size = static_cast<std::size_t>(key_size_u32);
    const std::size_t total_size = kHintHeaderSize + key_size;
    const std::uint32_t actual_crc = ComputeCrc32(data + 4, total_size - 4);
    if (actual_crc != expected_crc) {
        return DecodeStatus::CrcMismatch;
    }

    out_hint.record_offset = record_offset;
    out_hint.record_size = record_size;
    if (key_size > 0) {
        out_hint.key.assign(reinterpret_cast<const char*>(data + kHintHeaderSize), key_size);
    } else {
        out_hint.key.clear();
    }

    bytes_consumed = total_size;
    return DecodeStatus::Ok;
}

}  // namespace bitcask
