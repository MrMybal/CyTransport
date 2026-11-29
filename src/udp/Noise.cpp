#include "Noise.hpp"

#include <cstring>

namespace cytransport::udp::detail::noise {

namespace {

Bytes textBytes(std::string_view text) noexcept {
    return {reinterpret_cast<const std::uint8_t *>(text.data()), text.size()};
}

} // namespace

// ---------------------------------------------------------------------------------------------------
// Keys
// ---------------------------------------------------------------------------------------------------

std::optional<KeyPair> KeyPair::generate() noexcept {
    Key secret{};
    if (!crypto::randomBytes(secret)) {
        return std::nullopt;
    }
    KeyPair pair = fromPrivate(secret);
    crypto::secureZero(secret.data(), secret.size());
    return pair;
}

KeyPair KeyPair::fromPrivate(const Key &privateKey) noexcept {
    KeyPair pair;
    pair.privateKey = privateKey;
    pair.publicKey = crypto::x25519PublicKey(privateKey);
    return pair;
}

// ---------------------------------------------------------------------------------------------------
// SymmetricState
// ---------------------------------------------------------------------------------------------------

SymmetricState::SymmetricState() {
    // The protocol name is longer than HASHLEN (33 > 32): h = HASH(name).
    h_ = crypto::hash(textBytes(kProtocolName));
    ck_ = h_;
    mixHash(textBytes(kPrologue));
}

SymmetricState::~SymmetricState() {
    crypto::secureZero(h_.data(), h_.size());
    crypto::secureZero(ck_.data(), ck_.size());
    crypto::secureZero(k_.data(), k_.size());
}

void SymmetricState::mixHash(Bytes data) noexcept {
    h_ = crypto::hash(h_, data);
}

void SymmetricState::mixKey(Bytes inputKeyMaterial) noexcept {
    Hash nextChain{};
    Hash key{};
    crypto::hkdf(ck_, inputKeyMaterial, nextChain, key);
    ck_ = nextChain;
    std::memcpy(k_.data(), key.data(), k_.size());
    n_ = 0;
    hasKey_ = true;
    crypto::secureZero(nextChain.data(), nextChain.size());
    crypto::secureZero(key.data(), key.size());
}

void SymmetricState::encryptAndHash(Bytes plaintext, std::uint8_t *out) noexcept {
    if (!hasKey_) {
        if (!plaintext.empty()) {
            std::memmove(out, plaintext.data(), plaintext.size());
        }
        mixHash(Bytes(out, plaintext.size()));
        return;
    }
    crypto::aeadSeal(k_, crypto::counterNonce(n_++), h_, plaintext, out);
    mixHash(Bytes(out, plaintext.size() + crypto::kTagSize));
}

bool SymmetricState::decryptAndHash(Bytes ciphertext, std::uint8_t *out) noexcept {
    if (!hasKey_) {
        if (!ciphertext.empty()) {
            std::memmove(out, ciphertext.data(), ciphertext.size());
        }
        mixHash(ciphertext);
        return true;
    }
    if (ciphertext.size() < crypto::kTagSize) {
        return false;
    }
    // The hash covers the ciphertext, which `out` may overwrite: hash it first.
    const Hash previous = h_;
    mixHash(ciphertext);
    if (!crypto::aeadOpen(k_, crypto::counterNonce(n_), previous, ciphertext, out)) {
        h_ = previous; // a failed handshake is discarded anyway; keep the state consistent
        return false;
    }
    ++n_;
    return true;
}

TransportKeys SymmetricState::split(bool initiator) const noexcept {
    Hash first{};
    Hash second{};
    crypto::hkdf(ck_, {}, first, second);
    TransportKeys keys;
    std::memcpy(initiator ? keys.send.data() : keys.receive.data(), first.data(), 32);
    std::memcpy(initiator ? keys.receive.data() : keys.send.data(), second.data(), 32);
    crypto::secureZero(first.data(), first.size());
    crypto::secureZero(second.data(), second.size());
    return keys;
}

// ---------------------------------------------------------------------------------------------------
// Initiator
// ---------------------------------------------------------------------------------------------------

Initiator::Initiator(const KeyPair &localStatic, const Key &remoteStatic)
    : static_(localStatic), remoteStatic_(remoteStatic) {
    state_.mixHash(remoteStatic_); // pre-message: <- s
}

bool Initiator::writeMessage(Bytes payload, std::vector<std::uint8_t> &out) {
    const std::optional<KeyPair> ephemeral = KeyPair::generate();
    if (!ephemeral) {
        return false;
    }
    ephemeral_ = *ephemeral;
    out.resize(initiationSize(payload.size()));
    std::uint8_t *cursor = out.data();

    // e
    std::memcpy(cursor, ephemeral_.publicKey.data(), 32);
    state_.mixHash(ephemeral_.publicKey);
    cursor += 32;

    // es
    Key shared{};
    if (!crypto::x25519(shared, ephemeral_.privateKey, remoteStatic_)) {
        return false;
    }
    state_.mixKey(shared);

    // s
    state_.encryptAndHash(static_.publicKey, cursor);
    cursor += 32 + crypto::kTagSize;

    // ss
    if (!crypto::x25519(shared, static_.privateKey, remoteStatic_)) {
        return false;
    }
    state_.mixKey(shared);
    crypto::secureZero(shared.data(), shared.size());

    state_.encryptAndHash(payload, cursor);
    return true;
}

bool Initiator::readMessage(Bytes message, std::vector<std::uint8_t> &payload) {
    if (message.size() < responseSize(0)) {
        return false;
    }
    Key remoteEphemeral{};
    std::memcpy(remoteEphemeral.data(), message.data(), 32);
    state_.mixHash(remoteEphemeral);

    Key shared{};
    // ee
    if (!crypto::x25519(shared, ephemeral_.privateKey, remoteEphemeral)) {
        return false;
    }
    state_.mixKey(shared);
    // se: the initiator's static with the responder's ephemeral
    if (!crypto::x25519(shared, static_.privateKey, remoteEphemeral)) {
        return false;
    }
    state_.mixKey(shared);
    crypto::secureZero(shared.data(), shared.size());

    const Bytes sealed = message.subspan(32);
    payload.resize(sealed.size() - crypto::kTagSize);
    return state_.decryptAndHash(sealed, payload.data());
}

// ---------------------------------------------------------------------------------------------------
// Responder
// ---------------------------------------------------------------------------------------------------

Responder::Responder(const KeyPair &localStatic) : static_(localStatic) {
    state_.mixHash(static_.publicKey); // pre-message: <- s
}

bool Responder::readMessage(Bytes message, std::vector<std::uint8_t> &payload) {
    if (message.size() < initiationSize(0)) {
        return false;
    }
    std::memcpy(remoteEphemeral_.data(), message.data(), 32);
    state_.mixHash(remoteEphemeral_);

    Key shared{};
    // es: the initiator's ephemeral with our static
    if (!crypto::x25519(shared, static_.privateKey, remoteEphemeral_)) {
        return false;
    }
    state_.mixKey(shared);

    // s
    if (!state_.decryptAndHash(message.subspan(32, 32 + crypto::kTagSize), remoteStatic_.data())) {
        return false;
    }

    // ss
    if (!crypto::x25519(shared, static_.privateKey, remoteStatic_)) {
        return false;
    }
    state_.mixKey(shared);
    crypto::secureZero(shared.data(), shared.size());

    const Bytes sealed = message.subspan(32 + 32 + crypto::kTagSize);
    payload.resize(sealed.size() - crypto::kTagSize);
    return state_.decryptAndHash(sealed, payload.data());
}

bool Responder::writeMessage(Bytes payload, std::vector<std::uint8_t> &out) {
    const std::optional<KeyPair> ephemeral = KeyPair::generate();
    if (!ephemeral) {
        return false;
    }
    out.resize(responseSize(payload.size()));
    std::uint8_t *cursor = out.data();

    // e
    std::memcpy(cursor, ephemeral->publicKey.data(), 32);
    state_.mixHash(ephemeral->publicKey);
    cursor += 32;

    Key shared{};
    // ee
    if (!crypto::x25519(shared, ephemeral->privateKey, remoteEphemeral_)) {
        return false;
    }
    state_.mixKey(shared);
    // se: our ephemeral with the initiator's static
    if (!crypto::x25519(shared, ephemeral->privateKey, remoteStatic_)) {
        return false;
    }
    state_.mixKey(shared);
    crypto::secureZero(shared.data(), shared.size());

    state_.encryptAndHash(payload, cursor);
    return true;
}

} // namespace cytransport::udp::detail::noise
