#include "bitcask/db.hpp"

#include <algorithm>
#include <cstring>
#include <iomanip>
#include <limits>
#include <sstream>
#include <utility>

#include "bitcask/record.hpp"

namespace bitcask {
namespace {

constexpr std::uint32_t kInitialFileId = 1;
constexpr std::size_t kMaxCachedReadHandles = 64;

struct DataFileInfo {
    std::uint32_t file_id = 0;
    std::filesystem::path path;
};

struct CompactCandidate {
    std::string key;
    IndexEntry entry;
};

std::uint32_t ReadUint32LE(const std::uint8_t* src) {
    return static_cast<std::uint32_t>(src[0]) |
           (static_cast<std::uint32_t>(src[1]) << 8U) |
           (static_cast<std::uint32_t>(src[2]) << 16U) |
           (static_cast<std::uint32_t>(src[3]) << 24U);
}

std::string FormatFileIdStem(std::uint32_t file_id) {
    std::ostringstream oss;
    oss << std::setw(6) << std::setfill('0') << file_id;
    return oss.str();
}

std::filesystem::path DataFilePath(const std::filesystem::path& dir, std::uint32_t file_id) {
    return dir / (FormatFileIdStem(file_id) + ".data");
}

std::filesystem::path TempDataFilePath(const std::filesystem::path& dir, std::uint32_t file_id) {
    return dir / (FormatFileIdStem(file_id) + ".data.tmp");
}

std::filesystem::path HintFilePath(const std::filesystem::path& dir, std::uint32_t file_id) {
    return dir / (FormatFileIdStem(file_id) + ".hint");
}

std::filesystem::path TempHintFilePath(const std::filesystem::path& dir, std::uint32_t file_id) {
    return dir / (FormatFileIdStem(file_id) + ".hint.tmp");
}

bool EndsWith(const std::string& text, const std::string& suffix) {
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool TryParseDataFileId(const std::string& filename, std::uint32_t& out_file_id) {
    static const std::string kDataExt = ".data";
    if (!EndsWith(filename, kDataExt)) {
        return false;
    }

    const std::size_t stem_len = filename.size() - kDataExt.size();
    if (stem_len < 6) {
        return false;
    }
    if (stem_len > 6 && filename[0] == '0') {
        return false;
    }

    std::uint64_t parsed = 0;
    const std::uint64_t max_u32 = std::numeric_limits<std::uint32_t>::max();
    for (std::size_t i = 0; i < stem_len; ++i) {
        const char ch = filename[i];
        if (ch < '0' || ch > '9') {
            return false;
        }
        parsed = parsed * 10ULL + static_cast<std::uint64_t>(ch - '0');
        if (parsed > max_u32) {
            return false;
        }
    }

    if (parsed == 0) {
        return false;
    }

    out_file_id = static_cast<std::uint32_t>(parsed);
    return true;
}

Status EnsureDirectory(const std::filesystem::path& dir) {
    std::error_code ec;
    const bool exists = std::filesystem::exists(dir, ec);
    if (ec) {
        return Status::IoError;
    }
    if (exists) {
        const bool is_dir = std::filesystem::is_directory(dir, ec);
        return (!ec && is_dir) ? Status::Ok : Status::IoError;
    }
    if (!std::filesystem::create_directories(dir, ec) || ec) {
        return Status::IoError;
    }
    return Status::Ok;
}

Status ScanDirectoryFiles(const std::filesystem::path& dir, std::vector<DataFileInfo>& out_files) {
    out_files.clear();

    std::error_code ec;
    std::filesystem::directory_iterator it(dir, ec);
    if (ec) {
        return Status::IoError;
    }

    const std::filesystem::directory_iterator end;
    for (; it != end; it.increment(ec)) {
        if (ec) {
            return Status::IoError;
        }

        const std::filesystem::path entry_path = it->path();
        const std::string filename = entry_path.filename().u8string();

        if (EndsWith(filename, ".data.tmp") || EndsWith(filename, ".hint.tmp")) {
            const bool is_file = it->is_regular_file(ec);
            if (ec) {
                return Status::IoError;
            }
            if (is_file) {
                std::filesystem::remove(entry_path, ec);
                if (ec) {
                    return Status::IoError;
                }
            }
            continue;
        }

        std::uint32_t file_id = 0;
        if (!TryParseDataFileId(filename, file_id)) {
            continue;
        }

        const bool is_file = it->is_regular_file(ec);
        if (ec || !is_file) {
            return Status::IoError;
        }

        out_files.push_back(DataFileInfo{file_id, entry_path});
    }

    std::sort(out_files.begin(),
              out_files.end(),
              [](const DataFileInfo& a, const DataFileInfo& b) { return a.file_id < b.file_id; });
    return Status::Ok;
}

Status RecoverSingleLog(std::uint32_t file_id,
                        const std::filesystem::path& data_path,
                        bool allow_tail_truncate,
                        std::unordered_map<std::string, IndexEntry>& index,
                        std::uint64_t& out_valid_offset) {
    out_valid_offset = 0;

    std::error_code ec;
    const std::uintmax_t raw_size = std::filesystem::file_size(data_path, ec);
    if (ec || raw_size > static_cast<std::uintmax_t>(std::numeric_limits<std::uint64_t>::max())) {
        return Status::IoError;
    }

    const std::uint64_t file_size = static_cast<std::uint64_t>(raw_size);
    bool needs_truncate = false;

    {
        std::ifstream in(data_path, std::ios::binary);
        if (!in.is_open()) {
            return Status::IoError;
        }

        std::uint64_t offset = 0;
        std::vector<std::uint8_t> header(kRecordHeaderSize);
        std::vector<std::uint8_t> record_buf;
        Record decoded;

        while (offset < file_size) {
            const std::uint64_t remaining = file_size - offset;
            if (remaining < kRecordHeaderSize) {
                if (!allow_tail_truncate) {
                    return Status::Corruption;
                }
                needs_truncate = true;
                break;
            }

            in.read(reinterpret_cast<char*>(header.data()),
                    static_cast<std::streamsize>(kRecordHeaderSize));
            if (in.gcount() != static_cast<std::streamsize>(kRecordHeaderSize) || !in) {
                return Status::IoError;
            }

            const std::uint64_t payload_avail = remaining - kRecordHeaderSize;
            const std::uint64_t key_size = ReadUint32LE(header.data() + 5);
            const std::uint64_t value_size = ReadUint32LE(header.data() + 9);
            if (key_size > payload_avail || value_size > payload_avail - key_size) {
                // Guard against oversized allocations on truncated or corrupt headers.
                if (!allow_tail_truncate) {
                    return Status::Corruption;
                }
                needs_truncate = true;
                break;
            }

            const std::uint64_t total_size_u64 = kRecordHeaderSize + key_size + value_size;
            if (total_size_u64 > std::numeric_limits<std::uint32_t>::max() ||
                total_size_u64 > std::numeric_limits<std::size_t>::max()) {
                if (!allow_tail_truncate) {
                    return Status::Corruption;
                }
                needs_truncate = true;
                break;
            }

            const std::size_t total_size = static_cast<std::size_t>(total_size_u64);
            record_buf.resize(total_size);
            std::memcpy(record_buf.data(), header.data(), kRecordHeaderSize);

            const std::size_t payload_size = static_cast<std::size_t>(key_size + value_size);
            if (payload_size > 0) {
                in.read(reinterpret_cast<char*>(record_buf.data() + kRecordHeaderSize),
                        static_cast<std::streamsize>(payload_size));
                if (in.gcount() != static_cast<std::streamsize>(payload_size) || !in) {
                    return Status::IoError;
                }
            }

            std::size_t consumed = 0;
            const DecodeStatus ds =
                DecodeRecord(record_buf.data(), record_buf.size(), decoded, consumed);
            if (ds != DecodeStatus::Ok || consumed != total_size) {
                if (!allow_tail_truncate) {
                    return Status::Corruption;
                }
                needs_truncate = true;
                break;
            }

            if (decoded.flags == RecordFlags::Normal) {
                index[decoded.key] =
                    IndexEntry{file_id, offset, static_cast<std::uint32_t>(total_size)};
            } else if (decoded.flags == RecordFlags::Tombstone) {
                index.erase(decoded.key);
            }

            offset += total_size;
        }

        out_valid_offset = offset;
    }  // Close input stream before resize_file to avoid Windows file locking errors.

    if (needs_truncate) {
        std::filesystem::resize_file(data_path, static_cast<std::uintmax_t>(out_valid_offset), ec);
        if (ec) {
            return Status::IoError;
        }
    }

    return Status::Ok;
}

template <typename StreamT>
Status ReadExactFromStream(StreamT& stream,
                           std::uint64_t offset,
                           std::uint32_t size,
                           std::vector<std::uint8_t>& out_buf) {
    out_buf.resize(size);
    stream.clear();
    stream.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!stream) {
        stream.clear();
        return Status::IoError;
    }

    stream.read(reinterpret_cast<char*>(out_buf.data()), static_cast<std::streamsize>(size));
    if (stream.gcount() != static_cast<std::streamsize>(size)) {
        const bool hit_eof = stream.eof();
        stream.clear();
        return hit_eof ? Status::Corruption : Status::IoError;
    }
    return Status::Ok;
}

void CleanupTempFiles(const std::filesystem::path& dir, const std::vector<std::uint32_t>& file_ids) {
    for (const std::uint32_t cid : file_ids) {
        std::error_code ec;
        std::filesystem::remove(TempDataFilePath(dir, cid), ec);
        std::filesystem::remove(TempHintFilePath(dir, cid), ec);
    }
}

bool TryRecoverFromHint(std::uint32_t file_id,
                        const std::filesystem::path& hint_path,
                        std::uint64_t data_file_size,
                        std::unordered_map<std::string, IndexEntry>& out_file_index) {
    out_file_index.clear();

    std::error_code ec;
    const bool exists = std::filesystem::exists(hint_path, ec);
    if (ec || !exists) {
        return false;
    }

    const bool is_file = std::filesystem::is_regular_file(hint_path, ec);
    if (ec || !is_file) {
        return false;
    }

    const std::uintmax_t raw_hint_size = std::filesystem::file_size(hint_path, ec);
    if (ec) {
        return false;
    }

    if (raw_hint_size == 0) {
        return data_file_size == 0;
    }

    constexpr std::uint64_t kMaxHintFileBytes = 512ULL * 1024ULL * 1024ULL;
    if (raw_hint_size > kMaxHintFileBytes ||
        raw_hint_size > static_cast<std::uintmax_t>(std::numeric_limits<std::size_t>::max()) ||
        raw_hint_size > static_cast<std::uintmax_t>(std::numeric_limits<std::streamsize>::max())) {
        return false;
    }

    const std::size_t hint_size = static_cast<std::size_t>(raw_hint_size);
    std::vector<std::uint8_t> buf(hint_size);

    {
        std::ifstream in(hint_path, std::ios::binary);
        if (!in.is_open()) {
            return false;
        }
        in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(hint_size));
        if (in.gcount() != static_cast<std::streamsize>(hint_size) || !in) {
            return false;
        }
    }

