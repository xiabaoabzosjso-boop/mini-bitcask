#include "bitcask/db.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <utility>

#if defined(_WIN32)
#include <io.h>
#include <share.h>
#else
#include <cerrno>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "bitcask/record.hpp"

namespace bitcask {
namespace {

constexpr std::uint32_t kInitialFileId = 1;

constexpr std::uint64_t MaxFileOffset() noexcept {
#if defined(_WIN32)
    return static_cast<std::uint64_t>(std::numeric_limits<__int64>::max());
#else
    return static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
#endif
}

struct DataFileInfo {
    std::uint32_t file_id = 0;
    std::filesystem::path path;
};

struct CompactCandidate {
    std::string key;
    IndexEntry entry;
};

struct PendingBatchOp {
    RecordFlags flags = RecordFlags::BatchPut;
    std::string key;
    std::uint64_t offset = 0;
    std::uint32_t size = 0;
};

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

bool IsStructurallyValidRecord(const Record& candidate) noexcept {
    if (candidate.flags == RecordFlags::BatchCommit) {
        return candidate.key.empty() && candidate.value.size() == 4U;
    }
    return !candidate.key.empty();
}

Status HasValidRecordAfter(const std::filesystem::path& data_path,
                           std::uint64_t scan_start,
                           std::uint64_t file_size,
                           bool& out_found_valid) {
    out_found_valid = false;
    if (scan_start >= file_size || file_size - scan_start < kRecordHeaderSize) {
        return Status::Ok;
    }

    std::ifstream scan_in(data_path, std::ios::binary);
    if (!scan_in.is_open()) {
        return Status::IoError;
    }
    if (scan_start > static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max())) {
        return Status::IoError;
    }
    scan_in.seekg(static_cast<std::streamoff>(scan_start), std::ios::beg);
    if (!scan_in) {
        return Status::IoError;
    }

    constexpr std::size_t kChunkReadSize = 65536U;
    constexpr std::size_t kOverlap = kRecordHeaderSize - 1U;
    std::vector<std::uint8_t> window(kOverlap + kChunkReadSize);
    std::size_t window_len = 0;
    std::uint64_t window_base_offset = scan_start;
    std::uint64_t next_read_offset = scan_start;

    std::vector<std::uint8_t> candidate_buf;
    Record candidate_record;

    while (next_read_offset < file_size) {
        const std::uint64_t to_read_u64 =
            std::min<std::uint64_t>(kChunkReadSize, file_size - next_read_offset);
        const std::size_t to_read = static_cast<std::size_t>(to_read_u64);

        scan_in.read(reinterpret_cast<char*>(window.data() + window_len),
                     static_cast<std::streamsize>(to_read));
        if (scan_in.gcount() != static_cast<std::streamsize>(to_read) || !scan_in) {
            return Status::IoError;
        }

        window_len += to_read;
        next_read_offset += to_read_u64;

        if (window_len < kRecordHeaderSize) {
            continue;
        }

        const std::size_t max_start = window_len - kRecordHeaderSize;
        for (std::size_t i = 0; i <= max_start; ++i) {
            const std::uint8_t* h = window.data() + i;
            const std::uint8_t raw_flags = h[4];
            if (raw_flags > static_cast<std::uint8_t>(RecordFlags::BatchCommit)) {
                continue;
            }

            const std::uint64_t abs_pos = window_base_offset + static_cast<std::uint64_t>(i);
            const std::uint64_t payload_avail = file_size - abs_pos - kRecordHeaderSize;
            const std::uint64_t cand_key_size = ReadUint32LE(h + 5);
            const std::uint64_t cand_value_size = ReadUint32LE(h + 9);
            if (cand_key_size > payload_avail ||
                cand_value_size > payload_avail - cand_key_size) {
                continue;
            }

            if (raw_flags == static_cast<std::uint8_t>(RecordFlags::BatchCommit)) {
                if (cand_key_size != 0ULL || cand_value_size != 4ULL) {
                    continue;
                }
            } else if (cand_key_size == 0ULL) {
                continue;
            }

            const std::uint64_t cand_total_u64 =
                kRecordHeaderSize + cand_key_size + cand_value_size;
            if (cand_total_u64 > std::numeric_limits<std::uint32_t>::max() ||
                cand_total_u64 > std::numeric_limits<std::size_t>::max()) {
                continue;
            }
            const std::size_t cand_total = static_cast<std::size_t>(cand_total_u64);

            std::size_t cand_consumed = 0;
            DecodeStatus cand_ds = DecodeStatus::Truncated;
            if (i + cand_total <= window_len) {
                cand_ds = DecodeRecord(h, cand_total, candidate_record, cand_consumed);
            } else {
                if (abs_pos >
                    static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max())) {
                    return Status::IoError;
                }
                candidate_buf.resize(cand_total);
                std::ifstream rec_in(data_path, std::ios::binary);
                if (!rec_in.is_open()) {
                    return Status::IoError;
                }
                rec_in.seekg(static_cast<std::streamoff>(abs_pos), std::ios::beg);
                if (!rec_in) {
                    return Status::IoError;
                }
                rec_in.read(reinterpret_cast<char*>(candidate_buf.data()),
                            static_cast<std::streamsize>(cand_total));
                if (rec_in.gcount() != static_cast<std::streamsize>(cand_total) || !rec_in) {
                    return Status::IoError;
                }
                cand_ds =
                    DecodeRecord(candidate_buf.data(), cand_total, candidate_record, cand_consumed);
            }

            if (cand_ds == DecodeStatus::Ok &&
                cand_consumed == cand_total &&
                IsStructurallyValidRecord(candidate_record)) {
                out_found_valid = true;
                return Status::Ok;
            }
        }

