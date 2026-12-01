#include "bitcask/crc32.hpp"
#include "bitcask/record.hpp"

#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;

template <typename T, typename U>
void ExpectEq(const T& actual, const U& expected, const char* expr, int line) {
    if (!(actual == expected)) {
        std::cerr << "[FAIL] Line " << line << ": equality failed for " << expr << '\n';
        ++g_failures;
    }
}

#define EXPECT_EQ(actual, expected) ExpectEq((actual), (expected), #actual " == " #expected, __LINE__)

void WriteUint32LE(std::uint8_t* dst, std::uint32_t value) {
    dst[0] = static_cast<std::uint8_t>(value & 0xFFU);
    dst[1] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    dst[2] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
    dst[3] = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
}

void TestCrc32StandardVectors() {
    EXPECT_EQ(bitcask::ComputeCrc32(nullptr, 0), 0x00000000U);

    const std::uint8_t dummy = 0xAAU;
    EXPECT_EQ(bitcask::ComputeCrc32(&dummy, 0), 0x00000000U);

    const char* kCheckInput = "123456789";
    const std::uint32_t crc = bitcask::ComputeCrc32(
        reinterpret_cast<const std::uint8_t*>(kCheckInput), std::strlen(kCheckInput));
    EXPECT_EQ(crc, 0xCBF43926U);
}

void TestNormalRoundTrip() {
    const std::vector<bitcask::Record> cases = {
        {bitcask::RecordFlags::Normal, "hello", "world"},
        {bitcask::RecordFlags::Normal, "empty_value_key", ""},
        {bitcask::RecordFlags::Normal, "", "empty_key_value"},
        {bitcask::RecordFlags::Normal, "", ""},
        {bitcask::RecordFlags::Normal,
         std::string("k\0e\x01y\xFF", 6),
         std::string("\0val\0ue\xFE\x00", 9)},
    };

    for (const auto& input : cases) {
        const std::vector<std::uint8_t> encoded = bitcask::EncodeRecord(input);
        EXPECT_EQ(encoded.size(), bitcask::kRecordHeaderSize + input.key.size() + input.value.size());

        bitcask::Record decoded;
        std::size_t consumed = 9999;
        const bitcask::DecodeStatus status =
            bitcask::DecodeRecord(encoded.data(), encoded.size(), decoded, consumed);
        EXPECT_EQ(status, bitcask::DecodeStatus::Ok);
        EXPECT_EQ(consumed, encoded.size());
        EXPECT_EQ(decoded.flags, input.flags);
        EXPECT_EQ(decoded.key, input.key);
        EXPECT_EQ(decoded.value, input.value);
    }
}

void TestTombstoneRoundTrip() {
    const bitcask::Record tombstone{bitcask::RecordFlags::Tombstone, "deleted:key", ""};
    const std::vector<std::uint8_t> encoded = bitcask::EncodeRecord(tombstone);

    bitcask::Record decoded;
    std::size_t consumed = 0;
    const bitcask::DecodeStatus status =
        bitcask::DecodeRecord(encoded.data(), encoded.size(), decoded, consumed);
    EXPECT_EQ(status, bitcask::DecodeStatus::Ok);
    EXPECT_EQ(consumed, encoded.size());
    EXPECT_EQ(decoded.flags, bitcask::RecordFlags::Tombstone);
    EXPECT_EQ(decoded.key, tombstone.key);
    EXPECT_EQ(decoded.value, tombstone.value);
}

void TestLittleEndianHeaderLayout() {
    // Choose multi-byte sizes to verify little-endian byte order across all 4 bytes.
    const std::string key(0x010203U, 'K');
    const std::string value(0x0405U, 'V');
    const bitcask::Record record{bitcask::RecordFlags::Tombstone, key, value};

    const std::vector<std::uint8_t> encoded = bitcask::EncodeRecord(record);
    EXPECT_EQ(encoded.size(), bitcask::kRecordHeaderSize + key.size() + value.size());

    // Byte 4: Flags
    EXPECT_EQ(encoded[4], static_cast<std::uint8_t>(0x01U));

    // Bytes 5..8: KeySize = 0x00010203 in little-endian -> 03 02 01 00
    EXPECT_EQ(encoded[5], static_cast<std::uint8_t>(0x03U));
    EXPECT_EQ(encoded[6], static_cast<std::uint8_t>(0x02U));
    EXPECT_EQ(encoded[7], static_cast<std::uint8_t>(0x01U));
    EXPECT_EQ(encoded[8], static_cast<std::uint8_t>(0x00U));

    // Bytes 9..12: ValueSize = 0x00000405 in little-endian -> 05 04 00 00
    EXPECT_EQ(encoded[9], static_cast<std::uint8_t>(0x05U));
    EXPECT_EQ(encoded[10], static_cast<std::uint8_t>(0x04U));
    EXPECT_EQ(encoded[11], static_cast<std::uint8_t>(0x00U));
    EXPECT_EQ(encoded[12], static_cast<std::uint8_t>(0x00U));

    // Bytes 0..3: CRC32 over bytes [4..end) in little-endian
    const std::uint32_t expected_crc =
        bitcask::ComputeCrc32(encoded.data() + 4, encoded.size() - 4);
    EXPECT_EQ(encoded[0], static_cast<std::uint8_t>(expected_crc & 0xFFU));
    EXPECT_EQ(encoded[1], static_cast<std::uint8_t>((expected_crc >> 8U) & 0xFFU));
    EXPECT_EQ(encoded[2], static_cast<std::uint8_t>((expected_crc >> 16U) & 0xFFU));
    EXPECT_EQ(encoded[3], static_cast<std::uint8_t>((expected_crc >> 24U) & 0xFFU));
}

