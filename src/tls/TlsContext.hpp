#pragma once

/// The OpenSSL side of the backend: the shared SSL_CTX (TLS 1.3 only, mutual authentication, ALPN)
/// and the identity helpers. Only the I/O thread touches the per-connection SSL objects.

#include <CyTransport/Result.hpp>
#include <CyTransport/Tls/TlsBackend.hpp>
#include <CyTransport/Types.hpp>

#include <memory>
#include <string_view>

using SSL = struct ssl_st;
using SSL_CTX = struct ssl_ctx_st;
using X509 = struct x509_st;

namespace cytransport::tls::detail {

/// SHA-256 of the DER encoding of `certificate`.
[[nodiscard]] Result<PeerId> peerIdOfCertificate(X509 *certificate);

class TlsContext {
public:
    /// Loads the identity and configures the context.
    [[nodiscard]] static Result<std::shared_ptr<TlsContext>> create(const TlsIdentity &identity);

    ~TlsContext();
    TlsContext(const TlsContext &) = delete;
    TlsContext &operator=(const TlsContext &) = delete;

    [[nodiscard]] const PeerId &localId() const noexcept { return localId_; }

    /// A new connection object with memory BIOs: the caller moves the ciphertext between the BIOs
    /// and the socket. Null on failure.
    [[nodiscard]] SSL *newConnection(bool client) const;

private:
    TlsContext() = default;

    SSL_CTX *ctx_{nullptr};
    PeerId localId_;
};

} // namespace cytransport::tls::detail
