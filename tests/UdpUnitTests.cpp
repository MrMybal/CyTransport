// Unit tests of the internals of CyTransport::Udp: known-answer tests of the cryptographic
// primitives (RFC 7748, RFC 8439, RFC 7693), round trips of the Noise IK handshake, the replay
// window, and the reliability layer driven over a lossy in-memory link. The sources under test are
// compiled into this executable, so the tests do not depend on symbols the library keeps private.

#include "TestSupport.hpp"

#include "../src/udp/Crypto.hpp"
#include "../src/udp/Noise.hpp"
#include "../src/udp/Transport.hpp"
#include "../src/udp/UdpWire.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace cytransport::udp::detail;

namespace {

std::vector<std::uint8_t> fromHex(std::string_view hex) {
    std::vector<std::uint8_t> out;
    const auto value = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        return c - 'A' + 10;
    };
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
        out.push_back(static_cast<std::uint8_t>((value(hex[i]) << 4) | value(hex[i + 1])));
    }
    return out;
}

template <std::size_t N>
std::array<std::uint8_t, N> arrayFromHex(std::string_view hex) {
    const std::vector<std::uint8_t> bytes = fromHex(hex);
    std::array<std::uint8_t, N> out{};
    for (std::size_t i = 0; i < N && i < bytes.size(); ++i) {
        out[i] = bytes[i];
    }
    return out;
}

template <class Container>
std::string toHex(const Container &bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    for (const std::uint8_t byte : bytes) {
        out.push_back(kDigits[byte >> 4]);
        out.push_back(kDigits[byte & 0x0F]);
    }
    return out;
}

std::span<const std::uint8_t> text(std::string_view value) {
    return {reinterpret_cast<const std::uint8_t *>(value.data()), value.size()};
}

} // namespace

CYT_TEST(x25519_matches_rfc7748) {
    // Section 5.2, first vector.
    const auto scalar = arrayFromHex<32>("a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4");
    const auto point = arrayFromHex<32>("e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c");
    crypto::Key out{};
    CYT_REQUIRE(crypto::x25519(out, scalar, point));
    CYT_CHECK(toHex(out) == "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552");

    // Section 6.1: key agreement between Alice and Bob.
    const auto alicePrivate =
        arrayFromHex<32>("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a");
    const auto bobPrivate =
        arrayFromHex<32>("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb");
    const crypto::Key alicePublic = crypto::x25519PublicKey(alicePrivate);
    const crypto::Key bobPublic = crypto::x25519PublicKey(bobPrivate);
    CYT_CHECK(toHex(alicePublic) == "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a");
    CYT_CHECK(toHex(bobPublic) == "de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f");
    crypto::Key aliceShared{};
    crypto::Key bobShared{};
    CYT_REQUIRE(crypto::x25519(aliceShared, alicePrivate, bobPublic));
    CYT_REQUIRE(crypto::x25519(bobShared, bobPrivate, alicePublic));
    CYT_CHECK(toHex(aliceShared) == "4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742");
    CYT_CHECK(aliceShared == bobShared);

    // A low-order point gives the all-zero output, which is refused.
    const crypto::Key zeroPoint{};
    CYT_CHECK(!crypto::x25519(out, scalar, zeroPoint));
}