        const std::size_t keep = std::min(window_len, kOverlap);
        const std::size_t discard = window_len - keep;
        if (keep > 0 && discard > 0) {
            std::memmove(window.data(), window.data() + discard, keep);
        }
        window_base_offset += static_cast<std::uint64_t>(discard);
        window_len = keep;
    }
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
    bool needs_tail_check = false;
    bool check_has_record_end = false;
    std::uint64_t check_scan_start = 0;
    std::uint64_t check_record_end = 0;

    std::uint64_t offset = 0;
    std::uint64_t batch_start_offset = 0;
    std::vector<PendingBatchOp> pending_batch;

    {
        std::ifstream in(data_path, std::ios::binary);
        if (!in.is_open()) {
            return Status::IoError;
        }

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
                needs_tail_check = true;
                check_scan_start = offset + 1ULL;
                check_has_record_end = false;
                break;
            }

            const std::uint64_t total_size_u64 = kRecordHeaderSize + key_size + value_size;
            if (total_size_u64 > std::numeric_limits<std::uint32_t>::max() ||
                total_size_u64 > std::numeric_limits<std::size_t>::max()) {
                if (!allow_tail_truncate) {
                    return Status::Corruption;
                }
                needs_tail_check = true;
                check_scan_start = offset + 1ULL;
                check_has_record_end = false;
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
                needs_tail_check = true;
                check_scan_start = offset + 1ULL;
                check_has_record_end = true;
                check_record_end = offset + total_size_u64;
                break;
            }

            if (decoded.flags == RecordFlags::Normal || decoded.flags == RecordFlags::Tombstone) {
                if (!pending_batch.empty()) {
                    // A complete committed record following an uncommitted batch indicates
                    // mid-log structural corruption rather than a tail crash.
                    return Status::Corruption;
                }
                if (decoded.flags == RecordFlags::Normal) {
                    index[decoded.key] =
                        IndexEntry{file_id, offset, static_cast<std::uint32_t>(total_size)};
                } else {
                    index.erase(decoded.key);
                }
            } else if (decoded.flags == RecordFlags::BatchPut ||
                       decoded.flags == RecordFlags::BatchDel) {
                if (decoded.key.empty()) {
                    if (!allow_tail_truncate) {
                        return Status::Corruption;
                    }
                    needs_tail_check = true;
                    check_scan_start = offset + 1ULL;
                    check_has_record_end = true;
                    check_record_end = offset + total_size_u64;
                    break;
                }
                if (pending_batch.empty()) {
                    batch_start_offset = offset;
                }
                pending_batch.push_back(PendingBatchOp{decoded.flags,
                                                       std::move(decoded.key),
                                                       offset,
                                                       static_cast<std::uint32_t>(total_size)});
            } else if (decoded.flags == RecordFlags::BatchCommit) {
                bool commit_valid = !pending_batch.empty() &&
                                    decoded.key.empty() &&
                                    decoded.value.size() == 4U;
                if (commit_valid) {
                    const std::uint32_t expected_count = ReadUint32LE(
                        reinterpret_cast<const std::uint8_t*>(decoded.value.data()));
                    commit_valid = (static_cast<std::uint64_t>(expected_count) ==
                                    static_cast<std::uint64_t>(pending_batch.size()));
                }
                if (!commit_valid) {
                    if (!allow_tail_truncate || pending_batch.empty()) {
                        return Status::Corruption;
                    }
                    needs_tail_check = true;
                    check_scan_start = offset + 1ULL;
                    check_has_record_end = true;
                    check_record_end = offset + total_size_u64;
                    break;
                }
                for (const PendingBatchOp& op : pending_batch) {
                    if (op.flags == RecordFlags::BatchPut) {
                        index[op.key] = IndexEntry{file_id, op.offset, op.size};
                    } else {
                        index.erase(op.key);
                    }
                }
                pending_batch.clear();
            }

