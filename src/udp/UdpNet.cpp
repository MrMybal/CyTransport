#include "UdpNet.hpp"

#if defined(_WIN32)
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    ifndef NOMINMAX
#        define NOMINMAX
#    endif
#    include <winsock2.h>
#    include <ws2tcpip.h>
// winsock2.h first: mstcpip.h relies on its types.
#    include <mstcpip.h>
#    ifndef SIO_UDP_CONNRESET
#        define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#    endif
#else
#    include <arpa/inet.h>
#    include <cerrno>
#    include <fcntl.h>
#    include <netdb.h>
#    include <netinet/in.h>
#    include <poll.h>
#    include <sys/socket.h>
#    include <sys/types.h>
#    include <unistd.h>
#endif

#include <charconv>
#include <cstring>

// BSD systems (macOS, iOS) carry the length of a socket address inside it.
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
#    define CYT_SET_SIN_LEN(address) ((address).sin_len = sizeof(address))
#    define CYT_SET_SIN6_LEN(address) ((address).sin6_len = sizeof(address))
#else
#    define CYT_SET_SIN_LEN(address) ((void)0)
#    define CYT_SET_SIN6_LEN(address) ((void)0)
#endif

namespace cytransport::udp::detail {

namespace {

#if defined(_WIN32)
using SockLen = int;
using IoLen = int;

int lastError() noexcept {
    return WSAGetLastError();
}
bool wouldBlock(int error) noexcept {
    return error == WSAEWOULDBLOCK;
}
/// Errors a datagram socket reports about an earlier datagram (ICMP), or about a datagram too
/// large for the buffer, which was discarded: the socket itself is fine.
bool transient(int error) noexcept {
    return error == WSAECONNRESET || error == WSAEMSGSIZE || error == WSAENETRESET || error == WSAEINTR;
}
bool addressInUse(int error) noexcept {
    return error == WSAEADDRINUSE || error == WSAEACCES;
}
void closeNative(NativeSocket fd) noexcept {
    ::closesocket(static_cast<SOCKET>(fd));
}
bool setNonBlocking(NativeSocket fd) noexcept {
    u_long mode = 1;
    return ::ioctlsocket(static_cast<SOCKET>(fd), static_cast<long>(FIONBIO), &mode) == 0;
}
#else
using SockLen = socklen_t;
using IoLen = std::size_t;

int lastError() noexcept {
    return errno;
}
bool wouldBlock(int error) noexcept {
    return error == EAGAIN || error == EWOULDBLOCK;
}
bool transient(int error) noexcept {
    return error == ECONNREFUSED || error == ECONNRESET || error == EMSGSIZE || error == EINTR ||
           error == EHOSTUNREACH || error == ENETUNREACH;
}
bool addressInUse(int error) noexcept {
    return error == EADDRINUSE || error == EACCES;
}
void closeNative(NativeSocket fd) noexcept {
    ::close(fd);
}
bool setNonBlocking(NativeSocket fd) noexcept {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}
#endif

const sockaddr *asSockaddr(const Endpoint &endpoint) noexcept {
    return reinterpret_cast<const sockaddr *>(endpoint.storage.data());
}

int familyOf(const Endpoint &endpoint) noexcept {
    sockaddr_storage storage{};
    std::memcpy(&storage, endpoint.storage.data(), sizeof(storage));
    return storage.ss_family;
}

Socket makeSocket(int domain, int type) noexcept {
#if defined(_WIN32)
    const SOCKET fd =
        ::WSASocketW(domain, type, 0, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (fd == INVALID_SOCKET) {
        return Socket{};
    }
    Socket socket{static_cast<NativeSocket>(fd)};
#else
#    if defined(SOCK_CLOEXEC)
    type |= SOCK_CLOEXEC;
#    endif
    const int fd = ::socket(domain, type, 0);
    if (fd < 0) {
        return Socket{};
    }
    Socket socket{fd};
#endif
    if (!setNonBlocking(socket.get())) {
        return Socket{};
    }
    return socket;
}

std::vector<Endpoint> lookup(const HostPort &hostPort, int flags) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;
    hints.ai_flags = flags | AI_NUMERICSERV;
    char port[8] = {};
    std::to_chars(port, port + sizeof(port) - 1, hostPort.port);

    addrinfo *list = nullptr;
    if (::getaddrinfo(hostPort.host.c_str(), port, &hints, &list) != 0 || list == nullptr) {
        return {};
    }
    std::vector<Endpoint> endpoints;
    for (const addrinfo *it = list; it != nullptr; it = it->ai_next) {
        if (it->ai_addr == nullptr || it->ai_addrlen == 0 ||
            static_cast<std::size_t>(it->ai_addrlen) > sizeof(Endpoint::storage)) {
            continue;
        }
        Endpoint endpoint;
        std::memcpy(endpoint.storage.data(), it->ai_addr, static_cast<std::size_t>(it->ai_addrlen));
        endpoint.length = static_cast<std::uint32_t>(it->ai_addrlen);
        endpoints.push_back(endpoint);
    }
    ::freeaddrinfo(list);
    return endpoints;
}

constexpr std::array<std::uint8_t, 12> kMappedPrefix{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};

/// The IPv4 address of an IPv4 or IPv4-mapped endpoint.
bool v4Address(const Endpoint &endpoint, std::array<std::uint8_t, 4> &address, std::uint16_t &port) noexcept {
    const int family = familyOf(endpoint);
    if (family == AF_INET) {
        sockaddr_in in{};
        std::memcpy(&in, endpoint.storage.data(), sizeof(in));
        std::memcpy(address.data(), &in.sin_addr, 4);
        port = ntohs(in.sin_port);
        return true;
    }
    if (family == AF_INET6) {
        sockaddr_in6 in6{};
        std::memcpy(&in6, endpoint.storage.data(), sizeof(in6));
        std::array<std::uint8_t, 16> bytes{};
        std::memcpy(bytes.data(), &in6.sin6_addr, 16);
        if (std::memcmp(bytes.data(), kMappedPrefix.data(), kMappedPrefix.size()) == 0) {
            std::memcpy(address.data(), bytes.data() + 12, 4);
            port = ntohs(in6.sin6_port);
            return true;
        }
    }
    return false;
}

Endpoint makeV4(const std::array<std::uint8_t, 4> &address, std::uint16_t port) noexcept {
    sockaddr_in in{};
    CYT_SET_SIN_LEN(in);
    in.sin_family = AF_INET;
    in.sin_port = htons(port);
    std::memcpy(&in.sin_addr, address.data(), 4);
    Endpoint endpoint;
    std::memcpy(endpoint.storage.data(), &in, sizeof(in));
    endpoint.length = sizeof(in);
    return endpoint;
}

} // namespace

// ---------------------------------------------------------------------------------------------------
// Library and addresses
// ---------------------------------------------------------------------------------------------------

NetLibrary::NetLibrary() {
#if defined(_WIN32)
    WSADATA data{};
    ok_ = ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
#else
    ok_ = true;
#endif
}

NetLibrary::~NetLibrary() {
#if defined(_WIN32)
    if (ok_) {
        ::WSACleanup();
    }
#endif
}

std::optional<HostPort> splitHostPort(std::string_view address) {
    HostPort result;
    std::string_view portText;
    if (!address.empty() && address.front() == '[') {
        const std::size_t close = address.find(']');
        if (close == std::string_view::npos || close + 1 >= address.size() || address[close + 1] != ':') {
            return std::nullopt;
        }
        result.host = std::string(address.substr(1, close - 1));
        portText = address.substr(close + 2);
    } else {
        const std::size_t colon = address.rfind(':');
        if (colon == std::string_view::npos || address.find(':') != colon) {
            return std::nullopt; // no port, or an IPv6 literal without brackets
        }
        result.host = std::string(address.substr(0, colon));
        portText = address.substr(colon + 1);
    }
    if (result.host.empty() || portText.empty()) {
        return std::nullopt;
    }
    unsigned value = 0;
    const auto [end, error] = std::from_chars(portText.data(), portText.data() + portText.size(), value);
    if (error != std::errc{} || end != portText.data() + portText.size() || value > 65535) {
        return std::nullopt;
    }
    result.port = static_cast<std::uint16_t>(value);
    return result;
}

std::vector<Endpoint> numericEndpoints(const HostPort &hostPort) {
    return lookup(hostPort, AI_NUMERICHOST);
}

std::vector<Endpoint> resolveEndpoints(const HostPort &hostPort) {
    return lookup(hostPort, AI_ADDRCONFIG);
}

std::string formatEndpoint(const Endpoint &endpoint) {
    char host[64] = {};
    std::array<std::uint8_t, 4> v4{};
    std::uint16_t port = 0;
    if (v4Address(endpoint, v4, port)) {
        ::inet_ntop(AF_INET, v4.data(), host, sizeof(host));
        return std::string(host) + ":" + std::to_string(port);
    }
    if (familyOf(endpoint) == AF_INET6) {
        sockaddr_in6 v6{};
        std::memcpy(&v6, endpoint.storage.data(), sizeof(v6));
        ::inet_ntop(AF_INET6, &v6.sin6_addr, host, sizeof(host));
        port = ntohs(v6.sin6_port);
        return "[" + std::string(host) + "]:" + std::to_string(port);
    }
    return {};
}

ConnectionMode classifyEndpoint(const Endpoint &endpoint) noexcept {
    std::array<std::uint8_t, 4> v4{};
    std::uint16_t port = 0;
    if (v4Address(endpoint, v4, port)) {
        if (v4[0] == 127) {
            return ConnectionMode::Loopback;
        }
        if (v4[0] == 10 || (v4[0] == 172 && (v4[1] & 0xf0) == 16) || (v4[0] == 192 && v4[1] == 168) ||
            (v4[0] == 169 && v4[1] == 254)) {
            return ConnectionMode::DirectLAN;
        }
        return ConnectionMode::DirectWAN_P2P;
    }
    if (familyOf(endpoint) != AF_INET6) {
        return ConnectionMode::Unknown;
    }
    sockaddr_in6 in6{};
    std::memcpy(&in6, endpoint.storage.data(), sizeof(in6));
    std::array<std::uint8_t, 16> a{};
    std::memcpy(a.data(), &in6.sin6_addr, 16);
    constexpr std::array<std::uint8_t, 16> kLoopback{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    if (a == kLoopback) {
        return ConnectionMode::Loopback;
    }
    if ((a[0] == 0xfe && (a[1] & 0xc0) == 0x80) || (a[0] & 0xfe) == 0xfc) {
        return ConnectionMode::DirectLAN; // link-local fe80::/10, unique local fc00::/7
    }
    return ConnectionMode::DirectWAN_P2P;
}

bool isIpv6(const Endpoint &endpoint) noexcept {
    return familyOf(endpoint) == AF_INET6;
}

bool isUnspecified(const Endpoint &endpoint) noexcept {
    const int family = familyOf(endpoint);
    if (family == AF_INET) {
        sockaddr_in in{};
        std::memcpy(&in, endpoint.storage.data(), sizeof(in));
        return in.sin_addr.s_addr == 0;
    }
    if (family == AF_INET6) {
        sockaddr_in6 in6{};
        std::memcpy(&in6, endpoint.storage.data(), sizeof(in6));
        std::array<std::uint8_t, 16> a{};
        std::memcpy(a.data(), &in6.sin6_addr, 16);
        return a == std::array<std::uint8_t, 16>{};
    }
    return false;
}

Endpoint normalize(const Endpoint &endpoint) noexcept {
    std::array<std::uint8_t, 4> v4{};
    std::uint16_t port = 0;
    if (familyOf(endpoint) == AF_INET6 && v4Address(endpoint, v4, port)) {
        return makeV4(v4, port);
    }
    return endpoint;
}

std::optional<Endpoint> forSocketFamily(const Endpoint &endpoint, bool socketIsIpv6) noexcept {
    const Endpoint plain = normalize(endpoint);
    const int family = familyOf(plain);
    if (!socketIsIpv6) {
        if (family == AF_INET) {
            return plain;
        }
        return std::nullopt;
    }
    if (family == AF_INET6) {
        return plain;
    }
    if (family != AF_INET) {
        return std::nullopt;
    }
    sockaddr_in in{};
    std::memcpy(&in, plain.storage.data(), sizeof(in));
    sockaddr_in6 mapped{};
    CYT_SET_SIN6_LEN(mapped);
    mapped.sin6_family = AF_INET6;
    mapped.sin6_port = in.sin_port;
    std::array<std::uint8_t, 16> bytes{};
    std::memcpy(bytes.data(), kMappedPrefix.data(), kMappedPrefix.size());
    std::memcpy(bytes.data() + 12, &in.sin_addr, 4);
    std::memcpy(&mapped.sin6_addr, bytes.data(), 16);
    Endpoint result;
    std::memcpy(result.storage.data(), &mapped, sizeof(mapped));
    result.length = sizeof(mapped);
    return result;
}

std::vector<std::uint8_t> endpointKey(const Endpoint &endpoint) {
    const Endpoint plain = normalize(endpoint);
    std::vector<std::uint8_t> key;
    const int family = familyOf(plain);
    if (family == AF_INET) {
        sockaddr_in in{};
        std::memcpy(&in, plain.storage.data(), sizeof(in));
        key.resize(1 + 2 + 4);
        key[0] = 4;
        std::memcpy(key.data() + 1, &in.sin_port, 2);
        std::memcpy(key.data() + 3, &in.sin_addr, 4);
    } else if (family == AF_INET6) {
        sockaddr_in6 in6{};
        std::memcpy(&in6, plain.storage.data(), sizeof(in6));
        key.resize(1 + 2 + 16 + 4);
        key[0] = 6;
        std::memcpy(key.data() + 1, &in6.sin6_port, 2);
        std::memcpy(key.data() + 3, &in6.sin6_addr, 16);
        std::memcpy(key.data() + 19, &in6.sin6_scope_id, 4);
    }
    return key;
}

bool sameEndpoint(const Endpoint &a, const Endpoint &b) {
    return endpointKey(a) == endpointKey(b);
}

std::array<std::uint8_t, kEncodedEndpointSize> encodeEndpoint(const Endpoint &endpoint) {
    std::array<std::uint8_t, kEncodedEndpointSize> out{};
    const Endpoint plain = normalize(endpoint);
    const int family = familyOf(plain);
    if (family == AF_INET) {
        sockaddr_in in{};
        std::memcpy(&in, plain.storage.data(), sizeof(in));
        out[0] = 4;
        std::memcpy(out.data() + 1, &in.sin_addr, 4);
        std::memcpy(out.data() + 17, &in.sin_port, 2); // already in network order
    } else if (family == AF_INET6) {
        sockaddr_in6 in6{};
        std::memcpy(&in6, plain.storage.data(), sizeof(in6));
        out[0] = 6;
        std::memcpy(out.data() + 1, &in6.sin6_addr, 16);
        std::memcpy(out.data() + 17, &in6.sin6_port, 2);
    }
    return out;
}

std::optional<Endpoint> decodeEndpoint(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < kEncodedEndpointSize) {
        return std::nullopt;
    }
    Endpoint endpoint;
    if (bytes[0] == 4) {
        sockaddr_in in{};
        CYT_SET_SIN_LEN(in);
        in.sin_family = AF_INET;
        std::memcpy(&in.sin_addr, bytes.data() + 1, 4);
        std::memcpy(&in.sin_port, bytes.data() + 17, 2);
        std::memcpy(endpoint.storage.data(), &in, sizeof(in));
        endpoint.length = sizeof(in);
        return endpoint;
    }
    if (bytes[0] == 6) {
        sockaddr_in6 in6{};
        CYT_SET_SIN6_LEN(in6);
        in6.sin6_family = AF_INET6;
        std::memcpy(&in6.sin6_addr, bytes.data() + 1, 16);
        std::memcpy(&in6.sin6_port, bytes.data() + 17, 2);
        std::memcpy(endpoint.storage.data(), &in6, sizeof(in6));
        endpoint.length = sizeof(in6);
        return endpoint;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------------------------------
// Sockets
// ---------------------------------------------------------------------------------------------------

void Socket::close() noexcept {
    if (fd_ != kInvalidSocket) {
        closeNative(fd_);
        fd_ = kInvalidSocket;
    }
}

Result<Socket> openUdpSocket(const Endpoint &bindTo, std::size_t bufferSize) {
    const int family = familyOf(bindTo);
    Socket socket = makeSocket(family, SOCK_DGRAM);
    if (!socket.valid()) {
        return TransportError::InternalError;
    }
    int one = 1;
#if defined(_WIN32)
    // Nobody else may bind the port while we hold it.
    ::setsockopt(socket.get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&one),
                 sizeof(one));
    // Without this, an ICMP "port unreachable" about one peer makes the next recvfrom() fail.
    BOOL reportReset = FALSE;
    DWORD returned = 0;
    ::WSAIoctl(static_cast<SOCKET>(socket.get()), SIO_UDP_CONNRESET, &reportReset, sizeof(reportReset),
               nullptr, 0, &returned, nullptr, nullptr);
#else
    (void)one;
#endif
    if (family == AF_INET6) {
        int zero = 0; // dual stack: "[::]" also serves IPv4
        ::setsockopt(socket.get(), IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char *>(&zero),
                     sizeof(zero));
    }
    if (bufferSize > 0) {
        const int size = bufferSize > (1U << 30) ? (1 << 30) : static_cast<int>(bufferSize);
        ::setsockopt(socket.get(), SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&size),
                     sizeof(size));
        ::setsockopt(socket.get(), SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&size),
                     sizeof(size));
    }
    if (::bind(socket.get(), asSockaddr(bindTo), static_cast<SockLen>(bindTo.length)) != 0) {
        return addressInUse(lastError()) ? TransportError::AlreadyExists : TransportError::InvalidArgument;
    }
    return socket;
}

