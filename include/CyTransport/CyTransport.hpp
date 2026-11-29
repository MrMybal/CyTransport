#pragma once

/// @file CyTransport.hpp
/// Umbrella header of the CyTransport contract.
///
/// CyTransport is the boundary between the CyLink libraries (CyPTchat, CyPSend, CyPVPN, CyRTC,
/// CyEIPBridge) and the network stacks that carry their traffic. A library is written against three
/// interfaces and runs unchanged on any backend:
///
///   ITransportBackend   one network stack: registers protocol handlers, listens, connects
///     IPeerSession      one authenticated connection to a peer: streams, datagrams, metrics
///       IStream         one reliable ordered byte stream, with backpressure
///
/// Rules that hold for every backend
/// ---------------------------------
/// Errors      No interface reports failure through an exception. Synchronous operations return a
///             Result; asynchronous outcomes reach a callback.
///
/// Threads     Every method of the three interfaces is thread-safe. Callbacks run on backend threads,
///             never re-entrantly from inside a call made by the application, and are serialized per
///             session. Callbacks must not block and must not throw.
///
/// Lifetime    Sessions and streams are std::shared_ptr. The backend keeps them alive while they are
///             connected or open; a handle kept beyond that stays valid and its methods fail with an
///             error code. Callbacks should capture std::weak_ptr. After
///             ITransportBackend::shutdown() returns on an application thread, no callback runs.
///
/// Memory      Payloads cross the interface as std::span<const std::uint8_t>: no allocation is
///             imposed on the caller, and the single copy is the one into the backend's send buffer.

#include <CyTransport/Bytes.hpp>
#include <CyTransport/IPeerSession.hpp>
#include <CyTransport/IStream.hpp>
#include <CyTransport/ITransportBackend.hpp>
#include <CyTransport/NetworkSim.hpp>
#include <CyTransport/Result.hpp>
#include <CyTransport/Types.hpp>
#include <CyTransport/Version.hpp>