            offset += total_size;
            if (pending_batch.empty()) {
                batch_start_offset = offset;
            }
        }
    }  // Close input stream before tail inspection or resize_file.

    if (needs_tail_check) {
        bool found_valid_after = false;
        const Status scan_status =
            HasValidRecordAfter(data_path, check_scan_start, file_size, found_valid_after);
        if (scan_status != Status::Ok) {
            return scan_status;
        }
        if (found_valid_after) {
            return Status::Corruption;
        }
        if (check_has_record_end && (file_size - check_record_end) >= kRecordHeaderSize) {
            return Status::Corruption;
        }
        needs_truncate = true;
    }

    if (!pending_batch.empty()) {
        if (!allow_tail_truncate) {
            return Status::Corruption;
        }
        pending_batch.clear();
        offset = batch_start_offset;
        needs_truncate = true;
    }

    out_valid_offset = offset;

    if (needs_truncate) {
        std::filesystem::resize_file(data_path, static_cast<std::uintmax_t>(out_valid_offset), ec);
        if (ec) {
            return Status::IoError;
        }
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
    std::uint64_t expected_data_offset = 0;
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
            hint.record_offset != expected_data_offset ||
            hint.record_size < min_record_size ||
            hint.record_size > data_file_size - expected_data_offset) {
            return false;
        }

        if (!parsed.emplace(hint.key, IndexEntry{file_id, hint.record_offset, hint.record_size})
                 .second) {
            return false;
        }
        expected_data_offset += hint.record_size;
        offset += consumed;
    }

    if (expected_data_offset != data_file_size || (parsed.empty() && data_file_size > 0)) {
        return false;
    }

    out_file_index = std::move(parsed);
    return true;
}

std::atomic<detail::TestRemoveFaultHook> g_test_remove_fault_hook{nullptr};

bool RemoveFileChecked(const std::filesystem::path& path) {
    const detail::TestRemoveFaultHook hook =
        g_test_remove_fault_hook.load(std::memory_order_acquire);
    if (hook != nullptr && hook(path)) {
        return false;
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return !ec;
}

}  // namespace

namespace detail {

void SetTestRemoveFaultHook(TestRemoveFaultHook hook) noexcept {
    g_test_remove_fault_hook.store(hook, std::memory_order_release);
}

ScopedFile::~ScopedFile() {
    (void)Close();
}

ScopedFile::ScopedFile(ScopedFile&& other) noexcept : fp_(other.fp_) {
    other.fp_ = nullptr;
}

ScopedFile& ScopedFile::operator=(ScopedFile&& other) noexcept {
    if (this != &other) {
        (void)Close();
        fp_ = other.fp_;
        other.fp_ = nullptr;
    }
    return *this;
}

Status ScopedFile::Open(const std::filesystem::path& path, FileOpenMode mode) {
    (void)Close();

#if defined(_WIN32)
    const wchar_t* mode_str = L"rb";
    switch (mode) {
        case FileOpenMode::ReadOnly:
            mode_str = L"rb";
            break;
        case FileOpenMode::ReadWriteExisting:
            mode_str = L"rb+";
            break;
        case FileOpenMode::CreateTruncate:
            mode_str = L"wb+";
            break;
    }
    std::FILE* fp = _wfsopen(path.c_str(), mode_str, _SH_DENYNO);
#else
    const char* mode_str = "rb";
    switch (mode) {
        case FileOpenMode::ReadOnly:
            mode_str = "rb";
            break;
        case FileOpenMode::ReadWriteExisting:
            mode_str = "rb+";
            break;
        case FileOpenMode::CreateTruncate:
            mode_str = "wb+";
            break;
    }
    std::FILE* fp = std::fopen(path.c_str(), mode_str);
#endif

    if (fp == nullptr) {
        return Status::IoError;
    }
    fp_ = fp;
    return Status::Ok;
}

Status ScopedFile::SeekTo(std::uint64_t offset) {
    if (fp_ == nullptr || offset > MaxFileOffset()) {
        return Status::IoError;
    }
#if defined(_WIN32)
    if (_fseeki64(fp_, static_cast<__int64>(offset), SEEK_SET) != 0) {
        std::clearerr(fp_);
        return Status::IoError;
    }
#else
    if (::fseeko(fp_, static_cast<off_t>(offset), SEEK_SET) != 0) {
        std::clearerr(fp_);
        return Status::IoError;
    }
#endif
    return Status::Ok;
}

Status ScopedFile::WriteExact(const void* data, std::size_t size) {
    if (fp_ == nullptr) {
        return Status::IoError;
    }
    if (size == 0) {
        return Status::Ok;
    }
    const std::size_t written = std::fwrite(data, 1U, size, fp_);
    if (written != size) {
        std::clearerr(fp_);
        return Status::IoError;
    }
    return Status::Ok;
}

Status ScopedFile::ReadExact(void* data, std::size_t size) {
    if (fp_ == nullptr) {
        return Status::IoError;
    }
    if (size == 0) {
        return Status::Ok;
    }
    const std::size_t read_bytes = std::fread(data, 1U, size, fp_);
    if (read_bytes != size) {
        const bool hit_eof = (std::feof(fp_) != 0);
        std::clearerr(fp_);
        return hit_eof ? Status::Corruption : Status::IoError;
    }
    return Status::Ok;
}

Status ScopedFile::Flush() {
    if (fp_ == nullptr) {
        return Status::IoError;
    }
    if (std::fflush(fp_) != 0) {
        std::clearerr(fp_);
        return Status::IoError;
    }
    return Status::Ok;
}

Status ScopedFile::Sync() {
    const Status flush_status = Flush();
    if (flush_status != Status::Ok) {
        return flush_status;
    }
#if defined(_WIN32)
    const int fd = _fileno(fp_);
    if (fd < 0 || _commit(fd) != 0) {
        return Status::IoError;
    }
#else
    const int fd = ::fileno(fp_);
    if (fd < 0) {
        return Status::IoError;
    }
    while (::fsync(fd) != 0) {
        if (errno == EINTR) {
            continue;
        }
        return Status::IoError;
    }
#endif
    return Status::Ok;
}

Status ScopedFile::Close() noexcept {
    if (fp_ == nullptr) {
        return Status::Ok;
    }
    std::FILE* fp = fp_;
    fp_ = nullptr;
    return (std::fclose(fp) == 0) ? Status::Ok : Status::IoError;
}

}  // namespace detail