std::optional<Endpoint> localEndpoint(NativeSocket fd) {
    sockaddr_storage storage{};
    SockLen length = sizeof(storage);
    if (::getsockname(fd, reinterpret_cast<sockaddr *>(&storage), &length) != 0) {
        return std::nullopt;
    }
    Endpoint endpoint;
    std::memcpy(endpoint.storage.data(), &storage, sizeof(storage));
    endpoint.length = static_cast<std::uint32_t>(length);
    return endpoint;
}

IoStatus sendTo(NativeSocket fd, const std::uint8_t *data, std::size_t size, const Endpoint &to) noexcept {
    const auto sent = ::sendto(fd, reinterpret_cast<const char *>(data), static_cast<IoLen>(size), 0,
                               asSockaddr(to), static_cast<SockLen>(to.length));
    if (sent >= 0) {
        return IoStatus::Ok;
    }
    return wouldBlock(lastError()) ? IoStatus::WouldBlock : IoStatus::Failed;
}

IoResult receiveFrom(NativeSocket fd, std::uint8_t *data, std::size_t size, Endpoint &from) noexcept {
    for (;;) {
        sockaddr_storage storage{};
        SockLen length = sizeof(storage);
        const auto received = ::recvfrom(fd, reinterpret_cast<char *>(data), static_cast<IoLen>(size), 0,
                                         reinterpret_cast<sockaddr *>(&storage), &length);
        if (received >= 0) {
            std::memcpy(from.storage.data(), &storage, sizeof(storage));
            from.length = static_cast<std::uint32_t>(length);
            return {IoStatus::Ok, static_cast<std::size_t>(received)};
        }
        const int error = lastError();
        if (transient(error)) {
            continue; // about another datagram: try the next one
        }
        return {wouldBlock(error) ? IoStatus::WouldBlock : IoStatus::Failed, 0};
    }
}

