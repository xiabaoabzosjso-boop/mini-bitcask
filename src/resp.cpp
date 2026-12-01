#include "bitcask/resp.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace bitcask {
namespace {

RespParseStatus ParseSizeLine(const std::string& buffer,
                              std::size_t& pos,
                              char expected_prefix,
                              std::size_t max_value,
                              std::size_t& out_value) {
    if (pos >= buffer.size()) {
        return RespParseStatus::Incomplete;
    }
    if (buffer[pos] != expected_prefix) {
        return RespParseStatus::Error;
    }

    std::size_t idx = pos + 1;
    std::size_t value = 0;
    bool has_digits = false;

    while (idx < buffer.size()) {
        const char ch = buffer[idx];
        if (ch == '\r') {
            if (idx + 1 >= buffer.size()) {
                return RespParseStatus::Incomplete;
            }
            if (buffer[idx + 1] != '\n') {
                return RespParseStatus::Error;
            }
            if (!has_digits) {
                return RespParseStatus::Error;
            }
            out_value = value;
            pos = idx + 2;
            return RespParseStatus::Ok;
        }
        if (ch == '\n' || ch < '0' || ch > '9') {
            return RespParseStatus::Error;
        }

        has_digits = true;
        const std::size_t digit = static_cast<std::size_t>(ch - '0');
        if (value > (max_value - digit) / 10U) {
            return RespParseStatus::Error;
        }
        value = value * 10U + digit;

        if (idx - pos > kMaxRespHeaderDigits) {
            return RespParseStatus::Error;
        }
        ++idx;
    }

    return RespParseStatus::Incomplete;
}

std::string SanitizeSingleLine(const std::string& msg) {
    std::string clean;
    clean.reserve(msg.size());
    for (char ch : msg) {
        if (ch == '\r' || ch == '\n') {
            clean.push_back(' ');
        } else {
            clean.push_back(ch);
        }
    }
    return clean;
}

}  // namespace

RespParseStatus ParseRespCommand(const std::string& buffer,
                                 std::vector<std::string>& out_args,
                                 std::size_t& bytes_consumed) {
    out_args.clear();
    bytes_consumed = 0;

    std::size_t pos = 0;
    std::size_t argc = 0;
    const RespParseStatus argc_status =
        ParseSizeLine(buffer, pos, '*', kMaxRespArrayLength, argc);
    if (argc_status != RespParseStatus::Ok) {
        return argc_status;
    }
    if (argc == 0) {
        return RespParseStatus::Error;
    }

    // Pass 1: Validate full frame bounds and syntax with zero allocations so
    // incomplete large frames do not repeatedly allocate and copy partial arguments.
    const std::size_t args_start_pos = pos;
    std::size_t total_payload_bytes = 0;
    for (std::size_t i = 0; i < argc; ++i) {
        std::size_t bulk_len = 0;
        const RespParseStatus len_status =
            ParseSizeLine(buffer, pos, '$', kMaxRespBulkLength, bulk_len);
        if (len_status != RespParseStatus::Ok) {
            return len_status;
        }
        if (bulk_len > kMaxRespCommandBytes - total_payload_bytes) {
            return RespParseStatus::Error;
        }
        total_payload_bytes += bulk_len;

        const std::size_t remaining = buffer.size() - pos;
        if (remaining > bulk_len && buffer[pos + bulk_len] != '\r') {
            return RespParseStatus::Error;
        }
        if (remaining < bulk_len + 2U) {
            return RespParseStatus::Incomplete;
        }
        if (buffer[pos + bulk_len] != '\r' || buffer[pos + bulk_len + 1U] != '\n') {
            return RespParseStatus::Error;
        }

        pos += bulk_len + 2U;
    }

    // Pass 2: Extract validated arguments into out_args in one pass.
    std::vector<std::string> parsed_args;
    parsed_args.reserve(argc);
    std::size_t extract_pos = args_start_pos;
    for (std::size_t i = 0; i < argc; ++i) {
        std::size_t bulk_len = 0;
        (void)ParseSizeLine(buffer, extract_pos, '$', kMaxRespBulkLength, bulk_len);
        parsed_args.emplace_back(buffer.data() + extract_pos, bulk_len);
        extract_pos += bulk_len + 2U;
    }

    out_args = std::move(parsed_args);
    bytes_consumed = pos;
    return RespParseStatus::Ok;
}

std::string EncodeSimpleString(const std::string& msg) {
    const std::string clean = SanitizeSingleLine(msg);
    std::string out;
    out.reserve(clean.size() + 3U);
    out.push_back('+');
    out.append(clean);
    out.append("\r\n");
    return out;
}

std::string EncodeError(const std::string& msg) {
    const std::string clean = SanitizeSingleLine(msg);
    std::string out;
    out.reserve(clean.size() + 7U);
    out.append("-ERR ");
    out.append(clean);
    out.append("\r\n");
    return out;
}

std::string EncodeInteger(std::int64_t val) {
    return ":" + std::to_string(val) + "\r\n";
}

std::string EncodeBulkString(const std::string& val) {
    const std::string len_str = std::to_string(val.size());
    std::string out;
    out.reserve(1U + len_str.size() + 2U + val.size() + 2U);
    out.push_back('$');
    out.append(len_str);
    out.append("\r\n");
    out.append(val.data(), val.size());
    out.append("\r\n");
    return out;
}

std::string EncodeNullBulkString() {
    return "$-1\r\n";
}

}  // namespace bitcask