CYT_TEST(chacha20_poly1305_matches_rfc8439) {
    // Section 2.8.2.
    const auto key = arrayFromHex<32>("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f");
    const auto nonce = arrayFromHex<12>("070000004041424344454647");
    const std::vector<std::uint8_t> aad = fromHex("50515253c0c1c2c3c4c5c6c7");
    const std::string_view plaintext =
        "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, "
        "sunscreen would be it.";
    std::vector<std::uint8_t> sealed(plaintext.size() + crypto::kTagSize);
    crypto::aeadSeal(key, nonce, aad, text(plaintext), sealed.data());
    const std::string sealedHex = toHex(sealed);
    CYT_CHECK(sealedHex.rfind("d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d6", 0) == 0);
    CYT_CHECK(sealedHex.substr(sealedHex.size() - 32) == "1ae10b594f09e26a7e902ecbd0600691");

    std::vector<std::uint8_t> opened(plaintext.size());
    CYT_REQUIRE(crypto::aeadOpen(key, nonce, aad, sealed, opened.data()));
    CYT_CHECK(std::string(opened.begin(), opened.end()) == plaintext);

    // Any modification of the ciphertext, the tag or the associated data is detected.
    for (const std::size_t index : {std::size_t{0}, sealed.size() / 2, sealed.size() - 1}) {
        std::vector<std::uint8_t> tampered = sealed;
        tampered[index] ^= 0x01;
        CYT_CHECK(!crypto::aeadOpen(key, nonce, aad, tampered, opened.data()));
    }
    std::vector<std::uint8_t> otherAad = aad;
    otherAad[0] ^= 0x80;
    CYT_CHECK(!crypto::aeadOpen(key, nonce, otherAad, sealed, opened.data()));

    // In-place operation, and the empty message.
    std::vector<std::uint8_t> inPlace(plaintext.begin(), plaintext.end());
    inPlace.resize(plaintext.size() + crypto::kTagSize);
    crypto::aeadSeal(key, nonce, aad, std::span<const std::uint8_t>(inPlace.data(), plaintext.size()),
                     inPlace.data());
    CYT_CHECK(inPlace == sealed);
    CYT_REQUIRE(crypto::aeadOpen(key, nonce, aad, inPlace, inPlace.data()));
    CYT_CHECK(std::string(inPlace.begin(), inPlace.begin() + static_cast<std::ptrdiff_t>(plaintext.size())) ==
              plaintext);
    std::array<std::uint8_t, crypto::kTagSize> emptySealed{};
    crypto::aeadSeal(key, nonce, {}, {}, emptySealed.data());
    CYT_CHECK(crypto::aeadOpen(key, nonce, {}, emptySealed, nullptr));
}

CYT_TEST(blake2s_matches_rfc7693) {
    CYT_CHECK(toHex(crypto::hash(text("abc"))) ==
              "508c5e8c327c14e2e1a72ba34eeb452f37458b209ed63a294d999b4c86675982");
    CYT_CHECK(toHex(crypto::hash({})) == "69217a3079908094e11121d042354a7c1f55b6482ca1a51e1b250dfd1ed0eef9");

    // Splitting the input anywhere gives the same digest, including across block boundaries.
    std::vector<std::uint8_t> data(1000);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::uint8_t>(i * 31 + 7);
    }
    const crypto::Hash whole = crypto::hash(data);
    for (const std::size_t split : {std::size_t{1}, std::size_t{63}, std::size_t{64}, std::size_t{65},
                                    std::size_t{128}, std::size_t{999}}) {
        const std::span<const std::uint8_t> all(data);
        CYT_CHECK(crypto::hash(all.first(split), all.subspan(split)) == whole);
    }

    // Keyed mode: the RFC 7693 appendix self-test computes over keyed and unkeyed digests; here the
    // key must change the output and different keys must disagree.
    const std::array<std::uint8_t, 32> keyA{1};
    const std::array<std::uint8_t, 32> keyB{2};
    CYT_CHECK(crypto::mac(keyA, text("message")) != crypto::mac(keyB, text("message")));
    CYT_CHECK(crypto::hmac(keyA, text("message")) != crypto::hmac(keyB, text("message")));
    crypto::Hash first{};
    crypto::Hash second{};
    crypto::Hash third{};
    crypto::hkdf(crypto::hash(text("chain")), text("ikm"), first, second, &third);
    CYT_CHECK(first != second);
    CYT_CHECK(second != third);
}

CYT_TEST(blake2s_keyed_matches_the_reference_test_vector) {
    // blake2s-kat.txt of the BLAKE2 reference implementation: key 00..1f, empty input.
    std::array<std::uint8_t, 32> key{};
    for (std::size_t i = 0; i < key.size(); ++i) {
        key[i] = static_cast<std::uint8_t>(i);
    }
    crypto::Blake2s keyed(32, key);
    crypto::Hash out{};
    keyed.finish(out.data());
    CYT_CHECK(toHex(out) == "48a8997da407876b3d79c0d92325ad3b89cbb754d86ab71aee047ad345fd2c49");

    // Same key, input 00..fe (255 bytes): the last entry of the file.
    std::vector<std::uint8_t> input(255);
    for (std::size_t i = 0; i < input.size(); ++i) {
        input[i] = static_cast<std::uint8_t>(i);
    }
    crypto::Blake2s keyedLong(32, key);
    keyedLong.update(input);
    keyedLong.finish(out.data());
    CYT_CHECK(toHex(out) == "3fb735061abc519dfe979e54c1ee5bfad0a9d858b3315bad34bde999efd724dd");
}

