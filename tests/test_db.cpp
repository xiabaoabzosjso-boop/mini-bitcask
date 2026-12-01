#include "bitcask/crc32.hpp"
#include "bitcask/db.hpp"
#include "bitcask/record.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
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
                ("mini_bitcask_test_db_" + std::to_string(ticks) + "_" +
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

void AppendBytes(const std::filesystem::path& file_path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream out(file_path, std::ios::binary | std::ios::app);
    EXPECT_TRUE(out.is_open());
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    out.flush();
    EXPECT_TRUE(static_cast<bool>(out));
}

std::vector<std::uint8_t> ReadAllBytes(const std::filesystem::path& file_path) {
    std::ifstream in(file_path, std::ios::binary);
    EXPECT_TRUE(in.is_open());
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in),
                                     std::istreambuf_iterator<char>());
}

void WriteAllBytes(const std::filesystem::path& file_path,
                   const std::vector<std::uint8_t>& bytes) {
    std::ofstream out(file_path, std::ios::binary | std::ios::trunc);
    EXPECT_TRUE(out.is_open());
    if (!bytes.empty()) {
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    out.flush();
    EXPECT_TRUE(static_cast<bool>(out));
}

void TestBasicCrudAndEdgeCases() {
    TempDir temp;
    const std::filesystem::path db_dir = temp.Path() / "nested" / "db";

    std::unique_ptr<bitcask::DB> db;
    EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
    EXPECT_TRUE(db != nullptr);

    const std::filesystem::path data_file = db_dir / "000001.data";
    EXPECT_TRUE(std::filesystem::exists(data_file));

    std::string value = "untouched";
    EXPECT_EQ(db->Put("", "v"), bitcask::Status::InvalidArgument);
    EXPECT_EQ(db->Del(""), bitcask::Status::InvalidArgument);
    EXPECT_EQ(db->Get("missing", value), bitcask::Status::NotFound);
    EXPECT_EQ(value, "untouched");

    const std::uintmax_t size_before_missing_del = std::filesystem::file_size(data_file);
    EXPECT_EQ(db->Del("missing"), bitcask::Status::NotFound);
    EXPECT_EQ(std::filesystem::file_size(data_file), size_before_missing_del);

    EXPECT_EQ(db->Put("k1", "v1"), bitcask::Status::Ok);
    EXPECT_EQ(db->Get("k1", value), bitcask::Status::Ok);
    EXPECT_EQ(value, "v1");

    // Overwrite existing key.
    EXPECT_EQ(db->Put("k1", "v2"), bitcask::Status::Ok);
    EXPECT_EQ(db->Get("k1", value), bitcask::Status::Ok);
    EXPECT_EQ(value, "v2");

    // Empty value is allowed.
    value = "stale";
    EXPECT_EQ(db->Put("empty_key", ""), bitcask::Status::Ok);
    EXPECT_EQ(db->Get("empty_key", value), bitcask::Status::Ok);
    EXPECT_EQ(value, "");

    // Binary keys and values containing embedded NUL bytes.
    const std::string bin_key("k\0a\x01", 4);
    const std::string bin_val("\0v\0\xFE", 4);
    EXPECT_EQ(db->Put(bin_key, bin_val), bitcask::Status::Ok);
    EXPECT_EQ(db->Get(bin_key, value), bitcask::Status::Ok);
    EXPECT_EQ(value, bin_val);

    // Delete and verify NotFound.
    EXPECT_EQ(db->Del("k1"), bitcask::Status::Ok);
    EXPECT_EQ(db->Get("k1", value), bitcask::Status::NotFound);
    EXPECT_EQ(db->Del("k1"), bitcask::Status::NotFound);

    // Close is idempotent, and operations after Close return IoError.
    db->Close();
    db->Close();
    EXPECT_EQ(db->Put("after_close", "x"), bitcask::Status::IoError);
    EXPECT_EQ(db->Get("empty_key", value), bitcask::Status::IoError);
    EXPECT_EQ(db->Del("empty_key"), bitcask::Status::IoError);
}

void TestPersistenceAcrossRestart() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("alpha", "1"), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("beta", "2"), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("gamma", "3"), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("alpha", "1_new"), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("empty", ""), bitcask::Status::Ok);
        EXPECT_EQ(db->Del("beta"), bitcask::Status::Ok);
        db->Close();
    }

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);

        std::string value;
        EXPECT_EQ(db->Get("alpha", value), bitcask::Status::Ok);
        EXPECT_EQ(value, "1_new");

        EXPECT_EQ(db->Get("beta", value), bitcask::Status::NotFound);

        EXPECT_EQ(db->Get("gamma", value), bitcask::Status::Ok);
        EXPECT_EQ(value, "3");

        value = "non_empty";
        EXPECT_EQ(db->Get("empty", value), bitcask::Status::Ok);
        EXPECT_EQ(value, "");
        db->Close();
    }
}

