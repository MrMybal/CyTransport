#pragma once

/// Portable non-blocking sockets: Winsock on Windows, BSD sockets elsewhere. System headers stay in
/// Net.cpp; this header only exposes what the backend needs.

#include <CyTransport/Result.hpp>
#include <CyTransport/Types.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cytransport::tls::detail {

#if defined(_WIN32)
using NativeSocket = std::uintptr_t; // SOCKET
inline constexpr NativeSocket kInvalidSocket = ~NativeSocket{0};
#else
using NativeSocket = int;
inline constexpr NativeSocket kInvalidSocket = -1;
#endif

/// Keeps the socket library initialized (WSAStartup on Windows) while at least one exists.
class NetLibrary {
public:
    NetLibrary();
    ~NetLibrary();
    NetLibrary(const NetLibrary &) = delete;
    NetLibrary &operator=(const NetLibrary &) = delete;
    [[nodiscard]] bool ok() const noexcept { return ok_; }

private:
    bool ok_{false};
};

/// A socket address (sockaddr_storage), copied by value.
struct Endpoint {
    std::array<std::uint8_t, 128> storage{};
    std::uint32_t length{0};
};

struct HostPort {
    std::string host;
    std::uint16_t port{0};
};

/// Splits "host:port" or "[v6]:port". Returns nullopt when the text is malformed.
[[nodiscard]] std::optional<HostPort> splitHostPort(std::string_view address);

/// Endpoints of a numeric host, without any lookup. Empty when the host is a name.
[[nodiscard]] std::vector<Endpoint> numericEndpoints(const HostPort &hostPort);

/// Blocking name resolution (getaddrinfo). Empty on failure.
[[nodiscard]] std::vector<Endpoint> resolveEndpoints(const HostPort &hostPort);

/// "1.2.3.4:5" or "[::1]:5".
[[nodiscard]] std::string formatEndpoint(const Endpoint &endpoint);

/// Loopback, DirectLAN (private, link-local) or DirectWAN_P2P, from the remote address.
[[nodiscard]] ConnectionMode classifyEndpoint(const Endpoint &endpoint) noexcept;

/// Owning wrapper of a native socket.
class Socket {
public:
    Socket() noexcept = default;
    explicit Socket(NativeSocket fd) noexcept : fd_(fd) {}
    ~Socket() { close(); }
    Socket(Socket &&other) noexcept : fd_(other.release()) {}
    Socket &operator=(Socket &&other) noexcept {
        if (this != &other) {
            close();
            fd_ = other.release();
        }
        return *this;
    }
    Socket(const Socket &) = delete;
    Socket &operator=(const Socket &) = delete;

    [[nodiscard]] NativeSocket get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ != kInvalidSocket; }
    NativeSocket release() noexcept {
        const NativeSocket fd = fd_;
        fd_ = kInvalidSocket;
        return fd;
    }
    void close() noexcept;

private:
    NativeSocket fd_{kInvalidSocket};
};

/// A listening TCP socket, non-blocking. AlreadyExists when the address is in use.
[[nodiscard]] Result<Socket> openListener(const Endpoint &endpoint);

/// Accepts one pending connection, non-blocking, with TCP_NODELAY. Invalid when none is pending.
[[nodiscard]] Socket acceptConnection(NativeSocket listener, Endpoint &peer);

/// Starts a non-blocking connect. Invalid on immediate failure; completion is signalled by
/// writability, then checked with pendingError().
[[nodiscard]] Socket startConnect(const Endpoint &endpoint);

/// The pending error of a socket (SO_ERROR): 0 once a connect has succeeded.
[[nodiscard]] int pendingError(NativeSocket fd) noexcept;

/// Local address of a bound socket.
[[nodiscard]] std::optional<Endpoint> localEndpoint(NativeSocket fd);

enum class IoStatus : std::uint8_t { Ok, WouldBlock, Closed, Failed };

struct IoResult {
    IoStatus status;
    std::size_t bytes;
};

/// send()/recv() without SIGPIPE.
[[nodiscard]] IoResult sendSome(NativeSocket fd, const std::uint8_t *data, std::size_t size) noexcept;
[[nodiscard]] IoResult receiveSome(NativeSocket fd, std::uint8_t *data, std::size_t size) noexcept;

/// One socket of a poll() call.
struct PollItem {
    NativeSocket fd{kInvalidSocket};
    bool wantRead{false};
    bool wantWrite{false};
    bool readable{false};
    bool writable{false};
    bool failed{false}; // error or hang-up
};

/// poll()/WSAPoll() over `items`. Returns false on an unexpected error.
bool pollSockets(std::vector<PollItem> &items, int timeoutMs);

/// Wakes a thread blocked in pollSockets(): a UDP socket connected to itself. wake() is cheap and
/// thread-safe; repeated wakes before the next drain() send a single byte.
class Waker {
public:
    Waker() = default;
    Waker(const Waker &) = delete;
    Waker &operator=(const Waker &) = delete;

    [[nodiscard]] bool open();
    void wake() noexcept;
    /// Called by the polling thread after it woke up, before it looks at the work to do.
    void drain() noexcept;
    void close() noexcept;
    [[nodiscard]] NativeSocket fd() const noexcept { return socket_.get(); }

private:
    std::mutex mutex_; // guards the socket against close() during wake()
    Socket socket_;
    std::atomic<bool> signaled_{false};
};

} // namespace cytransport::tls::detail