bool pollReadable(std::vector<PollItem> &items, int timeoutMs) {
    thread_local std::vector<pollfd> fds;
    fds.resize(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) {
        fds[i] = pollfd{};
#if defined(_WIN32)
        fds[i].fd = static_cast<SOCKET>(items[i].fd);
#else
        fds[i].fd = items[i].fd;
#endif
        fds[i].events = POLLIN;
    }
#if defined(_WIN32)
    const int result = ::WSAPoll(fds.data(), static_cast<ULONG>(fds.size()), timeoutMs);
#else
    const int result = ::poll(fds.data(), static_cast<nfds_t>(fds.size()), timeoutMs);
#endif
    if (result < 0) {
#if !defined(_WIN32)
        if (errno == EINTR) {
            return true;
        }
#endif
        return false;
    }
    for (std::size_t i = 0; i < items.size(); ++i) {
        items[i].readable = (fds[i].revents & (POLLIN | POLLERR | POLLHUP)) != 0;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------
// Waker
// ---------------------------------------------------------------------------------------------------

bool Waker::open() {
    Socket socket = makeSocket(AF_INET, SOCK_DGRAM);
    if (!socket.valid()) {
        return false;
    }
    sockaddr_in address{};
    CYT_SET_SIN_LEN(address);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(socket.get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
        return false;
    }
    const std::optional<Endpoint> self = localEndpoint(socket.get());
    if (!self || ::connect(socket.get(), asSockaddr(*self), static_cast<SockLen>(self->length)) != 0) {
        return false;
    }
    std::lock_guard lock(mutex_);
    socket_ = std::move(socket);
    return true;
}

void Waker::wake() noexcept {
    if (signaled_.exchange(true, std::memory_order_acq_rel)) {
        return; // a wake-up is already pending
    }
    std::lock_guard lock(mutex_);
    if (socket_.valid()) {
        const char byte = 1;
        (void)::send(socket_.get(), &byte, 1, 0);
    }
}

void Waker::drain() noexcept {
    signaled_.store(false, std::memory_order_release);
    std::array<char, 64> sink{};
    for (;;) {
        const auto received = ::recv(socket_.get(), sink.data(), static_cast<IoLen>(sink.size()), 0);
        if (received <= 0) {
            break;
        }
    }
}

void Waker::close() noexcept {
    std::lock_guard lock(mutex_);
    socket_.close();
}

} // namespace cytransport::udp::detail
