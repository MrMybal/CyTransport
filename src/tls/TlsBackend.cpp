#include <CyTransport/Tls/TlsBackend.hpp>

#include "TlsContext.hpp"
#include "TlsCore.hpp"

#include <utility>

namespace cytransport::tls {

namespace {

/// The object handed to the application. It owns the core and shuts it down when destroyed.
class TlsBackendImpl final : public TlsBackend {
public:
    explicit TlsBackendImpl(std::shared_ptr<detail::TlsCore> core) : core_(std::move(core)) {}
    ~TlsBackendImpl() override { core_->shutdown(); }

    [[nodiscard]] std::string_view name() const noexcept override { return "tls-tcp"; }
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

    void shutdown() override { core_->shutdown(); }

private:
    const std::shared_ptr<detail::TlsCore> core_;
};

} // namespace

Result<std::shared_ptr<TlsBackend>> createTlsBackend(const TlsOptions &options) {
    Result<std::shared_ptr<detail::TlsContext>> context = detail::TlsContext::create(options.identity);
    if (!context) {
        return context.error();
    }
    auto core = std::make_shared<detail::TlsCore>(std::move(context).value(), options);
    if (Status started = core->start(); !started) {
        core->shutdown();
        return started.error();
    }
    return std::shared_ptr<TlsBackend>(std::make_shared<TlsBackendImpl>(std::move(core)));
}

} // namespace cytransport::tls