void TestTamperDetection() {
    const bitcask::Record original{bitcask::RecordFlags::Normal, "abcde", "1234567"};
    const std::vector<std::uint8_t> encoded = bitcask::EncodeRecord(original);

    // Flip 1 bit in:
    // - CRC byte 0
    // - Flags byte 4 (0x00 -> 0x05 without updating CRC must fail CRC, not InvalidFlags)
    // - KeySize byte 5 (5 -> 4, keeps total_size <= len)
    // - ValueSize byte 9 (7 -> 6, keeps total_size <= len)
    // - Key payload byte 13
    // - Value payload last byte
    const std::vector<std::pair<std::size_t, std::uint8_t>> bit_flips = {
        {0, static_cast<std::uint8_t>(0x01U)},
        {4, static_cast<std::uint8_t>(0x05U)},
        {5, static_cast<std::uint8_t>(0x01U)},
        {9, static_cast<std::uint8_t>(0x01U)},
        {bitcask::kRecordHeaderSize, static_cast<std::uint8_t>(0x01U)},
        {encoded.size() - 1, static_cast<std::uint8_t>(0x80U)},
    };

    for (const auto& [offset, mask] : bit_flips) {
        std::vector<std::uint8_t> corrupted = encoded;
        corrupted[offset] ^= mask;

        bitcask::Record decoded{bitcask::RecordFlags::Tombstone, "sentinel", "keep"};
        std::size_t consumed = 42;
        const bitcask::DecodeStatus status =
            bitcask::DecodeRecord(corrupted.data(), corrupted.size(), decoded, consumed);
        EXPECT_EQ(status, bitcask::DecodeStatus::CrcMismatch);
        EXPECT_EQ(consumed, std::size_t{0});
        EXPECT_EQ(decoded.key, "sentinel");
        EXPECT_EQ(decoded.value, "keep");
    }
}

void TestTruncationAndOverflowGuards() {
    const bitcask::Record record{bitcask::RecordFlags::Normal, "key1", "value123"};
    const std::vector<std::uint8_t> encoded = bitcask::EncodeRecord(record);

    bitcask::Record decoded;
    std::size_t consumed = 77;

    EXPECT_EQ(bitcask::DecodeRecord(nullptr, 0, decoded, consumed), bitcask::DecodeStatus::Truncated);
    EXPECT_EQ(consumed, std::size_t{0});

    for (std::size_t truncated_len = 0; truncated_len < encoded.size(); ++truncated_len) {
        consumed = 77;
        const bitcask::DecodeStatus status =
            bitcask::DecodeRecord(encoded.data(), truncated_len, decoded, consumed);
        EXPECT_EQ(status, bitcask::DecodeStatus::Truncated);
        EXPECT_EQ(consumed, std::size_t{0});
    }

    // Overflow guard: KeySize + ValueSize would overflow uint32_t / 32-bit size_t if added naively.
    std::vector<std::uint8_t> overflow_buf(64, 0U);
    WriteUint32LE(overflow_buf.data() + 5, 0xFFFFFFFCU);
    WriteUint32LE(overflow_buf.data() + 9, 0x00000010U);
    consumed = 77;
    EXPECT_EQ(bitcask::DecodeRecord(overflow_buf.data(), overflow_buf.size(), decoded, consumed),
              bitcask::DecodeStatus::Truncated);
    EXPECT_EQ(consumed, std::size_t{0});
}

