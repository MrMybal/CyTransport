#include "Crypto.hpp"

#if defined(_WIN32)
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    ifndef NOMINMAX
#        define NOMINMAX
#    endif
#    include <windows.h>
// windows.h first: bcrypt.h relies on its types.
#    include <bcrypt.h>
#elif defined(__APPLE__)
#    include <stdlib.h>
#else
#    include <cerrno>
#    include <fcntl.h>
#    include <unistd.h>
#endif

#include <cstring>

namespace cytransport::udp::detail::crypto {

namespace {

[[nodiscard]] inline std::uint32_t load32(const std::uint8_t *in) noexcept {
    return static_cast<std::uint32_t>(in[0]) | (static_cast<std::uint32_t>(in[1]) << 8) |
           (static_cast<std::uint32_t>(in[2]) << 16) | (static_cast<std::uint32_t>(in[3]) << 24);
}

inline void store32(std::uint8_t *out, std::uint32_t value) noexcept {
    out[0] = static_cast<std::uint8_t>(value);
    out[1] = static_cast<std::uint8_t>(value >> 8);
    out[2] = static_cast<std::uint8_t>(value >> 16);
    out[3] = static_cast<std::uint8_t>(value >> 24);
}

inline void store64(std::uint8_t *out, std::uint64_t value) noexcept {
    store32(out, static_cast<std::uint32_t>(value));
    store32(out + 4, static_cast<std::uint32_t>(value >> 32));
}

[[nodiscard]] constexpr std::uint32_t rotl(std::uint32_t value, int count) noexcept {
    return (value << count) | (value >> (32 - count));
}

[[nodiscard]] constexpr std::uint32_t rotr(std::uint32_t value, int count) noexcept {
    return (value >> count) | (value << (32 - count));
}

// ---------------------------------------------------------------------------------------------------
// ChaCha20 (RFC 8439, section 2.3)
// ---------------------------------------------------------------------------------------------------

inline void quarterRound(std::uint32_t &a, std::uint32_t &b, std::uint32_t &c, std::uint32_t &d) noexcept {
    a += b;
    d = rotl(d ^ a, 16);
    c += d;
    b = rotl(b ^ c, 12);
    a += b;
    d = rotl(d ^ a, 8);
    c += d;
    b = rotl(b ^ c, 7);
}

class ChaCha20 {
public:
    ChaCha20(const Key &key, const Nonce &nonce, std::uint32_t counter) noexcept {
        state_[0] = 0x61707865U;
        state_[1] = 0x3320646eU;
        state_[2] = 0x79622d32U;
        state_[3] = 0x6b206574U;
        for (std::size_t i = 0; i < 8; ++i) {
            state_[4 + i] = load32(key.data() + 4 * i);
        }
        state_[12] = counter;
        state_[13] = load32(nonce.data());
        state_[14] = load32(nonce.data() + 4);
        state_[15] = load32(nonce.data() + 8);
    }

    ~ChaCha20() { secureZero(state_.data(), sizeof(state_)); }
    ChaCha20(const ChaCha20 &) = delete;
    ChaCha20 &operator=(const ChaCha20 &) = delete;

    /// The next 64-byte key stream block.
    void block(std::uint8_t *out) noexcept {
        std::array<std::uint32_t, 16> x = state_;
        for (int round = 0; round < 10; ++round) {
            quarterRound(x[0], x[4], x[8], x[12]);
            quarterRound(x[1], x[5], x[9], x[13]);
            quarterRound(x[2], x[6], x[10], x[14]);
            quarterRound(x[3], x[7], x[11], x[15]);
            quarterRound(x[0], x[5], x[10], x[15]);
            quarterRound(x[1], x[6], x[11], x[12]);
            quarterRound(x[2], x[7], x[8], x[13]);
            quarterRound(x[3], x[4], x[9], x[14]);
        }
        for (std::size_t i = 0; i < 16; ++i) {
            store32(out + 4 * i, x[i] + state_[i]);
        }
        secureZero(x.data(), sizeof(x));
        ++state_[12];
    }

