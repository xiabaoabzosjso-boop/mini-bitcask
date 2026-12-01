#include "bitcask/crc32.hpp"
#include "bitcask/db.hpp"
#include "bitcask/record.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;
std::uint64_t g_temp_counter = 0;

template <typename T, typename U>
void ExpectEq(const T& actual, const U& expected, const char* expr, int line) {
    if (!(actual == expected)) {
        std::cerr << "[FAIL] Line " << line << ": equality failed for " << expr << '\n';
        ++g_failures;
    }
}

void ExpectTrue(bool condition, const char* expr, int line) {
    if (!condition) {
        std::cerr << "[FAIL] Line " << line << ": condition failed for " << expr << '\n';
        ++g_failures;
    }
}

#define EXPECT_EQ(actual, expected) ExpectEq((actual), (expected), #actual " == " #expected, __LINE__)
#define EXPECT_TRUE(condition) ExpectTrue((condition), #condition, __LINE__)

class TempDir {
public:
    TempDir() {
        const auto ticks = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        ++g_temp_counter;
        path_ = std::filesystem::temp_directory_path() /
                ("mini_bitcask_test_hint_" + std::to_string(ticks) + "_" +
                 std::to_string(g_temp_counter));
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    const std::filesystem::path& Path() const { return path_; }

private:
    std::filesystem::path path_;
};

void WriteUint32LE(std::uint8_t* dst, std::uint32_t value) {
    dst[0] = static_cast<std::uint8_t>(value & 0xFFU);
    dst[1] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    dst[2] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
    dst[3] = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
}

bool EndsWith(const std::string& text, const std::string& suffix) {
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::vector<std::filesystem::path> ListFilesWithSuffix(const std::filesystem::path& dir,
                                                       const std::string& suffix) {
    std::vector<std::filesystem::path> result;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) {
            break;
        }
        if (entry.is_regular_file(ec) && !ec) {
            const std::string name = entry.path().filename().u8string();
            if (EndsWith(name, suffix)) {
                result.push_back(entry.path());
            }
        }
    }
    std::sort(result.begin(), result.end());
    return result;
}

void PopulateAndCompactDataset(const std::filesystem::path& db_dir,
                               const bitcask::Options& opts) {
    std::unique_ptr<bitcask::DB> db;
    EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);

    for (int i = 0; i < 60; ++i) {
        EXPECT_EQ(db->Put("hkey_" + std::to_string(i), "init_val_" + std::to_string(i)),
                  bitcask::Status::Ok);
    }
    for (int round = 1; round <= 3; ++round) {
        for (int i = 0; i < 40; ++i) {
            EXPECT_EQ(db->Put("hkey_" + std::to_string(i),
                              "r" + std::to_string(round) + "_val_" + std::to_string(i)),
                      bitcask::Status::Ok);
        }
    }
    for (int i = 0; i < 15; ++i) {
        EXPECT_EQ(db->Del("hkey_" + std::to_string(i)), bitcask::Status::Ok);
    }

    EXPECT_EQ(db->Compact(), bitcask::Status::Ok);
    db->Close();
}

void VerifyCompactDataset(bitcask::DB& db) {
    for (int i = 0; i < 15; ++i) {
        std::string val;
        EXPECT_EQ(db.Get("hkey_" + std::to_string(i), val), bitcask::Status::NotFound);
    }
    for (int i = 15; i < 40; ++i) {
        std::string val;
        EXPECT_EQ(db.Get("hkey_" + std::to_string(i), val), bitcask::Status::Ok);
        EXPECT_EQ(val, "r3_val_" + std::to_string(i));
    }
    for (int i = 40; i < 60; ++i) {
        std::string val;
        EXPECT_EQ(db.Get("hkey_" + std::to_string(i), val), bitcask::Status::Ok);
        EXPECT_EQ(val, "init_val_" + std::to_string(i));
    }
}