    std::unordered_map<std::string, IndexEntry> parsed;
    parsed.reserve(buf.size() / (kHintHeaderSize + 8U) + 1U);

    std::size_t offset = 0;
    HintRecord hint;
    while (offset < buf.size()) {
        std::size_t consumed = 0;
        const DecodeStatus ds =
            DecodeHintRecord(buf.data() + offset, buf.size() - offset, hint, consumed);
        if (ds != DecodeStatus::Ok || consumed == 0) {
            return false;
        }

        const std::uint64_t min_record_size =
            static_cast<std::uint64_t>(kRecordHeaderSize) + hint.key.size();
        if (hint.key.empty() ||
            hint.record_size < min_record_size ||
            hint.record_offset > data_file_size ||
            hint.record_size > data_file_size - hint.record_offset) {
            return false;
        }

        parsed[hint.key] = IndexEntry{file_id, hint.record_offset, hint.record_size};
        offset += consumed;
    }

    if (parsed.empty() && data_file_size > 0) {
        return false;
    }

    out_file_index = std::move(parsed);
    return true;
}

}  // namespace

DB::DB(ConstructKey) {}

DB::~DB() {
    Close();
}

Status DB::Open(const std::filesystem::path& dir, std::unique_ptr<DB>& out_db) {
    return Open(dir, Options{}, out_db);
}