CYT_TEST(random_bytes_are_not_constant) {
    std::array<std::uint8_t, 32> a{};
    std::array<std::uint8_t, 32> b{};
    CYT_REQUIRE(crypto::randomBytes(a));
    CYT_REQUIRE(crypto::randomBytes(b));
    CYT_CHECK(a != b);
}

CYT_TEST(noise_ik_handshake_agrees_on_keys) {
    const noise::KeyPair initiator = noise::KeyPair::generate().value();
    const noise::KeyPair responder = noise::KeyPair::generate().value();

    noise::Initiator alice(initiator, responder.publicKey);
    std::vector<std::uint8_t> message1;
    CYT_REQUIRE(alice.writeMessage(text("hello payload"), message1));

    noise::Responder bob(responder);
    std::vector<std::uint8_t> payload1;
    CYT_REQUIRE(bob.readMessage(message1, payload1));
    CYT_CHECK(std::string(payload1.begin(), payload1.end()) == "hello payload");
    CYT_CHECK(bob.remoteStatic() == initiator.publicKey);

    std::vector<std::uint8_t> message2;
    CYT_REQUIRE(bob.writeMessage(text("welcome"), message2));
    std::vector<std::uint8_t> payload2;
    CYT_REQUIRE(alice.readMessage(message2, payload2));
    CYT_CHECK(std::string(payload2.begin(), payload2.end()) == "welcome");

    const noise::TransportKeys aliceKeys = alice.split();
    const noise::TransportKeys bobKeys = bob.split();
    CYT_CHECK(aliceKeys.send == bobKeys.receive);
    CYT_CHECK(aliceKeys.receive == bobKeys.send);
    CYT_CHECK(aliceKeys.send != aliceKeys.receive);
}

CYT_TEST(noise_ik_rejects_the_wrong_responder_and_tampering) {
    const noise::KeyPair initiator = noise::KeyPair::generate().value();
    const noise::KeyPair responder = noise::KeyPair::generate().value();
    const noise::KeyPair impostor = noise::KeyPair::generate().value();

    // A message for another responder cannot be read.
    noise::Initiator alice(initiator, responder.publicKey);
    std::vector<std::uint8_t> message1;
    CYT_REQUIRE(alice.writeMessage({}, message1));
    noise::Responder wrong(impostor);
    std::vector<std::uint8_t> payload;
    CYT_CHECK(!wrong.readMessage(message1, payload));

    // A modified message is refused.
    for (const std::size_t index : {std::size_t{0}, std::size_t{40}, message1.size() - 1}) {
        std::vector<std::uint8_t> tampered = message1;
        tampered[index] ^= 0x01;
        noise::Responder bob(responder);
        CYT_CHECK(!bob.readMessage(tampered, payload));
    }

    // A response from a responder that is not the pinned one is refused.
    noise::Initiator carol(initiator, impostor.publicKey);
    std::vector<std::uint8_t> toImpostor;
    CYT_REQUIRE(carol.writeMessage({}, toImpostor));
    noise::Responder fake(impostor);
    CYT_REQUIRE(fake.readMessage(toImpostor, payload));
    std::vector<std::uint8_t> fakeResponse;
    CYT_REQUIRE(fake.writeMessage({}, fakeResponse));
    CYT_CHECK(!alice.readMessage(fakeResponse, payload));
}

// ---------------------------------------------------------------------------------------------------
// Replay window and range sets
// ---------------------------------------------------------------------------------------------------

