#include <CyTransport/Channels/MessageHub.hpp>
#include "../common/Insight.hpp"

#include <array>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

namespace cytransport::channels {

namespace {

/// Reliable messages are framed on their stream: length (4, big-endian), then the bytes.
constexpr std::size_t kLengthSize = 4;
/// Sequenced datagrams start with a 16-bit sequence number (big-endian).
constexpr std::size_t kSequenceSize = 2;

void putLength(std::uint8_t *out, std::uint32_t value) noexcept {
    out[0] = static_cast<std::uint8_t>(value >> 24);
    out[1] = static_cast<std::uint8_t>(value >> 16);
    out[2] = static_cast<std::uint8_t>(value >> 8);
    out[3] = static_cast<std::uint8_t>(value);
}

std::uint32_t getLength(const std::uint8_t *in) noexcept {
    return (static_cast<std::uint32_t>(in[0]) << 24) | (static_cast<std::uint32_t>(in[1]) << 16) |
           (static_cast<std::uint32_t>(in[2]) << 8) | static_cast<std::uint32_t>(in[3]);
}

/// True when `sequence` is newer than `last`, with wrap-around (RFC 1982 serial arithmetic).
bool newer(std::uint16_t sequence, std::uint16_t last) noexcept {
    const auto distance = static_cast<std::uint16_t>(sequence - last);
    return distance != 0 && distance < 0x8000U;
}

class HubImpl final : public MessageHub,
                      public ISessionObserver,
                      public std::enable_shared_from_this<HubImpl> {
public:
    HubImpl(const std::shared_ptr<ITransportBackend> &backend, MessageHubOptions options,
            MessageHandler onMessage, WritableHandler onWritable)
        : backend_(backend), options_(std::move(options)),
          onMessage_(std::make_shared<const MessageHandler>(std::move(onMessage))),
          onWritable_(onWritable ? std::make_shared<const WritableHandler>(std::move(onWritable)) : nullptr) {
        for (const ChannelConfig &channel : options_.channels) {
            configs_[channel.id] = channel;
        }
    }

    ~HubImpl() override { close(); }

    /// Registers the protocol handlers and the observer. Undoes what it did on failure.
    Status registerAll(ITransportBackend &backend) {
        for (const ChannelConfig &channel : options_.channels) {
            if (!isReliable(channel.delivery)) {
                continue;
            }
            const std::string protocol = protocolFor(channel.id);
            const Status registered = backend.registerProtocolHandler(
                protocol,
                [weak = weak_from_this(), id = channel.id](const std::shared_ptr<IPeerSession> &session,
                                                           const std::shared_ptr<IStream> &stream) {
                    if (const std::shared_ptr<HubImpl> self = weak.lock()) {
                        self->acceptStream(session, stream, id);
                    } else {
                        stream->abort();
                    }
                });
            if (!registered) {
                for (const std::string &done : registered_) {
                    backend.unregisterProtocolHandler(done);
                }
                registered_.clear();
                return registered;
            }
            registered_.push_back(protocol);
        }
        backend.addSessionObserver(std::weak_ptr<ISessionObserver>(shared_from_this()));
        return {};
    }

    [[nodiscard]] std::string protocolFor(std::uint8_t id) const {
        return options_.protocolPrefix + "/" + std::to_string(id) + "/1";
    }

    // --- MessageHub ------------------------------------------------------------------------------

    Status attach(const std::shared_ptr<IPeerSession> &session) override {
        if (!session) {
            return TransportError::InvalidArgument;
        }
        if (!session->isConnected()) {
            return TransportError::Disconnected;
        }
        {
            std::lock_guard lock(mutex_);
            if (closed_) {
                return TransportError::ShuttingDown;
            }
            if (const auto it = peers_.find(session.get());
                it != peers_.end() && !it->second.session.expired()) {
                return {};
            }
            peers_[session.get()] = Peer{session};
        }
        for (const ChannelConfig &channel : options_.channels) {
            if (isReliable(channel.delivery)) {
                continue;
            }
            session->setDatagramHandler(
                channel.id, [weak = weak_from_this(), weakSession = std::weak_ptr<IPeerSession>(session),
                             id = channel.id](std::uint8_t, std::span<const std::uint8_t> payload) {
                    const std::shared_ptr<HubImpl> self = weak.lock();
                    const std::shared_ptr<IPeerSession> peer = weakSession.lock();
                    if (self && peer) {
                        self->onDatagram(peer, id, payload);
                    }
                });
        }
        return {};
    }

    Status send(const std::shared_ptr<IPeerSession> &session, std::uint8_t channel,
                std::span<const std::uint8_t> message) override {
        CYT_INSIGHT_SCOPE("Channels/Send");
        const std::optional<ChannelConfig> &config = configs_[channel];
        if (!session || !config) {
            return TransportError::InvalidArgument;
        }
        if (Status attached = attach(session); !attached) {
            return attached;
        }
        switch (config->delivery) {
        case Delivery::Unreliable:
            return session->sendDatagram(channel, message);
        case Delivery::UnreliableSequenced:
            return sendSequenced(session, channel, message);
        case Delivery::ReliableOrdered:
        case Delivery::ReliableUnordered:
            return sendReliable(session, *config, message);
        }
        return TransportError::InvalidArgument;
    }

    [[nodiscard]] std::size_t maxMessageSize(const std::shared_ptr<IPeerSession> &session,
                                             std::uint8_t channel) const override {
        const std::optional<ChannelConfig> &config = configs_[channel];
        if (!session || !config || !session->isConnected()) {
            return 0;
        }
        switch (config->delivery) {
        case Delivery::Unreliable:
            return session->maxDatagramSize();
        case Delivery::UnreliableSequenced: {
            const std::size_t limit = session->maxDatagramSize();
            return limit > kSequenceSize ? limit - kSequenceSize : 0;
        }
        default:
            return options_.maxMessageSize;
        }
    }

    void close() override {
        std::vector<std::string> registered;
        std::unordered_map<const IPeerSession *, Peer> peers;
        std::shared_ptr<const MessageHandler> onMessage;
        std::shared_ptr<const WritableHandler> onWritable;
        {
            std::lock_guard lock(mutex_);
            if (closed_) {
                return;
            }
            closed_ = true;
            registered.swap(registered_);
            peers.swap(peers_);
            onMessage = std::move(onMessage_);
            onWritable = std::move(onWritable_);
        }
        if (const std::shared_ptr<ITransportBackend> backend = backend_.lock()) {
            for (const std::string &protocol : registered) {
                backend->unregisterProtocolHandler(protocol);
            }
        }
        for (auto &entry : peers) {
            const std::shared_ptr<IPeerSession> session = entry.second.session.lock();
            for (const ChannelConfig &channel : options_.channels) {
                if (!isReliable(channel.delivery) && session) {
                    session->setDatagramHandler(channel.id, nullptr);
                }
            }
            for (const std::shared_ptr<IStream> &stream : entry.second.ordered) {
                if (stream) {
                    stream->close();
                }
            }
        }
    }

    // --- ISessionObserver ------------------------------------------------------------------------

    void onSessionOpened(const std::shared_ptr<IPeerSession> &session) override { (void)attach(session); }

    void onSessionClosed(const std::shared_ptr<IPeerSession> &session, TransportError /*reason*/) override {
        Peer released; // its streams are released outside the lock
        std::lock_guard lock(mutex_);
        if (const auto it = peers_.find(session.get()); it != peers_.end()) {
            released = std::move(it->second);
            peers_.erase(it);
        }
    }

private:
    struct Peer {
        std::weak_ptr<IPeerSession> session;
        std::array<std::shared_ptr<IStream>, 256> ordered{}; // the outgoing stream of each ordered channel
        std::array<std::uint16_t, 256> nextSequence{};
        std::array<std::uint16_t, 256> lastSequence{};
        std::array<bool, 256> haveSequence{};
    };

    /// Reassembles the framed messages of one incoming stream.
    struct Reader {
        std::vector<std::uint8_t> buffer;
        std::size_t head{0};
    };

    void deliver(const std::shared_ptr<IPeerSession> &session, std::uint8_t channel,
                 std::span<const std::uint8_t> message) {
        CYT_INSIGHT_SCOPE("Channels/Deliver");
        std::shared_ptr<const MessageHandler> handler;
        {
            std::lock_guard lock(mutex_);
            handler = onMessage_;
        }
        if (handler && *handler) {
            (*handler)(session, channel, message);
        }
    }

    void onDatagram(const std::shared_ptr<IPeerSession> &session, std::uint8_t channel,
                    std::span<const std::uint8_t> payload) {
        const std::optional<ChannelConfig> &config = configs_[channel];
        if (!config) {
            return;
        }
        if (config->delivery == Delivery::UnreliableSequenced) {
            if (payload.size() < kSequenceSize) {
                return;
            }
            const auto sequence = static_cast<std::uint16_t>((static_cast<unsigned>(payload[0]) << 8) |
                                                             static_cast<unsigned>(payload[1]));
            {
                std::lock_guard lock(mutex_);
                const auto it = peers_.find(session.get());
                if (it == peers_.end()) {
                    return;
                }
                Peer &peer = it->second;
                if (peer.haveSequence[channel] && !newer(sequence, peer.lastSequence[channel])) {
                    return; // older than what the application already has: the latest state wins
                }
                peer.haveSequence[channel] = true;
                peer.lastSequence[channel] = sequence;
            }
            deliver(session, channel, payload.subspan(kSequenceSize));
            return;
        }
        deliver(session, channel, payload);
    }

    Status sendSequenced(const std::shared_ptr<IPeerSession> &session, std::uint8_t channel,
                         std::span<const std::uint8_t> message) {
        const std::size_t limit = session->maxDatagramSize();
        if (limit == 0) {
            return TransportError::NotSupported;
        }
        if (message.size() + kSequenceSize > limit) {
            return TransportError::MessageTooLarge;
        }
        std::vector<std::uint8_t> datagram(kSequenceSize + message.size());
        {
            std::lock_guard lock(mutex_);
            const auto it = peers_.find(session.get());
            if (it == peers_.end()) {
                return TransportError::Disconnected;
            }
            const std::uint16_t sequence = it->second.nextSequence[channel]++;
            datagram[0] = static_cast<std::uint8_t>(sequence >> 8);
            datagram[1] = static_cast<std::uint8_t>(sequence);
        }
        if (!message.empty()) {
            std::memcpy(datagram.data() + kSequenceSize, message.data(), message.size());
        }
        return session->sendDatagram(channel, datagram);
    }

    Status sendReliable(const std::shared_ptr<IPeerSession> &session, const ChannelConfig &config,
                        std::span<const std::uint8_t> message) {
        if (message.size() > options_.maxMessageSize || message.size() > 0xFFFFFFFFU) {
            return TransportError::MessageTooLarge;
        }
        // One send() per message: sends are all-or-nothing, so a frame is never cut by BufferFull.
        std::vector<std::uint8_t> frame(kLengthSize + message.size());
        putLength(frame.data(), static_cast<std::uint32_t>(message.size()));
        if (!message.empty()) {
            std::memcpy(frame.data() + kLengthSize, message.data(), message.size());
        }
        if (config.delivery == Delivery::ReliableUnordered) {
            // A stream per message: messages do not wait for each other's retransmissions.
            Result<std::shared_ptr<IStream>> stream =
                session->openStream(protocolFor(config.id), config.priority);
            if (!stream) {
                return stream.error();
            }
            const Status sent = (*stream)->send(frame);
            (*stream)->close(); // delivers what was accepted, then ends the stream
            return sent;
        }
        for (int attempt = 0; attempt < 2; ++attempt) {
            std::shared_ptr<IStream> stream;
            {
                std::lock_guard lock(mutex_);
                if (closed_) {
                    return TransportError::ShuttingDown;
                }
                const auto it = peers_.find(session.get());
                if (it == peers_.end()) {
                    return TransportError::Disconnected;
                }
                std::shared_ptr<IStream> &slot = it->second.ordered[config.id];
                if (!slot || !slot->isOpen()) {
                    Result<std::shared_ptr<IStream>> opened =
                        session->openStream(protocolFor(config.id), config.priority);
                    if (!opened) {
                        return opened.error();
                    }
                    StreamCallbacks callbacks;
                    callbacks.onWritable = [weak = weak_from_this(),
                                            weakSession = std::weak_ptr<IPeerSession>(session),
                                            id = config.id] {
                        const std::shared_ptr<HubImpl> self = weak.lock();
                        const std::shared_ptr<IPeerSession> peer = weakSession.lock();
                        if (self && peer) {
                            self->writable(peer, id);
                        }
                    };
                    (*opened)->setCallbacks(std::move(callbacks));
                    slot = std::move(opened).value();
                }
                stream = slot;
            }
            const Status sent = stream->send(frame);
            if (sent.error() != TransportError::StreamClosed) {
                return sent;
            }
            // The stream ended under us (the peer refused or reset it): one more try on a new one.
        }
        return TransportError::StreamClosed;
    }

    void writable(const std::shared_ptr<IPeerSession> &session, std::uint8_t channel) {
        std::shared_ptr<const WritableHandler> handler;
        {
            std::lock_guard lock(mutex_);
            handler = onWritable_;
        }
        if (handler && *handler) {
            (*handler)(session, channel);
        }
    }

    void acceptStream(const std::shared_ptr<IPeerSession> &session, const std::shared_ptr<IStream> &stream,
                      std::uint8_t channel) {
        {
            std::lock_guard lock(mutex_);
            if (closed_) {
                stream->abort();
                return;
            }
        }
        (void)attach(session);
        auto reader = std::make_shared<Reader>();
        StreamCallbacks callbacks;
        callbacks.onData = [weak = weak_from_this(), weakSession = std::weak_ptr<IPeerSession>(session),
                            weakStream = std::weak_ptr<IStream>(stream), reader, channel,
                            maxSize = options_.maxMessageSize](std::span<const std::uint8_t> data) {
            const std::shared_ptr<HubImpl> self = weak.lock();
            const std::shared_ptr<IPeerSession> peer = weakSession.lock();
            if (!self || !peer) {
                return;
            }
            reader->buffer.insert(reader->buffer.end(), data.begin(), data.end());
            for (;;) {
                const std::size_t available = reader->buffer.size() - reader->head;
                if (available < kLengthSize) {
                    break;
                }
                const std::uint32_t length = getLength(reader->buffer.data() + reader->head);
                if (length > maxSize) {
                    if (const std::shared_ptr<IStream> self2 = weakStream.lock()) {
                        self2->abort(); // the peer breaks the limit: drop its stream
                    }
                    reader->buffer.clear();
                    reader->head = 0;
                    return;
                }
                if (available < kLengthSize + length) {
                    break;
                }
                self->deliver(peer, channel,
                              std::span<const std::uint8_t>(
                                  reader->buffer.data() + reader->head + kLengthSize, length));
                reader->head += kLengthSize + length;
            }
            // Keep only the incomplete tail.
            if (reader->head > 0) {
                reader->buffer.erase(reader->buffer.begin(),
                                     reader->buffer.begin() + static_cast<std::ptrdiff_t>(reader->head));
                reader->head = 0;
            }
        };
        stream->setCallbacks(std::move(callbacks));
    }

    const std::weak_ptr<ITransportBackend> backend_;
    const MessageHubOptions options_;
    std::array<std::optional<ChannelConfig>, 256> configs_{};

    mutable std::mutex mutex_;
    bool closed_{false};
    std::shared_ptr<const MessageHandler> onMessage_;
    std::shared_ptr<const WritableHandler> onWritable_;
    std::vector<std::string> registered_;
    std::unordered_map<const IPeerSession *, Peer> peers_;
};

} // namespace

Result<std::shared_ptr<MessageHub>> MessageHub::create(const std::shared_ptr<ITransportBackend> &backend,
                                                       MessageHubOptions options, MessageHandler onMessage,
                                                       WritableHandler onWritable) {
    if (!backend || !onMessage) {
        return TransportError::InvalidArgument;
    }
    std::array<bool, 256> seen{};
    for (const ChannelConfig &channel : options.channels) {
        if (seen[channel.id] ||
            static_cast<std::uint8_t>(channel.delivery) >
                static_cast<std::uint8_t>(Delivery::ReliableUnordered) ||
            static_cast<std::uint8_t>(channel.priority) >
                static_cast<std::uint8_t>(StreamPriority::Background)) {
            return TransportError::InvalidArgument;
        }
        seen[channel.id] = true;
    }
    if (!isValidProtocolId(options.protocolPrefix + "/255/1") || options.maxMessageSize == 0) {
        return TransportError::InvalidArgument;
    }
    auto hub =
        std::make_shared<HubImpl>(backend, std::move(options), std::move(onMessage), std::move(onWritable));
    if (Status registered = hub->registerAll(*backend); !registered) {
        return registered.error();
    }
    return std::shared_ptr<MessageHub>(std::move(hub));
}

} // namespace cytransport::channels
