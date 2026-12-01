#include "bitcask/db.hpp"

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <string>

namespace {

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

void PrintUsage(const char* prog) {
    const char* name = (prog != nullptr && prog[0] != '\0') ? prog : "bitcask_cli";
    std::cerr << "Usage:\n"
              << "  " << name << " <db_dir> put <key> <value> [--max-file-size <bytes>] [--sync]\n"
              << "  " << name << " <db_dir> get <key> [--max-file-size <bytes>]\n"
              << "  " << name << " <db_dir> del <key> [--max-file-size <bytes>] [--sync]\n"
              << "  " << name << " <db_dir> compact [--max-file-size <bytes>]\n"
              << "  " << name << " <db_dir> batch [--max-file-size <bytes>] [--sync]\n";
}

bool ParsePositiveUint64(const char* text, std::uint64_t& out_value) {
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

    if (value == 0) {
        return false;
    }

    out_value = value;
    return true;
}

bool ParseTrailingOptions(int argc,
                          char* argv[],
                          int option_start,
                          bool allow_sync,
                          bitcask::Options& out_options) {
    for (int i = option_start; i < argc;) {
        const std::string arg(argv[i]);
        if (arg == "--max-file-size") {
            if (i + 1 >= argc || !ParsePositiveUint64(argv[i + 1], out_options.max_file_size)) {
                return false;
            }
            i += 2;
        } else if (arg == "--sync") {
            if (!allow_sync) {
                return false;
            }
            out_options.sync_on_write = true;
            ++i;
        } else {
            return false;
        }
    }
    return true;
}

bool IsBlankTail(const std::string& line, std::size_t pos) {
    return line.find_first_not_of(" \t", pos) == std::string::npos;
}

int RunBatchMode(bitcask::DB& db) {
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);

    bool in_transaction = false;
    bitcask::WriteBatch pending_batch;

    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }

        const std::size_t cmd_start = line.find_first_not_of(" \t");
        if (cmd_start == std::string::npos) {
            continue;
        }

        const std::size_t cmd_end = line.find_first_of(" \t", cmd_start);
        const std::string cmd = (cmd_end == std::string::npos)
                                    ? line.substr(cmd_start)
                                    : line.substr(cmd_start, cmd_end - cmd_start);

        if (cmd == "quit") {
            if (cmd_end != std::string::npos && !IsBlankTail(line, cmd_end)) {
                std::cerr << "Invalid arguments for 'quit'.\n";
                db.Close();
                return 1;
            }
            db.Close();
            return 0;
        }

        if (cmd == "begin") {
            if (cmd_end != std::string::npos && !IsBlankTail(line, cmd_end)) {
                std::cerr << "Invalid arguments for 'begin'.\n";
                db.Close();
                return 1;
            }
            if (in_transaction) {
                std::cerr << "Transaction already in progress.\n";
                db.Close();
                return 1;
            }
            pending_batch.Clear();
            in_transaction = true;
            std::cout << "OK\n" << std::flush;
            continue;
        }

        if (cmd == "commit") {
            if (cmd_end != std::string::npos && !IsBlankTail(line, cmd_end)) {
                std::cerr << "Invalid arguments for 'commit'.\n";
                db.Close();
                return 1;
            }
            if (!in_transaction) {
                std::cerr << "No transaction in progress.\n";
                db.Close();
                return 1;
            }
            const bitcask::Status status = db.Write(pending_batch);
            pending_batch.Clear();
            in_transaction = false;
            if (status != bitcask::Status::Ok) {
                std::cerr << "commit failed: " << StatusToString(status) << '\n';
                db.Close();
                return 1;
            }
            std::cout << "OK\n" << std::flush;
            continue;
        }

        if (cmd == "compact") {
            if (cmd_end != std::string::npos && !IsBlankTail(line, cmd_end)) {
                std::cerr << "Invalid arguments for 'compact'.\n";
                db.Close();
                return 1;
            }
            if (in_transaction) {
                std::cerr << "Cannot run 'compact' inside an active transaction.\n";
                db.Close();
                return 1;
            }
            const bitcask::Status status = db.Compact();
            if (status != bitcask::Status::Ok) {
                std::cerr << "compact failed: " << StatusToString(status) << '\n';
                db.Close();
                return 1;
            }
            std::cout << "OK\n" << std::flush;
            continue;
        }

        if (cmd == "put") {
            if (cmd_end == std::string::npos) {
                std::cerr << "Invalid arguments for 'put'.\n";
                db.Close();
                return 1;
            }
            const std::size_t key_start = line.find_first_not_of(" \t", cmd_end);
            if (key_start == std::string::npos) {
                std::cerr << "Invalid arguments for 'put'.\n";
                db.Close();
                return 1;
            }
            const std::size_t key_end = line.find_first_of(" \t", key_start);
            if (key_end == std::string::npos) {
                std::cerr << "Invalid arguments for 'put'.\n";
                db.Close();
                return 1;
            }
            const std::string key = line.substr(key_start, key_end - key_start);
            const std::string value = line.substr(key_end + 1);
            if (in_transaction) {
                pending_batch.Put(key, value);
                std::cout << "OK\n" << std::flush;
                continue;
            }
            const bitcask::Status status = db.Put(key, value);
            if (status != bitcask::Status::Ok) {
                std::cerr << "put failed: " << StatusToString(status) << '\n';
                db.Close();
                return 1;
            }
            std::cout << "OK\n" << std::flush;
            continue;
        }

        if (cmd == "get" || cmd == "del") {
            if (cmd_end == std::string::npos) {
                std::cerr << "Invalid arguments for '" << cmd << "'.\n";
                db.Close();
                return 1;
            }
            const std::size_t key_start = line.find_first_not_of(" \t", cmd_end);
            if (key_start == std::string::npos) {
                std::cerr << "Invalid arguments for '" << cmd << "'.\n";
                db.Close();
                return 1;
            }
            const std::size_t key_end = line.find_first_of(" \t", key_start);
            if (key_end != std::string::npos && !IsBlankTail(line, key_end)) {
                std::cerr << "Invalid arguments for '" << cmd << "'.\n";
                db.Close();
                return 1;
            }
            const std::string key = (key_end == std::string::npos)
                                        ? line.substr(key_start)
                                        : line.substr(key_start, key_end - key_start);

            if (cmd == "get") {
                std::string value;
                const bitcask::Status status = db.Get(key, value);
                if (status == bitcask::Status::Ok) {
                    std::cout.write(value.data(), static_cast<std::streamsize>(value.size()));
                    std::cout.put('\n');
                    std::cout.flush();
                    continue;
                }
                if (status == bitcask::Status::NotFound) {
                    std::cout << "NOT_FOUND\n" << std::flush;
                    continue;
                }
                std::cerr << "get failed: " << StatusToString(status) << '\n';
                db.Close();
                return 1;
            }

            if (in_transaction) {
                pending_batch.Del(key);
                std::cout << "OK\n" << std::flush;
                continue;
            }

            const bitcask::Status status = db.Del(key);
            if (status == bitcask::Status::Ok) {
                std::cout << "OK\n" << std::flush;
                continue;
            }
            if (status == bitcask::Status::NotFound) {
                std::cout << "NOT_FOUND\n" << std::flush;
                continue;
            }
            std::cerr << "del failed: " << StatusToString(status) << '\n';
            db.Close();
            return 1;
        }

        std::cerr << "Unknown command: " << cmd << '\n';
        db.Close();
        return 1;
    }

    db.Close();
    return 0;
}

}  // namespace

