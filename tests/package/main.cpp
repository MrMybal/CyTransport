// Links against the installed package and uses one symbol of each target.

#include <CyTransport/CyTransport.hpp>
#include <CyTransport/Loopback/LoopbackBackend.hpp>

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
    std::printf("CyTransport %s: package OK\n", CYTRANSPORT_VERSION_STRING);
    return 0;
}
