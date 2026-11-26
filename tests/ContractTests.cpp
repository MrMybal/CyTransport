// Tests of the header-only contract: value types, Result and byte views. No backend involved.

#include "TestSupport.hpp"

#include <CyTransport/CyTransport.hpp>

#include <array>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

using namespace cytransport;

namespace {

constexpr std::string_view kHex = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";

// The value types are usable in constant expressions.
static_assert(PeerId{}.isNull());
static_assert(PeerId::fromHex(kHex).has_value());
static_assert(!PeerId::fromHex(kHex)->isNull());
static_assert(PeerId::fromHex(kHex)->bytes()[31] == 0x1F);
static_assert(!PeerId::fromHex("abcd").has_value());
static_assert(PeerId{} < *PeerId::fromHex(kHex));
static_assert(isValidProtocolId("cyptchat/1.0"));
static_assert(!isValidProtocolId(""));
static_assert(!isValidProtocolId("with space"));
static_assert(toString(TransportError::BufferFull) == "BufferFull");
static_assert(toString(ConnectionMode::DirectWAN_P2P) == "DirectWAN_P2P");
static_assert(toString(StreamPriority::Realtime) == "Realtime");
static_assert(StreamPriority::Realtime < StreamPriority::Background);
static_assert(Status{}.hasValue());
static_assert(Status{TransportError::Timeout}.error() == TransportError::Timeout);
static_assert(Result<int>{42}.value() == 42);
static_assert(Result<int>{42}.error() == TransportError::None);
static_assert(Result<int>{TransportError::Timeout}.error() == TransportError::Timeout);
static_assert(Result<int>{42}.valueOr(7) == 42);
static_assert(Result<int>{TransportError::Timeout}.valueOr(7) == 7);
static_assert([] {
    Result<int> value{42};
    const Result<int> constant{7};
    return value.value() == 42 && constant.value() == 7;
}());

// asBytes() accepts byte-sized contiguous buffers and nothing else.
static_assert(ByteBuffer<std::string>);
static_assert(ByteBuffer<std::vector<std::uint8_t>>);
static_assert(ByteBuffer<std::array<std::byte, 4>>);
static_assert(!ByteBuffer<std::vector<int>>);
static_assert(!ByteBuffer<char[5]>);
static_assert(!ByteBuffer<int>);

} // namespace

CYT_TEST(peer_id_round_trips_through_hex_and_bytes) {
    const std::optional<PeerId> parsed = PeerId::fromHex(kHex);
    CYT_REQUIRE(parsed.has_value());
    CYT_CHECK(parsed->toHex() == kHex);
    CYT_CHECK(parsed->toShortHex() == "00010203");

    // Upper case parses to the same id; the canonical form is lower case.
    std::string upper(kHex);
    for (char &c : upper) {
        if (c >= 'a' && c <= 'f') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    CYT_CHECK(PeerId::fromHex(upper) == parsed);

    const std::optional<PeerId> fromBytes = PeerId::fromBytes(parsed->bytes());
    CYT_CHECK(fromBytes == parsed);

    CYT_CHECK(!PeerId::fromHex(kHex.substr(1)).has_value());                     // wrong length
    CYT_CHECK(!PeerId::fromHex(std::string(64, 'g')).has_value());               // not hexadecimal
    CYT_CHECK(!PeerId::fromBytes(std::vector<std::uint8_t>(31, 1)).has_value()); // wrong length
}

CYT_TEST(peer_id_works_as_a_container_key) {
    PeerId::Bytes low{};
    PeerId::Bytes high{};
    low[31] = 1;
    high[0] = 1;
    const PeerId a{low};
    const PeerId b{high};
    CYT_CHECK(a != b);
    CYT_CHECK(a < b);
    CYT_CHECK(PeerId{} < a);

    std::unordered_map<PeerId, std::string> names;
    names[a] = "a";
    names[b] = "b";
    names[a] = "again";
    CYT_CHECK(names.size() == 2);
    CYT_CHECK(names.at(a) == "again");
    CYT_CHECK(names.at(b) == "b");
}

CYT_TEST(result_holds_a_value_or_an_error) {
    Result<std::string> ok = std::string("payload");
    CYT_CHECK(ok.hasValue());
    CYT_CHECK(static_cast<bool>(ok));
    CYT_CHECK(ok.error() == TransportError::None);
    CYT_CHECK(*ok == "payload");
    CYT_CHECK(ok->size() == 7);

    const Result<std::string> failed = TransportError::Disconnected;
    CYT_CHECK(!failed);
    CYT_CHECK(failed.error() == TransportError::Disconnected);
    CYT_CHECK(failed.valueOr("fallback") == "fallback");

    // Converts like the value it holds: a shared_ptr to a derived type becomes a Result of the base.
    struct Base {
        virtual ~Base() = default;
    };
    struct Derived : Base {};
    const Result<std::shared_ptr<Base>> converted = std::make_shared<Derived>();
    CYT_CHECK(converted.hasValue());
    CYT_CHECK(*converted != nullptr);

    Result<std::unique_ptr<int>> moveOnly = std::make_unique<int>(5);
    const std::unique_ptr<int> taken = std::move(moveOnly).value();
    CYT_CHECK(taken != nullptr && *taken == 5);

    const Status success;
    const Status failure = TransportError::BufferFull;
    CYT_CHECK(success);
    CYT_CHECK(!failure);
    CYT_CHECK(failure.error() == TransportError::BufferFull);
}

CYT_TEST(byte_views_do_not_copy) {
    const std::string text = "ping";
    const std::span<const std::uint8_t> bytes = asBytes(text);
    CYT_CHECK(bytes.size() == 4);
    CYT_CHECK(static_cast<const void *>(bytes.data()) == static_cast<const void *>(text.data()));
    CYT_CHECK(asStringView(bytes) == "ping");

    // A literal is viewed without its terminating NUL.
    CYT_CHECK(asBytes("ping").size() == 4);

    const std::vector<std::uint8_t> buffer{1, 2, 3};
    CYT_CHECK(asBytes(buffer).size() == 3);
    CYT_CHECK(asBytes(buffer).data() == buffer.data());
}

CYT_TEST(defaults_are_neutral) {
    const LinkMetrics metrics;
    CYT_CHECK(metrics.mode == ConnectionMode::Unknown);
    CYT_CHECK(metrics.rttMs == 0.0);
    CYT_CHECK(metrics.estimatedBandwidthBps == 0);
    CYT_CHECK(metrics.packetLossRatio == 0.0);

    const ConnectOptions options;
    CYT_CHECK(options.peer.isNull());
    CYT_CHECK(options.address.empty());
    CYT_CHECK(options.timeout.count() > 0);

    CYT_CHECK(isValidProtocolId(std::string(kMaxProtocolIdLength, 'a')));
    CYT_CHECK(!isValidProtocolId(std::string(kMaxProtocolIdLength + 1, 'a')));
    CYT_CHECK(kVersionString == CYTRANSPORT_VERSION_STRING);
}
