#include "TlsContext.hpp"

#include "Wire.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <array>
#include <climits>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>

namespace cytransport::tls {

namespace detail {

namespace {

struct BioFree {
    void operator()(BIO *bio) const noexcept { BIO_free(bio); }
};
struct X509Free {
    void operator()(X509 *x509) const noexcept { X509_free(x509); }
};
struct PkeyFree {
    void operator()(EVP_PKEY *key) const noexcept { EVP_PKEY_free(key); }
};
using BioPtr = std::unique_ptr<BIO, BioFree>;
using X509Ptr = std::unique_ptr<X509, X509Free>;
using PkeyPtr = std::unique_ptr<EVP_PKEY, PkeyFree>;

/// ALPN wire form: one length-prefixed protocol name.
constexpr std::array<unsigned char, sizeof(kAlpn)> makeAlpnProtos() noexcept {
    std::array<unsigned char, sizeof(kAlpn)> protos{};
    protos[0] = static_cast<unsigned char>(sizeof(kAlpn) - 1);
    for (std::size_t i = 0; i + 1 < sizeof(kAlpn); ++i) {
        protos[i + 1] = static_cast<unsigned char>(kAlpn[i]);
    }
    return protos;
}
constexpr std::array<unsigned char, sizeof(kAlpn)> kAlpnProtos = makeAlpnProtos();

BioPtr readOnlyBio(std::string_view text) {
    if (text.size() > static_cast<std::size_t>(INT_MAX)) {
        return nullptr;
    }
    return BioPtr(BIO_new_mem_buf(text.data(), static_cast<int>(text.size())));
}

std::optional<std::string> readTextFile(const std::filesystem::path &file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::optional<std::string> pemText(const std::string &inMemory, const std::filesystem::path &file) {
    if (!inMemory.empty()) {
        return inMemory;
    }
    if (file.empty()) {
        return std::nullopt;
    }
    return readTextFile(file);
}

X509Ptr parseCertificate(std::string_view pem) {
    const BioPtr bio = readOnlyBio(pem);
    if (!bio) {
        return nullptr;
    }
    return X509Ptr(PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr));
}

PkeyPtr parsePrivateKey(std::string_view pem) {
    const BioPtr bio = readOnlyBio(pem);
    if (!bio) {
        return nullptr;
    }
    return PkeyPtr(PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr));
}

std::string drainBio(BIO *bio) {
    std::string text(BIO_ctrl_pending(bio), '\0');
    if (!text.empty()) {
        const int read = BIO_read(bio, text.data(), static_cast<int>(text.size()));
        text.resize(read > 0 ? static_cast<std::size_t>(read) : 0);
    }
    return text;
}

/// Accepts any certificate: identities are pinned by PeerId after the handshake, not chained to an
/// authority. TLS 1.3 still proves that the peer holds the private key of what it presented.
int acceptAnyCertificate(int /*preverified*/, X509_STORE_CTX * /*store*/) {
    return 1;
}

int selectAlpn(SSL * /*ssl*/, const unsigned char **out, unsigned char *outLength, const unsigned char *in,
               unsigned int inLength, void * /*arg*/) {
    unsigned char *selected = nullptr;
    unsigned char selectedLength = 0;
    if (SSL_select_next_proto(&selected, &selectedLength, kAlpnProtos.data(),
                              static_cast<unsigned int>(kAlpnProtos.size()), in,
                              inLength) != OPENSSL_NPN_NEGOTIATED) {
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    }
    *out = selected;
    *outLength = selectedLength;
    return SSL_TLSEXT_ERR_OK;
}

} // namespace

Result<PeerId> peerIdOfCertificate(X509 *certificate) {
    if (certificate == nullptr) {
        return TransportError::InvalidArgument;
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int length = 0;
    if (X509_digest(certificate, EVP_sha256(), digest.data(), &length) != 1 || length != PeerId::kSize) {
        return TransportError::InternalError;
    }
    const std::optional<PeerId> id = PeerId::fromBytes(std::span<const std::uint8_t>(digest.data(), length));
    if (!id) {
        return TransportError::InternalError;
    }
    return *id;
}

Result<std::shared_ptr<TlsContext>> TlsContext::create(const TlsIdentity &identity) {
    ERR_clear_error();
    const std::optional<std::string> certificatePem =
        pemText(identity.certificatePem, identity.certificateFile);
    const std::optional<std::string> keyPem = pemText(identity.privateKeyPem, identity.privateKeyFile);
    if (!certificatePem || !keyPem) {
        return TransportError::InvalidArgument;
    }
    const X509Ptr certificate = parseCertificate(*certificatePem);
    const PkeyPtr key = parsePrivateKey(*keyPem);
    if (!certificate || !key) {
        ERR_clear_error();
        return TransportError::InvalidArgument;
    }
    Result<PeerId> localId = peerIdOfCertificate(certificate.get());
    if (!localId) {
        return localId.error();
    }

    std::shared_ptr<TlsContext> context(new TlsContext());
    context->localId_ = *localId;
    context->ctx_ = SSL_CTX_new(TLS_method());
    SSL_CTX *ctx = context->ctx_;
    if (ctx == nullptr) {
        ERR_clear_error();
        return TransportError::InternalError;
    }
    // The macros SSL_CTX_set_{min,max}_proto_version and SSL_CTX_set_session_cache_mode expand to
    // these calls; spelling them out keeps old-style casts out of this file.
    const bool configured =
        SSL_CTX_ctrl(ctx, SSL_CTRL_SET_MIN_PROTO_VERSION, TLS1_3_VERSION, nullptr) == 1 &&
        SSL_CTX_ctrl(ctx, SSL_CTRL_SET_MAX_PROTO_VERSION, TLS1_3_VERSION, nullptr) == 1 &&
        SSL_CTX_set_num_tickets(ctx, 0) == 1 && SSL_CTX_use_certificate(ctx, certificate.get()) == 1 &&
        SSL_CTX_use_PrivateKey(ctx, key.get()) == 1 && SSL_CTX_check_private_key(ctx) == 1;
    if (!configured) {
        ERR_clear_error();
        return TransportError::InvalidArgument; // most likely a key that does not match the certificate
    }
    SSL_CTX_ctrl(ctx, SSL_CTRL_SET_SESS_CACHE_MODE, SSL_SESS_CACHE_OFF, nullptr);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, acceptAnyCertificate);
    SSL_CTX_set_alpn_select_cb(ctx, selectAlpn, nullptr);
    return context;
}

TlsContext::~TlsContext() {
    SSL_CTX_free(ctx_);
}

SSL *TlsContext::newConnection(bool client) const {
    ERR_clear_error();
    SSL *ssl = SSL_new(ctx_);
    if (ssl == nullptr) {
        return nullptr;
    }
    BIO *input = BIO_new(BIO_s_mem());
    BIO *output = BIO_new(BIO_s_mem());
    if (input == nullptr || output == nullptr) {
        BIO_free(input);
        BIO_free(output);
        SSL_free(ssl);
        return nullptr;
    }
    // An empty memory BIO means "no data yet", not end of file (BIO_set_mem_eof_return).
    BIO_ctrl(input, BIO_C_SET_BUF_MEM_EOF_RETURN, -1, nullptr);
    BIO_ctrl(output, BIO_C_SET_BUF_MEM_EOF_RETURN, -1, nullptr);
    SSL_set_bio(ssl, input, output); // the SSL object owns both BIOs from now on
    if (client) {
        SSL_set_connect_state(ssl);
        if (SSL_set_alpn_protos(ssl, kAlpnProtos.data(), static_cast<unsigned int>(kAlpnProtos.size())) !=
            0) {
            SSL_free(ssl);
            return nullptr;
        }
    } else {
        SSL_set_accept_state(ssl);
    }
    return ssl;
}

} // namespace detail

