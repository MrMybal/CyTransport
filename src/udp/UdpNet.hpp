#pragma once

/// Portable non-blocking UDP sockets: Winsock on Windows, BSD sockets elsewhere. System headers stay
/// in UdpNet.cpp; this header only exposes what the backend needs.

#include <CyTransport/Result.hpp>
#include <CyTransport/Types.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cytransport::udp::detail {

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

/// "1.2.3.4:5" or "[::1]:5". IPv4-mapped IPv6 addresses are shown as IPv4.
[[nodiscard]] std::string formatEndpoint(const Endpoint &endpoint);

/// Loopback, DirectLAN (private, link-local) or DirectWAN_P2P, from the remote address.
[[nodiscard]] ConnectionMode classifyEndpoint(const Endpoint &endpoint) noexcept;

/// True for an IPv6 endpoint (including IPv4-mapped ones).
[[nodiscard]] bool isIpv6(const Endpoint &endpoint) noexcept;

/// True for 0.0.0.0 and ::.
[[nodiscard]] bool isUnspecified(const Endpoint &endpoint) noexcept;

/// IPv4-mapped IPv6 endpoints become plain IPv4; others are returned unchanged.
[[nodiscard]] Endpoint normalize(const Endpoint &endpoint) noexcept;

/// The form of `endpoint` a socket of the given family can send to: IPv4 becomes IPv4-mapped
/// IPv6 for an IPv6 socket. nullopt when impossible (IPv6 destination, IPv4 socket).
[[nodiscard]] std::optional<Endpoint> forSocketFamily(const Endpoint &endpoint, bool socketIsIpv6) noexcept;

/// The address bytes and port of a normalized endpoint, for hashing and comparisons: family (1),
/// port (2), address (4 or 16).
[[nodiscard]] std::vector<std::uint8_t> endpointKey(const Endpoint &endpoint);

[[nodiscard]] bool sameEndpoint(const Endpoint &a, const Endpoint &b);

/// Wire form of an endpoint: family (1: 4 or 6, 0 for none), address (16, IPv4 in the first 4),
/// port (2, big-endian). IPv4-mapped addresses are written as IPv4.
inline constexpr std::size_t kEncodedEndpointSize = 19;
[[nodiscard]] std::array<std::uint8_t, kEncodedEndpointSize> encodeEndpoint(const Endpoint &endpoint);
[[nodiscard]] std::optional<Endpoint> decodeEndpoint(std::span<const std::uint8_t> bytes);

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

/// A bound, non-blocking UDP socket. An IPv6 socket is dual stack. AlreadyExists when the address
/// is in use, InvalidArgument when it cannot be bound, InternalError when no socket can be made.
[[nodiscard]] Result<Socket> openUdpSocket(const Endpoint &bindTo, std::size_t bufferSize);

/// Local address of a bound socket.
[[nodiscard]] std::optional<Endpoint> localEndpoint(NativeSocket fd);

enum class IoStatus : std::uint8_t { Ok, WouldBlock, Failed };

struct IoResult {
    IoStatus status;
    std::size_t bytes;
};

/// sendto() of one datagram.
[[nodiscard]] IoStatus sendTo(NativeSocket fd, const std::uint8_t *data, std::size_t size,
                              const Endpoint &to) noexcept;

/// recvfrom() of one datagram. Errors caused by ICMP messages about earlier datagrams are reported
/// as WouldBlock: they say nothing about the socket itself.
[[nodiscard]] IoResult receiveFrom(NativeSocket fd, std::uint8_t *data, std::size_t size,
                                   Endpoint &from) noexcept;

/// One socket of a poll() call.
struct PollItem {
    NativeSocket fd{kInvalidSocket};
    bool readable{false};
};

/// poll()/WSAPoll() for readability over `items`. Returns false on an unexpected error.
bool pollReadable(std::vector<PollItem> &items, int timeoutMs);

/// Wakes a thread blocked in pollReadable(): a UDP socket connected to itself. wake() is cheap and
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

} // namespace cytransport::udp::detail
