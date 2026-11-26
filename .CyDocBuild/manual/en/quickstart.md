---
id: quickstart
title: Connect two peers
description: Register a protocol, open a stream and exchange datagrams.
section: Manual
order: 20
revision: 1
parent: overview
---

## Application wiring {#wiring}

A library receives an `ITransportBackend` from the application and never learns which one it is.

```cpp
#include <CyTransport/CyTransport.hpp>

using namespace cytransport;

// Accepting side: one handler per protocol id.
backend->registerProtocolHandler("cyptchat/1.0",
    [](const std::shared_ptr<IPeerSession> &session, const std::shared_ptr<IStream> &stream) {
        StreamCallbacks callbacks;
        callbacks.onData = [](std::span<const std::uint8_t> data) { /* parse; copy what must outlive the call */ };
        callbacks.onClosed = [](TransportError reason) { /* always the last callback */ };
        stream->setCallbacks(std::move(callbacks));
    });
backend->listen();

// Connecting side.
ConnectOptions options;
options.peer = remoteId;                  // identity the peer must prove
options.address = "203.0.113.7:4433";     // backend-specific; unused by backends that find peers by id
backend->connect(options, [](Result<std::shared_ptr<IPeerSession>> result) {
    if (!result) {
        return;                           // result.error(): PeerUnreachable, Timeout, AuthenticationFailed...
    }
    const std::shared_ptr<IPeerSession> &session = *result;

    // Reliable, ordered stream.
    Result<std::shared_ptr<IStream>> stream = session->openStream("cyptchat/1.0", StreamPriority::Normal);
    if (stream && !(*stream)->send(asBytes("hello"))) {
        // BufferFull: keep the data and retry from onWritable
    }

    // Unreliable real-time datagram, on a channel number the two sides agreed on.
    const std::uint8_t voiceChannel = 1;
    if (voiceFrame.size() <= session->maxDatagramSize()) {
        session->sendDatagram(voiceChannel, voiceFrame);
    }

    // Link quality.
    const LinkMetrics metrics = session->metrics(); // mode, rttMs, jitterMs, packetLossRatio, ...
});
```

`examples/loopback_demo.cpp` is a complete program built on the same calls.

## Run a complete example {#example}

The snippet above assumes that the application supplies `backend`, `remoteId`, and `voiceFrame`;
it illustrates integration calls rather than a complete program. The full
[loopback demo](https://github.com/MrMybal/CyTransport/blob/main/examples/loopback_demo.cpp)
creates two backends, registers an echo protocol, sends a stream and datagram, and shuts down.
Build it using the [development preset](doc:build#build).

Register the receiving protocol before opening its streams. Keep application state alive until
shutdown returns, and use weak captures for callback owners. See the
[callback and lifetime rules](doc:contract#lifetime) before adapting the example.
