#include "bitcask/db.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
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
                ("mini_bitcask_test_compaction_" + std::to_string(ticks) + "_" +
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
    return result;
}

std::uint64_t TotalDataBytes(const std::filesystem::path& dir) {
    std::uint64_t total = 0;
    std::error_code ec;
    for (const auto& p : ListFilesWithSuffix(dir, ".data")) {
        const std::uintmax_t sz = std::filesystem::file_size(p, ec);
        if (!ec) {
            total += static_cast<std::uint64_t>(sz);
        }
    }
    return total;
}

void TestMultiFileRotationAndReopen() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    bitcask::Options opts;
    opts.max_file_size = 512;

    const int kNumKeys = 60;
    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        for (int i = 0; i < kNumKeys; ++i) {
            const std::string key = "rot_key_" + std::to_string(i);
            const std::string val = "rot_value_payload_" + std::to_string(i);
            EXPECT_EQ(db->Put(key, val), bitcask::Status::Ok);
        }

        const auto data_files = ListFilesWithSuffix(db_dir, ".data");
        EXPECT_TRUE(data_files.size() >= 3U);

        for (int i = 0; i < kNumKeys; ++i) {
            std::string val;
            EXPECT_EQ(db->Get("rot_key_" + std::to_string(i), val), bitcask::Status::Ok);
            EXPECT_EQ(val, "rot_value_payload_" + std::to_string(i));
        }
        db->Close();
    }

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        for (int i = 0; i < kNumKeys; ++i) {
            std::string val;
            EXPECT_EQ(db->Get("rot_key_" + std::to_string(i), val), bitcask::Status::Ok);
            EXPECT_EQ(val, "rot_value_payload_" + std::to_string(i));
        }
        db->Close();
    }
}

void TestCompactionReclaimsSpaceAndPreservesConsistency() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    bitcask::Options opts;
    opts.max_file_size = 512;

    std::unique_ptr<bitcask::DB> db;
    EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);

    // Write 100 keys.
    for (int i = 0; i < 100; ++i) {
        EXPECT_EQ(db->Put("k_" + std::to_string(i), "init_val_" + std::to_string(i)),
                  bitcask::Status::Ok);
    }

    // Overwrite 80 keys 5 times each.
    for (int round = 1; round <= 5; ++round) {
        for (int i = 0; i < 80; ++i) {
            EXPECT_EQ(db->Put("k_" + std::to_string(i),
                              "round_" + std::to_string(round) + "_val_" + std::to_string(i)),
                      bitcask::Status::Ok);
        }
    }

    // Delete 30 keys.
    for (int i = 0; i < 30; ++i) {
        EXPECT_EQ(db->Del("k_" + std::to_string(i)), bitcask::Status::Ok);
    }

    const auto old_files = ListFilesWithSuffix(db_dir, ".data");
    EXPECT_TRUE(old_files.size() >= 3U);
    std::set<std::string> old_names;
    for (const auto& p : old_files) {
        old_names.insert(p.filename().u8string());
    }
    const std::uint64_t bytes_before = TotalDataBytes(db_dir);
    EXPECT_TRUE(bytes_before > 0);

    EXPECT_EQ(db->Compact(), bitcask::Status::Ok);

    const std::uint64_t bytes_after = TotalDataBytes(db_dir);
    EXPECT_TRUE(bytes_after > 0);
    EXPECT_TRUE(bytes_after * 100ULL < bytes_before * 40ULL);
    EXPECT_TRUE(ListFilesWithSuffix(db_dir, ".data.tmp").empty());

    // Ensure all old files were removed.
    for (const auto& p : ListFilesWithSuffix(db_dir, ".data")) {
        EXPECT_TRUE(old_names.find(p.filename().u8string()) == old_names.end());
    }

    auto verify_dataset = [](bitcask::DB& target) {
        for (int i = 0; i < 30; ++i) {
            std::string val;
            EXPECT_EQ(target.Get("k_" + std::to_string(i), val), bitcask::Status::NotFound);
        }
        for (int i = 30; i < 80; ++i) {
            std::string val;
            EXPECT_EQ(target.Get("k_" + std::to_string(i), val), bitcask::Status::Ok);
            EXPECT_EQ(val, "round_5_val_" + std::to_string(i));
        }
        for (int i = 80; i < 100; ++i) {
            std::string val;
            EXPECT_EQ(target.Get("k_" + std::to_string(i), val), bitcask::Status::Ok);
            EXPECT_EQ(val, "init_val_" + std::to_string(i));
        }
    };

    verify_dataset(*db);
    db->Close();
    db.reset();

    // Reopen and verify consistency across restart.
    EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
    verify_dataset(*db);
    db->Close();
}

