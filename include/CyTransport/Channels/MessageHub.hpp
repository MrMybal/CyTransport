#pragma once

/// @file MessageHub.hpp
/// CyTransport::Channels: message channels with the delivery guarantees game and real-time
/// protocols use, built on the transport contract alone. They work on every backend (Loopback, Udp,
/// Tls) and do not change their wire format.
///
///   Unreliable           a datagram: may be lost, duplicated or reordered; never delayed
///   UnreliableSequenced  a datagram, but one older than the newest received is dropped: the latest
///                        state wins (positions, inputs, snapshots)
///   ReliableOrdered      every message, in the order sent, on one stream per channel (chat, RPC,
///                        game events that must apply in order)
///   ReliableUnordered    every message, delivered as soon as it is complete, each on a stream of
///                        its own: a lost packet delays only its own message (asset chunks,
///                        independent notifications)
///
/// A hub serves every session of one backend. Both peers must declare the same channels: the
/// channel number is the datagram channel for unreliable modes, and is part of the stream protocol
/// id ("<prefix>/<channel>/1") for reliable ones.

#include <CyTransport/Channels/Export.hpp>
#include <CyTransport/ITransportBackend.hpp>
#include <CyTransport/Result.hpp>
#include <CyTransport/Types.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace cytransport::channels {

enum class Delivery : std::uint8_t {
    Unreliable,
    UnreliableSequenced,
    ReliableOrdered,
    ReliableUnordered,
};

[[nodiscard]] constexpr bool isReliable(Delivery delivery) noexcept {
    return delivery == Delivery::ReliableOrdered || delivery == Delivery::ReliableUnordered;
}

struct ChannelConfig {
    std::uint8_t id{0};
    Delivery delivery{Delivery::ReliableOrdered};
    /// Scheduling class of the streams of a reliable channel.
    StreamPriority priority{StreamPriority::Normal};
};

struct MessageHubOptions {
    std::vector<ChannelConfig> channels;

    /// First part of the stream protocol ids of the reliable channels. Two hubs on one backend need
    /// different prefixes.
    std::string protocolPrefix{"cytransport.msg"};

    /// Largest message of a reliable channel, in bytes. A longer one is refused by send() and, from
    /// a peer, aborts its stream.
    std::size_t maxMessageSize{16 * 1024 * 1024};
};

/// Receives the messages of every channel. Runs on a backend thread, with the rules of the
/// transport callbacks: it must not block and must not throw; `message` is valid until it returns.
using MessageHandler = std::function<void(const std::shared_ptr<IPeerSession> &session, std::uint8_t channel,
                                          std::span<const std::uint8_t> message)>;

/// A reliable ordered channel accepts messages again after send() returned BufferFull. Runs on a
/// backend thread.
using WritableHandler =
    std::function<void(const std::shared_ptr<IPeerSession> &session, std::uint8_t channel)>;

/// The channels of one backend. Thread-safe: send() may be called from any thread, including from a
/// handler.
class CYTRANSPORT_CHANNELS_API MessageHub {
public:
    /// Registers the channels on `backend`: the protocol handlers of the reliable channels, and an
    /// observer that attaches every session opened from now on.
    ///
    /// @return the hub, or InvalidArgument when a channel number is repeated, the prefix does not
    ///         make valid protocol ids or a handler is empty, or AlreadyExists when the backend
    ///         already has a handler for one of the protocol ids, or ShuttingDown.
    [[nodiscard]] static Result<std::shared_ptr<MessageHub>>
    create(const std::shared_ptr<ITransportBackend> &backend, MessageHubOptions options,
           MessageHandler onMessage, WritableHandler onWritable = {});

    virtual ~MessageHub() = default;
    MessageHub(const MessageHub &) = delete;
    MessageHub &operator=(const MessageHub &) = delete;

    /// Attaches a session opened before the hub was created. Sessions opened later are attached
    /// automatically. Idempotent.
    /// @return success, or Disconnected when the session is closed.
    virtual Status attach(const std::shared_ptr<IPeerSession> &session) = 0;

    /// Sends one message. Unreliable modes: success means handed to the link (see sendDatagram).
    /// ReliableOrdered: BufferFull while the channel's stream is full, then WritableHandler fires.
    /// ReliableUnordered: always accepted while the session is up.
    ///
    /// @return success, or InvalidArgument for an unknown channel, MessageTooLarge, NotSupported
    ///         (no datagrams on this session), Disconnected, BufferFull, ShuttingDown.
    virtual Status send(const std::shared_ptr<IPeerSession> &session, std::uint8_t channel,
                        std::span<const std::uint8_t> message) = 0;

    /// Largest message `channel` carries on `session`; 0 for an unknown channel or a closed session.
    [[nodiscard]] virtual std::size_t maxMessageSize(const std::shared_ptr<IPeerSession> &session,
                                                     std::uint8_t channel) const = 0;

    /// Unregisters the protocol handlers and the datagram handlers, closes the hub's streams and
    /// releases the handlers. Idempotent; also done by the destructor.
    virtual void close() = 0;

protected:
    MessageHub() = default;
};

} // namespace cytransport::channels