// ---------------------------------------------------------------------------------------------------
// Public identity helpers
// ---------------------------------------------------------------------------------------------------

Result<PeerId> peerIdFromCertificatePem(std::string_view pem) {
    ERR_clear_error();
    const detail::X509Ptr certificate = detail::parseCertificate(pem);
    if (!certificate) {
        ERR_clear_error();
        return TransportError::InvalidArgument;
    }
    return detail::peerIdOfCertificate(certificate.get());
}

Result<PeerId> peerIdFromCertificateFile(const std::filesystem::path &file) {
    const std::optional<std::string> pem = detail::readTextFile(file);
    if (!pem) {
        return TransportError::InvalidArgument;
    }
    return peerIdFromCertificatePem(*pem);
}

Result<PeerId> peerIdOf(const TlsIdentity &identity) {
    const std::optional<std::string> pem = detail::pemText(identity.certificatePem, identity.certificateFile);
    if (!pem) {
        return TransportError::InvalidArgument;
    }
    return peerIdFromCertificatePem(*pem);
}

Result<TlsIdentity> generateTlsIdentity(std::string_view commonName) {
    ERR_clear_error();
    const std::string name(commonName.empty() ? std::string_view("cytransport") : commonName);
    const detail::PkeyPtr key(EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-384"));
    const detail::X509Ptr certificate(X509_new());
    if (!key || !certificate) {
        ERR_clear_error();
        return TransportError::InternalError;
    }

    std::array<unsigned char, 8> serialBytes{};
    std::uint64_t serial = 0;
    if (RAND_bytes(serialBytes.data(), static_cast<int>(serialBytes.size())) == 1) {
        for (const unsigned char byte : serialBytes) {
            serial = (serial << 8) | byte;
        }
    }
    serial = (serial >> 1) | 1; // positive and non-zero

    X509 *x509 = certificate.get();
    X509_NAME *subject = X509_get_subject_name(x509);
    constexpr long kDay = 24L * 60 * 60;
    const bool built =
        X509_set_version(x509, 2) == 1 && ASN1_INTEGER_set_uint64(X509_get_serialNumber(x509), serial) == 1 &&
        X509_gmtime_adj(X509_getm_notBefore(x509), -kDay) != nullptr &&
        X509_gmtime_adj(X509_getm_notAfter(x509), 20L * 365 * kDay) != nullptr &&
        X509_set_pubkey(x509, key.get()) == 1 &&
        X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char *>(name.c_str()), -1, -1, 0) == 1 &&
        X509_set_issuer_name(x509, subject) == 1 && X509_sign(x509, key.get(), EVP_sha384()) > 0;
    if (!built) {
        ERR_clear_error();
        return TransportError::InternalError;
    }

    const detail::BioPtr certificateBio(BIO_new(BIO_s_mem()));
    const detail::BioPtr keyBio(BIO_new(BIO_s_mem()));
    if (!certificateBio || !keyBio || PEM_write_bio_X509(certificateBio.get(), x509) != 1 ||
        PEM_write_bio_PrivateKey(keyBio.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1) {
        ERR_clear_error();
        return TransportError::InternalError;
    }
    TlsIdentity identity;
    identity.certificatePem = detail::drainBio(certificateBio.get());
    identity.privateKeyPem = detail::drainBio(keyBio.get());
    return identity;
}

} // namespace cytransport::tls
