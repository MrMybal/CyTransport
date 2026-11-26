#pragma once

/// Helpers shared by the backend tests: they record what the callbacks of the contract receive, for
/// the test thread to wait on.

#include "TestSupport.hpp"

#include <CyTransport/CyTransport.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>

namespace cytest {

/// Reports the outcome of a connect() attempt, waiting for the callback when one is due.
inline cytransport::Result<std::shared_ptr<cytransport::IPeerSession>>
connectAndWait(cytransport::ITransportBackend &from, const cytransport::ConnectOptions &options,
               std::chrono::milliseconds wait = std::chrono::seconds{20}) {
    using namespace cytransport;
    struct State {
        Monitor monitor;
        bool done = false;
        std::shared_ptr<IPeerSession> session;
        TransportError error = TransportError::None;
    };
    // Shared with the callback, so that a timeout here cannot leave it with dangling references.
    const auto state = std::make_shared<State>();
    const Status started = from.connect(options, [state](Result<std::shared_ptr<IPeerSession>> result) {
        state->monitor.update([&] {
            state->done = true;
            if (result) {
                state->session = std::move(result).value();
            } else {
                state->error = result.error();
            }
        });
    });
    if (!started) {
        return started.error();
    }
    if (!state->monitor.waitFor([&] { return state->done; }, wait)) {
        return TransportError::Timeout;
    }
    return state->monitor.read([&]() -> Result<std::shared_ptr<IPeerSession>> {
        if (state->session) {
            return state->session;
        }
        return state->error;
    });
}

inline cytransport::Result<std::shared_ptr<cytransport::IPeerSession>>
connectAndWait(cytransport::ITransportBackend &from, const cytransport::PeerId &to) {
    cytransport::ConnectOptions options;
    options.peer = to;
    return connectAndWait(from, options);
}

/// Records what a stream's callbacks receive.
class StreamProbe {
public:
    cytransport::StreamCallbacks callbacks() {
        cytransport::StreamCallbacks handlers;
        handlers.onData = [this](std::span<const std::uint8_t> data) {
            monitor_.update([&] { received_.append(cytransport::asStringView(data)); });
        };
        handlers.onWritable = [this] { monitor_.update([&] { ++writableCount_; }); };
        handlers.onClosed = [this](cytransport::TransportError reason) {
            monitor_.update([&] {
                ++closedCount_;
                closeReason_ = reason;
            });
        };
        return handlers;
    }

    [[nodiscard]] bool waitReceived(std::size_t size) {
        return monitor_.waitFor([&] { return received_.size() >= size; });
    }
    [[nodiscard]] bool waitWritable(int count) {
        return monitor_.waitFor([&] { return writableCount_ >= count; });
    }
    [[nodiscard]] bool waitClosed() {
        return monitor_.waitFor([&] { return closedCount_ > 0; });
    }

    [[nodiscard]] std::string received() {
        return monitor_.read([&] { return received_; });
    }
    [[nodiscard]] int writableCount() {
        return monitor_.read([&] { return writableCount_; });
    }
    [[nodiscard]] int closedCount() {
        return monitor_.read([&] { return closedCount_; });
    }
    [[nodiscard]] cytransport::TransportError closeReason() {
        return monitor_.read([&] { return closeReason_; });
    }

private:
    Monitor monitor_;
    std::string received_;
    int writableCount_ = 0;
    int closedCount_ = 0;
    cytransport::TransportError closeReason_ = cytransport::TransportError::None;
};

/// Holds the stream a protocol handler accepted, for the test thread to pick up.
class Accepted {
public:
    void set(const std::shared_ptr<cytransport::IStream> &stream) {
        monitor_.update([&] { stream_ = stream; });
    }
    [[nodiscard]] bool wait() {
        return monitor_.waitFor([&] { return stream_ != nullptr; });
    }
    [[nodiscard]] std::shared_ptr<cytransport::IStream> get() {
        return monitor_.read([&] { return stream_; });
    }

private:
    Monitor monitor_;
    std::shared_ptr<cytransport::IStream> stream_;
};

/// Counts session events.
class SessionRecorder final : public cytransport::ISessionObserver {
public:
    void onSessionOpened(const std::shared_ptr<cytransport::IPeerSession> & /*session*/) override {
        monitor_.update([&] { ++opened_; });
    }
    void onSessionClosed(const std::shared_ptr<cytransport::IPeerSession> & /*session*/,
                         cytransport::TransportError reason) override {
        monitor_.update([&] {
            ++closed_;
            closeReason_ = reason;
        });
    }

    [[nodiscard]] bool waitOpened(int count) {
        return monitor_.waitFor([&] { return opened_ >= count; });
    }
    [[nodiscard]] bool waitClosed(int count) {
        return monitor_.waitFor([&] { return closed_ >= count; });
    }
    [[nodiscard]] int opened() {
        return monitor_.read([&] { return opened_; });
    }
    [[nodiscard]] int closed() {
        return monitor_.read([&] { return closed_; });
    }
    [[nodiscard]] cytransport::TransportError closeReason() {
        return monitor_.read([&] { return closeReason_; });
    }

private:
    Monitor monitor_;
    int opened_ = 0;
    int closed_ = 0;
    cytransport::TransportError closeReason_ = cytransport::TransportError::None;
};

} // namespace cytest