void TestHintCodecRoundTripAndLayout() {
    const std::vector<bitcask::HintRecord> cases = {
        {0ULL, 32U, "alpha"},
        {0x0000010203040506ULL, 0x0708090AU, "big_offset_key"},
        {128ULL, 64U, std::string("bin\0key\xFE\x01", 9)},
        {4096ULL, 20U, ""},
    };

    for (const auto& input : cases) {
        const std::vector<std::uint8_t> encoded = bitcask::EncodeHintRecord(input);
        EXPECT_EQ(encoded.size(), bitcask::kHintHeaderSize + input.key.size());

        bitcask::HintRecord decoded;
        std::size_t consumed = 9999;
        const bitcask::DecodeStatus status =
            bitcask::DecodeHintRecord(encoded.data(), encoded.size(), decoded, consumed);
        EXPECT_EQ(status, bitcask::DecodeStatus::Ok);
        EXPECT_EQ(consumed, encoded.size());
        EXPECT_EQ(decoded.record_offset, input.record_offset);
        EXPECT_EQ(decoded.record_size, input.record_size);
        EXPECT_EQ(decoded.key, input.key);
    }

    // Verify exact little-endian wire layout:
    // CRC32(4B) | KeySize(4B) | RecordOffset(8B) | RecordSize(4B) | Key
    const std::string key(0x0102U, 'H');
    const bitcask::HintRecord layout_hint{0x0102030405060708ULL, 0x11223344U, key};
    const std::vector<std::uint8_t> encoded = bitcask::EncodeHintRecord(layout_hint);
    EXPECT_EQ(encoded.size(), bitcask::kHintHeaderSize + key.size());

    // KeySize = 0x00000102 -> 02 01 00 00
    EXPECT_EQ(encoded[4], static_cast<std::uint8_t>(0x02U));
    EXPECT_EQ(encoded[5], static_cast<std::uint8_t>(0x01U));
    EXPECT_EQ(encoded[6], static_cast<std::uint8_t>(0x00U));
    EXPECT_EQ(encoded[7], static_cast<std::uint8_t>(0x00U));

    // RecordOffset = 0x0102030405060708 -> 08 07 06 05 04 03 02 01
    EXPECT_EQ(encoded[8], static_cast<std::uint8_t>(0x08U));
    EXPECT_EQ(encoded[9], static_cast<std::uint8_t>(0x07U));
    EXPECT_EQ(encoded[10], static_cast<std::uint8_t>(0x06U));
    EXPECT_EQ(encoded[11], static_cast<std::uint8_t>(0x05U));
    EXPECT_EQ(encoded[12], static_cast<std::uint8_t>(0x04U));
    EXPECT_EQ(encoded[13], static_cast<std::uint8_t>(0x03U));
    EXPECT_EQ(encoded[14], static_cast<std::uint8_t>(0x02U));
    EXPECT_EQ(encoded[15], static_cast<std::uint8_t>(0x01U));

    // RecordSize = 0x11223344 -> 44 33 22 11
    EXPECT_EQ(encoded[16], static_cast<std::uint8_t>(0x44U));
    EXPECT_EQ(encoded[17], static_cast<std::uint8_t>(0x33U));
    EXPECT_EQ(encoded[18], static_cast<std::uint8_t>(0x22U));
    EXPECT_EQ(encoded[19], static_cast<std::uint8_t>(0x11U));

    // CRC32 over bytes [4..end)
    const std::uint32_t expected_crc =
        bitcask::ComputeCrc32(encoded.data() + 4, encoded.size() - 4);
    EXPECT_EQ(encoded[0], static_cast<std::uint8_t>(expected_crc & 0xFFU));
    EXPECT_EQ(encoded[1], static_cast<std::uint8_t>((expected_crc >> 8U) & 0xFFU));
    EXPECT_EQ(encoded[2], static_cast<std::uint8_t>((expected_crc >> 16U) & 0xFFU));
    EXPECT_EQ(encoded[3], static_cast<std::uint8_t>((expected_crc >> 24U) & 0xFFU));
}

