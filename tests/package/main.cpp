// Links against the installed package and uses one symbol of each target.

#include <CyTransport/CyTransport.hpp>
#include <CyTransport/Loopback/LoopbackBackend.hpp>
#if defined(CYT_PACKAGE_HAS_UDP)
#    include <CyTransport/Udp/UdpBackend.hpp>
#endif
#if defined(CYT_PACKAGE_HAS_CHANNELS)
#    include <CyTransport/Channels/MessageHub.hpp>
#endif
#if defined(CYT_PACKAGE_HAS_TLS)
#    include <CyTransport/Tls/TlsBackend.hpp>
#endif

#include <cstdio>

int main() {
    using namespace cytransport;

    const PeerId id = loopback::makeLoopbackPeerId("package-test");
    const std::shared_ptr<ITransportBackend> backend = loopback::createLoopbackBackend(nullptr, id);
#if defined(CYT_PACKAGE_HAS_CHANNELS)
    channels::MessageHubOptions hubOptions;
    hubOptions.channels = {{1, channels::Delivery::ReliableOrdered, StreamPriority::Normal}};
    if (!channels::MessageHub::create(backend, hubOptions,
                                      [](const auto &, std::uint8_t, std::span<const std::uint8_t>) {})) {
        std::fprintf(stderr, "the installed channels library does not work\n");
        return 1;
    }
#endif
    if (!backend->listen() || backend->localPeerId() != id) {
        std::fprintf(stderr, "the installed loopback backend does not work\n");
        return 1;
    }
    backend->shutdown();

#if defined(CYT_PACKAGE_HAS_UDP)
    udp::UdpOptions udpOptions;
    udpOptions.identity = udp::generateUdpIdentity().value();
    const Result<std::shared_ptr<udp::UdpBackend>> realtime = udp::createUdpBackend(udpOptions);
    if (!realtime || !(*realtime)->listen("127.0.0.1:0") ||
        (*realtime)->localPeerId() != udp::peerIdOf(udpOptions.identity).value()) {
        std::fprintf(stderr, "the installed UDP backend does not work\n");
        return 1;
    }
    std::printf("UDP backend listening on %s\n", (*realtime)->listeningAddress().c_str());
#endif

#if defined(CYT_PACKAGE_HAS_TLS)
    tls::TlsOptions options;
    options.identity = tls::generateTlsIdentity("package-test").value();
    const Result<std::shared_ptr<tls::TlsBackend>> secure = tls::createTlsBackend(options);
    if (!secure || !(*secure)->listen("127.0.0.1:0") ||
        (*secure)->localPeerId() != tls::peerIdOf(options.identity).value()) {
        std::fprintf(stderr, "the installed TLS backend does not work\n");
        return 1;
    }
    std::printf("TLS backend listening on %s\n", (*secure)->listeningAddress().c_str());
#endif

    std::printf("CyTransport %s: package OK\n", CYTRANSPORT_VERSION_STRING);
    return 0;
}
