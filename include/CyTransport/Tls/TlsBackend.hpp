#pragma once

/// @file TlsBackend.hpp
/// CyTransport::Tls: an ITransportBackend over TLS 1.3 and TCP, built on OpenSSL 3.
///
/// Identity. Each backend presents one X.509 certificate, and both sides of a session must present
/// theirs (mutual authentication). The PeerId of an endpoint is the SHA-256 digest of its
/// certificate in DER form. That is exactly how Syncthing derives a Device ID, so a backend loaded
/// with the certificate and key of a Syncthing instance (cert.pem, key.pem) has that instance's
/// Device ID as PeerId. Certificates are not checked against any authority: trust comes from
/// pinning, ConnectOptions::peer being mandatory for connect().
///
/// Wire format. One TLS connection per session, ALPN "cytransport/1". Streams, datagrams, flow
/// control credits and keep-alives are framed inside it; see docs/TlsWireProtocol.md. Datagrams
/// travel inside the TCP stream: they keep their boundaries and are dropped when the send or
/// receive queue is full, but they are subject to TCP's head-of-line blocking.
///
/// Threads. Each backend owns an I/O thread, which runs no application code, and a dispatch thread,
/// on which every callback runs. Host name resolution, when an address is not numeric, runs on a
/// third thread started on first use.

#include <CyTransport/ITransportBackend.hpp>
#include <CyTransport/Result.hpp>
#include <CyTransport/Tls/Export.hpp>
#include <CyTransport/Types.hpp>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace cytransport::tls {

/// A certificate and its private key, PEM-encoded, given in memory or as files.
///
/// For each of the two items the in-memory PEM text wins when it is not empty; otherwise the file
/// is read. Keys must not be encrypted. RSA, ECDSA and Ed25519 keys are accepted.
struct TlsIdentity {
    std::string certificatePem;
    std::string privateKeyPem;
    std::filesystem::path certificateFile;
    std::filesystem::path privateKeyFile;

    /// The certificate and key of a Syncthing home directory: `<home>/cert.pem` and `<home>/key.pem`.
    [[nodiscard]] static TlsIdentity fromSyncthingHome(const std::filesystem::path &home) {
        TlsIdentity identity;
        identity.certificateFile = home / "cert.pem";
        identity.privateKeyFile = home / "key.pem";
        return identity;
    }
};

/// Tunables of one TLS backend.
struct TlsOptions {
    /// The certificate this backend presents. Required.
    TlsIdentity identity;

    /// Receive buffer of each stream, in bytes, announced to the peer as its flow-control window.
    /// The peer's IStream::send() returns BufferFull while this many bytes are in flight.
    std::size_t streamReceiveWindow = 256 * 1024;

    /// Largest datagram this backend accepts. A session uses the smaller of the two peers' values;
    /// 0 disables datagrams.
    std::size_t maxDatagramSize = 1200;

    /// Datagrams queued for sending, and received but not yet delivered, beyond which new ones are
    /// dropped. Send-side drops are reported by LinkMetrics::packetLossRatio.
    std::size_t datagramQueueCapacity = 256;

    /// Upper bound on the TLS handshake of an incoming connection.
    std::chrono::milliseconds handshakeTimeout{std::chrono::seconds{10}};

    /// Interval of the keep-alive pings, which also measure LinkMetrics::rttMs.
    std::chrono::milliseconds keepAliveInterval{std::chrono::seconds{10}};

    /// A session that receives nothing for this long is closed with Timeout.
    std::chrono::milliseconds idleTimeout{std::chrono::seconds{30}};
};

/// The TLS backend. Adds to ITransportBackend what only a socket-based stack has.
///
/// Addresses are "host:port". Hosts are IPv4 literals, bracketed IPv6 literals ("[::1]:22100") or
/// names, resolved with the system resolver. listen("") listens on all IPv4 interfaces on a port
/// chosen by the system; listeningAddress() tells which.
///
/// When two peers connect to each other at the same time, both keep the connection opened by the
/// peer with the smaller PeerId and drop the other before it is exposed: each side ends up with one
/// session and both connect() calls receive it.
class TlsBackend : public ITransportBackend {
public:
    /// The address the backend actually listens on, for example "0.0.0.0:51234", or an empty
    /// string when it does not listen.
    [[nodiscard]] virtual std::string listeningAddress() const = 0;

protected:
    TlsBackend() = default;
};

/// Creates a backend presenting `options.identity`.
///
/// @return the backend, or InvalidArgument when the certificate or key cannot be read or parsed,
///         or when they do not match, or InternalError when OpenSSL cannot be initialized.
[[nodiscard]] CYTRANSPORT_TLS_API Result<std::shared_ptr<TlsBackend>>
createTlsBackend(const TlsOptions &options);

/// PeerId of a PEM certificate: the SHA-256 digest of its DER encoding (a Syncthing Device ID).
/// @return the id, or InvalidArgument when no certificate can be parsed.
[[nodiscard]] CYTRANSPORT_TLS_API Result<PeerId> peerIdFromCertificatePem(std::string_view pem);

/// Same as peerIdFromCertificatePem(), reading the certificate from a file.
[[nodiscard]] CYTRANSPORT_TLS_API Result<PeerId> peerIdFromCertificateFile(const std::filesystem::path &file);

/// PeerId of the certificate of `identity`, read from memory or from its file.
[[nodiscard]] CYTRANSPORT_TLS_API Result<PeerId> peerIdOf(const TlsIdentity &identity);

/// Generates a fresh self-signed identity in memory: an ECDSA P-384 key and a certificate valid
/// for 20 years, like the ones Syncthing creates. Store both PEM texts to keep the identity.
[[nodiscard]] CYTRANSPORT_TLS_API Result<TlsIdentity>
generateTlsIdentity(std::string_view commonName = "cytransport");

} // namespace cytransport::tls