    /// out = in XOR key stream. `out` may alias `in`.
    void apply(const std::uint8_t *in, std::uint8_t *out, std::size_t size) noexcept {
        std::array<std::uint8_t, 64> stream{};
        while (size > 0) {
            block(stream.data());
            const std::size_t chunk = size < 64 ? size : 64;
            for (std::size_t i = 0; i < chunk; ++i) {
                out[i] = static_cast<std::uint8_t>(in[i] ^ stream[i]);
            }
            in += chunk;
            out += chunk;
            size -= chunk;
        }
        secureZero(stream.data(), sizeof(stream));
    }

private:
    std::array<std::uint32_t, 16> state_{};
};

// ---------------------------------------------------------------------------------------------------
// Poly1305 (RFC 8439, section 2.5), 26-bit limbs
// ---------------------------------------------------------------------------------------------------

class Poly1305 {
public:
    explicit Poly1305(const std::uint8_t *key) noexcept {
        r_[0] = load32(key + 0) & 0x3ffffffU;
        r_[1] = (load32(key + 3) >> 2) & 0x3ffff03U;
        r_[2] = (load32(key + 6) >> 4) & 0x3ffc0ffU;
        r_[3] = (load32(key + 9) >> 6) & 0x3f03fffU;
        r_[4] = (load32(key + 12) >> 8) & 0x00fffffU;
        for (std::size_t i = 0; i < 4; ++i) {
            pad_[i] = load32(key + 16 + 4 * i);
        }
    }

    ~Poly1305() {
        secureZero(r_.data(), sizeof(r_));
        secureZero(h_.data(), sizeof(h_));
        secureZero(pad_.data(), sizeof(pad_));
        secureZero(buffer_.data(), sizeof(buffer_));
    }
    Poly1305(const Poly1305 &) = delete;
    Poly1305 &operator=(const Poly1305 &) = delete;

    void update(Bytes data) noexcept {
        const std::uint8_t *in = data.data();
        std::size_t size = data.size();
        if (buffered_ > 0) {
            const std::size_t take = (16 - buffered_) < size ? (16 - buffered_) : size;
            std::memcpy(buffer_.data() + buffered_, in, take);
            buffered_ += take;
            in += take;
            size -= take;
            if (buffered_ < 16) {
                return;
            }
            blocks(buffer_.data(), 16, false);
            buffered_ = 0;
        }
        const std::size_t whole = size & ~std::size_t{15};
        if (whole > 0) {
            blocks(in, whole, false);
            in += whole;
            size -= whole;
        }
        if (size > 0) {
            std::memcpy(buffer_.data(), in, size);
            buffered_ = size;
        }
    }

    /// Zero bytes up to the next multiple of 16, as the AEAD construction requires.
    void padTo16() noexcept {
        if (buffered_ > 0) {
            std::memset(buffer_.data() + buffered_, 0, 16 - buffered_);
            blocks(buffer_.data(), 16, false);
            buffered_ = 0;
        }
    }