void TestTailCorruptionRecovery() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();
    const std::filesystem::path data_file = db_dir / "000001.data";

    // Case 1: garbage at offset 0 (corrupt very first record).
    {
        std::error_code ec;
        std::filesystem::create_directories(db_dir, ec);
        EXPECT_TRUE(!ec);
        AppendBytes(data_file, {0x01U, 0x02U, 0x03U, 0x04U, 0x05U});

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
        EXPECT_EQ(std::filesystem::file_size(data_file), std::uintmax_t{0});
        EXPECT_EQ(db->Put("k1", "value1"), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("k2", "value2"), bitcask::Status::Ok);
        db->Close();
    }

    std::uintmax_t valid_size = std::filesystem::file_size(data_file);
    EXPECT_TRUE(valid_size > 0);

    // Case 2: partial header (< 13 bytes) appended at tail.
    {
        std::vector<std::uint8_t> partial =
            bitcask::EncodeRecord({bitcask::RecordFlags::Normal, "k3", "value3"});
        partial.resize(7);
        AppendBytes(data_file, partial);

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
        EXPECT_EQ(std::filesystem::file_size(data_file), valid_size);

        std::string value;
        EXPECT_EQ(db->Get("k1", value), bitcask::Status::Ok);
        EXPECT_EQ(value, "value1");
        EXPECT_EQ(db->Get("k2", value), bitcask::Status::Ok);
        EXPECT_EQ(value, "value2");
        EXPECT_EQ(db->Get("k3", value), bitcask::Status::NotFound);

        EXPECT_EQ(db->Put("k4", "value4"), bitcask::Status::Ok);
        db->Close();
    }

    valid_size = std::filesystem::file_size(data_file);

    // Case 3: partial payload (>= 13 bytes header present, body truncated).
    {
        std::vector<std::uint8_t> partial =
            bitcask::EncodeRecord({bitcask::RecordFlags::Normal, "k5", "longer_payload_5"});
        partial.resize(bitcask::kRecordHeaderSize + 4);
        AppendBytes(data_file, partial);

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
        EXPECT_EQ(std::filesystem::file_size(data_file), valid_size);

        std::string value;
        EXPECT_EQ(db->Get("k4", value), bitcask::Status::Ok);
        EXPECT_EQ(value, "value4");
        EXPECT_EQ(db->Get("k5", value), bitcask::Status::NotFound);
        db->Close();
    }

    // Case 4: CRC mismatch garbage bytes (>= 13 bytes) at tail.
    {
        std::vector<std::uint8_t> garbage(24, 0xAAU);
        // Set small KeySize=2, ValueSize=5 so recovery executes full DecodeRecord -> CrcMismatch.
        WriteUint32LE(garbage.data() + 5, 2U);
        WriteUint32LE(garbage.data() + 9, 5U);
        AppendBytes(data_file, garbage);

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
        EXPECT_EQ(std::filesystem::file_size(data_file), valid_size);
        db->Close();
    }

    // Case 5: InvalidFlags with matching CRC at tail.
    {
        std::vector<std::uint8_t> bad_flags =
            bitcask::EncodeRecord({bitcask::RecordFlags::Normal, "bad", "flags"});
        bad_flags[4] = 0x05U;
        const std::uint32_t crc =
            bitcask::ComputeCrc32(bad_flags.data() + 4, bad_flags.size() - 4);
        WriteUint32LE(bad_flags.data(), crc);
        AppendBytes(data_file, bad_flags);

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
        EXPECT_EQ(std::filesystem::file_size(data_file), valid_size);

        std::string value;
        EXPECT_EQ(db->Get("k1", value), bitcask::Status::Ok);
        EXPECT_EQ(value, "value1");
        EXPECT_EQ(db->Get("k2", value), bitcask::Status::Ok);
        EXPECT_EQ(value, "value2");
        EXPECT_EQ(db->Get("k4", value), bitcask::Status::Ok);
        EXPECT_EQ(value, "value4");
        EXPECT_EQ(db->Get("bad", value), bitcask::Status::NotFound);

        EXPECT_EQ(db->Put("k6", "after_recovery"), bitcask::Status::Ok);
        db->Close();
    }

    // Reopen again to verify post-recovery write persisted cleanly.
    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);

        std::string value;
        EXPECT_EQ(db->Get("k6", value), bitcask::Status::Ok);
        EXPECT_EQ(value, "after_recovery");
        db->Close();
    }
}

