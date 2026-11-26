#include "Net.hpp"

#if defined(_WIN32)
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    ifndef NOMINMAX
#        define NOMINMAX
#    endif
#    include <winsock2.h>
#    include <ws2tcpip.h>
#else
#    include <arpa/inet.h>
#    include <cerrno>
#    include <fcntl.h>
#    include <netdb.h>
#    include <netinet/in.h>
#    include <netinet/tcp.h>
#    include <poll.h>
#    include <sys/socket.h>
#    include <sys/types.h>
#    include <unistd.h>
#endif

#include <charconv>
#include <cstring>

namespace cytransport::tls::detail {

namespace {

#if defined(_WIN32)
using SockLen = int;
using IoLen = int;
constexpr int kSendFlags = 0;

int lastError() noexcept {
    return WSAGetLastError();
}
bool wouldBlock(int error) noexcept {
    return error == WSAEWOULDBLOCK;
}
bool inProgress(int error) noexcept {
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS;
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
#    if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#    else
constexpr int kSendFlags = 0; // SO_NOSIGPIPE is set on the socket instead
#    endif

int lastError() noexcept {
    return errno;
}
bool wouldBlock(int error) noexcept {
    return error == EAGAIN || error == EWOULDBLOCK;
}
bool inProgress(int error) noexcept {
    return error == EINPROGRESS || error == EINTR;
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

int family(const Endpoint &endpoint) noexcept {
    sockaddr_storage storage{};
    std::memcpy(&storage, endpoint.storage.data(), sizeof(storage));
    return storage.ss_family;
}

void configureStream(NativeSocket fd) noexcept {
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&one), sizeof(one));
#if defined(SO_NOSIGPIPE)
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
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
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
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
    std::uint16_t port = 0;
    sockaddr_storage storage{};
    std::memcpy(&storage, endpoint.storage.data(), sizeof(storage));
    if (storage.ss_family == AF_INET) {
        sockaddr_in v4{};
        std::memcpy(&v4, &storage, sizeof(v4));
        ::inet_ntop(AF_INET, &v4.sin_addr, host, sizeof(host));
        port = ntohs(v4.sin_port);
        return std::string(host) + ":" + std::to_string(port);
    }
    if (storage.ss_family == AF_INET6) {
        sockaddr_in6 v6{};
        std::memcpy(&v6, &storage, sizeof(v6));
        ::inet_ntop(AF_INET6, &v6.sin6_addr, host, sizeof(host));
        port = ntohs(v6.sin6_port);
        return "[" + std::string(host) + "]:" + std::to_string(port);
    }
    return {};
}

ConnectionMode classifyEndpoint(const Endpoint &endpoint) noexcept {
    sockaddr_storage storage{};
    std::memcpy(&storage, endpoint.storage.data(), sizeof(storage));
    std::array<std::uint8_t, 4> v4{};
    bool isV4 = false;
    if (storage.ss_family == AF_INET) {
        sockaddr_in in{};
        std::memcpy(&in, &storage, sizeof(in));
        std::memcpy(v4.data(), &in.sin_addr, 4);
        isV4 = true;
    } else if (storage.ss_family == AF_INET6) {
        sockaddr_in6 in6{};
        std::memcpy(&in6, &storage, sizeof(in6));
        std::array<std::uint8_t, 16> a{};
        std::memcpy(a.data(), &in6.sin6_addr, 16);
        constexpr std::array<std::uint8_t, 12> kMapped{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        if (std::memcmp(a.data(), kMapped.data(), kMapped.size()) == 0) {
            std::memcpy(v4.data(), a.data() + 12, 4);
            isV4 = true;
        } else {
            constexpr std::array<std::uint8_t, 16> kLoopback{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
            if (a == kLoopback) {
                return ConnectionMode::Loopback;
            }
            if ((a[0] == 0xfe && (a[1] & 0xc0) == 0x80) || (a[0] & 0xfe) == 0xfc) {
                return ConnectionMode::DirectLAN; // link-local fe80::/10, unique local fc00::/7
            }
            return ConnectionMode::DirectWAN_P2P;
        }
    } else {
        return ConnectionMode::Unknown;
    }
    if (isV4) {
        if (v4[0] == 127) {
            return ConnectionMode::Loopback;
        }
        if (v4[0] == 10 || (v4[0] == 172 && (v4[1] & 0xf0) == 16) || (v4[0] == 192 && v4[1] == 168) ||
            (v4[0] == 169 && v4[1] == 254)) {
            return ConnectionMode::DirectLAN;
        }
    }
    return ConnectionMode::DirectWAN_P2P;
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

Result<Socket> openListener(const Endpoint &endpoint) {
    Socket socket = makeSocket(family(endpoint), SOCK_STREAM);
    if (!socket.valid()) {
        return TransportError::InternalError;
    }
    int one = 1;
#if defined(_WIN32)
    ::setsockopt(socket.get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&one),
                 sizeof(one));
#else
    ::setsockopt(socket.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#endif
    if (family(endpoint) == AF_INET6) {
        int zero = 0; // dual-stack: "[::]" also accepts IPv4
        ::setsockopt(socket.get(), IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char *>(&zero),
                     sizeof(zero));
    }
    if (::bind(socket.get(), asSockaddr(endpoint), static_cast<SockLen>(endpoint.length)) != 0) {
        return addressInUse(lastError()) ? TransportError::AlreadyExists : TransportError::InvalidArgument;
    }
    if (::listen(socket.get(), SOMAXCONN) != 0) {
        return TransportError::InternalError;
    }
    return socket;
}

Socket acceptConnection(NativeSocket listener, Endpoint &peer) {
    sockaddr_storage storage{};
    SockLen length = sizeof(storage);
#if defined(_WIN32)
    const SOCKET fd =
        ::accept(static_cast<SOCKET>(listener), reinterpret_cast<sockaddr *>(&storage), &length);
    if (fd == INVALID_SOCKET) {
        return Socket{};
    }
    Socket socket{static_cast<NativeSocket>(fd)};
#else
    const int fd = ::accept(listener, reinterpret_cast<sockaddr *>(&storage), &length);
    if (fd < 0) {
        return Socket{};
    }
    Socket socket{fd};
#    if defined(FD_CLOEXEC)
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
#    endif
#endif
    if (!setNonBlocking(socket.get())) {
        return Socket{};
    }
    configureStream(socket.get());
    std::memcpy(peer.storage.data(), &storage, sizeof(storage));
    peer.length = static_cast<std::uint32_t>(length);
    return socket;
}

Socket startConnect(const Endpoint &endpoint) {
    Socket socket = makeSocket(family(endpoint), SOCK_STREAM);
    if (!socket.valid()) {
        return Socket{};
    }
    configureStream(socket.get());
    if (::connect(socket.get(), asSockaddr(endpoint), static_cast<SockLen>(endpoint.length)) != 0 &&
        !inProgress(lastError())) {
        return Socket{};
    }
    return socket;
}

int pendingError(NativeSocket fd) noexcept {
    int error = 0;
    SockLen length = sizeof(error);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&error), &length) != 0) {
        return -1;
    }
    return error;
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

IoResult sendSome(NativeSocket fd, const std::uint8_t *data, std::size_t size) noexcept {
    const std::size_t chunk = size > (1U << 30) ? (1U << 30) : size;
    const auto sent = ::send(fd, reinterpret_cast<const char *>(data), static_cast<IoLen>(chunk), kSendFlags);
    if (sent >= 0) {
        return {IoStatus::Ok, static_cast<std::size_t>(sent)};
    }
    return {wouldBlock(lastError()) ? IoStatus::WouldBlock : IoStatus::Failed, 0};
}

IoResult receiveSome(NativeSocket fd, std::uint8_t *data, std::size_t size) noexcept {
    const std::size_t chunk = size > (1U << 30) ? (1U << 30) : size;
    const auto received = ::recv(fd, reinterpret_cast<char *>(data), static_cast<IoLen>(chunk), 0);
    if (received > 0) {
        return {IoStatus::Ok, static_cast<std::size_t>(received)};
    }
    if (received == 0) {
        return {IoStatus::Closed, 0};
    }
    return {wouldBlock(lastError()) ? IoStatus::WouldBlock : IoStatus::Failed, 0};
}

bool pollSockets(std::vector<PollItem> &items, int timeoutMs) {
    thread_local std::vector<pollfd> fds;
    fds.resize(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) {
        fds[i] = pollfd{};
#if defined(_WIN32)
        fds[i].fd = static_cast<SOCKET>(items[i].fd);
#else
        fds[i].fd = items[i].fd;
#endif
        fds[i].events =
            static_cast<short>((items[i].wantRead ? POLLIN : 0) | (items[i].wantWrite ? POLLOUT : 0));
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
        const short revents = fds[i].revents;
        items[i].readable = (revents & POLLIN) != 0;
        items[i].writable = (revents & POLLOUT) != 0;
        items[i].failed = (revents & (POLLERR | POLLHUP | POLLNVAL)) != 0;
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
        const std::uint8_t byte = 1;
        (void)sendSome(socket_.get(), &byte, 1);
    }
}

void Waker::drain() noexcept {
    signaled_.store(false, std::memory_order_release);
    std::array<std::uint8_t, 64> sink{};
    for (;;) {
        const IoResult result = receiveSome(socket_.get(), sink.data(), sink.size());
        if (result.status != IoStatus::Ok) {
            break;
        }
    }
}

void Waker::close() noexcept {
    std::lock_guard lock(mutex_);
    socket_.close();
}

} // namespace cytransport::tls::detail