CYT_TEST(the_replay_window_accepts_each_packet_number_once) {
    ReplayWindow window;
    for (std::uint64_t n = 0; n <= 10; ++n) {
        CYT_CHECK(window.accept(n));
    }
    CYT_CHECK(!window.accept(5)); // a duplicate
    CYT_CHECK(window.accept(100));
    CYT_CHECK(window.accept(50)); // late but inside the window
    CYT_CHECK(!window.accept(50));
    CYT_CHECK(window.accept(100 + ReplayWindow::kBits + 10)); // a jump clears the window
    CYT_CHECK(!window.accept(100));                           // now too old
    CYT_CHECK(window.accept(100 + ReplayWindow::kBits + 9));
    CYT_CHECK(!window.accept(100 + ReplayWindow::kBits + 10));
}

CYT_TEST(range_sets_merge_and_split) {
    RangeSet set;
    set.add(10, 20);
    set.add(30, 40);
    set.add(20, 30); // bridges the two
    CYT_CHECK(set.front() == std::make_pair(std::uint64_t{10}, std::uint64_t{40}));
    CYT_CHECK(set.prefixEnd() == 0);
    set.add(0, 10);
    CYT_CHECK(set.prefixEnd() == 40);
    set.remove(5, 15);
    CYT_CHECK(set.front() == std::make_pair(std::uint64_t{0}, std::uint64_t{5}));
    set.remove(0, 5);
    CYT_CHECK(set.front() == std::make_pair(std::uint64_t{15}, std::uint64_t{40}));
    int ranges = 0;
    set.forEachOverlap(0, 100, [&](std::uint64_t, std::uint64_t) { ++ranges; });
    CYT_CHECK(ranges == 1);
    set.remove(0, 100);
    CYT_CHECK(set.empty());
}

// ---------------------------------------------------------------------------------------------------
// The reliability layer over a lossy in-memory link, in virtual time
// ---------------------------------------------------------------------------------------------------

namespace {

using cytransport::StreamPriority;
using cytransport::TransportError;

struct RecordingSink final : TransportSink {
    std::map<std::uint32_t, std::string> data;
    std::map<std::uint32_t, std::string> protocols;
    std::map<std::uint32_t, TransportError> ended;
    std::map<std::uint32_t, std::uint64_t> credits;
    std::vector<std::uint32_t> dataOrder;
    std::vector<std::string> datagrams;
    bool peerClosed = false;

    void streamOpened(std::uint32_t id, StreamPriority, std::string_view protocolId) override {
        protocols[id] = std::string(protocolId);
    }
    void streamData(std::uint32_t id, std::span<const std::uint8_t> bytes) override {
        data[id].append(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        dataOrder.push_back(id);
    }
    void streamEnded(std::uint32_t id, TransportError reason) override { ended[id] = reason; }
    void streamCredit(std::uint32_t id, std::uint64_t bytes) override { credits[id] += bytes; }
    void datagram(std::uint8_t, std::span<const std::uint8_t> payload) override {
        datagrams.emplace_back(reinterpret_cast<const char *>(payload.data()), payload.size());
    }
    void closed(CloseReason) override { peerClosed = true; }
    bool extension(FrameType, std::span<const std::uint8_t>) override { return true; }
};

TransportConfig configFor(bool initiator) {
    TransportConfig config;
    config.initiator = initiator;
    config.frameBudget = 1200;
    config.localStreamWindow = 1024 * 1024;
    return config;
}

/// Two transports joined by a link with a fixed one-way delay and deterministic random loss.
struct LossyLink {
    Clock::time_point now = Clock::now();
    Transport a{configFor(true), now};
    Transport b{configFor(false), now};
    RecordingSink sinkA;
    RecordingSink sinkB;
    double loss;
    Clock::duration delay;
    std::uint64_t rng = 0x1234;
    std::multimap<Clock::time_point, std::pair<bool, std::pair<std::uint64_t, std::vector<std::uint8_t>>>>
        wire;

    LossyLink(double lossRatio, Clock::duration oneWay) : loss(lossRatio), delay(oneWay) {}

    bool dropped() {
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        return static_cast<double>(rng >> 11) * (1.0 / 9007199254740992.0) < loss;
    }

    void put(bool toB, std::uint64_t number, const std::vector<std::uint8_t> &frames) {
        if (!dropped()) {
            wire.emplace(now + delay, std::make_pair(toB, std::make_pair(number, frames)));
        }
    }

