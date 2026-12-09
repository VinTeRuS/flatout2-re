#include "vlan_crypto.h"
#include <cstring>
#include <fcntl.h>
#include <sys/random.h>
#include <unistd.h>

namespace vlan {
namespace {

inline uint32_t rol(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }
inline uint32_t ld32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
inline uint64_t ld64(const uint8_t* p) { return uint64_t(ld32(p)) | uint64_t(ld32(p + 4)) << 32; }
inline void st32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = uint8_t(v >> (8 * i)); }
inline void st64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = uint8_t(v >> (8 * i)); }

#define QR(a, b, c, d) a += b; d ^= a; d = rol(d, 16); c += d; b ^= c; b = rol(b, 12); \
                       a += b; d ^= a; d = rol(d, 8);  c += d; b ^= c; b = rol(b, 7);

struct Poly {
    uint64_t r[3], h[3] = {0, 0, 0}, pad[2];
    uint8_t buf[16];
    size_t fill = 0;
    typedef unsigned __int128 u128;
    explicit Poly(const uint8_t key[32]) {
        uint64_t t0 = ld64(key), t1 = ld64(key + 8);
        r[0] = t0 & 0xffc0fffffffULL;
        r[1] = ((t0 >> 44) | (t1 << 20)) & 0xfffffc0ffffULL;
        r[2] = (t1 >> 24) & 0x00ffffffc0fULL;
        pad[0] = ld64(key + 16);
        pad[1] = ld64(key + 24);
    }
    void block(const uint8_t* m, uint64_t hibit) {
        const uint64_t M44 = 0xfffffffffffULL, M42 = 0x3ffffffffffULL;
        uint64_t s1 = r[1] * 20, s2 = r[2] * 20;
        uint64_t t0 = ld64(m), t1 = ld64(m + 8);
        h[0] += t0 & M44;
        h[1] += ((t0 >> 44) | (t1 << 20)) & M44;
        h[2] += ((t1 >> 24) & M42) | hibit;
        u128 d0 = (u128)h[0] * r[0] + (u128)h[1] * s2 + (u128)h[2] * s1;
        u128 d1 = (u128)h[0] * r[1] + (u128)h[1] * r[0] + (u128)h[2] * s2;
        u128 d2 = (u128)h[0] * r[2] + (u128)h[1] * r[1] + (u128)h[2] * r[0];
        uint64_t c = uint64_t(d0 >> 44); h[0] = uint64_t(d0) & M44;
        d1 += c; c = uint64_t(d1 >> 44); h[1] = uint64_t(d1) & M44;
        d2 += c; c = uint64_t(d2 >> 42); h[2] = uint64_t(d2) & M42;
        h[0] += c * 5; c = h[0] >> 44; h[0] &= M44; h[1] += c;
    }
    void update(const uint8_t* m, size_t n) {
        while (n) {
            size_t k = 16 - fill < n ? 16 - fill : n;
            std::memcpy(buf + fill, m, k);
            fill += k; m += k; n -= k;
            if (fill == 16) { block(buf, 1ULL << 40); fill = 0; }
        }
    }
    void finish(uint8_t tag[16]) {
        const uint64_t M44 = 0xfffffffffffULL, M42 = 0x3ffffffffffULL;
        if (fill) {
            buf[fill] = 1;
            std::memset(buf + fill + 1, 0, 15 - fill);
            block(buf, 0);
        }
        uint64_t c = h[1] >> 44; h[1] &= M44; h[2] += c;
        c = h[2] >> 42; h[2] &= M42; h[0] += c * 5;
        c = h[0] >> 44; h[0] &= M44; h[1] += c;
        c = h[1] >> 44; h[1] &= M44; h[2] += c;
        c = h[2] >> 42; h[2] &= M42; h[0] += c * 5;
        c = h[0] >> 44; h[0] &= M44; h[1] += c;
        uint64_t g0 = h[0] + 5; c = g0 >> 44; g0 &= M44;
        uint64_t g1 = h[1] + c; c = g1 >> 44; g1 &= M44;
        uint64_t g2 = h[2] + c - (1ULL << 42);
        c = (g2 >> 63) - 1;
        g0 &= c; g1 &= c; g2 &= c;
        c = ~c;
        h[0] = (h[0] & c) | g0; h[1] = (h[1] & c) | g1; h[2] = (h[2] & c) | g2;
        uint64_t t0 = h[0] | (h[1] << 44);
        uint64_t t1 = (h[1] >> 20) | (h[2] << 24);
        u128 s = (u128)t0 + pad[0];
        t0 = uint64_t(s);
        t1 = t1 + pad[1] + uint64_t(s >> 64);
        st64(tag, t0); st64(tag + 8, t1);
    }
};

