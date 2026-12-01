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
                ("mini_bitcask_test_batch_" + std::to_string(ticks) + "_" +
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
    if (!bytes.empty()) {
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    out.flush();
    EXPECT_TRUE(static_cast<bool>(out));
}

void TestWriteBatchLifecycleAndEmptyBatch() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    bitcask::WriteBatch batch;
    EXPECT_TRUE(batch.Empty());
    EXPECT_EQ(batch.Size(), std::size_t{0});

    batch.Put("a", "1");
    batch.Del("b");
    EXPECT_TRUE(!batch.Empty());
    EXPECT_EQ(batch.Size(), std::size_t{2});

    batch.Clear();
    EXPECT_TRUE(batch.Empty());
    EXPECT_EQ(batch.Size(), std::size_t{0});

    std::unique_ptr<bitcask::DB> db;
    EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
    EXPECT_EQ(db->Write(batch), bitcask::Status::Ok);
    db->Close();

    EXPECT_EQ(std::filesystem::file_size(db_dir / "000001.data"), std::uintmax_t{0});
}

void TestBasicAtomicCommitAndRestart() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("existing", "old"), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("keep_me", "stay"), bitcask::Status::Ok);

        bitcask::WriteBatch batch;
        batch.Put("k1", "v1");
        batch.Put("k2", "v2");
        batch.Put("k1", "v1_overwritten");
        batch.Put("k3", "v3");
        batch.Del("k2");
        batch.Del("existing");
        batch.Del("absent_key");
        batch.Put("empty_val", "");

        EXPECT_EQ(batch.Size(), std::size_t{8});
        EXPECT_EQ(db->Write(batch), bitcask::Status::Ok);

        auto verify = [](bitcask::DB& target) {
            std::string val;
            EXPECT_EQ(target.Get("k1", val), bitcask::Status::Ok);
            EXPECT_EQ(val, "v1_overwritten");
            EXPECT_EQ(target.Get("k2", val), bitcask::Status::NotFound);
            EXPECT_EQ(target.Get("k3", val), bitcask::Status::Ok);
            EXPECT_EQ(val, "v3");
            EXPECT_EQ(target.Get("existing", val), bitcask::Status::NotFound);
            EXPECT_EQ(target.Get("keep_me", val), bitcask::Status::Ok);
            EXPECT_EQ(val, "stay");
            EXPECT_EQ(target.Get("absent_key", val), bitcask::Status::NotFound);
            EXPECT_EQ(target.Get("empty_val", val), bitcask::Status::Ok);
            EXPECT_EQ(val, "");
        };

        verify(*db);
        db->Close();
        db.reset();

        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
        verify(*db);
        db->Close();
    }
}

void TestInvalidArgumentRejectsWholeBatch() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();
    const std::filesystem::path data_file = db_dir / "000001.data";

    std::uintmax_t size_before = 0;
    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("safe", "before"), bitcask::Status::Ok);
        db->Close();
        size_before = std::filesystem::file_size(data_file);
    }

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);

        bitcask::WriteBatch bad_put_batch;
        bad_put_batch.Put("should_not_exist_1", "val1");
        bad_put_batch.Put("", "invalid_empty_key");
        bad_put_batch.Put("should_not_exist_2", "val2");
        EXPECT_EQ(db->Write(bad_put_batch), bitcask::Status::InvalidArgument);

        bitcask::WriteBatch bad_del_batch;
        bad_del_batch.Put("should_not_exist_3", "val3");
        bad_del_batch.Del("");
        EXPECT_EQ(db->Write(bad_del_batch), bitcask::Status::InvalidArgument);

        std::string val;
        EXPECT_EQ(db->Get("safe", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "before");
        EXPECT_EQ(db->Get("should_not_exist_1", val), bitcask::Status::NotFound);
        EXPECT_EQ(db->Get("should_not_exist_2", val), bitcask::Status::NotFound);
        EXPECT_EQ(db->Get("should_not_exist_3", val), bitcask::Status::NotFound);
        db->Close();
    }

    EXPECT_EQ(std::filesystem::file_size(data_file), size_before);

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
        std::string val;
        EXPECT_EQ(db->Get("safe", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "before");
        EXPECT_EQ(db->Get("should_not_exist_1", val), bitcask::Status::NotFound);
        db->Close();
    }
}