    void finish(std::uint8_t *tag) noexcept {
        if (buffered_ > 0) {
            buffer_[buffered_] = 1;
            std::memset(buffer_.data() + buffered_ + 1, 0, 16 - buffered_ - 1);
            blocks(buffer_.data(), 16, true);
            buffered_ = 0;
        }
        constexpr std::uint32_t kMask = 0x3ffffffU;
        std::uint32_t h0 = h_[0];
        std::uint32_t h1 = h_[1];
        std::uint32_t h2 = h_[2];
        std::uint32_t h3 = h_[3];
        std::uint32_t h4 = h_[4];

        std::uint32_t c = h1 >> 26;
        h1 &= kMask;
        h2 += c;
        c = h2 >> 26;
        h2 &= kMask;
        h3 += c;
        c = h3 >> 26;
        h3 &= kMask;
        h4 += c;
        c = h4 >> 26;
        h4 &= kMask;
        h0 += c * 5;
        c = h0 >> 26;
        h0 &= kMask;
        h1 += c;

        // g = h + -p
        std::uint32_t g0 = h0 + 5;
        c = g0 >> 26;
        g0 &= kMask;
        std::uint32_t g1 = h1 + c;
        c = g1 >> 26;
        g1 &= kMask;
        std::uint32_t g2 = h2 + c;
        c = g2 >> 26;
        g2 &= kMask;
        std::uint32_t g3 = h3 + c;
        c = g3 >> 26;
        g3 &= kMask;
        const std::uint32_t g4 = h4 + c - (1U << 26);

        // Select h if h < p, else h + -p, without branching on secret data.
        std::uint32_t mask = (g4 >> 31) - 1U;
        g0 &= mask;
        g1 &= mask;
        g2 &= mask;
        g3 &= mask;
        const std::uint32_t g4m = g4 & mask;
        mask = ~mask;
        h0 = (h0 & mask) | g0;
        h1 = (h1 & mask) | g1;
        h2 = (h2 & mask) | g2;
        h3 = (h3 & mask) | g3;
        h4 = (h4 & mask) | g4m;

        // h %= 2^128, then h += pad.
        const std::uint32_t w0 = h0 | (h1 << 26);
        const std::uint32_t w1 = (h1 >> 6) | (h2 << 20);
        const std::uint32_t w2 = (h2 >> 12) | (h3 << 14);
        const std::uint32_t w3 = (h3 >> 18) | (h4 << 8);

        std::uint64_t f = static_cast<std::uint64_t>(w0) + pad_[0];
        store32(tag, static_cast<std::uint32_t>(f));
        f = static_cast<std::uint64_t>(w1) + pad_[1] + (f >> 32);
        store32(tag + 4, static_cast<std::uint32_t>(f));
        f = static_cast<std::uint64_t>(w2) + pad_[2] + (f >> 32);
        store32(tag + 8, static_cast<std::uint32_t>(f));
        f = static_cast<std::uint64_t>(w3) + pad_[3] + (f >> 32);
        store32(tag + 12, static_cast<std::uint32_t>(f));
    }

private:
    void blocks(const std::uint8_t *in, std::size_t size, bool final) noexcept {
        constexpr std::uint32_t kMask = 0x3ffffffU;
        const std::uint32_t hibit = final ? 0U : (1U << 24);
        const std::uint64_t r0 = r_[0];
        const std::uint64_t r1 = r_[1];
        const std::uint64_t r2 = r_[2];
        const std::uint64_t r3 = r_[3];
        const std::uint64_t r4 = r_[4];
        const std::uint64_t s1 = r1 * 5;
        const std::uint64_t s2 = r2 * 5;
        const std::uint64_t s3 = r3 * 5;
        const std::uint64_t s4 = r4 * 5;
        std::uint32_t h0 = h_[0];
        std::uint32_t h1 = h_[1];
        std::uint32_t h2 = h_[2];
        std::uint32_t h3 = h_[3];
        std::uint32_t h4 = h_[4];

        while (size >= 16) {
            h0 += load32(in + 0) & kMask;
            h1 += (load32(in + 3) >> 2) & kMask;
            h2 += (load32(in + 6) >> 4) & kMask;
            h3 += (load32(in + 9) >> 6) & kMask;
            h4 += (load32(in + 12) >> 8) | hibit;

            const std::uint64_t d0 = h0 * r0 + h1 * s4 + h2 * s3 + h3 * s2 + h4 * s1;
            std::uint64_t d1 = h0 * r1 + h1 * r0 + h2 * s4 + h3 * s3 + h4 * s2;
            std::uint64_t d2 = h0 * r2 + h1 * r1 + h2 * r0 + h3 * s4 + h4 * s3;
            std::uint64_t d3 = h0 * r3 + h1 * r2 + h2 * r1 + h3 * r0 + h4 * s4;
            std::uint64_t d4 = h0 * r4 + h1 * r3 + h2 * r2 + h3 * r1 + h4 * r0;

            std::uint64_t c = d0 >> 26;
            h0 = static_cast<std::uint32_t>(d0) & kMask;
            d1 += c;
            c = d1 >> 26;
            h1 = static_cast<std::uint32_t>(d1) & kMask;
            d2 += c;
            c = d2 >> 26;
            h2 = static_cast<std::uint32_t>(d2) & kMask;
            d3 += c;
            c = d3 >> 26;
            h3 = static_cast<std::uint32_t>(d3) & kMask;
            d4 += c;
            c = d4 >> 26;
            h4 = static_cast<std::uint32_t>(d4) & kMask;
            h0 += static_cast<std::uint32_t>(c) * 5;
            const std::uint32_t carry = h0 >> 26;
            h0 &= kMask;
            h1 += carry;

            in += 16;
            size -= 16;
        }
        h_[0] = h0;
        h_[1] = h1;
        h_[2] = h2;
        h_[3] = h3;
        h_[4] = h4;
    }