void TestWritesAfterCompaction() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    bitcask::Options opts;
    opts.max_file_size = 512;

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        for (int i = 0; i < 30; ++i) {
            EXPECT_EQ(db->Put("base_" + std::to_string(i), "v0_" + std::to_string(i)),
                      bitcask::Status::Ok);
        }
        for (int i = 0; i < 30; ++i) {
            EXPECT_EQ(db->Put("base_" + std::to_string(i), "v1_" + std::to_string(i)),
                      bitcask::Status::Ok);
        }

        EXPECT_EQ(db->Compact(), bitcask::Status::Ok);

        EXPECT_EQ(db->Put("after_new_1", "hello"), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("after_new_2", "world"), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("base_5", "v2_updated"), bitcask::Status::Ok);
        EXPECT_EQ(db->Del("base_10"), bitcask::Status::Ok);
        db->Close();
    }

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);

        std::string val;
        EXPECT_EQ(db->Get("after_new_1", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "hello");
        EXPECT_EQ(db->Get("after_new_2", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "world");
        EXPECT_EQ(db->Get("base_5", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "v2_updated");
        EXPECT_EQ(db->Get("base_10", val), bitcask::Status::NotFound);
        EXPECT_EQ(db->Get("base_11", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "v1_11");
        db->Close();
    }
}

void TestCleanupStaleTempFilesOnOpen() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    bitcask::Options opts;
    opts.max_file_size = 512;

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("keep_me", "alive_value"), bitcask::Status::Ok);
        db->Close();
    }

    const std::filesystem::path stale_tmp = db_dir / "999999.data.tmp";
    {
        std::ofstream out(stale_tmp, std::ios::binary | std::ios::trunc);
        EXPECT_TRUE(out.is_open());
        const char garbage[] = "partial_compaction_crash_garbage";
        out.write(garbage, sizeof(garbage));
        out.flush();
        EXPECT_TRUE(static_cast<bool>(out));
    }
    EXPECT_TRUE(std::filesystem::exists(stale_tmp));

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        EXPECT_TRUE(!std::filesystem::exists(stale_tmp));

        std::string val;
        EXPECT_EQ(db->Get("keep_me", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "alive_value");
        db->Close();
    }
}

void TestOldReadOnlyCorruptionVsActiveTailTruncation() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    bitcask::Options opts;
    opts.max_file_size = 128;

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        for (int i = 0; i < 15; ++i) {
            EXPECT_EQ(db->Put("key_" + std::to_string(i), "payload_value_" + std::to_string(i)),
                      bitcask::Status::Ok);
        }
        db->Close();
    }

    auto files = ListFilesWithSuffix(db_dir, ".data");
    EXPECT_TRUE(files.size() >= 3U);
    std::sort(files.begin(), files.end());

    // Corrupt tail of the latest active file: should truncate and recover Ok.
    const std::filesystem::path latest_file = files.back();
    EXPECT_TRUE(std::filesystem::exists(latest_file));
    const std::uintmax_t latest_valid_size = std::filesystem::file_size(latest_file);
    {
        std::ofstream append(latest_file, std::ios::binary | std::ios::app);
        EXPECT_TRUE(append.is_open());
        const char junk[5] = {1, 2, 3, 4, 5};
        append.write(junk, sizeof(junk));
        append.flush();
    }

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        EXPECT_EQ(std::filesystem::file_size(latest_file), latest_valid_size);
        db->Close();
    }

    // Corrupt an old read-only file: Open must fail with Corruption without truncating.
    const std::filesystem::path old_file = files.front();
    const std::uintmax_t old_size = std::filesystem::file_size(old_file);
    EXPECT_TRUE(old_size > 10U);
    {
        std::fstream tamper(old_file, std::ios::binary | std::ios::in | std::ios::out);
        EXPECT_TRUE(tamper.is_open());
        tamper.seekg(static_cast<std::streamoff>(old_size - 1), std::ios::beg);
        char byte = 0;
        tamper.get(byte);
        EXPECT_TRUE(static_cast<bool>(tamper));
        tamper.clear();
        tamper.seekp(static_cast<std::streamoff>(old_size - 1), std::ios::beg);
        tamper.put(static_cast<char>(static_cast<std::uint8_t>(byte) ^ 0xFFU));
        tamper.flush();
    }

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Corruption);
        EXPECT_TRUE(db == nullptr);
        EXPECT_EQ(std::filesystem::file_size(old_file), old_size);
    }
}

