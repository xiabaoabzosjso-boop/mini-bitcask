#include "bitcask/server.hpp"

#include <csignal>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <string>

namespace {

volatile std::sig_atomic_t g_signal_stop = 0;

void HandleSignal(int /*sig*/) {
    g_signal_stop = 1;
}

void PrintUsage(const char* prog) {
    const char* name = (prog != nullptr && prog[0] != '\0') ? prog : "bitcask_server";
    std::cerr << "Usage:\n"
              << "  " << name
              << " <db_dir> [--host 127.0.0.1] [--port 6379] [--max-file-size <bytes>] [--sync]\n";
}

bool ParseUint64(const char* text, std::uint64_t& out_value, bool allow_zero) {
    if (text == nullptr || text[0] == '\0') {
        return false;
    }

    std::uint64_t value = 0;
    const std::uint64_t max_u64 = std::numeric_limits<std::uint64_t>::max();
    for (const char* p = text; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        const std::uint64_t digit = static_cast<std::uint64_t>(*p - '0');
        if (value > (max_u64 - digit) / 10ULL) {
            return false;
        }
        value = value * 10ULL + digit;
    }

    if (!allow_zero && value == 0) {
        return false;
    }
    out_value = value;
    return true;
}

bool ParsePort(const char* text, std::uint16_t& out_port) {
    std::uint64_t value = 0;
    if (!ParseUint64(text, value, true) ||
        value > static_cast<std::uint64_t>(std::numeric_limits<std::uint16_t>::max())) {
        return false;
    }
    out_port = static_cast<std::uint16_t>(value);
    return true;
}

const char* StatusToString(bitcask::Status status) {
    switch (status) {
        case bitcask::Status::Ok:
            return "Ok";
        case bitcask::Status::NotFound:
            return "NotFound";
        case bitcask::Status::IoError:
            return "IoError";
        case bitcask::Status::Corruption:
            return "Corruption";
        case bitcask::Status::InvalidArgument:
            return "InvalidArgument";
    }
    return "Unknown";
}

}  // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cerr << "Invalid arguments.\n";
        PrintUsage(argc > 0 ? argv[0] : nullptr);
        return 1;
    }

    const std::string first_arg(argv[1]);
    if (first_arg == "-h" || first_arg == "--help") {
        PrintUsage(argv[0]);
        return 0;
    }

    const std::filesystem::path db_dir(first_arg);
    bitcask::ServerOptions server_options;

    for (int i = 2; i < argc;) {
        const std::string arg(argv[i]);
        if (arg == "--host") {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                std::cerr << "Invalid '--host' option.\n";
                PrintUsage(argv[0]);
                return 1;
            }
            server_options.host = argv[i + 1];
            i += 2;
        } else if (arg == "--port") {
            if (i + 1 >= argc || !ParsePort(argv[i + 1], server_options.port)) {
                std::cerr << "Invalid '--port' option.\n";
                PrintUsage(argv[0]);
                return 1;
            }
            i += 2;
        } else if (arg == "--max-file-size") {
            if (i + 1 >= argc ||
                !ParseUint64(argv[i + 1], server_options.db_options.max_file_size, false)) {
                std::cerr << "Invalid '--max-file-size' option.\n";
                PrintUsage(argv[0]);
                return 1;
            }
            i += 2;
        } else if (arg == "--sync") {
            server_options.db_options.sync_on_write = true;
            ++i;
        } else {
            std::cerr << "Unknown option: " << arg << '\n';
            PrintUsage(argv[0]);
            return 1;
        }
    }

    std::signal(SIGINT, HandleSignal);
#ifdef SIGTERM
    std::signal(SIGTERM, HandleSignal);
#endif

    bitcask::BitcaskServer server;
    const bitcask::Status start_status = server.Start(db_dir, server_options);
    if (start_status != bitcask::Status::Ok) {
        std::cerr << "Server start failed: " << StatusToString(start_status) << '\n';
        return 1;
    }

    std::cout << "LISTENING " << server.BoundHost() << ":" << server.ActualPort() << '\n'
              << std::flush;

    const bitcask::Status serve_status = server.Serve(&g_signal_stop);
    if (serve_status != bitcask::Status::Ok) {
        std::cerr << "Server failed: " << StatusToString(serve_status) << '\n';
        return 1;
    }
    return 0;
}