Status DB::Open(const std::filesystem::path& dir,
                const Options& options,
                std::unique_ptr<DB>& out_db) {
    out_db.reset();
    if (dir.empty()) {
        return Status::InvalidArgument;
    }

    const Status dir_status = EnsureDirectory(dir);
    if (dir_status != Status::Ok) {
        return dir_status;
    }

    std::vector<DataFileInfo> files;
    const Status scan_status = ScanDirectoryFiles(dir, files);
    if (scan_status != Status::Ok) {
        return scan_status;
    }

    std::unordered_map<std::string, IndexEntry> recovered_index;
    std::unordered_map<std::uint32_t, std::uint64_t> recovered_sizes;
    std::uint32_t active_id = kInitialFileId;
    std::uint64_t active_offset = 0;
    const bool create_initial = files.empty();

    if (!files.empty()) {
        std::unordered_map<std::string, IndexEntry> hint_index;
        for (std::size_t i = 0; i < files.size(); ++i) {
            const bool is_latest = (i + 1 == files.size());
            std::uint64_t valid_offset = 0;

            std::error_code size_ec;
            const std::uintmax_t raw_data_size =
                std::filesystem::file_size(files[i].path, size_ec);
            if (size_ec ||
                raw_data_size >
                    static_cast<std::uintmax_t>(std::numeric_limits<std::uint64_t>::max())) {
                return Status::IoError;
            }
            const std::uint64_t data_file_size = static_cast<std::uint64_t>(raw_data_size);

            if (TryRecoverFromHint(files[i].file_id,
                                   HintFilePath(dir, files[i].file_id),
                                   data_file_size,
                                   hint_index)) {
                recovered_index.reserve(recovered_index.size() + hint_index.size());
                for (const auto& kv : hint_index) {
                    recovered_index[kv.first] = kv.second;
                }
                hint_index.clear();
                valid_offset = data_file_size;
            } else {
                const Status rec_status = RecoverSingleLog(
                    files[i].file_id, files[i].path, is_latest, recovered_index, valid_offset);
                if (rec_status != Status::Ok) {
                    return rec_status;
                }
            }

            if (is_latest) {
                active_id = files[i].file_id;
                active_offset = valid_offset;
            } else {
                recovered_sizes[files[i].file_id] = valid_offset;
            }
        }
    }

    auto db = std::make_unique<DB>(ConstructKey{});
    db->dir_ = dir;
    db->options_ = options;
    db->index_ = std::move(recovered_index);
    db->historical_file_sizes_ = std::move(recovered_sizes);

    const Status open_status = db->OpenActiveFile(active_id, active_offset, create_initial);
    if (open_status != Status::Ok) {
        db->Close();
        return open_status;
    }

    out_db = std::move(db);
    return Status::Ok;
}