void TestReadTamperDetection() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();
    const std::filesystem::path data_file = db_dir / "000001.data";

    std::unique_ptr<bitcask::DB> db;
    EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
    EXPECT_EQ(db->Put("tamper_key", "tamper_value_payload"), bitcask::Status::Ok);

    // Flip 1 byte in the value payload on disk while DB remains open.
    const std::uintmax_t file_len = std::filesystem::file_size(data_file);
    EXPECT_TRUE(file_len > bitcask::kRecordHeaderSize);
    const std::streamoff target_offset = static_cast<std::streamoff>(file_len - 2);

    {
        std::fstream tamper(data_file, std::ios::binary | std::ios::in | std::ios::out);
        EXPECT_TRUE(tamper.is_open());
        tamper.seekg(target_offset, std::ios::beg);
        char ch = 0;
        tamper.get(ch);
        EXPECT_TRUE(static_cast<bool>(tamper));

        ch = static_cast<char>(static_cast<std::uint8_t>(ch) ^ 0x01U);
        tamper.clear();
        tamper.seekp(target_offset, std::ios::beg);
        tamper.put(ch);
        tamper.flush();
        EXPECT_TRUE(static_cast<bool>(tamper));
    }

    std::string out = "preserve_on_error";
    EXPECT_EQ(db->Get("tamper_key", out), bitcask::Status::Corruption);
    EXPECT_EQ(out, "preserve_on_error");
    db->Close();
}

void TestOpenRejectsRegularFilePath() {
    TempDir temp;
    std::error_code ec;
    std::filesystem::create_directories(temp.Path(), ec);
    EXPECT_TRUE(!ec);

    const std::filesystem::path not_a_dir = temp.Path() / "regular_file";
    AppendBytes(not_a_dir, {0x00U});

    std::unique_ptr<bitcask::DB> db;
    EXPECT_EQ(bitcask::DB::Open(not_a_dir, db), bitcask::Status::IoError);
    EXPECT_TRUE(db == nullptr);
}