void TestHintTamperAndTruncationGuards() {
    const bitcask::HintRecord original{4096ULL, 256U, "hint_key_sample"};
    const std::vector<std::uint8_t> encoded = bitcask::EncodeHintRecord(original);

    const std::vector<std::pair<std::size_t, std::uint8_t>> bit_flips = {
        {0, static_cast<std::uint8_t>(0x01U)},
        {4, static_cast<std::uint8_t>(0x01U)},
        {8, static_cast<std::uint8_t>(0x01U)},
        {15, static_cast<std::uint8_t>(0x80U)},
        {16, static_cast<std::uint8_t>(0x01U)},
        {bitcask::kHintHeaderSize, static_cast<std::uint8_t>(0x01U)},
        {encoded.size() - 1, static_cast<std::uint8_t>(0x80U)},
    };

    for (const auto& [offset, mask] : bit_flips) {
        std::vector<std::uint8_t> corrupted = encoded;
        corrupted[offset] ^= mask;

        bitcask::HintRecord decoded{99ULL, 77U, "sentinel"};
        std::size_t consumed = 42;
        const bitcask::DecodeStatus status =
            bitcask::DecodeHintRecord(corrupted.data(), corrupted.size(), decoded, consumed);
        EXPECT_EQ(status, bitcask::DecodeStatus::CrcMismatch);
        EXPECT_EQ(consumed, std::size_t{0});
        EXPECT_EQ(decoded.record_offset, std::uint64_t{99});
        EXPECT_EQ(decoded.record_size, std::uint32_t{77});
        EXPECT_EQ(decoded.key, "sentinel");
    }

    bitcask::HintRecord decoded;
    std::size_t consumed = 88;
    EXPECT_EQ(bitcask::DecodeHintRecord(nullptr, 0, decoded, consumed),
              bitcask::DecodeStatus::Truncated);
    EXPECT_EQ(consumed, std::size_t{0});

    for (std::size_t truncated_len = 0; truncated_len < encoded.size(); ++truncated_len) {
        consumed = 88;
        EXPECT_EQ(bitcask::DecodeHintRecord(encoded.data(), truncated_len, decoded, consumed),
                  bitcask::DecodeStatus::Truncated);
        EXPECT_EQ(consumed, std::size_t{0});
    }

    // Overflow guard on KeySize.
    std::vector<std::uint8_t> overflow_buf(64, 0U);
    WriteUint32LE(overflow_buf.data() + 4, 0xFFFFFFFFU);
    consumed = 88;
    EXPECT_EQ(bitcask::DecodeHintRecord(overflow_buf.data(), overflow_buf.size(), decoded, consumed),
              bitcask::DecodeStatus::Truncated);
    EXPECT_EQ(consumed, std::size_t{0});

    // Sequential multi-hint decode.
    const bitcask::HintRecord h1{0ULL, 30U, "k1"};
    const bitcask::HintRecord h2{30ULL, 45U, "k2"};
    const std::vector<std::uint8_t> b1 = bitcask::EncodeHintRecord(h1);
    const std::vector<std::uint8_t> b2 = bitcask::EncodeHintRecord(h2);

    std::vector<std::uint8_t> stream;
    stream.insert(stream.end(), b1.begin(), b1.end());
    stream.insert(stream.end(), b2.begin(), b2.end());
    stream.push_back(0x01U);
    stream.push_back(0x02U);

    std::size_t offset = 0;
    EXPECT_EQ(bitcask::DecodeHintRecord(stream.data() + offset, stream.size() - offset, decoded, consumed),
              bitcask::DecodeStatus::Ok);
    EXPECT_EQ(consumed, b1.size());
    EXPECT_EQ(decoded.key, h1.key);
    offset += consumed;

    EXPECT_EQ(bitcask::DecodeHintRecord(stream.data() + offset, stream.size() - offset, decoded, consumed),
              bitcask::DecodeStatus::Ok);
    EXPECT_EQ(consumed, b2.size());
    EXPECT_EQ(decoded.key, h2.key);
    offset += consumed;

    EXPECT_EQ(bitcask::DecodeHintRecord(stream.data() + offset, stream.size() - offset, decoded, consumed),
              bitcask::DecodeStatus::Truncated);
    EXPECT_EQ(consumed, std::size_t{0});
}

