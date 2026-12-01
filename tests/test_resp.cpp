#include "bitcask/resp.hpp"

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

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

void TestStandardCommandParsing() {
    std::vector<std::string> args;
    std::size_t consumed = 0;

    const std::string ping_cmd = "*1\r\n$4\r\nPING\r\n";
    EXPECT_EQ(bitcask::ParseRespCommand(ping_cmd, args, consumed), bitcask::RespParseStatus::Ok);
    EXPECT_EQ(consumed, ping_cmd.size());
    EXPECT_EQ(args.size(), std::size_t{1});
    EXPECT_EQ(args[0], std::string("PING"));

    const std::string set_cmd = "*3\r\n$3\r\nSET\r\n$4\r\nuser\r\n$0\r\n\r\n";
    EXPECT_EQ(bitcask::ParseRespCommand(set_cmd, args, consumed), bitcask::RespParseStatus::Ok);
    EXPECT_EQ(consumed, set_cmd.size());
    EXPECT_EQ(args.size(), std::size_t{3});
    EXPECT_EQ(args[0], std::string("SET"));
    EXPECT_EQ(args[1], std::string("user"));
    EXPECT_EQ(args[2], std::string(""));
}

void TestBinarySafeBulkStrings() {
    const std::string bin_key("k\0ey", 4);
    const std::string bin_val("val\r\n\0mid\xFF\xFE\r\n", 13);

    const std::string wire =
        "*3\r\n$3\r\nSET\r\n$4\r\n" + bin_key + "\r\n$13\r\n" + bin_val + "\r\n";

    std::vector<std::string> args;
    std::size_t consumed = 0;
    EXPECT_EQ(bitcask::ParseRespCommand(wire, args, consumed), bitcask::RespParseStatus::Ok);
    EXPECT_EQ(consumed, wire.size());
    EXPECT_EQ(args.size(), std::size_t{3});
    EXPECT_EQ(args[0], std::string("SET"));
    EXPECT_EQ(args[1], bin_key);
    EXPECT_EQ(args[2], bin_val);
}

void TestIncompleteHalfPackets() {
    const std::string full = "*3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$5\r\nva\r\n1\r\n";
    std::vector<std::string> args = {"stale"};
    std::size_t consumed = 999;

    EXPECT_EQ(bitcask::ParseRespCommand("", args, consumed), bitcask::RespParseStatus::Incomplete);
    EXPECT_TRUE(args.empty());
    EXPECT_EQ(consumed, std::size_t{0});

    for (std::size_t len = 1; len < full.size(); ++len) {
        args = {"stale"};
        consumed = 999;
        const std::string prefix = full.substr(0, len);
        EXPECT_EQ(bitcask::ParseRespCommand(prefix, args, consumed),
                  bitcask::RespParseStatus::Incomplete);
        EXPECT_TRUE(args.empty());
        EXPECT_EQ(consumed, std::size_t{0});
    }

    EXPECT_EQ(bitcask::ParseRespCommand(full, args, consumed), bitcask::RespParseStatus::Ok);
    EXPECT_EQ(consumed, full.size());
    EXPECT_EQ(args.size(), std::size_t{3});
    EXPECT_EQ(args[2], std::string("va\r\n1"));
}

void TestStickyAndPipelinedPackets() {
    const std::string cmd1 = "*3\r\n$3\r\nSET\r\n$2\r\nk1\r\n$2\r\nv1\r\n";
    const std::string cmd2 = "*2\r\n$3\r\nGET\r\n$2\r\nk1\r\n";
    const std::string partial_cmd3 = "*2\r\n$3\r\nDEL\r\n$2\r\n";

    std::string buffer = cmd1 + cmd2 + partial_cmd3;
    std::vector<std::string> args;
    std::size_t consumed = 0;

    EXPECT_EQ(bitcask::ParseRespCommand(buffer, args, consumed), bitcask::RespParseStatus::Ok);
    EXPECT_EQ(consumed, cmd1.size());
    EXPECT_EQ(args, (std::vector<std::string>{"SET", "k1", "v1"}));
    buffer.erase(0, consumed);

    EXPECT_EQ(bitcask::ParseRespCommand(buffer, args, consumed), bitcask::RespParseStatus::Ok);
    EXPECT_EQ(consumed, cmd2.size());
    EXPECT_EQ(args, (std::vector<std::string>{"GET", "k1"}));
    buffer.erase(0, consumed);

    EXPECT_EQ(bitcask::ParseRespCommand(buffer, args, consumed),
              bitcask::RespParseStatus::Incomplete);
    EXPECT_TRUE(args.empty());
    EXPECT_EQ(consumed, std::size_t{0});

    buffer.append("k1\r\n");
    EXPECT_EQ(bitcask::ParseRespCommand(buffer, args, consumed), bitcask::RespParseStatus::Ok);
    EXPECT_EQ(consumed, buffer.size());
    EXPECT_EQ(args, (std::vector<std::string>{"DEL", "k1"}));
}

void TestInvalidFormatsAndOverflowGuards() {
    const std::vector<std::string> invalid_inputs = {
        "+PING\r\n",
        "-ERR bad\r\n",
        ":123\r\n",
        "$4\r\nPING\r\n",
        "PING\r\n",
        "*0\r\n",
        "*-1\r\n",
        "*\r\n",
        "*abc\r\n",
        "*1\n$4\r\nPING\r\n",
        "*1\rX$4\r\nPING\r\n",
        "*1\r\n$-1\r\n",
        "*1\r\n$\r\n",
        "*1\r\n$abc\r\n",
        "*1\r\n+PING\r\n",
        "*1\r\n$3\r\nPING\r\n",
        "*1\r\n$4\r\nPINGXX",
        "*1\r\n$4\r\nPING\rX",
        "*1\r\n$4\r\nPING\n",
        "*99999999999999999999\r\n",
        "*" + std::to_string(bitcask::kMaxRespArrayLength + 1U) + "\r\n",
        "*1\r\n$99999999999999999999\r\n",
        "*1\r\n$" + std::to_string(bitcask::kMaxRespBulkLength + 1U) + "\r\n",
    };

    for (const std::string& bad : invalid_inputs) {
        std::vector<std::string> args = {"stale"};
        std::size_t consumed = 42;
        EXPECT_EQ(bitcask::ParseRespCommand(bad, args, consumed),
                  bitcask::RespParseStatus::Error);
        EXPECT_TRUE(args.empty());
        EXPECT_EQ(consumed, std::size_t{0});
    }
}

