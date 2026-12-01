#ifndef BITCASK_DB_HPP
#define BITCASK_DB_HPP

#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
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

struct Options {
    std::uint64_t max_file_size = 4ULL * 1024ULL * 1024ULL;
};

struct IndexEntry {
    std::uint32_t file_id = 1;
    std::uint64_t offset = 0;
    std::uint32_t size = 0;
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

    /// Rewrites live records into compacted data/hint files and removes stale logs.
    Status Compact();

    /// Flushes and closes all underlying data files (idempotent).
    void Close();

private:
    Status OpenActiveFile(std::uint32_t file_id, std::uint64_t write_offset, bool create_file);
    Status RotateActiveFile();
    Status AppendRecord(const Record& record,
                        std::uint32_t& out_file_id,
                        std::uint64_t& out_offset,
                        std::uint32_t& out_size);
    Status ReadAndVerifyRecord(const IndexEntry& entry,
                               const std::string& expected_key,
                               Record* out_record,
                               std::vector<std::uint8_t>* out_raw_bytes);
    Status GetReadStream(std::uint32_t file_id, std::ifstream*& out_stream);
    void CloseReadHandles();

    std::filesystem::path dir_;
    Options options_;
    std::uint32_t active_file_id_ = 1;
    std::filesystem::path active_file_path_;
    std::fstream active_file_;
    std::uint64_t active_write_offset_ = 0;
    std::unordered_map<std::string, IndexEntry> index_;
    std::unordered_map<std::uint32_t, std::uint64_t> historical_file_sizes_;
    std::unordered_map<std::uint32_t, std::ifstream> read_handles_;
    std::deque<std::uint32_t> read_handle_fifo_;
};

}  // namespace bitcask

#endif  // BITCASK_DB_HPP