void TestCompactionGeneratesHintsAndFastRecovery() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    bitcask::Options opts;
    opts.max_file_size = 512;

    PopulateAndCompactDataset(db_dir, opts);

    const auto data_files = ListFilesWithSuffix(db_dir, ".data");
    const auto hint_files = ListFilesWithSuffix(db_dir, ".hint");
    EXPECT_TRUE(data_files.size() >= 3U);
    // All compacted files have .hint; the single trailing active file is empty and has no .hint.
    EXPECT_EQ(hint_files.size(), data_files.size() - 1U);
    EXPECT_TRUE(ListFilesWithSuffix(db_dir, ".data.tmp").empty());
    EXPECT_TRUE(ListFilesWithSuffix(db_dir, ".hint.tmp").empty());

    std::set<std::string> first_hints;
    for (const auto& p : hint_files) {
        first_hints.insert(p.filename().u8string());
    }

    // Drop a stale .hint.tmp file and verify Open cleans it up and recovers from .hint.
    const std::filesystem::path stale_hint_tmp = db_dir / "999999.hint.tmp";
    {
        std::ofstream out(stale_hint_tmp, std::ios::binary | std::ios::trunc);
        EXPECT_TRUE(out.is_open());
        out.write("stale_hint_tmp", 14);
        out.flush();
    }
    EXPECT_TRUE(std::filesystem::exists(stale_hint_tmp));

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        EXPECT_TRUE(!std::filesystem::exists(stale_hint_tmp));
        VerifyCompactDataset(*db);

        // Second compaction should delete old .hint files and emit fresh .hint files.
        EXPECT_EQ(db->Put("hkey_0", "reborn_0"), bitcask::Status::Ok);
        EXPECT_EQ(db->Del("hkey_40"), bitcask::Status::Ok);
        EXPECT_EQ(db->Compact(), bitcask::Status::Ok);
        db->Close();
    }

    const auto second_hints = ListFilesWithSuffix(db_dir, ".hint");
    EXPECT_TRUE(!second_hints.empty());
    for (const auto& p : second_hints) {
        EXPECT_TRUE(first_hints.find(p.filename().u8string()) == first_hints.end());
    }

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        std::string val;
        EXPECT_EQ(db->Get("hkey_0", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "reborn_0");
        EXPECT_EQ(db->Get("hkey_40", val), bitcask::Status::NotFound);
        EXPECT_EQ(db->Get("hkey_39", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "r3_val_39");
        db->Close();
    }
}

void TestOpenActuallyUsesHintSkippingDataValueScan() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    bitcask::Options opts;
    opts.max_file_size = 1024 * 1024;

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("good_key", "good_value_payload"), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("bad_key", "bad_value_payload"), bitcask::Status::Ok);
        EXPECT_EQ(db->Compact(), bitcask::Status::Ok);
        db->Close();
    }

    const auto hint_files = ListFilesWithSuffix(db_dir, ".hint");
    EXPECT_EQ(hint_files.size(), std::size_t{1});

    const auto data_files = ListFilesWithSuffix(db_dir, ".data");
    EXPECT_EQ(data_files.size(), std::size_t{2});
    const std::filesystem::path compacted_data = data_files.front();
    const std::uintmax_t compacted_size = std::filesystem::file_size(compacted_data);
    EXPECT_TRUE(compacted_size > bitcask::kRecordHeaderSize);

    // Corrupt 1 byte of the last record in the compacted .data file without touching .hint.
    // If Open scanned .data, Open would return Status::Corruption; using .hint allows Open to succeed.
    {
        std::fstream tamper(compacted_data, std::ios::binary | std::ios::in | std::ios::out);
        EXPECT_TRUE(tamper.is_open());
        tamper.seekg(static_cast<std::streamoff>(compacted_size - 2), std::ios::beg);
        char byte = 0;
        tamper.get(byte);
        EXPECT_TRUE(static_cast<bool>(tamper));
        tamper.clear();
        tamper.seekp(static_cast<std::streamoff>(compacted_size - 2), std::ios::beg);
        tamper.put(static_cast<char>(static_cast<std::uint8_t>(byte) ^ 0xFFU));
        tamper.flush();
    }

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);

        std::string good_val;
        EXPECT_EQ(db->Get("good_key", good_val), bitcask::Status::Ok);
        EXPECT_EQ(good_val, "good_value_payload");

        std::string bad_val;
        EXPECT_EQ(db->Get("bad_key", bad_val), bitcask::Status::Corruption);
        db->Close();
    }
}

