#include <CyTransport/Loopback/LoopbackBackend.hpp>

#include "BackendCore.hpp"

#include <cassert>
#include <cstdint>
#include <utility>

namespace cytransport::loopback {

namespace {

/// The object handed to the application. It owns the core and shuts it down when destroyed.
class LoopbackBackend final : public ITransportBackend {
public:
    explicit LoopbackBackend(std::shared_ptr<detail::BackendCore> core) : core_(std::move(core)) {}
    ~LoopbackBackend() override { core_->shutdown(); }

    [[nodiscard]] std::string_view name() const noexcept override { return "loopback"; }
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

    // Peers are found by id on the hub: the address is ignored.
    Status listen(std::string_view /*address*/) override { return core_->listen(); }
    void stopListening() override { core_->stopListening(); }

    Status connect(const ConnectOptions &options, ConnectCallback callback) override {
        return core_->connect(options, std::move(callback));
    }
    [[nodiscard]] std::shared_ptr<IPeerSession> findSession(const PeerId &peer) const override {
        return core_->findSession(peer);
    }

    void shutdown() override { core_->shutdown(); }

    void setNetworkSim(const NetworkSimConfig &config) { core_->setNetworkSim(config); }

private:
    const std::shared_ptr<detail::BackendCore> core_;
};

} // namespace

std::shared_ptr<LoopbackHub> createLoopbackHub() {
    return std::make_shared<LoopbackHub>();
}

std::shared_ptr<ITransportBackend> createLoopbackBackend(std::shared_ptr<LoopbackHub> hub,
                                                         const PeerId &localId,
                                                         const LoopbackOptions &options) {
    assert(!localId.isNull() && "a loopback backend needs a non-null PeerId");
    if (!hub) {
        hub = createLoopbackHub();
    }
    auto core = std::make_shared<detail::BackendCore>(std::move(hub), localId, options);
    core->start();
    return std::make_shared<LoopbackBackend>(std::move(core));
}

Status setLoopbackNetworkSim(ITransportBackend &backend, const NetworkSimConfig &config) {
    auto *loopback = dynamic_cast<LoopbackBackend *>(&backend);
    if (loopback == nullptr) {
        return TransportError::InvalidArgument;
    }
    loopback->setNetworkSim(config);
    return {};
}

PeerId makeLoopbackPeerId(std::string_view label) noexcept {
    // FNV-1a over the label, then stretched to 32 bytes. Stable across platforms and runs.
    constexpr std::uint64_t kOffsetBasis = 0xcbf29ce484222325ULL;
    constexpr std::uint64_t kPrime = 0x100000001b3ULL;

    std::uint64_t state = kOffsetBasis;
    for (const char c : label) {
        state ^= static_cast<std::uint8_t>(c);
        state *= kPrime;
    }
    PeerId::Bytes bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        state ^= static_cast<std::uint64_t>(i) + 1;
        state *= kPrime;
        bytes[i] = static_cast<std::uint8_t>(state >> 56);
    }
    bytes[0] |= 0x01; // never the null id
    return PeerId{bytes};
}

} // namespace cytransport::loopback