void TestInvalidFlagsWithValidCrc() {
    const bitcask::Record base{bitcask::RecordFlags::Normal, "k", "v"};
    for (const std::uint8_t bad_flag : {static_cast<std::uint8_t>(0x05U),
                                        static_cast<std::uint8_t>(0xFFU)}) {
        std::vector<std::uint8_t> encoded = bitcask::EncodeRecord(base);

        // Replace Flags with invalid value (>= 0x05) and recompute CRC so CRC check passes.
        encoded[4] = bad_flag;
        const std::uint32_t new_crc = bitcask::ComputeCrc32(encoded.data() + 4, encoded.size() - 4);
        WriteUint32LE(encoded.data(), new_crc);

        bitcask::Record decoded;
        std::size_t consumed = 99;
        const bitcask::DecodeStatus status =
            bitcask::DecodeRecord(encoded.data(), encoded.size(), decoded, consumed);
        EXPECT_EQ(status, bitcask::DecodeStatus::InvalidFlags);
        EXPECT_EQ(consumed, std::size_t{0});
    }
}

void TestBatchFlagsRoundTrip() {
    std::string commit_payload(4, '\0');
    WriteUint32LE(reinterpret_cast<std::uint8_t*>(commit_payload.data()), 3U);

    const std::vector<bitcask::Record> cases = {
        {bitcask::RecordFlags::BatchPut, "batch_k1", "batch_v1"},
        {bitcask::RecordFlags::BatchDel, "batch_k2", ""},
        {bitcask::RecordFlags::BatchCommit, "", commit_payload},
    };

    for (const auto& input : cases) {
        const std::vector<std::uint8_t> encoded = bitcask::EncodeRecord(input);
        bitcask::Record decoded;
        std::size_t consumed = 0;
        const bitcask::DecodeStatus status =
            bitcask::DecodeRecord(encoded.data(), encoded.size(), decoded, consumed);
        EXPECT_EQ(status, bitcask::DecodeStatus::Ok);
        EXPECT_EQ(consumed, encoded.size());
        EXPECT_EQ(decoded.flags, input.flags);
        EXPECT_EQ(decoded.key, input.key);
        EXPECT_EQ(decoded.value, input.value);
    }
}

void TestSequentialMultiRecordDecode() {
    const bitcask::Record r1{bitcask::RecordFlags::Normal, "alpha", "first-value"};
    const bitcask::Record r2{bitcask::RecordFlags::Tombstone, "beta", ""};

    const std::vector<std::uint8_t> b1 = bitcask::EncodeRecord(r1);
    const std::vector<std::uint8_t> b2 = bitcask::EncodeRecord(r2);

    std::vector<std::uint8_t> stream;
    stream.insert(stream.end(), b1.begin(), b1.end());
    stream.insert(stream.end(), b2.begin(), b2.end());

    std::size_t offset = 0;
    std::size_t consumed = 0;
    bitcask::Record decoded;

    EXPECT_EQ(bitcask::DecodeRecord(stream.data() + offset, stream.size() - offset, decoded, consumed),
              bitcask::DecodeStatus::Ok);
    EXPECT_EQ(consumed, b1.size());
    EXPECT_EQ(decoded.flags, r1.flags);
    EXPECT_EQ(decoded.key, r1.key);
    EXPECT_EQ(decoded.value, r1.value);
    offset += consumed;

    EXPECT_EQ(bitcask::DecodeRecord(stream.data() + offset, stream.size() - offset, decoded, consumed),
              bitcask::DecodeStatus::Ok);
    EXPECT_EQ(consumed, b2.size());
    EXPECT_EQ(decoded.flags, r2.flags);
    EXPECT_EQ(decoded.key, r2.key);
    EXPECT_EQ(decoded.value, r2.value);
    offset += consumed;

    EXPECT_EQ(offset, stream.size());

    // Appending a truncated third record should yield Truncated after the first two succeed.
    stream.push_back(0x11U);
    stream.push_back(0x22U);
    EXPECT_EQ(bitcask::DecodeRecord(stream.data() + offset, stream.size() - offset, decoded, consumed),
              bitcask::DecodeStatus::Truncated);
    EXPECT_EQ(consumed, std::size_t{0});
}

}  // namespace

int main() {
    TestCrc32StandardVectors();
    TestNormalRoundTrip();
    TestTombstoneRoundTrip();
    TestLittleEndianHeaderLayout();
    TestTamperDetection();
    TestTruncationAndOverflowGuards();
    TestInvalidFlagsWithValidCrc();
    TestBatchFlagsRoundTrip();
    TestSequentialMultiRecordDecode();

    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed.\n";
        return 1;
    }

    std::cout << "All test_record checks passed.\n";
    return 0;
}
