#ifndef BITCASK_DB_HPP
#define BITCASK_DB_HPP

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <set>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace bitcask {

struct Record;

enum class Status : std::uint8_t {
    Ok,
    NotFound,
    IoError,
    Corruption,
    InvalidArgument,
};

namespace detail {

enum class FileOpenMode : std::uint8_t {
    ReadOnly,
    ReadWriteExisting,
    CreateTruncate,
};

/// RAII wrapper around std::FILE* for binary I/O and OS-level disk synchronization.
class ScopedFile {
public:
    ScopedFile() = default;
    ~ScopedFile();

    ScopedFile(const ScopedFile&) = delete;
    ScopedFile& operator=(const ScopedFile&) = delete;

    ScopedFile(ScopedFile&& other) noexcept;
    ScopedFile& operator=(ScopedFile&& other) noexcept;

    bool IsOpen() const noexcept { return fp_ != nullptr; }

    Status Open(const std::filesystem::path& path, FileOpenMode mode);
    Status SeekTo(std::uint64_t offset);
    Status WriteExact(const void* data, std::size_t size);
    Status ReadExact(void* data, std::size_t size);
    Status Flush();
    Status Sync();
    Status Close() noexcept;

private:
    std::FILE* fp_ = nullptr;
};

using TestRemoveFaultHook = bool (*)(const std::filesystem::path& path);
void SetTestRemoveFaultHook(TestRemoveFaultHook hook) noexcept;

}  // namespace detail

struct Options {
    std::uint64_t max_file_size = 4ULL * 1024ULL * 1024ULL;
    bool sync_on_write = false;
};

struct IndexEntry {
    std::uint32_t file_id = 1;
    std::uint64_t offset = 0;
    std::uint32_t size = 0;
};

class DB;

/// Atomic batch of Put/Del operations applied together via DB::Write().
class WriteBatch {
public:
    WriteBatch() = default;

    void Put(const std::string& key, const std::string& value);
    void Del(const std::string& key);
    void Clear();
    std::size_t Size() const;
    bool Empty() const;

private:
    friend class DB;

    enum class OpType : std::uint8_t {
        Put,
        Del,
    };

    struct Entry {
        OpType type = OpType::Put;
        std::string key;
        std::string value;
    };

    std::vector<Entry> entries_;
};

/// Multi-file append-only Bitcask storage engine with rotation, compaction, hint index, and in-memory index.
class DB {
private:
    struct ConstructKey {
        friend class DB;

    private:
        explicit ConstructKey() = default;
    };

public:
    explicit DB(ConstructKey);
    ~DB();

    DB(const DB&) = delete;
    DB& operator=(const DB&) = delete;

    /// Opens or creates a database directory with default Options.
    static Status Open(const std::filesystem::path& dir, std::unique_ptr<DB>& out_db);

    /// Opens or creates a database directory and recovers its in-memory index.
    static Status Open(const std::filesystem::path& dir,
                       const Options& options,
                       std::unique_ptr<DB>& out_db);

    /// Inserts or updates a key-value pair. Rejects empty keys with InvalidArgument.
    Status Put(const std::string& key, const std::string& value);

    /// Reads the value for key from disk and verifies record integrity.
    Status Get(const std::string& key, std::string& out_value);

    /// Appends a tombstone for an existing key and removes it from the index.
    Status Del(const std::string& key);

    /// Atomically appends all Put/Del operations in batch with a trailing commit marker.
    Status Write(const WriteBatch& batch);

    /// Rewrites live records into compacted data/hint files and removes stale logs.
    Status Compact();

    /// Flushes buffered writes and syncs the active data file to OS disk storage.
    Status Sync();

    /// Flushes and closes all underlying data files (idempotent).
    void Close();

private:
    Status OpenActiveFile(std::uint32_t file_id, std::uint64_t write_offset, bool create_file);
    Status RotateActiveFile();
    Status WriteBufferToActiveFile(const std::uint8_t* data,
                                   std::size_t size,
                                   std::uint32_t& out_file_id,
                                   std::uint64_t& out_offset);
    Status AppendRecord(const Record& record,
                        std::uint32_t& out_file_id,
                        std::uint64_t& out_offset,
                        std::uint32_t& out_size);
    Status ValidateIndexEntry(const IndexEntry& entry) const;
    Status ReadAndVerifyWithHandle(detail::ScopedFile& file,
                                   const IndexEntry& entry,
                                   const std::string& expected_key,
                                   Record* out_record,
                                   std::vector<std::uint8_t>* out_raw_bytes) const;
    Status CleanupPendingOldFiles();

    mutable std::shared_mutex rw_mutex_;
    std::filesystem::path dir_;
    Options options_;
    std::uint32_t active_file_id_ = 1;
    std::filesystem::path active_file_path_;
    detail::ScopedFile active_file_;
    std::uint64_t active_write_offset_ = 0;
    std::unordered_map<std::string, IndexEntry> index_;
    std::unordered_map<std::uint32_t, std::uint64_t> historical_file_sizes_;
    std::set<std::uint32_t> pending_cleanup_file_ids_;
};

}  // namespace bitcask

#endif  // BITCASK_DB_HPP