Status DB::OpenActiveFile(std::uint32_t file_id, std::uint64_t write_offset, bool create_file) {
    if (write_offset > static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max())) {
        return Status::IoError;
    }

    const std::filesystem::path data_path = DataFilePath(dir_, file_id);
    if (create_file) {
        std::ofstream creator(data_path, std::ios::binary | std::ios::trunc);
        if (!creator.is_open()) {
            return Status::IoError;
        }
        creator.flush();
        if (!creator) {
            return Status::IoError;
        }
    }

    active_file_.open(data_path, std::ios::binary | std::ios::in | std::ios::out);
    if (!active_file_.is_open()) {
        return Status::IoError;
    }

    active_file_.seekp(static_cast<std::streamoff>(write_offset), std::ios::beg);
    if (!active_file_) {
        active_file_.close();
        return Status::IoError;
    }

    active_file_id_ = file_id;
    active_file_path_ = data_path;
    active_write_offset_ = write_offset;
    return Status::Ok;
}

Status DB::RotateActiveFile() {
    if (!active_file_.is_open()) {
        return Status::IoError;
    }
    if (active_file_id_ == std::numeric_limits<std::uint32_t>::max()) {
        return Status::IoError;
    }

    active_file_.flush();
    if (!active_file_) {
        active_file_.clear();
        return Status::IoError;
    }
    active_file_.close();

    historical_file_sizes_[active_file_id_] = active_write_offset_;
    const std::uint32_t next_id = active_file_id_ + 1;
    return OpenActiveFile(next_id, 0, true);
}

