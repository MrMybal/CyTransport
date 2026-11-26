// Prints the CyTransport PeerId of a TLS identity, or creates one.
//
//   CyTransportTlsIdentity <syncthing-home>        PeerId of <home>/cert.pem
//   CyTransportTlsIdentity --generate <directory>  writes cert.pem and key.pem, prints the PeerId
//
// The PeerId is the SHA-256 of the certificate, so for a Syncthing home it is the Device ID of the
// instance, in hexadecimal instead of Syncthing's base32 notation.

#include <CyTransport/Tls/TlsBackend.hpp>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

using namespace cytransport;
using namespace cytransport::tls;

int main(int argc, char **argv) {
    if (argc == 3 && std::string(argv[1]) == "--generate") {
        const std::filesystem::path directory = argv[2];
        Result<TlsIdentity> identity = generateTlsIdentity();
        if (!identity) {
            std::fprintf(stderr, "generation failed: %s\n", std::string(toString(identity.error())).c_str());
            return 1;
        }
        std::filesystem::create_directories(directory);
        std::ofstream(directory / "cert.pem", std::ios::binary) << identity->certificatePem;
        std::ofstream(directory / "key.pem", std::ios::binary) << identity->privateKeyPem;
        std::printf("%s\n", peerIdOf(*identity).value().toHex().c_str());
        return 0;
    }
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <syncthing-home> | --generate <directory>\n", argv[0]);
        return 2;
    }

    // Loading the backend checks the key as well as the certificate.
    TlsOptions options;
    options.identity = TlsIdentity::fromSyncthingHome(argv[1]);
    Result<std::shared_ptr<TlsBackend>> backend = createTlsBackend(options);
    if (!backend) {
        std::fprintf(stderr, "cannot load %s/cert.pem and key.pem: %s\n", argv[1],
                     std::string(toString(backend.error())).c_str());
        return 1;
    }
    std::printf("%s\n", (*backend)->localPeerId().toHex().c_str());
    return 0;
}