void TestCompactEmptyAndAllDeleted() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    bitcask::Options opts;
    opts.max_file_size = 128;

    std::unique_ptr<bitcask::DB> db;
    EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
    EXPECT_EQ(db->Compact(), bitcask::Status::Ok);

    for (int i = 0; i < 20; ++i) {
        EXPECT_EQ(db->Put("tmp_" + std::to_string(i), "val_" + std::to_string(i)),
                  bitcask::Status::Ok);
    }
    for (int i = 0; i < 20; ++i) {
        EXPECT_EQ(db->Del("tmp_" + std::to_string(i)), bitcask::Status::Ok);
    }

    EXPECT_EQ(db->Compact(), bitcask::Status::Ok);
    EXPECT_EQ(TotalDataBytes(db_dir), std::uint64_t{0});

    EXPECT_EQ(db->Put("reborn", "ok"), bitcask::Status::Ok);
    db->Close();

    EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
    std::string val;
    EXPECT_EQ(db->Get("reborn", val), bitcask::Status::Ok);
    EXPECT_EQ(val, "ok");
    EXPECT_EQ(db->Get("tmp_0", val), bitcask::Status::NotFound);
    db->Close();
}

void CreateDirectoryBlocker(const std::filesystem::path& blocker_path) {
    std::error_code ec;
    std::filesystem::create_directories(blocker_path, ec);
    EXPECT_TRUE(!ec);
    std::ofstream marker(blocker_path / "blocker.txt", std::ios::binary | std::ios::trunc);
    EXPECT_TRUE(marker.is_open());
    marker << "block";
    marker.flush();
    EXPECT_TRUE(static_cast<bool>(marker));
}