void TestCrashPartialBatchAutoRollback() {
    // Sub-case 1: Uncommitted BatchPut records without BatchCommit.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();
        const std::filesystem::path data_file = db_dir / "000001.data";

        {
            std::unique_ptr<bitcask::DB> db;
            EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("base", "1"), bitcask::Status::Ok);
            db->Close();
        }

        const std::uintmax_t base_size = std::filesystem::file_size(data_file);
        EXPECT_TRUE(base_size > 0);

        const std::vector<std::uint8_t> rec1 =
            bitcask::EncodeRecord({bitcask::RecordFlags::BatchPut, "uncommitted_1", "val_1"});
        const std::vector<std::uint8_t> rec2 =
            bitcask::EncodeRecord({bitcask::RecordFlags::BatchPut, "uncommitted_2", "val_2"});
        AppendBytes(data_file, rec1);
        AppendBytes(data_file, rec2);
        EXPECT_EQ(std::filesystem::file_size(data_file), base_size + rec1.size() + rec2.size());

        {
            std::unique_ptr<bitcask::DB> db;
            EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
            EXPECT_EQ(std::filesystem::file_size(data_file), base_size);

            std::string val;
            EXPECT_EQ(db->Get("base", val), bitcask::Status::Ok);
            EXPECT_EQ(val, "1");
            EXPECT_EQ(db->Get("uncommitted_1", val), bitcask::Status::NotFound);
            EXPECT_EQ(db->Get("uncommitted_2", val), bitcask::Status::NotFound);

            EXPECT_EQ(db->Put("after_rollback", "ok"), bitcask::Status::Ok);
            db->Close();
        }

        {
            std::unique_ptr<bitcask::DB> db;
            EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
            std::string val;
            EXPECT_EQ(db->Get("base", val), bitcask::Status::Ok);
            EXPECT_EQ(val, "1");
            EXPECT_EQ(db->Get("after_rollback", val), bitcask::Status::Ok);
            EXPECT_EQ(val, "ok");
            EXPECT_EQ(db->Get("uncommitted_1", val), bitcask::Status::NotFound);
            db->Close();
        }
    }

    // Sub-case 2: Uncommitted BatchDel + BatchPut must NOT delete existing key.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();
        const std::filesystem::path data_file = db_dir / "000001.data";

        {
            std::unique_ptr<bitcask::DB> db;
            EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("base", "1"), bitcask::Status::Ok);
            db->Close();
        }
        const std::uintmax_t base_size = std::filesystem::file_size(data_file);

        AppendBytes(data_file, bitcask::EncodeRecord({bitcask::RecordFlags::BatchDel, "base", ""}));
        AppendBytes(data_file, bitcask::EncodeRecord({bitcask::RecordFlags::BatchPut, "ghost", "v"}));

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
        EXPECT_EQ(std::filesystem::file_size(data_file), base_size);

        std::string val;
        EXPECT_EQ(db->Get("base", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "1");
        EXPECT_EQ(db->Get("ghost", val), bitcask::Status::NotFound);
        db->Close();
    }

    // Sub-case 3: BatchCommit with mismatched count or truncated commit record rolls back whole batch.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();
        const std::filesystem::path data_file = db_dir / "000001.data";

        {
            std::unique_ptr<bitcask::DB> db;
            EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("base", "1"), bitcask::Status::Ok);
            db->Close();
        }
        const std::uintmax_t base_size = std::filesystem::file_size(data_file);

        AppendBytes(data_file, bitcask::EncodeRecord({bitcask::RecordFlags::BatchPut, "bad_1", "v1"}));
        AppendBytes(data_file, bitcask::EncodeRecord({bitcask::RecordFlags::BatchPut, "bad_2", "v2"}));

        std::uint8_t wrong_count[4]{};
        WriteUint32LE(wrong_count, 5U);
        AppendBytes(data_file,
                    bitcask::EncodeRecord(
                        {bitcask::RecordFlags::BatchCommit,
                         "",
                         std::string(reinterpret_cast<const char*>(wrong_count), 4)}));

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
        EXPECT_EQ(std::filesystem::file_size(data_file), base_size);

        std::string val;
        EXPECT_EQ(db->Get("base", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "1");
        EXPECT_EQ(db->Get("bad_1", val), bitcask::Status::NotFound);
        EXPECT_EQ(db->Get("bad_2", val), bitcask::Status::NotFound);
        db->Close();
    }

    // Sub-case 4: Truncated BatchCommit after valid BatchPut records rolls back entire batch.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();
        const std::filesystem::path data_file = db_dir / "000001.data";

        {
            std::unique_ptr<bitcask::DB> db;
            EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("base", "1"), bitcask::Status::Ok);
            db->Close();
        }
        const std::uintmax_t base_size = std::filesystem::file_size(data_file);

        AppendBytes(data_file, bitcask::EncodeRecord({bitcask::RecordFlags::BatchPut, "half_1", "v1"}));
        std::uint8_t count_one[4]{};
        WriteUint32LE(count_one, 1U);
        std::vector<std::uint8_t> commit_bytes = bitcask::EncodeRecord(
            {bitcask::RecordFlags::BatchCommit,
             "",
             std::string(reinterpret_cast<const char*>(count_one), 4)});
        commit_bytes.resize(7);
        AppendBytes(data_file, commit_bytes);

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
        EXPECT_EQ(std::filesystem::file_size(data_file), base_size);

        std::string val;
        EXPECT_EQ(db->Get("base", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "1");
        EXPECT_EQ(db->Get("half_1", val), bitcask::Status::NotFound);
        db->Close();
    }

    // Sub-case 5: Uncommitted batch in historical (non-latest) file fails with Corruption.
    {
        TempDir temp;
        const std::filesystem::path& db_dir = temp.Path();

        {
            std::unique_ptr<bitcask::DB> db;
            EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Ok);
            EXPECT_EQ(db->Put("base", "1"), bitcask::Status::Ok);
            db->Close();
        }

        AppendBytes(db_dir / "000001.data",
                    bitcask::EncodeRecord({bitcask::RecordFlags::BatchPut, "orphan", "v"}));
        AppendBytes(db_dir / "000002.data",
                    bitcask::EncodeRecord({bitcask::RecordFlags::Normal, "newer", "2"}));

        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, db), bitcask::Status::Corruption);
    }
}