void xorstream(const uint8_t key[32], const uint8_t nonce[12], const uint8_t* in, size_t n, uint8_t* out) {
    uint8_t ks[64];
    uint32_t ctr = 1;
    for (size_t o = 0; o < n; o += 64, ctr++) {
        chacha_block(key, ctr, nonce, ks);
        size_t k = n - o < 64 ? n - o : 64;
        for (size_t i = 0; i < k; i++) out[o + i] = in[o + i] ^ ks[i];
    }
}

void mac(const uint8_t key[32], const uint8_t nonce[12], const uint8_t* aad, size_t aadn, const uint8_t* ct, size_t n, uint8_t tag[16]) {
    uint8_t blk[64], otk[32];
    chacha_block(key, 0, nonce, blk);
    std::memcpy(otk, blk, 32);
    Poly p(otk);
    static const uint8_t zero[16] = {0};
    p.update(aad, aadn);
    if (aadn % 16) p.update(zero, 16 - aadn % 16);
    p.update(ct, n);
    if (n % 16) p.update(zero, 16 - n % 16);
    uint8_t len[16];
    st64(len, aadn); st64(len + 8, n);
    p.update(len, 16);
    p.finish(tag);
}

}  // namespace

void chacha_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t out[64]) {
    uint32_t s[16] = {0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};
    for (int i = 0; i < 8; i++) s[4 + i] = ld32(key + 4 * i);
    s[12] = counter;
    for (int i = 0; i < 3; i++) s[13 + i] = ld32(nonce + 4 * i);
    uint32_t x[16];
    std::memcpy(x, s, sizeof x);
    for (int i = 0; i < 10; i++) {
        QR(x[0], x[4], x[8], x[12]) QR(x[1], x[5], x[9], x[13]) QR(x[2], x[6], x[10], x[14]) QR(x[3], x[7], x[11], x[15])
        QR(x[0], x[5], x[10], x[15]) QR(x[1], x[6], x[11], x[12]) QR(x[2], x[7], x[8], x[13]) QR(x[3], x[4], x[9], x[14])
    }
    for (int i = 0; i < 16; i++) st32(out + 4 * i, x[i] + s[i]);
}

void poly1305(const uint8_t key[32], const uint8_t* m, size_t n, uint8_t tag[16]) {
    Poly p(key);
    p.update(m, n);
    p.finish(tag);
}

std::vector<uint8_t> aead_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t* aad, size_t aadn,
                               const uint8_t* pt, size_t n) {
    std::vector<uint8_t> out(n + 16);
    xorstream(key, nonce, pt, n, out.data());
    mac(key, nonce, aad, aadn, out.data(), n, out.data() + n);
    return out;
}

bool aead_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t* aad, size_t aadn,
               const uint8_t* ct, size_t n, std::vector<uint8_t>& pt) {
    if (n < 16) return false;
    n -= 16;
    uint8_t tag[16];
    mac(key, nonce, aad, aadn, ct, n, tag);
    uint8_t diff = 0;
    for (int i = 0; i < 16; i++) diff |= tag[i] ^ ct[n + i];
    if (diff) return false;
    pt.resize(n);
    xorstream(key, nonce, ct, n, pt.data());
    return true;
}

void random_bytes(void* p, size_t n) {
    uint8_t* b = (uint8_t*)p;
    while (n) {
        ssize_t r = getrandom(b, n, 0);
        if (r <= 0) {
            int fd = ::open("/dev/urandom", O_RDONLY);
            if (fd >= 0) { r = ::read(fd, b, n); ::close(fd); }
            if (r <= 0) return;
        }
        b += r; n -= size_t(r);
    }
}

}  // namespace vlan