    void step(Clock::duration dt = std::chrono::milliseconds{1}) {
        std::vector<std::uint8_t> frames;
        std::uint64_t number = 0;
        for (int i = 0; i < 256 && a.buildPacket(frames, number, now); ++i) {
            put(true, number, frames);
        }
        for (int i = 0; i < 256 && b.buildPacket(frames, number, now); ++i) {
            put(false, number, frames);
        }
        now += dt;
        while (!wire.empty() && wire.begin()->first <= now) {
            auto node = wire.extract(wire.begin());
            const bool toB = node.mapped().first;
            const auto &[packetNumber, payload] = node.mapped().second;
            Transport &receiver = toB ? b : a;
            CYT_REQUIRE(receiver.onPacket(packetNumber, payload, now, toB ? sinkB : sinkA));
            // As the backend does: a burst must not outgrow the acknowledgement bitmap.
            if (receiver.ackUrgent()) {
                receiver.buildAck(frames, number, now);
                put(!toB, number, frames);
            }
        }
        a.onTimeout(now);
        b.onTimeout(now);
    }

    template <class Predicate>
    bool runUntil(Predicate &&done, int maxSteps = 120000) {
        for (int i = 0; i < maxSteps && !done(); ++i) {
            step();
        }
        return done();
    }
};

std::vector<std::uint8_t> pattern(std::size_t size, std::uint8_t seed) {
    std::vector<std::uint8_t> bytes(size);
    for (std::size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<std::uint8_t>(i * 31 + seed);
    }
    return bytes;
}

} // namespace

CYT_TEST(transport_delivers_streams_intact_over_a_lossy_link) {
    LossyLink link(0.2, std::chrono::milliseconds{10});
    std::string expected;
    link.a.openStream(1, StreamPriority::Normal, "cytest/bulk/1.0");
    for (int i = 0; i < 30; ++i) {
        const std::vector<std::uint8_t> chunk = pattern(10 * 1024, static_cast<std::uint8_t>(i));
        expected.append(chunk.begin(), chunk.end());
        link.a.appendData(1, chunk);
    }
    link.a.finishStream(1);
    // The other direction, on a stream opened by the responder.
    link.b.openStream(2, StreamPriority::High, "cytest/reply/1.0");
    link.b.appendData(2, pattern(5000, 7));

    CYT_REQUIRE(
        link.runUntil([&] { return link.sinkB.ended.contains(1) && link.sinkA.data[2].size() == 5000; }));
    CYT_CHECK(link.sinkB.protocols[1] == "cytest/bulk/1.0");
    CYT_CHECK(link.sinkB.data[1] == expected); // every byte, in order, despite 20 % loss
    CYT_CHECK(link.sinkB.ended[1] == TransportError::None);
    CYT_CHECK(link.sinkA.protocols[2] == "cytest/reply/1.0");
    const std::vector<std::uint8_t> reply = pattern(5000, 7);
    CYT_CHECK(link.sinkA.data[2] == std::string(reply.begin(), reply.end()));

    const TransportStats stats = link.a.stats();
    CYT_CHECK(stats.packetsLost > 0);
    CYT_CHECK(stats.bytesRetransmitted > 0);
    CYT_CHECK(stats.haveRtt);
    CYT_CHECK(stats.srttMs >= 19.0 && stats.srttMs < 80.0); // 20 ms of round trip plus ack delays
    CYT_CHECK(stats.lossRatio > 0.05 && stats.lossRatio < 0.4);

    // Credits ride along with other packets; past an eighth of the window they get a packet of
    // their own. They travel reliably and add up.
    link.a.addCredit(2, 100000);
    link.a.addCredit(2, 50000);
    CYT_REQUIRE(link.runUntil([&] { return link.sinkB.credits[2] == 150000; }));
}

CYT_TEST(transport_serves_the_most_urgent_stream_first_and_resets) {
    LossyLink link(0.0, std::chrono::milliseconds{5});
    link.a.openStream(1, StreamPriority::Background, "cytest/bulk/1.0");
    link.a.appendData(1, pattern(200 * 1024, 1));
    link.a.openStream(3, StreamPriority::Realtime, "cytest/urgent/1.0");
    link.a.appendData(3, pattern(100, 2));

    CYT_REQUIRE(link.runUntil([&] { return link.sinkB.data[3].size() == 100; }));
    CYT_REQUIRE(!link.sinkB.dataOrder.empty());
    CYT_CHECK(link.sinkB.dataOrder.front() == 3); // queued last, sent first
    CYT_CHECK(link.sinkB.data[1].size() < 200 * 1024);

    link.a.resetStream(1, ResetCode::Aborted);
    CYT_REQUIRE(link.runUntil([&] { return link.sinkB.ended.contains(1); }));
    CYT_CHECK(link.sinkB.ended[1] == TransportError::StreamReset);
    const std::size_t before = link.sinkB.data[1].size();
    link.a.appendData(1, pattern(1000, 3)); // after the reset: dropped
    for (int i = 0; i < 100; ++i) {
        link.step();
    }
    CYT_CHECK(link.sinkB.data[1].size() == before);

    // A refused stream reports ProtocolNotSupported to its opener.
    link.a.openStream(5, StreamPriority::Normal, "cytest/unknown/1.0");
    link.a.appendData(5, pattern(10, 4));
    CYT_REQUIRE(link.runUntil([&] { return link.sinkB.protocols.contains(5); }));
    link.b.resetStream(5, ResetCode::ProtocolNotSupported);
    CYT_REQUIRE(link.runUntil([&] { return link.sinkA.ended.contains(5); }));
    CYT_CHECK(link.sinkA.ended[5] == TransportError::ProtocolNotSupported);
}

CYT_TEST(transport_never_retransmits_datagrams) {
    LossyLink link(0.5, std::chrono::milliseconds{5});
    std::vector<std::uint8_t> frames;
    std::uint64_t number = 0;
    for (int i = 0; i < 100; ++i) {
        const std::string payload = "datagram " + std::to_string(i);
        link.a.buildDatagram(1,
                             std::span<const std::uint8_t>(
                                 reinterpret_cast<const std::uint8_t *>(payload.data()), payload.size()),
                             frames, number, link.now);
        link.put(true, number, frames);
        link.step();
    }
    for (int i = 0; i < 2000; ++i) {
        link.step();
    }
    const std::size_t delivered = link.sinkB.datagrams.size();
    CYT_CHECK(delivered > 25 && delivered < 75); // about half, and each at most once
    CYT_CHECK(link.a.stats().bytesRetransmitted == 0);
    CYT_CHECK(link.a.stats().packetsLost > 0);
}

CYT_TEST(transport_accepts_streams_whose_first_frames_arrive_out_of_order) {
    LossyLink link(0.0, std::chrono::milliseconds{5});
    // Many background streams, then a realtime one: its frame, with the highest id, goes first.
    for (std::uint32_t i = 0; i < 1500; ++i) {
        link.a.openStream(1 + 2 * i, StreamPriority::Background, "cytest/bulk/1.0");
        link.a.appendData(1 + 2 * i, pattern(1, 1));
    }
    link.a.openStream(3001, StreamPriority::Realtime, "cytest/urgent/1.0");
    link.a.appendData(3001, pattern(10, 2));
    CYT_REQUIRE(link.runUntil([&] { return link.sinkB.protocols.size() == 1501; }));
    CYT_CHECK(link.sinkB.dataOrder.front() == 3001);
    CYT_CHECK(link.sinkB.data[1].size() == 1);
}

CYT_TEST(transport_refuses_a_peer_that_ignores_the_window) {
    // A frame far beyond what the receiving application consumed plus its window is a violation.
    const Clock::time_point now = Clock::now();
    TransportConfig config = configFor(false);
    config.localStreamWindow = 4096;
    Transport receiver(config, now);
    RecordingSink sink;
    std::vector<std::uint8_t> frame(kStreamFrameHeaderSize + 1);
    frame[0] = static_cast<std::uint8_t>(FrameType::Stream);
    putU32(frame.data() + 1, 1);
    putU64(frame.data() + 5, 4096 + 64ULL * 1024 * 1024 + 1000);
    putU16(frame.data() + 13, 1);
    CYT_CHECK(!receiver.onPacket(0, frame, now, sink));

    // Within the bound it is buffered.
    Transport other(config, now);
    putU64(frame.data() + 5, 1000);
    CYT_CHECK(other.onPacket(0, frame, now, sink));
}