void TestHintCorruptionFallsBackToDataScan() {
    // Subcase 1: 1-byte bit flip in a .hint file.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();
        bitcask::Options opts;
        opts.max_file_size = 512;
        PopulateAndCompactDataset(db_dir, opts);

        const auto hint_files = ListFilesWithSuffix(db_dir, ".hint");
        EXPECT_TRUE(!hint_files.empty());
        const std::filesystem::path target_hint = hint_files.front();
        const std::uintmax_t hint_len = std::filesystem::file_size(target_hint);
        EXPECT_TRUE(hint_len > bitcask::kHintHeaderSize);

        {
            std::fstream tamper(target_hint, std::ios::binary | std::ios::in | std::ios::out);
            EXPECT_TRUE(tamper.is_open());
            tamper.seekg(static_cast<std::streamoff>(hint_len / 2), std::ios::beg);
            char byte = 0;
            tamper.get(byte);
            EXPECT_TRUE(static_cast<bool>(tamper));
            tamper.clear();
            tamper.seekp(static_cast<std::streamoff>(hint_len / 2), std::ios::beg);
            tamper.put(static_cast<char>(static_cast<std::uint8_t>(byte) ^ 0x01U));
            tamper.flush();
        }

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        VerifyCompactDataset(*db);
        db->Close();
    }

    // Subcase 2: mid-record truncation of a .hint file.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();
        bitcask::Options opts;
        opts.max_file_size = 512;
        PopulateAndCompactDataset(db_dir, opts);

        const auto hint_files = ListFilesWithSuffix(db_dir, ".hint");
        EXPECT_TRUE(!hint_files.empty());
        const std::filesystem::path target_hint = hint_files.back();
        const std::uintmax_t hint_len = std::filesystem::file_size(target_hint);
        EXPECT_TRUE(hint_len > 7U);

        std::error_code ec;
        std::filesystem::resize_file(target_hint, hint_len - 5U, ec);
        EXPECT_TRUE(!ec);

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        VerifyCompactDataset(*db);
        db->Close();
    }

    // Subcase 3: 0-byte truncated .hint file for non-empty .data file.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();
        bitcask::Options opts;
        opts.max_file_size = 512;
        PopulateAndCompactDataset(db_dir, opts);

        const auto hint_files = ListFilesWithSuffix(db_dir, ".hint");
        EXPECT_TRUE(!hint_files.empty());
        std::error_code ec;
        std::filesystem::resize_file(hint_files.front(), 0U, ec);
        EXPECT_TRUE(!ec);

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        VerifyCompactDataset(*db);
        db->Close();
    }

    // Subcase 4: valid-CRC hint entry with out-of-bounds offset falls back cleanly.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();
        bitcask::Options opts;
        opts.max_file_size = 512;
        PopulateAndCompactDataset(db_dir, opts);

        const auto hint_files = ListFilesWithSuffix(db_dir, ".hint");
        EXPECT_TRUE(!hint_files.empty());
        const std::vector<std::uint8_t> bogus =
            bitcask::EncodeHintRecord(bitcask::HintRecord{99999999ULL, 32U, "bogus"});
        {
            std::ofstream out(hint_files.front(), std::ios::binary | std::ios::trunc);
            EXPECT_TRUE(out.is_open());
            out.write(reinterpret_cast<const char*>(bogus.data()),
                      static_cast<std::streamsize>(bogus.size()));
            out.flush();
            EXPECT_TRUE(static_cast<bool>(out));
        }

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        VerifyCompactDataset(*db);
        db->Close();
    }
}

void TestMissingHintFallsBackToDataScan() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    bitcask::Options opts;
    opts.max_file_size = 512;
    PopulateAndCompactDataset(db_dir, opts);

    const auto hint_files = ListFilesWithSuffix(db_dir, ".hint");
    EXPECT_TRUE(!hint_files.empty());
    for (const auto& p : hint_files) {
        std::error_code ec;
        EXPECT_TRUE(std::filesystem::remove(p, ec));
        EXPECT_TRUE(!ec);
    }
    EXPECT_TRUE(ListFilesWithSuffix(db_dir, ".hint").empty());

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        VerifyCompactDataset(*db);

        EXPECT_EQ(db->Put("post_fallback", "ok"), bitcask::Status::Ok);
        EXPECT_EQ(db->Del("hkey_39"), bitcask::Status::Ok);
        db->Close();
    }

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        std::string val;
        EXPECT_EQ(db->Get("post_fallback", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "ok");
        EXPECT_EQ(db->Get("hkey_39", val), bitcask::Status::NotFound);
        EXPECT_EQ(db->Get("hkey_38", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "r3_val_38");
        db->Close();
    }
}