Status DB::AppendRecord(const Record& record,
                        std::uint32_t& out_file_id,
                        std::uint64_t& out_offset,
                        std::uint32_t& out_size) {
    if (!active_file_.is_open()) {
        return Status::IoError;
    }
    if (record.key.empty()) {
        return Status::InvalidArgument;
    }

    const std::size_t max_u32 = std::numeric_limits<std::uint32_t>::max();
    if (record.key.size() > max_u32 || record.value.size() > max_u32) {
        return Status::InvalidArgument;
    }

    const std::uint64_t total_size_u64 =
        static_cast<std::uint64_t>(kRecordHeaderSize) + record.key.size() + record.value.size();
    if (total_size_u64 > max_u32) {
        return Status::InvalidArgument;
    }

    if (active_write_offset_ > 0 &&
        (total_size_u64 > options_.max_file_size ||
         active_write_offset_ > options_.max_file_size - total_size_u64)) {
        const Status rot_status = RotateActiveFile();
        if (rot_status != Status::Ok) {
            return rot_status;
        }
    }

    const std::uint64_t max_off =
        static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max());
    if (active_write_offset_ > max_off - total_size_u64) {
        return Status::IoError;
    }

    const std::vector<std::uint8_t> encoded = EncodeRecord(record);
    active_file_.clear();
    active_file_.seekp(static_cast<std::streamoff>(active_write_offset_), std::ios::beg);
    if (!active_file_) {
        active_file_.clear();
        return Status::IoError;
    }

    active_file_.write(reinterpret_cast<const char*>(encoded.data()),
                       static_cast<std::streamsize>(encoded.size()));
    active_file_.flush();
    if (!active_file_) {
        active_file_.clear();
        return Status::IoError;
    }

    out_file_id = active_file_id_;
    out_offset = active_write_offset_;
    out_size = static_cast<std::uint32_t>(encoded.size());
    active_write_offset_ += encoded.size();
    return Status::Ok;
}

Status DB::GetReadStream(std::uint32_t file_id, std::ifstream*& out_stream) {
    out_stream = nullptr;
    const auto found = read_handles_.find(file_id);
    if (found != read_handles_.end()) {
        out_stream = &found->second;
        return Status::Ok;
    }

    if (read_handles_.size() >= kMaxCachedReadHandles && !read_handle_fifo_.empty()) {
        const std::uint32_t evict_id = read_handle_fifo_.front();
        read_handle_fifo_.pop_front();
        read_handles_.erase(evict_id);
    }

    std::ifstream stream(DataFilePath(dir_, file_id), std::ios::binary);
    if (!stream.is_open()) {
        return Status::IoError;
    }

    auto [inserted_it, inserted] = read_handles_.emplace(file_id, std::move(stream));
    if (!inserted) {
        return Status::IoError;
    }
    read_handle_fifo_.push_back(file_id);
    out_stream = &inserted_it->second;
    return Status::Ok;
}

