---
id: quickstart
title: Connect two peers
description: Register a protocol, open a stream and exchange datagrams.
section: Start here
order: 20
revision: 2
parent: overview
previous: build#build
next: contract
---

## Run a complete example {#example}

Exchange one reliable stream message and one datagram between two in-memory peers, without certificates or sockets. This uses the existing complete Loopback example, not a new application.

```callout
{"type":"note","title":"Before you start","body":"Have a C++20 compiler and CMake 3.24+ available, and open a terminal at the source root. TLS remains disabled for this tutorial. See [requirements](doc:build#requirements) if this is your first build."}
```

```steps
{"items":[{"title":"Configure","body":"Run `cmake --preset dev`.","result":"CMake creates `build/dev` with tests and examples enabled.","troubleshooting":"Check the CMake and compiler versions; this configuration does not require OpenSSL."},{"title":"Build and run the suites","body":"Run `cmake --build --preset dev`, then `ctest --preset dev`.","result":"The Contract and Loopback CTest suites finish successfully; the demonstration executable is built.","troubleshooting":"Read the first failed command. Use the same preset and build configuration for configure, build and test."},{"title":"Run the echo demonstration","body":"With a single-configuration generator run `./build/dev/bin/CyTransportLoopbackDemo`. With Visual Studio Debug run `./build/dev/bin/Debug/CyTransportLoopbackDemo.exe`.","result":"The terminal shows a stream echo and a datagram echo, then the program exits.","troubleshooting":"Check the executable path and selected configuration. The source is [examples/loopback_demo.cpp](https://github.com/MrMybal/CyTransport/blob/main/examples/loopback_demo.cpp)."}]}
```

The application wiring below explains the same public calls. It is an integration sketch: the application supplies `backend`, `remoteId` and `voiceFrame`. For a complete program, use the example above.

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


Register the receiving protocol before opening its streams. Keep captured state alive until shutdown returns, and use weak captures for callback owners. Continue with the [callback and lifetime rules](doc:contract#lifetime).
