#include "bitcask/db.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

std::atomic<int> g_failures{0};
std::uint64_t g_temp_counter = 0;
std::mutex g_log_mutex;

void RecordFailure(const std::string& msg) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    std::cerr << msg << '\n';
    g_failures.fetch_add(1, std::memory_order_relaxed);
}

template <typename T, typename U>
void ExpectEq(const T& actual, const U& expected, const char* expr, int line) {
    if (!(actual == expected)) {
        RecordFailure("[FAIL] Line " + std::to_string(line) + ": equality failed for " + expr);
    }
}

void ExpectTrue(bool condition, const char* expr, int line) {
    if (!condition) {
        RecordFailure("[FAIL] Line " + std::to_string(line) + ": condition failed for " + expr);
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
                ("mini_bitcask_test_concurrency_" + std::to_string(ticks) + "_" +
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

std::string MakeKey(int key_idx) {
    return "ckey_" + std::to_string(key_idx);
}

std::string MakeKeyPrefix(int key_idx) {
    return "v_" + std::to_string(key_idx) + "_w";
}

std::string MakeKeySuffix(int key_idx) {
    return "_" + std::string(40, static_cast<char>('a' + (key_idx % 26)));
}

std::string MakeValidValue(int key_idx, int writer_id, std::uint64_t seq) {
    return MakeKeyPrefix(key_idx) + std::to_string(writer_id) + "_s" + std::to_string(seq) +
           MakeKeySuffix(key_idx);
}

bool IsValidValueForKey(int key_idx, const std::string& value) {
    const std::string prefix = MakeKeyPrefix(key_idx);
    const std::string suffix = MakeKeySuffix(key_idx);
    if (value.size() < prefix.size() + suffix.size() + 3U) {
        return false;
    }
    if (value.compare(0, prefix.size(), prefix) != 0) {
        return false;
    }
    if (value.compare(value.size() - suffix.size(), suffix.size(), suffix) != 0) {
        return false;
    }
    const std::size_t mid_start = prefix.size();
    const std::size_t mid_end = value.size() - suffix.size();
    const std::size_t seq_tag = value.find("_s", mid_start);
    return seq_tag != std::string::npos && seq_tag > mid_start && seq_tag + 2U < mid_end;
}

void TestConcurrentMixedReadWriteCompact() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    constexpr int kNumKeys = 100;
    constexpr int kWriterThreads = 2;
    constexpr int kReaderThreads = 4;
    constexpr int kOpsPerWriter = 2000;
    constexpr int kMinReadsPerReader = 2500;

    bitcask::Options opts;
    opts.max_file_size = 2048ULL;
    opts.sync_on_write = false;

    std::unique_ptr<bitcask::DB> db;
    EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
    if (!db) {
        return;
    }

    for (int i = 0; i < kNumKeys; ++i) {
        EXPECT_EQ(db->Put(MakeKey(i), MakeValidValue(i, 9, 0)), bitcask::Status::Ok);
    }

    std::atomic<int> ready_threads{0};
    std::atomic<bool> start_go{false};
    std::atomic<int> writers_done{0};
    std::atomic<std::uint64_t> total_writes{0};
    std::atomic<std::uint64_t> total_reads{0};
    std::atomic<std::uint64_t> ok_reads{0};
    std::atomic<std::uint64_t> total_compacts{0};
    std::atomic<std::uint64_t> unexpected_errors{0};

    const int total_workers = kWriterThreads + kReaderThreads + 1;

    std::vector<std::thread> threads;
    threads.reserve(static_cast<std::size_t>(total_workers));

    // 2 writer threads executing Put and Del concurrently.
    for (int w = 0; w < kWriterThreads; ++w) {
        threads.emplace_back([&, w]() {
            std::mt19937_64 rng(0x9E3779B97F4A7C15ULL + static_cast<std::uint64_t>(w));
            ready_threads.fetch_add(1, std::memory_order_release);
            while (!start_go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            for (int op = 0; op < kOpsPerWriter; ++op) {
                const int key_idx = static_cast<int>(rng() % static_cast<std::uint64_t>(kNumKeys));
                const std::string key = MakeKey(key_idx);
                if (op % 6 == 5) {
                    const bitcask::Status st = db->Del(key);
                    if (st != bitcask::Status::Ok && st != bitcask::Status::NotFound) {
                        unexpected_errors.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    const std::string val =
                        MakeValidValue(key_idx, w, static_cast<std::uint64_t>(op + 1));
                    const bitcask::Status st = db->Put(key, val);
                    if (st != bitcask::Status::Ok) {
                        unexpected_errors.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                total_writes.fetch_add(1, std::memory_order_relaxed);
            }

            writers_done.fetch_add(1, std::memory_order_release);
        });
    }

    // 4 reader threads executing concurrent Get under shared_lock.
    for (int r = 0; r < kReaderThreads; ++r) {
        threads.emplace_back([&, r]() {
            std::mt19937_64 rng(0xBF58476D1CE4E5B9ULL + static_cast<std::uint64_t>(r));
            ready_threads.fetch_add(1, std::memory_order_release);
            while (!start_go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            std::uint64_t local_reads = 0;
            std::uint64_t local_ok = 0;
            while (writers_done.load(std::memory_order_acquire) < kWriterThreads ||
                   local_reads < static_cast<std::uint64_t>(kMinReadsPerReader)) {
                const int key_idx = static_cast<int>(rng() % static_cast<std::uint64_t>(kNumKeys));
                std::string value;
                const bitcask::Status st = db->Get(MakeKey(key_idx), value);
                if (st == bitcask::Status::Ok) {
                    if (!IsValidValueForKey(key_idx, value)) {
                        unexpected_errors.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        ++local_ok;
                    }
                } else if (st != bitcask::Status::NotFound) {
                    unexpected_errors.fetch_add(1, std::memory_order_relaxed);
                }
                ++local_reads;
            }

            total_reads.fetch_add(local_reads, std::memory_order_relaxed);
            ok_reads.fetch_add(local_ok, std::memory_order_relaxed);
        });
    }

    // 1 compactor thread periodically running Compact().
    threads.emplace_back([&]() {
        ready_threads.fetch_add(1, std::memory_order_release);
        while (!start_go.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }

        while (writers_done.load(std::memory_order_acquire) < kWriterThreads ||
               total_compacts.load(std::memory_order_relaxed) < 2U) {
            const bitcask::Status st = db->Compact();
            if (st != bitcask::Status::Ok) {
                unexpected_errors.fetch_add(1, std::memory_order_relaxed);
            }
            total_compacts.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });

    while (ready_threads.load(std::memory_order_acquire) < total_workers) {
        std::this_thread::yield();
    }
    start_go.store(true, std::memory_order_release);

    for (std::thread& t : threads) {
        t.join();
    }

    EXPECT_EQ(unexpected_errors.load(), std::uint64_t{0});
    EXPECT_EQ(total_writes.load(), static_cast<std::uint64_t>(kWriterThreads * kOpsPerWriter));
    EXPECT_TRUE(total_reads.load() >= static_cast<std::uint64_t>(kReaderThreads * kMinReadsPerReader));
    EXPECT_TRUE(ok_reads.load() > 0U);
    EXPECT_TRUE(total_compacts.load() >= 2U);

    // Reopen right after concurrent load to verify clean recovery before final deterministic pass.
    db->Close();
    db.reset();
    EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
    if (!db) {
        return;
    }

    // Write final deterministic state, Close(), reopen, and verify 100% live/deleted consistency.
    std::map<std::string, std::string> expected_live;
    std::vector<std::string> expected_deleted;
    for (int i = 0; i < kNumKeys; ++i) {
        const std::string key = MakeKey(i);
        if (i % 3 == 0) {
            const bitcask::Status st = db->Del(key);
            EXPECT_TRUE(st == bitcask::Status::Ok || st == bitcask::Status::NotFound);
            expected_deleted.push_back(key);
        } else {
            const std::string val = "final_state_" + std::to_string(i) + "_payload";
            EXPECT_EQ(db->Put(key, val), bitcask::Status::Ok);
            expected_live[key] = val;
        }
    }
    for (int i = 0; i < 20; ++i) {
        const std::string key = "post_conc_key_" + std::to_string(i);
        const std::string val = "post_conc_val_" + std::to_string(i);
        EXPECT_EQ(db->Put(key, val), bitcask::Status::Ok);
        if (i % 2 == 0) {
            EXPECT_EQ(db->Del(key), bitcask::Status::Ok);
            expected_deleted.push_back(key);
        } else {
            expected_live[key] = val;
        }
    }

    db->Close();
    db.reset();

    EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
    if (!db) {
        return;
    }

    for (const auto& [key, expected_val] : expected_live) {
        std::string actual_val;
        EXPECT_EQ(db->Get(key, actual_val), bitcask::Status::Ok);
        EXPECT_EQ(actual_val, expected_val);
    }
    for (const std::string& deleted_key : expected_deleted) {
        std::string actual_val = "sentinel";
        EXPECT_EQ(db->Get(deleted_key, actual_val), bitcask::Status::NotFound);
        EXPECT_EQ(actual_val, "sentinel");
    }
    db->Close();
}

void TestConcurrentSharedReadsAcrossMultipleFiles() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    bitcask::Options opts;
    opts.max_file_size = 1024ULL;

    std::unique_ptr<bitcask::DB> db;
    EXPECT_EQ(bitcask::DB::Open(db_dir, opts, db), bitcask::Status::Ok);
    if (!db) {
        return;
    }

    constexpr int kKeys = 160;
    for (int i = 0; i < kKeys; ++i) {
        EXPECT_EQ(db->Put("rkey_" + std::to_string(i),
                          "shared_read_payload_" + std::to_string(i) + "_" + std::string(32, 'x')),
                  bitcask::Status::Ok);
    }

    constexpr int kReaders = 8;
    constexpr int kReadsEach = 1500;
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<std::uint64_t> failures{0};

    std::vector<std::thread> readers;
    readers.reserve(kReaders);
    for (int t = 0; t < kReaders; ++t) {
        readers.emplace_back([&, t]() {
            std::mt19937_64 rng(0x13579BDF2468ACE0ULL + static_cast<std::uint64_t>(t));
            ready.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int iter = 0; iter < kReadsEach; ++iter) {
                const int idx = static_cast<int>(rng() % static_cast<std::uint64_t>(kKeys));
                std::string val;
                const bitcask::Status st = db->Get("rkey_" + std::to_string(idx), val);
                const std::string expected =
                    "shared_read_payload_" + std::to_string(idx) + "_" + std::string(32, 'x');
                if (st != bitcask::Status::Ok || val != expected) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    while (ready.load(std::memory_order_acquire) < kReaders) {
        std::this_thread::yield();
    }
    go.store(true, std::memory_order_release);
    for (std::thread& th : readers) {
        th.join();
    }

    EXPECT_EQ(failures.load(), std::uint64_t{0});
    db->Close();
}

void TestSyncOnWriteAndExplicitSync() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    const bitcask::Options sync_opts{2048ULL, /*sync_on_write=*/true};
    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, sync_opts, db), bitcask::Status::Ok);
        if (!db) {
            return;
        }

        // Sync() on a freshly opened empty active file should succeed.
        EXPECT_EQ(db->Sync(), bitcask::Status::Ok);

        for (int i = 0; i < 80; ++i) {
            EXPECT_EQ(db->Put("sync_k_" + std::to_string(i),
                              "sync_val_" + std::to_string(i) + "_" + std::string(48, 'S')),
                      bitcask::Status::Ok);
        }
        for (int i = 0; i < 20; ++i) {
            EXPECT_EQ(db->Del("sync_k_" + std::to_string(i)), bitcask::Status::Ok);
        }

        EXPECT_EQ(db->Sync(), bitcask::Status::Ok);
        EXPECT_EQ(db->Compact(), bitcask::Status::Ok);
        EXPECT_EQ(db->Put("sync_after_compact", "durable_value"), bitcask::Status::Ok);
        EXPECT_EQ(db->Sync(), bitcask::Status::Ok);
        db->Close();
    }

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, bitcask::Options{2048ULL, false}, db), bitcask::Status::Ok);
        if (!db) {
            return;
        }

        std::string val;
        for (int i = 0; i < 20; ++i) {
            EXPECT_EQ(db->Get("sync_k_" + std::to_string(i), val), bitcask::Status::NotFound);
        }
        for (int i = 20; i < 80; ++i) {
            EXPECT_EQ(db->Get("sync_k_" + std::to_string(i), val), bitcask::Status::Ok);
            EXPECT_EQ(val, "sync_val_" + std::to_string(i) + "_" + std::string(48, 'S'));
        }
        EXPECT_EQ(db->Get("sync_after_compact", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "durable_value");

        // Explicit Sync() also works when sync_on_write is false.
        EXPECT_EQ(db->Put("manual_sync_k", "manual_sync_v"), bitcask::Status::Ok);
        EXPECT_EQ(db->Sync(), bitcask::Status::Ok);
        db->Close();
    }

    {
        std::unique_ptr<bitcask::DB> db;
        EXPECT_EQ(bitcask::DB::Open(db_dir, sync_opts, db), bitcask::Status::Ok);
        if (!db) {
            return;
        }
        std::string val;
        EXPECT_EQ(db->Get("manual_sync_k", val), bitcask::Status::Ok);
        EXPECT_EQ(val, "manual_sync_v");
        db->Close();
    }
}

void TestSafetyAfterClose() {
    TempDir temp;
    const std::filesystem::path& db_dir = temp.Path();

    std::unique_ptr<bitcask::DB> db;
    EXPECT_EQ(bitcask::DB::Open(db_dir, bitcask::Options{4096ULL, false}, db), bitcask::Status::Ok);
    if (!db) {
        return;
    }

    EXPECT_EQ(db->Put("alive", "value"), bitcask::Status::Ok);
    EXPECT_EQ(db->Sync(), bitcask::Status::Ok);

    db->Close();
    db->Close();  // Idempotent Close().

    std::string val = "preserve";
    EXPECT_EQ(db->Put("after_close", "x"), bitcask::Status::IoError);
    EXPECT_EQ(db->Get("alive", val), bitcask::Status::IoError);
    EXPECT_EQ(val, "preserve");
    EXPECT_EQ(db->Del("alive"), bitcask::Status::IoError);
    EXPECT_EQ(db->Compact(), bitcask::Status::IoError);
    EXPECT_EQ(db->Sync(), bitcask::Status::IoError);
}

}  // namespace

int main() {
    TestConcurrentMixedReadWriteCompact();
    TestConcurrentSharedReadsAcrossMultipleFiles();
    TestSyncOnWriteAndExplicitSync();
    TestSafetyAfterClose();

    const int failures = g_failures.load();
    if (failures != 0) {
        std::cerr << failures << " check(s) failed.\n";
        return 1;
    }

    std::cout << "All test_concurrency checks passed.\n";
    return 0;
}
