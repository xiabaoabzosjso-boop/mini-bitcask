#ifndef BITCASK_RESP_HPP
#define BITCASK_RESP_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace bitcask {

/// Maximum number of arguments accepted in a single RESP2 array command.
inline constexpr std::size_t kMaxRespArrayLength = 16384;

/// Maximum digit count accepted in a RESP2 array or bulk length header line.
inline constexpr std::size_t kMaxRespHeaderDigits = 32;

/// Maximum byte length of one RESP2 size header line (*<digits>\r\n or $<digits>\r\n).
inline constexpr std::size_t kMaxRespSizeLineBytes = 1U + kMaxRespHeaderDigits + 2U;

/// Maximum byte length accepted for a single RESP2 bulk string argument (64 MiB).
inline constexpr std::size_t kMaxRespBulkLength = 64ULL * 1024ULL * 1024ULL;

/// Maximum total payload bytes accumulated across arguments in one RESP2 command (128 MiB).
inline constexpr std::size_t kMaxRespCommandBytes = 128ULL * 1024ULL * 1024ULL;

/// Maximum wire byte length of a single valid RESP2 command frame derived from parser limits.
inline constexpr std::size_t kMaxRespFrameBytes =
    kMaxRespSizeLineBytes +
    kMaxRespArrayLength * (kMaxRespSizeLineBytes + 2U) +
    kMaxRespCommandBytes;

enum class RespParseStatus : std::uint8_t {
    Ok,
    Incomplete,
    Error,
};

/// Parses a single RESP2 Bulk String Array command from the beginning of buffer.
/// On Ok, populates out_args and sets bytes_consumed to the byte length of that command.
/// On Incomplete or Error, clears out_args and sets bytes_consumed to 0.
RespParseStatus ParseRespCommand(const std::string& buffer,
                                 std::vector<std::string>& out_args,
                                 std::size_t& bytes_consumed);

/// Encodes a RESP2 simple string: +<msg>\r\n.
std::string EncodeSimpleString(const std::string& msg);

/// Encodes a RESP2 error reply: -ERR <msg>\r\n.
std::string EncodeError(const std::string& msg);

/// Encodes a RESP2 integer reply: :<val>\r\n.
std::string EncodeInteger(std::int64_t val);

/// Encodes a binary-safe RESP2 bulk string: $<len>\r\n<val>\r\n.
std::string EncodeBulkString(const std::string& val);

/// Encodes a RESP2 null bulk string: $-1\r\n.
std::string EncodeNullBulkString();

}  // namespace bitcask

#endif  // BITCASK_RESP_HPP