void TestMiddleRecordCorruptionPreservesFile() {
    // Subcase 1: 3 records, corrupt middle record's value payload -> Corruption & file intact.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();
        const std::filesystem::path data_file = db_dir / "000001.data";

        {
            std::unique_ptr<bitcask::DB> db;
            EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("m1", "first_value"), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("m2", "second_value_payload"), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("m3", "third_value"), bitcask::Status::Ok);
            db->Close();
        }

        const std::size_t rec1_size = bitcask::kRecordHeaderSize + 2U + 11U;
        std::vector<std::uint8_t> bytes = ReadAllBytes(data_file);
        EXPECT_TRUE(bytes.size() > rec1_size + bitcask::kRecordHeaderSize + 10U);
        // Flip one byte inside m2's value payload.
        bytes[rec1_size + bitcask::kRecordHeaderSize + 2U + 4U] ^= 0x01U;
        WriteAllBytes(data_file, bytes);

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Corruption);
        EXPECT_TRUE(db == nullptr);
        EXPECT_EQ(ReadAllBytes(data_file), bytes);
    }

    // Subcase 2: corrupt middle record's ValueSize so it overshoots EOF while m3 remains valid.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();
        const std::filesystem::path data_file = db_dir / "000001.data";

        {
            std::unique_ptr<bitcask::DB> db;
            EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("m1", "first_value"), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("m2", "second_value_payload"), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("m3", "third_value"), bitcask::Status::Ok);
            db->Close();
        }

        const std::size_t rec1_size = bitcask::kRecordHeaderSize + 2U + 11U;
        std::vector<std::uint8_t> bytes = ReadAllBytes(data_file);
        WriteUint32LE(bytes.data() + rec1_size + 9U, 999999U);
        WriteAllBytes(data_file, bytes);

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Corruption);
        EXPECT_TRUE(db == nullptr);
        EXPECT_EQ(ReadAllBytes(data_file), bytes);
    }

    // Subcase 3: uncommitted batch record followed by a valid committed Normal record.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();
        const std::filesystem::path data_file = db_dir / "000001.data";

        {
            std::unique_ptr<bitcask::DB> db;
            EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("a", "1"), bitcask::Status::Ok);
            db->Close();
        }

        AppendBytes(data_file,
                    bitcask::EncodeRecord({bitcask::RecordFlags::BatchPut, "orphan_b", "2"}));
        AppendBytes(data_file,
                    bitcask::EncodeRecord({bitcask::RecordFlags::Normal, "c", "3"}));
        const std::vector<std::uint8_t> expected_bytes = ReadAllBytes(data_file);

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Corruption);
        EXPECT_TRUE(db == nullptr);
        EXPECT_EQ(ReadAllBytes(data_file), expected_bytes);
    }

    // Subcase 4: multiple consecutive corrupt records at end (cannot confirm single tail record).
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();
        const std::filesystem::path data_file = db_dir / "000001.data";

        {
            std::unique_ptr<bitcask::DB> db;
            EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("m1", "first_value"), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("m2", "second_value"), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("m3", "third_value"), bitcask::Status::Ok);
            db->Close();
        }

        const std::size_t rec1_size = bitcask::kRecordHeaderSize + 2U + 11U;
        const std::size_t rec2_size = bitcask::kRecordHeaderSize + 2U + 12U;
        std::vector<std::uint8_t> bytes = ReadAllBytes(data_file);
        bytes[rec1_size + bitcask::kRecordHeaderSize + 3U] ^= 0x01U;
        bytes[rec1_size + rec2_size + bitcask::kRecordHeaderSize + 3U] ^= 0x01U;
        WriteAllBytes(data_file, bytes);

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Corruption);
        EXPECT_TRUE(db == nullptr);
        EXPECT_EQ(ReadAllBytes(data_file), bytes);
    }
}

}  // namespace

int main() {
    TestBasicCrudAndEdgeCases();
    TestPersistenceAcrossRestart();
    TestTailCorruptionRecovery();
    TestReadTamperDetection();
    TestOpenRejectsRegularFilePath();
    TestMiddleRecordCorruptionPreservesFile();

    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed.\n";
        return 1;
    }

    std::cout << "All test_db checks passed.\n";
    return 0;
}
