#include "vlan_crypto.h"
#include "../../../third_party/monocypher/monocypher.h"
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/random.h>
#include <unistd.h>

namespace vlan {

bool random_bytes(void* p, size_t n) {
    uint8_t* b = (uint8_t*)p;
    while (n) {
        ssize_t r = getrandom(b, n, 0);
        if (r <= 0) {
            int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
            if (fd < 0) return false;
            r = ::read(fd, b, n);
            ::close(fd);
            if (r <= 0) return false;
        }
        b += r; n -= size_t(r);
    }
    return true;
}

void wipe(void* p, size_t n) { crypto_wipe(p, n); }
bool ct_equal32(const uint8_t* a, const uint8_t* b) { return crypto_verify32(a, b) == 0; }

static void hexTag(const uint8_t* h, char out[17]) {
    static const char* X = "0123456789abcdef";
    for (int i = 0; i < 8; i++) { out[2 * i] = X[h[i] >> 4]; out[2 * i + 1] = X[h[i] & 15]; }
    out[16] = 0;
}

bool derive_room(const char* code, size_t n, RoomKeys& out) {
    static const uint8_t salt[16] = {'f','o','2','r','e','/','v','2','/','r','o','o','m','-','k','d'};
    uint8_t* work = (uint8_t*)std::malloc(size_t(ARGON_BLOCKS) * 1024);
    if (!work) return false;
    uint8_t h[64];
    crypto_argon2_config cfg{CRYPTO_ARGON2_ID, ARGON_BLOCKS, ARGON_PASSES, 1};
    crypto_argon2_inputs in{(const uint8_t*)code, salt, uint32_t(n), sizeof salt};
    crypto_argon2(h, sizeof h, work, cfg, in, crypto_argon2_no_extras);
    crypto_wipe(work, size_t(ARGON_BLOCKS) * 1024);
    std::free(work);
    std::memcpy(out.key, h, 32);
    crypto_wipe(h, sizeof h);
    static const char kHello[] = "fo2re/v2 hello", kTag[] = "fo2re/v2 topic";
    crypto_blake2b_keyed(out.hello, 32, out.key, 32, (const uint8_t*)kHello, sizeof kHello - 1);
    uint8_t t[32];
    crypto_blake2b_keyed(t, 32, out.key, 32, (const uint8_t*)kTag, sizeof kTag - 1);
    hexTag(t, out.tag);
    return true;
}

bool new_keypair(uint8_t sk[32], uint8_t pk[32]) {
    if (!random_bytes(sk, 32)) return false;
    crypto_x25519_public_key(pk, sk);
    return true;
}

uint32_t id_of(const uint8_t pk[32]) {
    uint8_t h[4];
    crypto_blake2b(h, 4, pk, 32);
    return (uint32_t(h[0]) | uint32_t(h[1]) << 8 | uint32_t(h[2]) << 16 | uint32_t(h[3]) << 24) | 1u;
}

void fingerprint(const uint8_t pk[32], char out[8]) {
    static const char* A = "23456789ABCDEFGHJKMNPQRSTUVWXYZ";
    uint8_t h[4];
    crypto_blake2b(h, 4, pk, 32);
    for (int i = 0; i < 4; i++) out[i] = A[h[i] % 31];
    out[4] = 0;
}

bool derive_session(const uint8_t roomKey[32], const uint8_t sk[32], const uint8_t mypk[32],
                    const uint8_t peerpk[32], uint8_t tx[32], uint8_t rx[32]) {
    static const uint8_t zero[32] = {0};
    uint8_t shared[32];
    crypto_x25519(shared, sk, peerpk);
    if (crypto_verify32(shared, zero) == 0) return false;   // low order point
    bool lo = std::memcmp(mypk, peerpk, 32) < 0;
    const uint8_t* a = lo ? mypk : peerpk;
    const uint8_t* b = lo ? peerpk : mypk;
    uint8_t msg[16 + 96];
    std::memcpy(msg, "fo2re/v2 session", 16);
    std::memcpy(msg + 16, shared, 32);
    std::memcpy(msg + 48, a, 32);
    std::memcpy(msg + 80, b, 32);
    uint8_t okm[64];
    crypto_blake2b_keyed(okm, 64, roomKey, 32, msg, sizeof msg);
    std::memcpy(tx, lo ? okm : okm + 32, 32);
    std::memcpy(rx, lo ? okm + 32 : okm, 32);
    crypto_wipe(shared, 32); crypto_wipe(msg, sizeof msg); crypto_wipe(okm, 64);
    return true;
}

void aead_seal(const uint8_t key[32], const uint8_t nonce[24], const uint8_t* aad, size_t aadn,
               const uint8_t* pt, size_t n, uint8_t* out) {
    crypto_aead_lock(out, out + n, key, nonce, aad, aadn, pt, n);
}

bool aead_open(const uint8_t key[32], const uint8_t nonce[24], const uint8_t* aad, size_t aadn,
               const uint8_t* ct, size_t n, uint8_t* pt) {
    if (n < 16) return false;
    n -= 16;
#ifdef VLAN_FUZZ_NOAUTH
    // fuzz builds only: skip the tag so the fuzzer reaches the parsers behind authentication
    (void)key; (void)nonce; (void)aad; (void)aadn;
    if (n) std::memcpy(pt, ct, n);
    return true;
#else
    return crypto_aead_unlock(pt, ct + n, key, nonce, aad, aadn, ct, n) == 0;
#endif
}

int crypto_selftest() {
    // RFC 7748 6.1 X25519
    static const uint8_t ska[32] = {0x77,0x07,0x6d,0x0a,0x73,0x18,0xa5,0x7d,0x3c,0x16,0xc1,0x72,0x51,0xb2,0x66,0x45,0xdf,0x4c,0x2f,0x87,0xeb,0xc0,0x99,0x2a,0xb1,0x77,0xfb,0xa5,0x1d,0xb9,0x2c,0x2a};
    static const uint8_t skb[32] = {0x5d,0xab,0x08,0x7e,0x62,0x4a,0x8a,0x4b,0x79,0xe1,0x7f,0x8b,0x83,0x80,0x0e,0xe6,0x6f,0x3b,0xb1,0x29,0x26,0x18,0xb6,0xfd,0x1c,0x2f,0x8b,0x27,0xff,0x88,0xe0,0xeb};
    static const uint8_t want[32] = {0x4a,0x5d,0x9d,0x5b,0xa4,0xce,0x2d,0xe1,0x72,0x8e,0x3b,0xf4,0x80,0x35,0x0f,0x25,0xe0,0x7e,0x21,0xc9,0x47,0xd1,0x9e,0x33,0x76,0xf0,0x9b,0x3c,0x1e,0x16,0x17,0x42};
    uint8_t pa[32], pb[32], s1[32], s2[32];
    crypto_x25519_public_key(pa, ska); crypto_x25519_public_key(pb, skb);
    crypto_x25519(s1, ska, pb); crypto_x25519(s2, skb, pa);
    if (std::memcmp(s1, want, 32) || std::memcmp(s2, want, 32)) return 1;
    // session keys agree and are directional
    uint8_t rk[32], t1[32], r1[32], t2[32], r2[32];
    random_bytes(rk, 32);
    if (!derive_session(rk, ska, pa, pb, t1, r1) || !derive_session(rk, skb, pb, pa, t2, r2)) return 2;
    if (std::memcmp(t1, r2, 32) || std::memcmp(r1, t2, 32) || !std::memcmp(t1, r1, 32)) return 3;
    // a different room key gives different session keys
    uint8_t rk2[32], t3[32], r3[32];
    random_bytes(rk2, 32);
    derive_session(rk2, ska, pa, pb, t3, r3);
    if (!std::memcmp(t1, t3, 32)) return 4;
    // low order point refused
    uint8_t zero[32] = {0};
    if (derive_session(rk, ska, pa, zero, t3, r3)) return 5;
    // AEAD round trip, tamper detection (skipped in the no-auth fuzz build)
    uint8_t nonce[24] = {1,2,3}, aad[12] = {9}, pt[40], ct[56], back[40];
    for (int i = 0; i < 40; i++) pt[i] = uint8_t(i * 7);
    aead_seal(rk, nonce, aad, 12, pt, 40, ct);
    if (!aead_open(rk, nonce, aad, 12, ct, 56, back) || std::memcmp(back, pt, 40)) return 6;
#ifndef VLAN_FUZZ_NOAUTH
    ct[5] ^= 1;
    if (aead_open(rk, nonce, aad, 12, ct, 56, back)) return 7;
    ct[5] ^= 1; aad[0] ^= 1;
    if (aead_open(rk, nonce, aad, 12, ct, 56, back)) return 8;
#endif
    // KDF is deterministic
    RoomKeys a, b;
    if (!derive_room("ABCD2345", 8, a) || !derive_room("ABCD2345", 8, b) || std::memcmp(a.key, b.key, 32) || std::strcmp(a.tag, b.tag)) return 9;
    if (!derive_room("ABCD2346", 8, b) || !std::memcmp(a.key, b.key, 32)) return 10;
    return 0;
}

}  // namespace vlan
