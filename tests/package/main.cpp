// Links against the installed package and uses one symbol of each target.

#include <CyTransport/CyTransport.hpp>
#include <CyTransport/Loopback/LoopbackBackend.hpp>
#if defined(CYT_PACKAGE_HAS_TLS)
#    include <CyTransport/Tls/TlsBackend.hpp>
#endif

#include <cstdio>

int main() {
    using namespace cytransport;

    const PeerId id = loopback::makeLoopbackPeerId("package-test");
    const std::shared_ptr<ITransportBackend> backend = loopback::createLoopbackBackend(nullptr, id);
    if (!backend->listen() || backend->localPeerId() != id) {
        std::fprintf(stderr, "the installed loopback backend does not work\n");
        return 1;
    }
    backend->shutdown();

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