    std::array<std::uint32_t, 5> r_{};
    std::array<std::uint32_t, 5> h_{};
    std::array<std::uint32_t, 4> pad_{};
    std::array<std::uint8_t, 16> buffer_{};
    std::size_t buffered_{0};
};

/// Poly1305 over aad || pad16 || ciphertext || pad16 || le64(|aad|) || le64(|ciphertext|).
void aeadTag(const Key &key, const Nonce &nonce, Bytes aad, Bytes ciphertext, std::uint8_t *tag) noexcept {
    std::array<std::uint8_t, 64> polyKey{};
    {
        ChaCha20 cipher(key, nonce, 0);
        cipher.block(polyKey.data());
    }
    Poly1305 poly(polyKey.data());
    secureZero(polyKey.data(), sizeof(polyKey));
    poly.update(aad);
    poly.padTo16();
    poly.update(ciphertext);
    poly.padTo16();
    std::array<std::uint8_t, 16> lengths{};
    store64(lengths.data(), aad.size());
    store64(lengths.data() + 8, ciphertext.size());
    poly.update(lengths);
    poly.finish(tag);
}

// ---------------------------------------------------------------------------------------------------
// BLAKE2s (RFC 7693)
// ---------------------------------------------------------------------------------------------------

constexpr std::array<std::uint32_t, 8> kBlake2sIv = {0x6A09E667U, 0xBB67AE85U, 0x3C6EF372U, 0xA54FF53AU,
                                                     0x510E527FU, 0x9B05688CU, 0x1F83D9ABU, 0x5BE0CD19U};

constexpr std::uint8_t kSigma[10][16] = {
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
    {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
    {11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4},
    {7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8},
    {9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13},
    {2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9},
    {12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11},
    {13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10},
    {6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5},
    {10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0},
};

inline void mixG(std::array<std::uint32_t, 16> &v, std::size_t a, std::size_t b, std::size_t c, std::size_t d,
                 std::uint32_t x, std::uint32_t y) noexcept {
    v[a] = v[a] + v[b] + x;
    v[d] = rotr(v[d] ^ v[a], 16);
    v[c] = v[c] + v[d];
    v[b] = rotr(v[b] ^ v[c], 12);
    v[a] = v[a] + v[b] + y;
    v[d] = rotr(v[d] ^ v[a], 8);
    v[c] = v[c] + v[d];
    v[b] = rotr(v[b] ^ v[c], 7);
}

// ---------------------------------------------------------------------------------------------------
// X25519 (RFC 7748), field elements as 16 limbs of 16 bits (TweetNaCl representation)
// ---------------------------------------------------------------------------------------------------

using Fe = std::array<std::int64_t, 16>;

void carry(Fe &o) noexcept {
    for (std::size_t i = 0; i < 16; ++i) {
        o[i] += std::int64_t{1} << 16;
        const std::int64_t c = o[i] >> 16;
        if (i < 15) {
            o[i + 1] += c - 1;
        } else {
            o[0] += 38 * (c - 1);
        }
        o[i] -= c * (std::int64_t{1} << 16);
    }
}

/// Swaps p and q when bit is 1, in constant time.
void conditionalSwap(Fe &p, Fe &q, std::int64_t bit) noexcept {
    const std::int64_t mask = ~(bit - 1);
    for (std::size_t i = 0; i < 16; ++i) {
        const std::int64_t t = mask & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

void pack(std::uint8_t *out, const Fe &n) noexcept {
    Fe t = n;
    carry(t);
    carry(t);
    carry(t);
    for (int pass = 0; pass < 2; ++pass) {
        Fe m{};
        m[0] = t[0] - 0xffed;
        for (std::size_t i = 1; i < 15; ++i) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        const std::int64_t borrow = (m[15] >> 16) & 1;
        m[14] &= 0xffff;
        conditionalSwap(t, m, 1 - borrow);
    }
    for (std::size_t i = 0; i < 16; ++i) {
        out[2 * i] = static_cast<std::uint8_t>(t[i] & 0xff);
        out[2 * i + 1] = static_cast<std::uint8_t>((t[i] >> 8) & 0xff);
    }
}

void unpack(Fe &o, const std::uint8_t *n) noexcept {
    for (std::size_t i = 0; i < 16; ++i) {
        o[i] = static_cast<std::int64_t>(n[2 * i]) + (static_cast<std::int64_t>(n[2 * i + 1]) << 8);
    }
    o[15] &= 0x7fff;
}

void add(Fe &o, const Fe &a, const Fe &b) noexcept {
    for (std::size_t i = 0; i < 16; ++i) {
        o[i] = a[i] + b[i];
    }
}

void sub(Fe &o, const Fe &a, const Fe &b) noexcept {
    for (std::size_t i = 0; i < 16; ++i) {
        o[i] = a[i] - b[i];
    }
}

void mul(Fe &o, const Fe &a, const Fe &b) noexcept {
    std::array<std::int64_t, 31> t{};
    for (std::size_t i = 0; i < 16; ++i) {
        for (std::size_t j = 0; j < 16; ++j) {
            t[i + j] += a[i] * b[j];
        }
    }
    for (std::size_t i = 0; i < 15; ++i) {
        t[i] += 38 * t[i + 16];
    }
    for (std::size_t i = 0; i < 16; ++i) {
        o[i] = t[i];
    }
    carry(o);
    carry(o);
}

void square(Fe &o, const Fe &a) noexcept {
    mul(o, a, a);
}

void invert(Fe &o, const Fe &in) noexcept {
    Fe c = in;
    for (int a = 253; a >= 0; --a) {
        square(c, c);
        if (a != 2 && a != 4) {
            mul(c, c, in);
        }
    }
    o = c;
}

void scalarMult(std::uint8_t *q, const std::uint8_t *n, const std::uint8_t *p) noexcept {
    std::array<std::uint8_t, 32> z{};
    for (std::size_t i = 0; i < 31; ++i) {
        z[i] = n[i];
    }
    z[31] = static_cast<std::uint8_t>((n[31] & 127) | 64);
    z[0] = static_cast<std::uint8_t>(z[0] & 248);

    Fe x{};
    unpack(x, p);
    Fe a{};
    Fe b = x;
    Fe c{};
    Fe d{};
    Fe e{};
    Fe f{};
    a[0] = 1;
    d[0] = 1;
    const Fe k121665 = {0xDB41, 1};

    for (int i = 254; i >= 0; --i) {
        const std::int64_t bit = (z[static_cast<std::size_t>(i) >> 3] >> (i & 7)) & 1;
        conditionalSwap(a, b, bit);
        conditionalSwap(c, d, bit);
        add(e, a, c);
        sub(a, a, c);
        add(c, b, d);
        sub(b, b, d);
        square(d, e);
        square(f, a);
        mul(a, c, a);
        mul(c, b, e);
        add(e, a, c);
        sub(a, a, c);
        square(b, a);
        sub(c, d, f);
        mul(a, c, k121665);
        add(a, a, d);
        mul(c, c, a);
        mul(a, d, f);
        mul(d, b, x);
        square(b, e);
        conditionalSwap(a, b, bit);
        conditionalSwap(c, d, bit);
    }
    invert(c, c);
    mul(a, a, c);
    pack(q, a);

    secureZero(z.data(), sizeof(z));
    secureZero(a.data(), sizeof(a));
    secureZero(b.data(), sizeof(b));
    secureZero(c.data(), sizeof(c));
    secureZero(d.data(), sizeof(d));
    secureZero(e.data(), sizeof(e));
    secureZero(f.data(), sizeof(f));
}

} // namespace

// ---------------------------------------------------------------------------------------------------
// Utilities
// ---------------------------------------------------------------------------------------------------

bool randomBytes(std::span<std::uint8_t> out) noexcept {
    if (out.empty()) {
        return true;
    }
#if defined(_WIN32)
    return BCryptGenRandom(nullptr, out.data(), static_cast<ULONG>(out.size()),
                           BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#elif defined(__APPLE__)
    arc4random_buf(out.data(), out.size());
    return true;
#else
    // /dev/urandom exists on every Linux and Android release, unlike getrandom() (Android API 28).
    int fd = -1;
    do {
        fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        return false;
    }
    std::size_t done = 0;
    while (done < out.size()) {
        const ssize_t got = ::read(fd, out.data() + done, out.size() - done);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            ::close(fd);
            return false;
        }
        done += static_cast<std::size_t>(got);
    }
    ::close(fd);
    return true;
#endif
}

void secureZero(void *data, std::size_t size) noexcept {
    volatile auto *bytes = static_cast<volatile std::uint8_t *>(data);
    for (std::size_t i = 0; i < size; ++i) {
        bytes[i] = 0;
    }
}

bool constantTimeEqual(Bytes a, Bytes b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    std::uint8_t difference = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        difference = static_cast<std::uint8_t>(difference | (a[i] ^ b[i]));
    }
    return difference == 0;
}

Nonce counterNonce(std::uint64_t counter) noexcept {
    Nonce nonce{};
    store64(nonce.data() + 4, counter);
    return nonce;
}

// ---------------------------------------------------------------------------------------------------
// AEAD
// ---------------------------------------------------------------------------------------------------

void aeadSeal(const Key &key, const Nonce &nonce, Bytes aad, Bytes plaintext, std::uint8_t *out) noexcept {
    {
        ChaCha20 cipher(key, nonce, 1);
        cipher.apply(plaintext.data(), out, plaintext.size());
    }
    aeadTag(key, nonce, aad, Bytes(out, plaintext.size()), out + plaintext.size());
}

bool aeadOpen(const Key &key, const Nonce &nonce, Bytes aad, Bytes sealed, std::uint8_t *out) noexcept {
    if (sealed.size() < kTagSize) {
        return false;
    }
    const std::size_t size = sealed.size() - kTagSize;
    std::array<std::uint8_t, kTagSize> expected{};
    aeadTag(key, nonce, aad, sealed.first(size), expected.data());
    if (!constantTimeEqual(expected, sealed.subspan(size))) {
        return false;
    }
    ChaCha20 cipher(key, nonce, 1);
    cipher.apply(sealed.data(), out, size);
    return true;
}

// ---------------------------------------------------------------------------------------------------
// BLAKE2s
// ---------------------------------------------------------------------------------------------------

Blake2s::Blake2s(std::size_t outputSize, Bytes key) noexcept
    : outputSize_(outputSize == 0 || outputSize > kHashSize ? kHashSize : outputSize) {
    h_ = kBlake2sIv;
    const std::size_t keySize = key.size() > kKeySize ? kKeySize : key.size();
    h_[0] ^=
        0x01010000U ^ (static_cast<std::uint32_t>(keySize) << 8) ^ static_cast<std::uint32_t>(outputSize_);
    if (keySize > 0) {
        std::array<std::uint8_t, 64> block{};
        std::memcpy(block.data(), key.data(), keySize);
        update(block);
        secureZero(block.data(), sizeof(block));
    }
}

void Blake2s::compress(bool last) noexcept {
    std::array<std::uint32_t, 16> m{};
    for (std::size_t i = 0; i < 16; ++i) {
        m[i] = load32(buffer_.data() + 4 * i);
    }
    std::array<std::uint32_t, 16> v{};
    for (std::size_t i = 0; i < 8; ++i) {
        v[i] = h_[i];
        v[i + 8] = kBlake2sIv[i];
    }
    v[12] ^= static_cast<std::uint32_t>(counter_);
    v[13] ^= static_cast<std::uint32_t>(counter_ >> 32);
    if (last) {
        v[14] = ~v[14];
    }
    for (const auto &s : kSigma) {
        mixG(v, 0, 4, 8, 12, m[s[0]], m[s[1]]);
        mixG(v, 1, 5, 9, 13, m[s[2]], m[s[3]]);
        mixG(v, 2, 6, 10, 14, m[s[4]], m[s[5]]);
        mixG(v, 3, 7, 11, 15, m[s[6]], m[s[7]]);
        mixG(v, 0, 5, 10, 15, m[s[8]], m[s[9]]);
        mixG(v, 1, 6, 11, 12, m[s[10]], m[s[11]]);
        mixG(v, 2, 7, 8, 13, m[s[12]], m[s[13]]);
        mixG(v, 3, 4, 9, 14, m[s[14]], m[s[15]]);
    }
    for (std::size_t i = 0; i < 8; ++i) {
        h_[i] ^= v[i] ^ v[i + 8];
    }
}

void Blake2s::update(Bytes data) noexcept {
    const std::uint8_t *in = data.data();
    std::size_t size = data.size();
    while (size > 0) {
        // The last block must be compressed with the final flag, so a full buffer waits for more.
        if (buffered_ == 64) {
            counter_ += 64;
            compress(false);
            buffered_ = 0;
        }
        const std::size_t take = (64 - buffered_) < size ? (64 - buffered_) : size;
        std::memcpy(buffer_.data() + buffered_, in, take);
        buffered_ += take;
        in += take;
        size -= take;
    }
}

void Blake2s::finish(std::uint8_t *out) noexcept {
    counter_ += buffered_;
    std::memset(buffer_.data() + buffered_, 0, 64 - buffered_);
    compress(true);
    std::array<std::uint8_t, 32> full{};
    for (std::size_t i = 0; i < 8; ++i) {
        store32(full.data() + 4 * i, h_[i]);
    }
    std::memcpy(out, full.data(), outputSize_);
    secureZero(full.data(), sizeof(full));
    secureZero(h_.data(), sizeof(h_));
    secureZero(buffer_.data(), sizeof(buffer_));
}

Hash hash(Bytes a, Bytes b, Bytes c) noexcept {
    Blake2s state;
    state.update(a);
    state.update(b);
    state.update(c);
    Hash out{};
    state.finish(out.data());
    return out;
}

Mac mac(Bytes key, Bytes data) noexcept {
    Blake2s state(kMacSize, key);
    state.update(data);
    Mac out{};
    state.finish(out.data());
    return out;
}

Hash hmac(Bytes key, Bytes a, Bytes b) noexcept {
    std::array<std::uint8_t, 64> block{};
    if (key.size() > block.size()) {
        const Hash reduced = hash(key);
        std::memcpy(block.data(), reduced.data(), reduced.size());
    } else {
        std::memcpy(block.data(), key.data(), key.size());
    }
    std::array<std::uint8_t, 64> pad{};
    for (std::size_t i = 0; i < 64; ++i) {
        pad[i] = static_cast<std::uint8_t>(block[i] ^ 0x36);
    }
    Hash inner{};
    {
        Blake2s state;
        state.update(pad);
        state.update(a);
        state.update(b);
        state.finish(inner.data());
    }
    for (std::size_t i = 0; i < 64; ++i) {
        pad[i] = static_cast<std::uint8_t>(block[i] ^ 0x5c);
    }
    Hash out{};
    {
        Blake2s state;
        state.update(pad);
        state.update(inner);
        state.finish(out.data());
    }
    secureZero(block.data(), sizeof(block));
    secureZero(pad.data(), sizeof(pad));
    secureZero(inner.data(), sizeof(inner));
    return out;
}

void hkdf(const Hash &chainingKey, Bytes inputKeyMaterial, Hash &first, Hash &second, Hash *third) noexcept {
    Hash temp = hmac(chainingKey, inputKeyMaterial);
    constexpr std::uint8_t kOne = 0x01;
    constexpr std::uint8_t kTwo = 0x02;
    constexpr std::uint8_t kThree = 0x03;
    first = hmac(temp, Bytes(&kOne, 1));
    second = hmac(temp, first, Bytes(&kTwo, 1));
    if (third != nullptr) {
        *third = hmac(temp, second, Bytes(&kThree, 1));
    }
    secureZero(temp.data(), sizeof(temp));
}

// ---------------------------------------------------------------------------------------------------
// X25519
// ---------------------------------------------------------------------------------------------------

bool x25519(Key &out, const Key &scalar, const Key &point) noexcept {
    scalarMult(out.data(), scalar.data(), point.data());
    std::uint8_t any = 0;
    for (const std::uint8_t byte : out) {
        any = static_cast<std::uint8_t>(any | byte);
    }
    return any != 0;
}

Key x25519PublicKey(const Key &privateKey) noexcept {
    Key basePoint{};
    basePoint[0] = 9;
    Key out{};
    scalarMult(out.data(), privateKey.data(), basePoint.data());
    return out;
}

} // namespace cytransport::udp::detail::crypto