void TestCompactionPartialPublishFailurePreservesOrder() {
    // Subcase 1: 000002.data goes live, then 000002.hint fails to publish.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("keep", "v_keep"), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("update_me", "v_old"), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("delete_me", "v_gone"), bitcask::Status::Ok);

        const std::filesystem::path blocker = db_dir / "000002.hint";
        CreateDirectoryBlocker(blocker);

        EXPECT_EQ(db->Compact(), bitcask::Status::IoError);
        EXPECT_TRUE(std::filesystem::exists(db_dir / "000002.data"));

        std::error_code ec;
        std::filesystem::remove_all(blocker, ec);
        EXPECT_TRUE(!ec);

        // Same DB object updates one key and deletes another after fault clears.
        EXPECT_EQ(db->Put("update_me", "v_new"), bitcask::Status::Ok);
        EXPECT_EQ(db->Del("delete_me"), bitcask::Status::Ok);

        std::string val;
        EXPECT_EQ(db->Get("keep", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "v_keep");
        EXPECT_EQ(db->Get("update_me", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "v_new");
        EXPECT_EQ(db->Get("delete_me", val), bitcask::Status::NotFound);
        db->Close();
        db.reset();

        // Restart: residual 000002.data must not overwrite v_new or resurrect delete_me.
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
        EXPECT_EQ(db->Get("keep", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "v_keep");
        EXPECT_EQ(db->Get("update_me", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "v_new");
        EXPECT_EQ(db->Get("delete_me", val), bitcask::Status::NotFound);

        // Subsequent compaction cleans up the residual published segment too.
        EXPECT_EQ(db->Compact(), bitcask::Status::Ok);
        EXPECT_TRUE(!std::filesystem::exists(db_dir / "000002.data"));
        db->Close();
    }

    // Subcase 2: first segment (000002.data + .hint) succeeds, second segment fails, then retry Compact.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();

        bitcask::Options opts;
        opts.max_file_size = 64;
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("s1", std::string(40, 'a')), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("s2", std::string(40, 'b')), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("s3", std::string(40, 'c')), bitcask::Status::Ok);

        // Note: initial 3 puts occupy 000001, 000002, 000003. Compact outputs start at 000004, 000005...
        const std::filesystem::path blocker = db_dir / "000005.data";
        CreateDirectoryBlocker(blocker);

        EXPECT_EQ(db->Compact(), bitcask::Status::IoError);
        EXPECT_TRUE(std::filesystem::exists(db_dir / "000004.data"));
        EXPECT_TRUE(std::filesystem::exists(db_dir / "000004.hint"));

        std::error_code ec;
        std::filesystem::remove_all(blocker, ec);
        EXPECT_TRUE(!ec);

        EXPECT_EQ(db->Put("s1", "updated_after_partial_compact"), bitcask::Status::Ok);
        EXPECT_EQ(db->Del("s2"), bitcask::Status::Ok);
        db->Close();
        db.reset();

        // Reopen BEFORE retrying Compact: residual 000004.data/.hint must not clobber updates.
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        std::string val;
        EXPECT_EQ(db->Get("s1", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "updated_after_partial_compact");
        EXPECT_EQ(db->Get("s2", val), bitcask::Status::NotFound);
        EXPECT_EQ(db->Get("s3", val), bitcask::Status::Ok);
        EXPECT_EQ(val, std::string(40, 'c'));

        // Subsequent compaction cleans up all stale segments including 000004.*.
        EXPECT_EQ(db->Compact(), bitcask::Status::Ok);
        EXPECT_TRUE(!std::filesystem::exists(db_dir / "000004.data"));
        EXPECT_TRUE(!std::filesystem::exists(db_dir / "000004.hint"));
        db->Close();
        db.reset();

        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        EXPECT_EQ(db->Get("s1", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "updated_after_partial_compact");
        EXPECT_EQ(db->Get("s2", val), bitcask::Status::NotFound);
        EXPECT_EQ(db->Get("s3", val), bitcask::Status::Ok);
        EXPECT_EQ(val, std::string(40, 'c'));
        db->Close();
    }
}

std::string g_fail_remove_filename;

bool MatchRemoveFaultFilename(const std::filesystem::path& path) {
    return !g_fail_remove_filename.empty() &&
           path.filename().u8string() == g_fail_remove_filename;
}

class ScopedRemoveFault {
public:
    explicit ScopedRemoveFault(const std::string& filename) {
        g_fail_remove_filename = filename;
        bitcask::detail::SetTestRemoveFaultHook(&MatchRemoveFaultFilename);
    }

    ~ScopedRemoveFault() {
        bitcask::detail::SetTestRemoveFaultHook(nullptr);
        g_fail_remove_filename.clear();
    }

    ScopedRemoveFault(const ScopedRemoveFault&) = delete;
    ScopedRemoveFault& operator=(const ScopedRemoveFault&) = delete;
};

void TestRotationCreationFailureKeepsDbUsable() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    bitcask::Options opts;
    opts.max_file_size = 64;
    std::unique_ptr<bitcask::DB> db;
    EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
    EXPECT_EQ(db->Put("k1", std::string(30, 'a')), bitcask::Status::Ok);

    const std::filesystem::path rot_blocker = db_dir / "000002.data";
    CreateDirectoryBlocker(rot_blocker);

    // Next write requires rotation to 000002.data, which fails.
    EXPECT_EQ(db->Put("k2", std::string(30, 'b')), bitcask::Status::IoError);

    // Original DB handle remains usable for reads of existing records.
    std::string val;
    EXPECT_EQ(db->Get("k1", val), bitcask::Status::Ok);
    EXPECT_EQ(val, std::string(30, 'a'));
    EXPECT_EQ(db->Get("k2", val), bitcask::Status::NotFound);

    // Clear the blocker and verify writes and compaction succeed and persist.
    std::error_code ec;
    std::filesystem::remove_all(rot_blocker, ec);
    EXPECT_TRUE(!ec);

    EXPECT_EQ(db->Put("k2", std::string(30, 'b')), bitcask::Status::Ok);
    EXPECT_EQ(db->Put("k3", std::string(30, 'c')), bitcask::Status::Ok);
    EXPECT_EQ(db->Compact(), bitcask::Status::Ok);
    db->Close();
    db.reset();

    EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
    EXPECT_EQ(db->Get("k1", val), bitcask::Status::Ok);
    EXPECT_EQ(val, std::string(30, 'a'));
    EXPECT_EQ(db->Get("k2", val), bitcask::Status::Ok);
    EXPECT_EQ(val, std::string(30, 'b'));
    EXPECT_EQ(db->Get("k3", val), bitcask::Status::Ok);
    EXPECT_EQ(val, std::string(30, 'c'));
    db->Close();
}

void TestCompactionOldFileDeleteFailureKeepsDbUsable() {
    // Subcase 1: fail removing 000001.data during compaction -> stops ascending cleanup,
    // preserves active handle & new index, supports reads/writes, retries cleanup later.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();

        bitcask::Options opts;
        opts.max_file_size = 64;
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("d1", std::string(40, 'x')), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("d2", std::string(40, 'y')), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("d3", std::string(40, 'z')), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("d1", "d1_v2"), bitcask::Status::Ok);
        EXPECT_EQ(db->Del("d2"), bitcask::Status::Ok);

        {
            ScopedRemoveFault fault("000001.data");
            EXPECT_EQ(db->Compact(), bitcask::Status::IoError);
        }

        // Ascending cleanup stopped at 000001.data, so 000001..000004 were not partially deleted
        // out of order.
        EXPECT_TRUE(std::filesystem::exists(db_dir / "000001.data"));
        EXPECT_TRUE(std::filesystem::exists(db_dir / "000002.data"));
        EXPECT_TRUE(std::filesystem::exists(db_dir / "000003.data"));
        EXPECT_TRUE(std::filesystem::exists(db_dir / "000004.data"));

        // Original DB object still reads existing records and accepts new writes.
        std::string val;
        EXPECT_EQ(db->Get("d1", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "d1_v2");
        EXPECT_EQ(db->Get("d2", val), bitcask::Status::NotFound);
        EXPECT_EQ(db->Get("d3", val), bitcask::Status::Ok);
        EXPECT_EQ(val, std::string(40, 'z'));

        EXPECT_EQ(db->Put("d4", "after_delete_failure"), bitcask::Status::Ok);
        EXPECT_EQ(db->Del("d3"), bitcask::Status::Ok);

        // Retry compaction after fault clears: old files (including pending 000001..000004) are removed.
        EXPECT_EQ(db->Compact(), bitcask::Status::Ok);
        EXPECT_TRUE(!std::filesystem::exists(db_dir / "000001.data"));
        EXPECT_TRUE(!std::filesystem::exists(db_dir / "000002.data"));
        EXPECT_TRUE(!std::filesystem::exists(db_dir / "000003.data"));
        EXPECT_TRUE(!std::filesystem::exists(db_dir / "000004.data"));
        db->Close();
        db.reset();

        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        EXPECT_EQ(db->Get("d1", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "d1_v2");
        EXPECT_EQ(db->Get("d2", val), bitcask::Status::NotFound);
        EXPECT_EQ(db->Get("d3", val), bitcask::Status::NotFound);
        EXPECT_EQ(db->Get("d4", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "after_delete_failure");
        db->Close();
    }

    // Subcase 2: all keys deleted so new_file_sizes is empty and active_write_offset_ == 0 after
    // cleanup failure -> subsequent Compact() with no new writes still retries pending cleanup.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("only", "val"), bitcask::Status::Ok);
        EXPECT_EQ(db->Del("only"), bitcask::Status::Ok);

        {
            ScopedRemoveFault fault("000001.data");
            EXPECT_EQ(db->Compact(), bitcask::Status::IoError);
        }
        EXPECT_TRUE(std::filesystem::exists(db_dir / "000001.data"));
        EXPECT_TRUE(std::filesystem::exists(db_dir / "000002.data"));

        std::string val;
        EXPECT_EQ(db->Get("only", val), bitcask::Status::NotFound);

        EXPECT_EQ(db->Compact(), bitcask::Status::Ok);
        EXPECT_TRUE(!std::filesystem::exists(db_dir / "000001.data"));
        EXPECT_TRUE(std::filesystem::exists(db_dir / "000002.data"));
        EXPECT_EQ(db->Put("fresh", "ok"), bitcask::Status::Ok);
        db->Close();
        db.reset();

        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
        EXPECT_EQ(db->Get("only", val), bitcask::Status::NotFound);
        EXPECT_EQ(db->Get("fresh", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "ok");
        db->Close();
    }
}

}  // namespace

int main() {
    TestMultiFileRotationAndReopen();
    TestCompactionReclaimsSpaceAndPreservesConsistency();
    TestWritesAfterCompaction();
    TestCleanupStaleTempFilesOnOpen();
    TestOldReadOnlyCorruptionVsActiveTailTruncation();
    TestCompactEmptyAndAllDeleted();
    TestCompactionPartialPublishFailurePreservesOrder();
    TestRotationCreationFailureKeepsDbUsable();
    TestCompactionOldFileDeleteFailureKeepsDbUsable();

    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed.\n";
        return 1;
    }

    std::cout << "All test_compaction checks passed.\n";
    return 0;
}