void WriteBatch::Put(const std::string& key, const std::string& value) {
    entries_.push_back(Entry{OpType::Put, key, value});
}

void WriteBatch::Del(const std::string& key) {
    entries_.push_back(Entry{OpType::Del, key, ""});
}

void WriteBatch::Clear() {
    entries_.clear();
}

std::size_t WriteBatch::Size() const {
    return entries_.size();
}

bool WriteBatch::Empty() const {
    return entries_.empty();
}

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
    if (write_offset > MaxFileOffset()) {
        return Status::IoError;
    }

    const std::filesystem::path data_path = DataFilePath(dir_, file_id);
    const detail::FileOpenMode open_mode = create_file ? detail::FileOpenMode::CreateTruncate
                                                       : detail::FileOpenMode::ReadWriteExisting;
    if (active_file_.Open(data_path, open_mode) != Status::Ok) {
        return Status::IoError;
    }

    if (active_file_.SeekTo(write_offset) != Status::Ok) {
        (void)active_file_.Close();
        return Status::IoError;
    }

    active_file_id_ = file_id;
    active_file_path_ = data_path;
    active_write_offset_ = write_offset;
    return Status::Ok;
}

Status DB::RotateActiveFile() {
    if (!active_file_.IsOpen()) {
        return Status::IoError;
    }
    if (active_file_id_ == std::numeric_limits<std::uint32_t>::max()) {
        return Status::IoError;
    }

    const Status flush_status =
        options_.sync_on_write ? active_file_.Sync() : active_file_.Flush();
    if (flush_status != Status::Ok) {
        return Status::IoError;
    }

    const std::uint32_t prev_id = active_file_id_;
    const std::uint64_t prev_offset = active_write_offset_;
    const std::uint32_t next_id = prev_id + 1;
    const std::filesystem::path next_path = DataFilePath(dir_, next_id);

    detail::ScopedFile next_file;
    if (next_file.Open(next_path, detail::FileOpenMode::CreateTruncate) != Status::Ok) {
        return Status::IoError;
    }

    const Status close_status = active_file_.Close();
    historical_file_sizes_[prev_id] = prev_offset;
    active_file_ = std::move(next_file);
    active_file_id_ = next_id;
    active_file_path_ = next_path;
    active_write_offset_ = 0;
    return (close_status == Status::Ok) ? Status::Ok : Status::IoError;
}

Status DB::WriteBufferToActiveFile(const std::uint8_t* data,
                                   std::size_t size,
                                   std::uint32_t& out_file_id,
                                   std::uint64_t& out_offset) {
    if (!active_file_.IsOpen()) {
        return Status::IoError;
    }

    const std::uint64_t total_size_u64 = static_cast<std::uint64_t>(size);
    if (active_write_offset_ > 0 &&
        (total_size_u64 > options_.max_file_size ||
         active_write_offset_ > options_.max_file_size - total_size_u64)) {
        const Status rot_status = RotateActiveFile();
        if (rot_status != Status::Ok) {
            return rot_status;
        }
    }

    if (total_size_u64 > MaxFileOffset() ||
        active_write_offset_ > MaxFileOffset() - total_size_u64) {
        return Status::IoError;
    }

    if (active_file_.SeekTo(active_write_offset_) != Status::Ok) {
        return Status::IoError;
    }
    if (active_file_.WriteExact(data, size) != Status::Ok) {
        return Status::IoError;
    }

    const Status persist_status =
        options_.sync_on_write ? active_file_.Sync() : active_file_.Flush();
    if (persist_status != Status::Ok) {
        return persist_status;
    }

    out_file_id = active_file_id_;
    out_offset = active_write_offset_;
    active_write_offset_ += total_size_u64;
    return Status::Ok;
}