Status DB::ReadAndVerifyRecord(const IndexEntry& entry,
                               const std::string& expected_key,
                               Record* out_record,
                               std::vector<std::uint8_t>* out_raw_bytes) {
    std::uint64_t file_limit = 0;
    const bool use_active = (entry.file_id == active_file_id_ && active_file_.is_open());
    if (use_active) {
        file_limit = active_write_offset_;
    } else {
        const auto size_it = historical_file_sizes_.find(entry.file_id);
        if (size_it == historical_file_sizes_.end()) {
            return Status::Corruption;
        }
        file_limit = size_it->second;
    }

    const std::uint64_t max_off =
        static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max());
    if (entry.size < kRecordHeaderSize ||
        entry.offset > file_limit ||
        entry.size > file_limit - entry.offset ||
        entry.offset > max_off) {
        return Status::Corruption;
    }

    std::vector<std::uint8_t> local_buf;
    std::vector<std::uint8_t>& buf = (out_raw_bytes != nullptr) ? *out_raw_bytes : local_buf;

    Status read_status = Status::Ok;
    if (use_active) {
        read_status = ReadExactFromStream(active_file_, entry.offset, entry.size, buf);
    } else {
        std::ifstream* in = nullptr;
        read_status = GetReadStream(entry.file_id, in);
        if (read_status == Status::Ok) {
            read_status = ReadExactFromStream(*in, entry.offset, entry.size, buf);
        }
    }
    if (read_status != Status::Ok) {
        return read_status;
    }

    Record decoded;
    std::size_t consumed = 0;
    const DecodeStatus ds = DecodeRecord(buf.data(), buf.size(), decoded, consumed);
    if (ds != DecodeStatus::Ok ||
        consumed != buf.size() ||
        decoded.flags != RecordFlags::Normal ||
        decoded.key != expected_key) {
        return Status::Corruption;
    }

    if (out_record != nullptr) {
        *out_record = std::move(decoded);
    }
    return Status::Ok;
}

Status DB::Put(const std::string& key, const std::string& value) {
    if (!active_file_.is_open()) {
        return Status::IoError;
    }
    if (key.empty()) {
        return Status::InvalidArgument;
    }

    std::uint32_t file_id = 0;
    std::uint64_t offset = 0;
    std::uint32_t size = 0;
    const Status status =
        AppendRecord(Record{RecordFlags::Normal, key, value}, file_id, offset, size);
    if (status != Status::Ok) {
        return status;
    }

    index_[key] = IndexEntry{file_id, offset, size};
    return Status::Ok;
}

Status DB::Get(const std::string& key, std::string& out_value) {
    if (!active_file_.is_open()) {
        return Status::IoError;
    }

    const auto it = index_.find(key);
    if (it == index_.end()) {
        return Status::NotFound;
    }

    Record decoded;
    const Status status = ReadAndVerifyRecord(it->second, key, &decoded, nullptr);
    if (status != Status::Ok) {
        return status;
    }

    out_value = std::move(decoded.value);
    return Status::Ok;
}

Status DB::Del(const std::string& key) {
    if (!active_file_.is_open()) {
        return Status::IoError;
    }
    if (key.empty()) {
        return Status::InvalidArgument;
    }

    const auto it = index_.find(key);
    if (it == index_.end()) {
        return Status::NotFound;
    }

    std::uint32_t file_id = 0;
    std::uint64_t offset = 0;
    std::uint32_t size = 0;
    const Status status =
        AppendRecord(Record{RecordFlags::Tombstone, key, ""}, file_id, offset, size);
    if (status != Status::Ok) {
        return status;
    }

    index_.erase(it);
    return Status::Ok;
}