int main(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "Invalid arguments.\n";
        PrintUsage(argc > 0 ? argv[0] : nullptr);
        return 1;
    }

    const std::filesystem::path db_dir(argv[1]);
    const std::string command(argv[2]);
    bitcask::Options options;
    int option_start = 0;
    bool allow_sync = false;

    if (command == "put") {
        if (argc < 5) {
            std::cerr << "Invalid arguments for 'put'.\n";
            PrintUsage(argv[0]);
            return 1;
        }
        option_start = 5;
        allow_sync = true;
    } else if (command == "get" || command == "del") {
        if (argc < 4) {
            std::cerr << "Invalid arguments for '" << command << "'.\n";
            PrintUsage(argv[0]);
            return 1;
        }
        option_start = 4;
        allow_sync = (command == "del");
    } else if (command == "compact" || command == "batch") {
        if (argc < 3) {
            std::cerr << "Invalid arguments for '" << command << "'.\n";
            PrintUsage(argv[0]);
            return 1;
        }
        option_start = 3;
        allow_sync = (command == "batch");
    } else {
        std::cerr << "Unknown command: " << command << '\n';
        PrintUsage(argv[0]);
        return 1;
    }

    if (!ParseTrailingOptions(argc, argv, option_start, allow_sync, options)) {
        std::cerr << "Invalid options.\n";
        PrintUsage(argv[0]);
        return 1;
    }

    std::unique_ptr<bitcask::DB> db;
    const bitcask::Status open_status = bitcask::DB::Open(db_dir, options, db);
    if (open_status != bitcask::Status::Ok || !db) {
        std::cerr << "Open failed: " << StatusToString(open_status) << '\n';
        return 1;
    }

    if (command == "put") {
        const bitcask::Status status = db->Put(argv[3], argv[4]);
        db->Close();
        if (status != bitcask::Status::Ok) {
            std::cerr << "put failed: " << StatusToString(status) << '\n';
            return 1;
        }
        std::cout << "OK\n";
        return 0;
    }

    if (command == "get") {
        std::string value;
        const bitcask::Status status = db->Get(argv[3], value);
        db->Close();
        if (status == bitcask::Status::Ok) {
            std::cout.write(value.data(), static_cast<std::streamsize>(value.size()));
            std::cout.put('\n');
            return 0;
        }
        if (status == bitcask::Status::NotFound) {
            std::cout << "NOT_FOUND\n";
            return 2;
        }
        std::cerr << "get failed: " << StatusToString(status) << '\n';
        return 1;
    }

    if (command == "del") {
        const bitcask::Status status = db->Del(argv[3]);
        db->Close();
        if (status == bitcask::Status::Ok) {
            std::cout << "OK\n";
            return 0;
        }
        if (status == bitcask::Status::NotFound) {
            std::cout << "NOT_FOUND\n";
            return 2;
        }
        std::cerr << "del failed: " << StatusToString(status) << '\n';
        return 1;
    }

    if (command == "compact") {
        const bitcask::Status status = db->Compact();
        db->Close();
        if (status != bitcask::Status::Ok) {
            std::cerr << "compact failed: " << StatusToString(status) << '\n';
            return 1;
        }
        std::cout << "OK\n";
        return 0;
    }

    return RunBatchMode(*db);
}