Status DB::AppendRecord(const Record& record,
                        std::uint32_t& out_file_id,
                        std::uint64_t& out_offset,
                        std::uint32_t& out_size) {
    if (!active_file_.IsOpen()) {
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

    const std::vector<std::uint8_t> encoded = EncodeRecord(record);
    const Status status =
        WriteBufferToActiveFile(encoded.data(), encoded.size(), out_file_id, out_offset);
    if (status != Status::Ok) {
        return status;
    }

    out_size = static_cast<std::uint32_t>(encoded.size());
    return Status::Ok;
}

Status DB::ValidateIndexEntry(const IndexEntry& entry) const {
    std::uint64_t file_limit = 0;
    const bool use_active = (entry.file_id == active_file_id_ && active_file_.IsOpen());
    if (use_active) {
        file_limit = active_write_offset_;
    } else {
        const auto size_it = historical_file_sizes_.find(entry.file_id);
        if (size_it == historical_file_sizes_.end()) {
            return Status::Corruption;
        }
        file_limit = size_it->second;
    }

    if (entry.size < kRecordHeaderSize ||
        entry.offset > file_limit ||
        entry.size > file_limit - entry.offset ||
        entry.offset > MaxFileOffset()) {
        return Status::Corruption;
    }
    return Status::Ok;
}

Status DB::ReadAndVerifyWithHandle(detail::ScopedFile& file,
                                   const IndexEntry& entry,
                                   const std::string& expected_key,
                                   Record* out_record,
                                   std::vector<std::uint8_t>* out_raw_bytes) const {
    std::vector<std::uint8_t> local_buf;
    std::vector<std::uint8_t>& buf = (out_raw_bytes != nullptr) ? *out_raw_bytes : local_buf;
    buf.resize(entry.size);

    const Status seek_status = file.SeekTo(entry.offset);
    if (seek_status != Status::Ok) {
        return seek_status;
    }
    const Status read_status = file.ReadExact(buf.data(), entry.size);
    if (read_status != Status::Ok) {
        return read_status;
    }

    Record decoded;
    std::size_t consumed = 0;
    const DecodeStatus ds = DecodeRecord(buf.data(), buf.size(), decoded, consumed);
    const bool valid_flag =
        (decoded.flags == RecordFlags::Normal || decoded.flags == RecordFlags::BatchPut);
    if (ds != DecodeStatus::Ok ||
        consumed != buf.size() ||
        !valid_flag ||
        decoded.key != expected_key) {
        return Status::Corruption;
    }

    if (out_record != nullptr) {
        *out_record = std::move(decoded);
    }
    return Status::Ok;
}

Status DB::Put(const std::string& key, const std::string& value) {
    std::unique_lock<std::shared_mutex> lock(rw_mutex_);
    if (!active_file_.IsOpen()) {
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
    std::shared_lock<std::shared_mutex> lock(rw_mutex_);
    if (!active_file_.IsOpen()) {
        return Status::IoError;
    }

    const auto it = index_.find(key);
    if (it == index_.end()) {
        return Status::NotFound;
    }

    const IndexEntry entry = it->second;
    const Status bounds_status = ValidateIndexEntry(entry);
    if (bounds_status != Status::Ok) {
        return bounds_status;
    }

    // Use a local read-only handle under shared_lock so concurrent Get() calls never
    // race on a shared seek/read stream, while shared_lock blocks Compact() from deleting files.
    detail::ScopedFile local_read;
    const Status open_status =
        local_read.Open(DataFilePath(dir_, entry.file_id), detail::FileOpenMode::ReadOnly);
    if (open_status != Status::Ok) {
        return open_status;
    }

    Record decoded;
    const Status status = ReadAndVerifyWithHandle(local_read, entry, key, &decoded, nullptr);
    if (status != Status::Ok) {
        return status;
    }

    out_value = std::move(decoded.value);
    return Status::Ok;
}

Status DB::Del(const std::string& key) {
    std::unique_lock<std::shared_mutex> lock(rw_mutex_);
    if (!active_file_.IsOpen()) {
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

Status DB::Write(const WriteBatch& batch) {
    std::unique_lock<std::shared_mutex> lock(rw_mutex_);
    if (!active_file_.IsOpen()) {
        return Status::IoError;
    }
    if (batch.Empty()) {
        return Status::Ok;
    }

    const std::size_t max_u32 = std::numeric_limits<std::uint32_t>::max();
    const std::size_t max_size = std::numeric_limits<std::size_t>::max();
    if (batch.entries_.size() > max_u32) {
        return Status::InvalidArgument;
    }

    const std::size_t commit_record_size = kRecordHeaderSize + 4U;
    std::size_t planned_total_bytes = commit_record_size;

    for (const WriteBatch::Entry& entry : batch.entries_) {
        if (entry.key.empty() || entry.key.size() > max_u32 || entry.value.size() > max_u32) {
            return Status::InvalidArgument;
        }
        const std::uint64_t rec_size_u64 =
            static_cast<std::uint64_t>(kRecordHeaderSize) + entry.key.size() + entry.value.size();
        if (rec_size_u64 > max_u32 || rec_size_u64 > max_size) {
            return Status::InvalidArgument;
        }
        const std::size_t rec_size = static_cast<std::size_t>(rec_size_u64);
        if (rec_size > max_size - planned_total_bytes) {
            return Status::InvalidArgument;
        }
        planned_total_bytes += rec_size;
    }

    struct PlannedIndexUpdate {
        WriteBatch::OpType type = WriteBatch::OpType::Put;
        std::string key;
        std::uint64_t rel_offset = 0;
        std::uint32_t size = 0;
    };

    std::vector<std::uint8_t> batch_buffer;
    batch_buffer.reserve(planned_total_bytes);
    std::vector<PlannedIndexUpdate> planned_updates;
    planned_updates.reserve(batch.entries_.size());

    for (const WriteBatch::Entry& entry : batch.entries_) {
        const RecordFlags flag =
            (entry.type == WriteBatch::OpType::Put) ? RecordFlags::BatchPut : RecordFlags::BatchDel;
        const std::vector<std::uint8_t> encoded =
            EncodeRecord(Record{flag, entry.key, entry.value});
        const std::uint64_t rel_offset = static_cast<std::uint64_t>(batch_buffer.size());
        batch_buffer.insert(batch_buffer.end(), encoded.begin(), encoded.end());
        planned_updates.push_back(PlannedIndexUpdate{
            entry.type, entry.key, rel_offset, static_cast<std::uint32_t>(encoded.size())});
    }

    std::uint8_t count_le[4]{};
    WriteUint32LE(count_le, static_cast<std::uint32_t>(batch.entries_.size()));
    const std::vector<std::uint8_t> commit_encoded = EncodeRecord(Record{
        RecordFlags::BatchCommit,
        "",
        std::string(reinterpret_cast<const char*>(count_le), sizeof(count_le))});
    batch_buffer.insert(batch_buffer.end(), commit_encoded.begin(), commit_encoded.end());

    std::uint32_t batch_file_id = 0;
    std::uint64_t batch_base_offset = 0;
    const Status write_status = WriteBufferToActiveFile(
        batch_buffer.data(), batch_buffer.size(), batch_file_id, batch_base_offset);
    if (write_status != Status::Ok) {
        return write_status;
    }

    for (const PlannedIndexUpdate& update : planned_updates) {
        if (update.type == WriteBatch::OpType::Put) {
            index_[update.key] =
                IndexEntry{batch_file_id, batch_base_offset + update.rel_offset, update.size};
        } else {
            index_.erase(update.key);
        }
    }
    return Status::Ok;
}

Status DB::Sync() {
    std::unique_lock<std::shared_mutex> lock(rw_mutex_);
    if (!active_file_.IsOpen()) {
        return Status::IoError;
    }
    return active_file_.Sync();
}

Status DB::CleanupPendingOldFiles() {
    for (auto it = pending_cleanup_file_ids_.begin(); it != pending_cleanup_file_ids_.end();) {
        const std::uint32_t old_id = *it;
        if (!RemoveFileChecked(DataFilePath(dir_, old_id)) ||
            !RemoveFileChecked(HintFilePath(dir_, old_id))) {
            return Status::IoError;
        }
        it = pending_cleanup_file_ids_.erase(it);
    }
    return Status::Ok;
}

Status DB::Compact() {
    std::unique_lock<std::shared_mutex> lock(rw_mutex_);
    if (!active_file_.IsOpen()) {
        return Status::IoError;
    }

    // Step 1: Flush/sync the current active file while keeping it open, and collect old files.
    const Status pre_flush_status =
        options_.sync_on_write ? active_file_.Sync() : active_file_.Flush();
    if (pre_flush_status != Status::Ok) {
        return Status::IoError;
    }

    if (historical_file_sizes_.empty() && active_write_offset_ == 0) {
        if (pending_cleanup_file_ids_.empty()) {
            return Status::Ok;
        }
        return CleanupPendingOldFiles();
    }

    std::vector<std::uint32_t> old_file_ids;
    old_file_ids.reserve(historical_file_sizes_.size() + 1);
    std::uint32_t max_used_id = active_file_id_;
    for (const auto& kv : historical_file_sizes_) {
        old_file_ids.push_back(kv.first);
        max_used_id = std::max(max_used_id, kv.first);
    }
    for (const std::uint32_t pending_id : pending_cleanup_file_ids_) {
        max_used_id = std::max(max_used_id, pending_id);
    }

    const std::uint32_t prev_active_id = active_file_id_;
    const std::uint64_t prev_active_offset = active_write_offset_;
    const bool prev_active_non_empty = (prev_active_offset > 0);
    old_file_ids.push_back(prev_active_id);
    std::sort(old_file_ids.begin(), old_file_ids.end());

    if (max_used_id == std::numeric_limits<std::uint32_t>::max()) {
        return Status::IoError;
    }

    // Step 2: Copy all live records into *.data.tmp and *.hint.tmp while keeping active_file_ open.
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

    std::uint32_t next_file_id = max_used_id + 1;
    std::vector<std::uint32_t> compact_file_ids;
    std::unordered_map<std::uint32_t, std::uint64_t> new_file_sizes;
    std::unordered_map<std::string, IndexEntry> new_index;
    new_index.reserve(candidates.size());

    detail::ScopedFile tmp_out;
    detail::ScopedFile hint_tmp_out;
    detail::ScopedFile source_read_file;
    std::uint32_t source_read_file_id = 0;
    std::uint32_t current_tmp_id = 0;
    std::uint64_t current_tmp_offset = 0;

    auto close_current_tmp = [&]() -> Status {
        const bool had_open = tmp_out.IsOpen() || hint_tmp_out.IsOpen();
        Status close_status = Status::Ok;
        if (tmp_out.IsOpen()) {
            const Status sync_status =
                options_.sync_on_write ? tmp_out.Sync() : tmp_out.Flush();
            if (sync_status != Status::Ok) {
                close_status = Status::IoError;
            }
            if (tmp_out.Close() != Status::Ok) {
                close_status = Status::IoError;
            }
        }
        if (hint_tmp_out.IsOpen()) {
            const Status sync_status =
                options_.sync_on_write ? hint_tmp_out.Sync() : hint_tmp_out.Flush();
            if (sync_status != Status::Ok) {
                close_status = Status::IoError;
            }
            if (hint_tmp_out.Close() != Status::Ok) {
                close_status = Status::IoError;
            }
        }
        if (close_status != Status::Ok) {
            return close_status;
        }
        if (had_open) {
            new_file_sizes[current_tmp_id] = current_tmp_offset;
        }
        return Status::Ok;
    };

    auto abort_before_publish = [&]() {
        (void)source_read_file.Close();
        (void)tmp_out.Close();
        (void)hint_tmp_out.Close();
        CleanupTempFiles(dir_, compact_file_ids);
    };

    auto open_next_tmp = [&]() -> Status {
        if (next_file_id == std::numeric_limits<std::uint32_t>::max()) {
            // Keep max uint32_t available for the subsequent empty active file ID.
            return Status::IoError;
        }
        const std::uint32_t cid = next_file_id++;
        if (tmp_out.Open(TempDataFilePath(dir_, cid), detail::FileOpenMode::CreateTruncate) !=
            Status::Ok) {
            return Status::IoError;
        }
        if (hint_tmp_out.Open(TempHintFilePath(dir_, cid), detail::FileOpenMode::CreateTruncate) !=
            Status::Ok) {
            (void)tmp_out.Close();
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
    Record decoded_record;
    for (const CompactCandidate& item : candidates) {
        const Status bounds_status = ValidateIndexEntry(item.entry);
        if (bounds_status != Status::Ok) {
            abort_before_publish();
            return bounds_status;
        }

        if (!source_read_file.IsOpen() || source_read_file_id != item.entry.file_id) {
            (void)source_read_file.Close();
            if (source_read_file.Open(DataFilePath(dir_, item.entry.file_id),
                                      detail::FileOpenMode::ReadOnly) != Status::Ok) {
                abort_before_publish();
                return Status::IoError;
            }
            source_read_file_id = item.entry.file_id;
        }

        const Status read_status = ReadAndVerifyWithHandle(
            source_read_file, item.entry, item.key, &decoded_record, &raw_bytes);
        if (read_status != Status::Ok) {
            abort_before_publish();
            return read_status;
        }

        if (decoded_record.flags != RecordFlags::Normal) {
            decoded_record.flags = RecordFlags::Normal;
            raw_bytes = EncodeRecord(decoded_record);
        }

        const std::uint64_t rec_size = static_cast<std::uint64_t>(raw_bytes.size());
        const bool need_rotate = !tmp_out.IsOpen() ||
                                 (current_tmp_offset > 0 &&
                                  (rec_size > options_.max_file_size ||
                                   current_tmp_offset > options_.max_file_size - rec_size));
        if (need_rotate) {
            if (close_current_tmp() != Status::Ok || open_next_tmp() != Status::Ok) {
                abort_before_publish();
                return Status::IoError;
            }
        }

        if (tmp_out.WriteExact(raw_bytes.data(), raw_bytes.size()) != Status::Ok) {
            abort_before_publish();
            return Status::IoError;
        }

        const HintRecord hint{
            current_tmp_offset, static_cast<std::uint32_t>(raw_bytes.size()), item.key};
        const std::vector<std::uint8_t> hint_bytes = EncodeHintRecord(hint);
        if (hint_tmp_out.WriteExact(hint_bytes.data(), hint_bytes.size()) != Status::Ok) {
            abort_before_publish();
            return Status::IoError;
        }

        new_index[item.key] = IndexEntry{
            current_tmp_id, current_tmp_offset, static_cast<std::uint32_t>(raw_bytes.size())};
        current_tmp_offset += rec_size;
    }

    (void)source_read_file.Close();

    if (close_current_tmp() != Status::Ok) {
        abort_before_publish();
        return Status::IoError;
    }

    // Step 3: Allocate and open the next active file (ID > all compacted outputs) BEFORE
    // publishing any segment so a partial publish failure never directs new writes to lower IDs.
    const std::uint32_t last_output_or_existing_id =
        compact_file_ids.empty() ? max_used_id : compact_file_ids.back();
    if (last_output_or_existing_id == std::numeric_limits<std::uint32_t>::max()) {
        CleanupTempFiles(dir_, compact_file_ids);
        return Status::IoError;
    }
    const std::uint32_t next_active_id = last_output_or_existing_id + 1;
    const std::filesystem::path next_active_path = DataFilePath(dir_, next_active_id);

    detail::ScopedFile next_active_file;
    if (next_active_file.Open(next_active_path, detail::FileOpenMode::CreateTruncate) !=
        Status::Ok) {
        CleanupTempFiles(dir_, compact_file_ids);
        return Status::IoError;
    }

    auto switch_to_next_active = [&]() {
        (void)active_file_.Close();
        active_file_ = std::move(next_active_file);
        active_file_id_ = next_active_id;
        active_file_path_ = next_active_path;
        active_write_offset_ = 0;
    };

    // Step 4: Publish *.data.tmp -> *.data and *.hint.tmp -> *.hint, tracking published segments.
    std::vector<std::uint32_t> published_ids;
    published_ids.reserve(compact_file_ids.size());
    bool publish_failed = false;

    for (std::size_t i = 0; i < compact_file_ids.size(); ++i) {
        const std::uint32_t cid = compact_file_ids[i];
        std::error_code ec;
        std::filesystem::rename(TempDataFilePath(dir_, cid), DataFilePath(dir_, cid), ec);
        if (ec) {
            publish_failed = true;
        } else {
            published_ids.push_back(cid);
            std::filesystem::rename(TempHintFilePath(dir_, cid), HintFilePath(dir_, cid), ec);
            if (ec) {
                publish_failed = true;
            }
        }
        if (publish_failed) {
            for (std::size_t j = i; j < compact_file_ids.size(); ++j) {
                std::error_code rm_ec;
                std::filesystem::remove(TempDataFilePath(dir_, compact_file_ids[j]), rm_ec);
                std::filesystem::remove(TempHintFilePath(dir_, compact_file_ids[j]), rm_ec);
            }
            break;
        }
    }

    if (publish_failed) {
        if (!published_ids.empty()) {
            // Preserve old index_ and old data files, queue published segments for later cleanup,
            // and move future writes onto the higher-numbered active file.
            if (prev_active_non_empty) {
                historical_file_sizes_[prev_active_id] = prev_active_offset;
            } else {
                pending_cleanup_file_ids_.insert(prev_active_id);
            }
            pending_cleanup_file_ids_.insert(published_ids.begin(), published_ids.end());
            switch_to_next_active();
            return Status::IoError;
        }

        // No compacted segment went live; try removing the unused empty next active file and
        // keeping prev_active_id open, or fall back to switching if removal fails.
        (void)next_active_file.Close();
        std::error_code rm_ec;
        std::filesystem::remove(next_active_path, rm_ec);
        if (rm_ec) {
            if (next_active_file.Open(next_active_path, detail::FileOpenMode::CreateTruncate) ==
                Status::Ok) {
                if (prev_active_non_empty) {
                    historical_file_sizes_[prev_active_id] = prev_active_offset;
                } else {
                    pending_cleanup_file_ids_.insert(prev_active_id);
                }
                switch_to_next_active();
            }
        }
        return Status::IoError;
    }

    // Step 5: Switch index, metadata, and active handle BEFORE deleting old files so reads and
    // writes remain available even if cleanup fails.
    index_ = std::move(new_index);
    historical_file_sizes_ = std::move(new_file_sizes);
    switch_to_next_active();

    pending_cleanup_file_ids_.insert(old_file_ids.begin(), old_file_ids.end());
    return CleanupPendingOldFiles();
}

void DB::Close() {
    std::unique_lock<std::shared_mutex> lock(rw_mutex_);
    if (active_file_.IsOpen()) {
        (void)active_file_.Flush();
        if (options_.sync_on_write) {
            (void)active_file_.Sync();
        }
        (void)active_file_.Close();
    }
    index_.clear();
    historical_file_sizes_.clear();
    pending_cleanup_file_ids_.clear();
    active_write_offset_ = 0;
}

}  // namespace bitcask