void TestBatchNeverSplitsAcrossFiles() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    bitcask::Options opts;
    opts.max_file_size = 200;

    std::uintmax_t file1_size_before = 0;
    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("base", "1"), bitcask::Status::Ok);
        db->Close();
        file1_size_before = std::filesystem::file_size(db_dir / "000001.data");
    }

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);

        bitcask::WriteBatch batch;
        for (int i = 0; i < 6; ++i) {
            batch.Put("rot_k" + std::to_string(i), "payload_value_" + std::to_string(i));
        }
        EXPECT_EQ(db->Write(batch), bitcask::Status::Ok);
        db->Close();
    }

    EXPECT_EQ(std::filesystem::file_size(db_dir / "000001.data"), file1_size_before);
    EXPECT_TRUE(std::filesystem::exists(db_dir / "000002.data"));
    EXPECT_TRUE(std::filesystem::file_size(db_dir / "000002.data") > 200U);

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        std::string val;
        EXPECT_EQ(db->Get("base", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "1");
        for (int i = 0; i < 6; ++i) {
            EXPECT_EQ(db->Get("rot_k" + std::to_string(i), val), bitcask::Status::Ok);
            EXPECT_EQ(val, "payload_value_" + std::to_string(i));
        }
        db->Close();
    }
}

void TestCompactionCompatibilityWithBatch() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    bitcask::Options opts;
    opts.max_file_size = 512;

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);

        EXPECT_EQ(db->Put("normal_keep", "nv1"), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("normal_del", "nv2"), bitcask::Status::Ok);

        for (int b = 0; b < 5; ++b) {
            bitcask::WriteBatch batch;
            for (int i = 0; i < 10; ++i) {
                batch.Put("bk_" + std::to_string(i),
                          "b" + std::to_string(b) + "_val_" + std::to_string(i));
            }
            if (b == 2) {
                batch.Del("normal_del");
            }
            if (b == 4) {
                batch.Del("bk_0");
                batch.Del("bk_1");
            }
            EXPECT_EQ(db->Write(batch), bitcask::Status::Ok);
        }

        EXPECT_EQ(db->Compact(), bitcask::Status::Ok);

        auto verify = [](bitcask::DB& target) {
            std::string val;
            EXPECT_EQ(target.Get("normal_keep", val), bitcask::Status::Ok);
            EXPECT_EQ(val, "nv1");
            EXPECT_EQ(target.Get("normal_del", val), bitcask::Status::NotFound);
            EXPECT_EQ(target.Get("bk_0", val), bitcask::Status::NotFound);
            EXPECT_EQ(target.Get("bk_1", val), bitcask::Status::NotFound);
            for (int i = 2; i < 10; ++i) {
                EXPECT_EQ(target.Get("bk_" + std::to_string(i), val), bitcask::Status::Ok);
                EXPECT_EQ(val, "b4_val_" + std::to_string(i));
            }
        };

        verify(*db);
        db->Close();
        db.reset();

        // Reopen with .hint files present.
        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        verify(*db);
        db->Close();
        db.reset();

        // Remove .hint files to ensure compacted .data files use clean RecordFlags::Normal.
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(db_dir, ec)) {
            if (!ec && entry.path().extension() == ".hint") {
                std::filesystem::remove(entry.path(), ec);
            }
        }

        EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
        verify(*db);
        db->Close();
    }
}

void TestSyncOnWriteBatchAndCloseSafety() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    bitcask::Options opts;
    opts.sync_on_write = true;

    bitcask::WriteBatch batch;
    batch.Put("sync_k1", "sync_v1");
    batch.Put("sync_k2", "sync_v2");

    std::unique_ptr<bitcask::DB> db;
    EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
    EXPECT_EQ(db->Write(batch), bitcask::Status::Ok);
    db->Close();

    EXPECT_EQ(db->Write(batch), bitcask::Status::IoError);
    db.reset();

    EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
    std::string val;
    EXPECT_EQ(db->Get("sync_k1", val), bitcask::Status::Ok);
    EXPECT_EQ(val, "sync_v1");
    EXPECT_EQ(db->Get("sync_k2", val), bitcask::Status::Ok);
    EXPECT_EQ(val, "sync_v2");
    db->Close();
}

}  // namespace

int main() {
    TestWriteBatchLifecycleAndEmptyBatch();
    TestBasicAtomicCommitAndRestart();
    TestInvalidArgumentRejectsWholeBatch();
    TestCrashPartialBatchAutoRollback();
    TestBatchNeverSplitsAcrossFiles();
    TestCompactionCompatibilityWithBatch();
    TestSyncOnWriteBatchAndCloseSafety();

    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed.\n";
        return 1;
    }

    std::cout << "All test_batch checks passed.\n";
    return 0;
}
