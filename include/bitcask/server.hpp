#ifndef BITCASK_SERVER_HPP
#define BITCASK_SERVER_HPP

#include "bitcask/db.hpp"

#include <csignal>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace bitcask {

struct ServerOptions {
    std::string host = "127.0.0.1";
    std::uint16_t port = 6379;
    Options db_options;
};

/// Cross-platform multi-threaded TCP/RESP2 server backed by bitcask::DB.
class BitcaskServer {
public:
    BitcaskServer();
    ~BitcaskServer();

    BitcaskServer(const BitcaskServer&) = delete;
    BitcaskServer& operator=(const BitcaskServer&) = delete;

    /// Opens the DB and binds/listens on host:port (port 0 chooses an ephemeral port).
    Status Start(const std::filesystem::path& db_dir, const ServerOptions& options);

    /// Accepts and serves client connections until SHUTDOWN or external stop flag is set.
    /// Joins all worker threads and closes the listening socket and DB before returning.
    Status Serve(const volatile std::sig_atomic_t* external_stop = nullptr);

    /// Signals the server to stop accepting new connections and exit cleanly.
    void RequestStop() noexcept;

    /// Stops the server if active and releases all socket and DB resources.
    void Stop();

    std::uint16_t ActualPort() const noexcept;
    const std::string& BoundHost() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace bitcask

#endif  // BITCASK_SERVER_HPP