void TestHintTruncatedAtEntryBoundaryFallsBackToDataScan() {
    // Subcase 1: truncate .hint cleanly right after the first complete hint entry.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();

        bitcask::Options opts;
        opts.max_file_size = 1024 * 1024;
        {
            std::unique_ptr<bitcask::DB> db;
            EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("alpha", "val_alpha"), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("beta", "val_beta"), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("gamma", "val_gamma"), bitcask::Status::Ok);
            EXPECT_EQ(db->Compact(), bitcask::Status::Ok);
            db->Close();
        }

        const auto hint_files = ListFilesWithSuffix(db_dir, ".hint");
        EXPECT_EQ(hint_files.size(), std::size_t{1});
        const std::filesystem::path hint_path = hint_files.front();

        std::vector<std::uint8_t> hint_bytes;
        {
            std::ifstream in(hint_path, std::ios::binary);
            EXPECT_TRUE(in.is_open());
            hint_bytes.assign(std::istreambuf_iterator<char>(in),
                              std::istreambuf_iterator<char>());
        }

        bitcask::HintRecord first_hint;
        std::size_t first_len = 0;
        EXPECT_EQ(bitcask::DecodeHintRecord(
                      hint_bytes.data(), hint_bytes.size(), first_hint, first_len),
                  bitcask::DecodeStatus::Ok);
        EXPECT_TRUE(first_len > 0U && first_len < hint_bytes.size());

        std::error_code ec;
        std::filesystem::resize_file(hint_path, first_len, ec);
        EXPECT_TRUE(!ec);

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        std::string val;
        EXPECT_EQ(db->Get("alpha", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "val_alpha");
        EXPECT_EQ(db->Get("beta", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "val_beta");
        EXPECT_EQ(db->Get("gamma", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "val_gamma");
        db->Close();
    }

    // Subcase 2: single valid hint entry that does not start at offset 0 / leaves a gap.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();

        bitcask::Options opts;
        opts.max_file_size = 1024 * 1024;
        {
            std::unique_ptr<bitcask::DB> db;
            EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("k1", "value_1"), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("k2", "value_2"), bitcask::Status::Ok);
            EXPECT_EQ(db->Compact(), bitcask::Status::Ok);
            db->Close();
        }

        const auto data_files = ListFilesWithSuffix(db_dir, ".data");
        const auto hint_files = ListFilesWithSuffix(db_dir, ".hint");
        EXPECT_EQ(data_files.size(), std::size_t{2});
        EXPECT_EQ(hint_files.size(), std::size_t{1});

        const std::uint64_t rec1_size = static_cast<std::uint64_t>(bitcask::kRecordHeaderSize + 2U + 7U);
        const std::uint64_t data_size =
            static_cast<std::uint64_t>(std::filesystem::file_size(data_files.front()));
        EXPECT_TRUE(data_size > rec1_size);

        // Only encode the second record (starts at rec1_size != 0).
        const std::vector<std::uint8_t> gapped = bitcask::EncodeHintRecord(
            bitcask::HintRecord{rec1_size, static_cast<std::uint32_t>(data_size - rec1_size), "k2"});
        {
            std::ofstream out(hint_files.front(), std::ios::binary | std::ios::trunc);
            EXPECT_TRUE(out.is_open());
            out.write(reinterpret_cast<const char*>(gapped.data()),
                      static_cast<std::streamsize>(gapped.size()));
            out.flush();
            EXPECT_TRUE(static_cast<bool>(out));
        }

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        std::string val;
        EXPECT_EQ(db->Get("k1", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "value_1");
        EXPECT_EQ(db->Get("k2", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "value_2");
        db->Close();
    }
}

}  // namespace

int main() {
    TestHintCodecRoundTripAndLayout();
    TestHintTamperAndTruncationGuards();
    TestCompactionGeneratesHintsAndFastRecovery();
    TestOpenActuallyUsesHintSkippingDataValueScan();
    TestHintCorruptionFallsBackToDataScan();
    TestMissingHintFallsBackToDataScan();
    TestHintTruncatedAtEntryBoundaryFallsBackToDataScan();

    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed.\n";
        return 1;
    }

    std::cout << "All test_hint checks passed.\n";
    return 0;
}