void TestResponseEncoders() {
    EXPECT_EQ(bitcask::EncodeSimpleString("OK"), std::string("+OK\r\n"));
    EXPECT_EQ(bitcask::EncodeSimpleString("PONG"), std::string("+PONG\r\n"));
    EXPECT_EQ(bitcask::EncodeError("bad syntax"), std::string("-ERR bad syntax\r\n"));
    EXPECT_EQ(bitcask::EncodeInteger(0), std::string(":0\r\n"));
    EXPECT_EQ(bitcask::EncodeInteger(1), std::string(":1\r\n"));
    EXPECT_EQ(bitcask::EncodeInteger(-42), std::string(":-42\r\n"));
    EXPECT_EQ(bitcask::EncodeBulkString(""), std::string("$0\r\n\r\n"));
    EXPECT_EQ(bitcask::EncodeBulkString("hello"), std::string("$5\r\nhello\r\n"));

    const std::string binary("a\0b\r\nc", 6);
    EXPECT_EQ(bitcask::EncodeBulkString(binary), std::string("$6\r\na\0b\r\nc\r\n", 12));
    EXPECT_EQ(bitcask::EncodeNullBulkString(), std::string("$-1\r\n"));
}

void TestMaxFrameBoundaryAndPayloadCap() {
    EXPECT_TRUE(bitcask::kMaxRespFrameBytes >=
                bitcask::kMaxRespCommandBytes + bitcask::kMaxRespSizeLineBytes +
                    bitcask::kMaxRespArrayLength * (bitcask::kMaxRespSizeLineBytes + 2U));

    // Exact boundary: kMaxRespArrayLength (16384) arguments totaling kMaxRespCommandBytes (128 MiB).
    const std::size_t arg_len = bitcask::kMaxRespCommandBytes / bitcask::kMaxRespArrayLength;
    EXPECT_EQ(arg_len * bitcask::kMaxRespArrayLength, bitcask::kMaxRespCommandBytes);

    const std::string elem = "$" + std::to_string(arg_len) + "\r\n" + std::string(arg_len, 'A') + "\r\n";
    std::string max_wire = "*" + std::to_string(bitcask::kMaxRespArrayLength) + "\r\n";
    max_wire.reserve(max_wire.size() + bitcask::kMaxRespArrayLength * elem.size());
    for (std::size_t i = 0; i < bitcask::kMaxRespArrayLength; ++i) {
        max_wire.append(elem);
    }
    EXPECT_TRUE(max_wire.size() > bitcask::kMaxRespCommandBytes + 65536U);
    EXPECT_TRUE(max_wire.size() <= bitcask::kMaxRespFrameBytes);

    std::vector<std::string> args;
    std::size_t consumed = 0;
    EXPECT_EQ(bitcask::ParseRespCommand(max_wire, args, consumed), bitcask::RespParseStatus::Ok);
    EXPECT_EQ(consumed, max_wire.size());
    EXPECT_EQ(args.size(), bitcask::kMaxRespArrayLength);
    EXPECT_EQ(args.front().size(), arg_len);
    EXPECT_EQ(args.back().size(), arg_len);

    // 32-digit leading-zero header succeeds; 33-digit header fails.
    const std::string zeros_31(bitcask::kMaxRespHeaderDigits - 1U, '0');
    const std::string max_digits_cmd =
        "*" + zeros_31 + "1\r\n$" + zeros_31 + "4\r\nPING\r\n";
    EXPECT_EQ(bitcask::ParseRespCommand(max_digits_cmd, args, consumed),
              bitcask::RespParseStatus::Ok);
    EXPECT_EQ(args, (std::vector<std::string>{"PING"}));

    const std::string too_many_digits_cmd =
        "*0" + zeros_31 + "1\r\n$4\r\nPING\r\n";
    EXPECT_EQ(bitcask::ParseRespCommand(too_many_digits_cmd, args, consumed),
              bitcask::RespParseStatus::Error);

    // Total payload exceeding kMaxRespCommandBytes by 1 byte returns Error.
    const std::string over_payload_wire =
        "*3\r\n$67108864\r\n" + std::string(64ULL * 1024ULL * 1024ULL, 'X') +
        "\r\n$67108864\r\n" + std::string(64ULL * 1024ULL * 1024ULL, 'Y') +
        "\r\n$1\r\nZ\r\n";
    EXPECT_EQ(bitcask::ParseRespCommand(over_payload_wire, args, consumed),
              bitcask::RespParseStatus::Error);
}

}  // namespace

int main() {
    TestStandardCommandParsing();
    TestBinarySafeBulkStrings();
    TestIncompleteHalfPackets();
    TestStickyAndPipelinedPackets();
    TestInvalidFormatsAndOverflowGuards();
    TestResponseEncoders();
    TestMaxFrameBoundaryAndPayloadCap();

    if (g_failures != 0) {
        std::cerr << g_failures << " assertion(s) failed.\n";
        return 1;
    }
    std::cout << "All RESP2 protocol unit tests passed.\n";
    return 0;
}