Status DB::Compact() {
    if (!active_file_.is_open()) {
        return Status::IoError;
    }

    // Step 1: Collect old files to compact/remove and flush+close the active write handle.
    std::vector<std::uint32_t> old_file_ids;
    old_file_ids.reserve(historical_file_sizes_.size() + 1);
    for (const auto& kv : historical_file_sizes_) {
        old_file_ids.push_back(kv.first);
    }

    if (old_file_ids.empty() && active_write_offset_ == 0) {
        return Status::Ok;
    }

    const std::uint32_t prev_active_id = active_file_id_;
    const std::uint64_t prev_active_offset = active_write_offset_;
    const bool prev_active_non_empty = (prev_active_offset > 0);

    active_file_.flush();
    if (!active_file_) {
        active_file_.clear();
        return Status::IoError;
    }
    active_file_.close();

    if (prev_active_non_empty) {
        historical_file_sizes_[prev_active_id] = prev_active_offset;
    }
    old_file_ids.push_back(prev_active_id);
    std::sort(old_file_ids.begin(), old_file_ids.end());

    auto restore_active_on_abort = [&]() {
        CloseReadHandles();
        if (prev_active_non_empty) {
            historical_file_sizes_.erase(prev_active_id);
        }
        OpenActiveFile(prev_active_id, prev_active_offset, false);
    };

    if (prev_active_id == std::numeric_limits<std::uint32_t>::max()) {
        restore_active_on_abort();
        return Status::IoError;
    }

    // Step 2: Copy all live records into rotated *.data.tmp files starting after prev_active_id.
    std::vector<CompactCandidate> candidates;
    candidates.reserve(index_.size());
    for (const auto& kv : index_) {
        candidates.push_back(CompactCandidate{kv.first, kv.second});
    }
    std::sort(candidates.begin(),
              candidates.end(),
              [](const CompactCandidate& a, const CompactCandidate& b) {
                  if (a.entry.file_id != b.entry.file_id) {
                      return a.entry.file_id < b.entry.file_id;
                  }
                  return a.entry.offset < b.entry.offset;
              });

    std::uint32_t next_file_id = prev_active_id + 1;
    std::vector<std::uint32_t> compact_file_ids;
    std::unordered_map<std::uint32_t, std::uint64_t> new_file_sizes;
    std::unordered_map<std::string, IndexEntry> new_index;
    new_index.reserve(candidates.size());

    std::ofstream tmp_out;
    std::ofstream hint_tmp_out;
    std::uint32_t current_tmp_id = 0;
    std::uint64_t current_tmp_offset = 0;

    auto close_current_tmp = [&]() -> Status {
        const bool had_open = tmp_out.is_open() || hint_tmp_out.is_open();
        Status close_status = Status::Ok;
        if (tmp_out.is_open()) {
            tmp_out.flush();
            if (!tmp_out) {
                close_status = Status::IoError;
            }
            tmp_out.close();
        }
        if (hint_tmp_out.is_open()) {
            hint_tmp_out.flush();
            if (!hint_tmp_out) {
                close_status = Status::IoError;
            }
            hint_tmp_out.close();
        }
        if (close_status != Status::Ok) {
            return close_status;
        }
        if (had_open) {
            new_file_sizes[current_tmp_id] = current_tmp_offset;
        }
        return Status::Ok;
    };

    auto abort_compaction = [&]() {
        if (tmp_out.is_open()) {
            tmp_out.close();
        }
        if (hint_tmp_out.is_open()) {
            hint_tmp_out.close();
        }
        CleanupTempFiles(dir_, compact_file_ids);
        restore_active_on_abort();
    };

    auto open_next_tmp = [&]() -> Status {
        if (next_file_id == std::numeric_limits<std::uint32_t>::max()) {
            // Keep max uint32_t available for the subsequent empty active file ID.
            return Status::IoError;
        }
        const std::uint32_t cid = next_file_id++;
        tmp_out.open(TempDataFilePath(dir_, cid), std::ios::binary | std::ios::trunc);
        if (!tmp_out.is_open()) {
            return Status::IoError;
        }
        hint_tmp_out.open(TempHintFilePath(dir_, cid), std::ios::binary | std::ios::trunc);
        if (!hint_tmp_out.is_open()) {
            tmp_out.close();
            std::error_code rm_ec;
            std::filesystem::remove(TempDataFilePath(dir_, cid), rm_ec);
            return Status::IoError;
        }
        compact_file_ids.push_back(cid);
        current_tmp_id = cid;
        current_tmp_offset = 0;
        return Status::Ok;
    };

    std::vector<std::uint8_t> raw_bytes;
    for (const CompactCandidate& item : candidates) {
        const Status read_status =
            ReadAndVerifyRecord(item.entry, item.key, nullptr, &raw_bytes);
        if (read_status != Status::Ok) {
            abort_compaction();
            return read_status;
        }

        const std::uint64_t rec_size = static_cast<std::uint64_t>(raw_bytes.size());
        const bool need_rotate = !tmp_out.is_open() ||
                                 (current_tmp_offset > 0 &&
                                  (rec_size > options_.max_file_size ||
                                   current_tmp_offset > options_.max_file_size - rec_size));
        if (need_rotate) {
            if (close_current_tmp() != Status::Ok || open_next_tmp() != Status::Ok) {
                abort_compaction();
                return Status::IoError;
            }
        }

        tmp_out.write(reinterpret_cast<const char*>(raw_bytes.data()),
                      static_cast<std::streamsize>(raw_bytes.size()));

        const HintRecord hint{
            current_tmp_offset, static_cast<std::uint32_t>(raw_bytes.size()), item.key};
        const std::vector<std::uint8_t> hint_bytes = EncodeHintRecord(hint);
        hint_tmp_out.write(reinterpret_cast<const char*>(hint_bytes.data()),
                           static_cast<std::streamsize>(hint_bytes.size()));

        if (!tmp_out || !hint_tmp_out) {
            abort_compaction();
            return Status::IoError;
        }

        new_index[item.key] = IndexEntry{
            current_tmp_id, current_tmp_offset, static_cast<std::uint32_t>(raw_bytes.size())};
        current_tmp_offset += rec_size;
    }

    if (close_current_tmp() != Status::Ok) {
        abort_compaction();
        return Status::IoError;
    }

    // Step 3: Rename all *.data.tmp and *.hint.tmp files to formal *.data and *.hint files.
    for (std::size_t i = 0; i < compact_file_ids.size(); ++i) {
        const std::uint32_t cid = compact_file_ids[i];
        std::error_code ec;
        std::filesystem::rename(TempDataFilePath(dir_, cid), DataFilePath(dir_, cid), ec);
        if (!ec) {
            std::filesystem::rename(TempHintFilePath(dir_, cid), HintFilePath(dir_, cid), ec);
        }
        if (ec) {
            for (std::size_t j = i; j < compact_file_ids.size(); ++j) {
                std::error_code rm_ec;
                std::filesystem::remove(TempDataFilePath(dir_, compact_file_ids[j]), rm_ec);
                std::filesystem::remove(TempHintFilePath(dir_, compact_file_ids[j]), rm_ec);
            }
            restore_active_on_abort();
            return Status::IoError;
        }
    }

    // Step 4: Switch index/metadata, close all old read handles (Windows lock safety),
    // and delete old *.data and *.hint files in ascending file_id order to prevent tombstone resurrection.
    CloseReadHandles();
    index_ = std::move(new_index);
    historical_file_sizes_ = std::move(new_file_sizes);

    for (const std::uint32_t old_id : old_file_ids) {
        std::error_code ec;
        std::filesystem::remove(DataFilePath(dir_, old_id), ec);
        if (ec) {
            return Status::IoError;
        }
        std::filesystem::remove(HintFilePath(dir_, old_id), ec);
        if (ec) {
            return Status::IoError;
        }
    }

    // Step 5: Allocate a fresh empty active file after the last compacted file ID.
    const std::uint32_t last_compact_id =
        compact_file_ids.empty() ? prev_active_id : compact_file_ids.back();
    if (last_compact_id == std::numeric_limits<std::uint32_t>::max()) {
        return Status::IoError;
    }

    return OpenActiveFile(last_compact_id + 1, 0, true);
}

void DB::CloseReadHandles() {
    read_handles_.clear();
    read_handle_fifo_.clear();
}

void DB::Close() {
    if (active_file_.is_open()) {
        active_file_.flush();
        active_file_.close();
    }
    CloseReadHandles();
    index_.clear();
    historical_file_sizes_.clear();
    active_write_offset_ = 0;
}

}  // namespace bitcask
