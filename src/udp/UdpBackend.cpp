#include <CyTransport/Udp/UdpBackend.hpp>

#include "Crypto.hpp"
#include "Noise.hpp"
#include "UdpCore.hpp"
#include "UdpWire.hpp"

#include <cstring>
#include <utility>

namespace cytransport::udp {

namespace {

/// The object handed to the application. It owns the core and shuts it down when destroyed.
class UdpBackendImpl final : public UdpBackend {
public:
    explicit UdpBackendImpl(std::shared_ptr<detail::UdpCore> core) : core_(std::move(core)) {}
    ~UdpBackendImpl() override { core_->shutdown(); }

    [[nodiscard]] std::string_view name() const noexcept override { return "udp"; }
    [[nodiscard]] PeerId localPeerId() const noexcept override { return core_->localPeerId(); }

    Status registerProtocolHandler(std::string_view protocolId, ProtocolHandler handler) override {
        return core_->registerProtocolHandler(protocolId, std::move(handler));
    }
    void unregisterProtocolHandler(std::string_view protocolId) override {
        core_->unregisterProtocolHandler(protocolId);
    }
    void addSessionObserver(std::weak_ptr<ISessionObserver> observer) override {
        core_->addSessionObserver(std::move(observer));
    }

    Status listen(std::string_view address) override { return core_->listen(address); }
    void stopListening() override { core_->stopListening(); }
    [[nodiscard]] std::string listeningAddress() const override { return core_->listeningAddress(); }

    Status connect(const ConnectOptions &options, ConnectCallback callback) override {
        return core_->connect(options, std::move(callback));
    }
    [[nodiscard]] std::shared_ptr<IPeerSession> findSession(const PeerId &peer) const override {
        return core_->findSession(peer);
    }

    void setNetworkSim(const NetworkSimConfig &config) override { core_->setNetworkSim(config); }
    [[nodiscard]] NetworkSimConfig networkSim() const override { return core_->networkSim(); }

    void shutdown() override { core_->shutdown(); }

private:
    const std::shared_ptr<detail::UdpCore> core_;
};

detail::noise::KeyPair keyPairOf(const UdpIdentity &identity) noexcept {
    detail::crypto::Key secret{};
    std::memcpy(secret.data(), identity.privateKey.data(), secret.size());
    detail::noise::KeyPair pair = detail::noise::KeyPair::fromPrivate(secret);
    detail::crypto::secureZero(secret.data(), secret.size());
    return pair;
}

} // namespace

Result<std::shared_ptr<UdpBackend>> createUdpBackend(const UdpOptions &options) {
    if (options.identity.isNull() || options.maxPacketSize < detail::kMinPacketSize ||
        options.maxPacketSize > detail::kMaxPacketSize || options.streamReceiveWindow == 0 ||
        options.maxDatagramSize > detail::kMaxDatagramSize) {
        return TransportError::InvalidArgument;
    }
    const detail::noise::KeyPair identity = keyPairOf(options.identity);
    const PeerId::Bytes &publicKey = identity.publicKey;
    if (PeerId{publicKey}.isNull()) {
        return TransportError::InvalidArgument;
    }
    if (!options.rendezvousAddress.empty() &&
        (options.rendezvousPeer.isNull() || options.rendezvousPeer == PeerId{publicKey} ||
         options.security != UdpSecurity::Encrypted)) {
        return TransportError::InvalidArgument;
    }
    auto core = std::make_shared<detail::UdpCore>(options, identity);
    if (Status started = core->start(); !started) {
        core->shutdown();
        return started.error();
    }
    return std::shared_ptr<UdpBackend>(std::make_shared<UdpBackendImpl>(std::move(core)));
}

Result<UdpIdentity> generateUdpIdentity() {
    UdpIdentity identity;
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (!detail::crypto::randomBytes(identity.privateKey)) {
            return TransportError::InternalError;
        }
        if (!identity.isNull()) {
            return identity;
        }
    }
    return TransportError::InternalError;
}

Result<PeerId> peerIdOf(const UdpIdentity &identity) {
    if (identity.isNull()) {
        return TransportError::InvalidArgument;
    }
    const detail::noise::KeyPair pair = keyPairOf(identity);
    return PeerId{pair.publicKey};
}

} // namespace cytransport::udp
