// Thin wrappers over Monocypher (XChaCha20-Poly1305, X25519, BLAKE2b, Argon2id).
#pragma once
#include <cstddef>
#include <cstdint>

namespace vlan {

constexpr uint32_t ARGON_BLOCKS = 16384;   // 16 MiB
constexpr uint32_t ARGON_PASSES = 3;

bool random_bytes(void* p, size_t n);      // false = no entropy, caller must abort
void wipe(void* p, size_t n);
bool ct_equal32(const uint8_t* a, const uint8_t* b);

struct RoomKeys { uint8_t key[32]; uint8_t hello[32]; char tag[17]; };
// Argon2id over the normalised room code. The code itself never leaves the device.
bool derive_room(const char* code, size_t n, RoomKeys& out);

bool new_keypair(uint8_t sk[32], uint8_t pk[32]);
uint32_t id_of(const uint8_t pk[32]);      // 31-bit member id (odd, never 0)
void fingerprint(const uint8_t pk[32], char out[8]);   // 4 chars + NUL, display only
// Pairwise session keys: BLAKE2b(roomKey; x25519 secret, both public keys). The room key only
// authenticates the exchange. Returns false for low-order peer keys.
bool derive_session(const uint8_t roomKey[32], const uint8_t sk[32], const uint8_t mypk[32],
                    const uint8_t peerpk[32], uint8_t tx[32], uint8_t rx[32]);

// XChaCha20-Poly1305. out has n+16 bytes (ciphertext || tag).
void aead_seal(const uint8_t key[32], const uint8_t nonce[24], const uint8_t* aad, size_t aadn,
               const uint8_t* pt, size_t n, uint8_t* out);
// ct holds n bytes including the 16 byte tag; pt gets n-16 bytes. false on auth failure.
bool aead_open(const uint8_t key[32], const uint8_t nonce[24], const uint8_t* aad, size_t aadn,
               const uint8_t* ct, size_t n, uint8_t* pt);

int crypto_selftest();   // 0 = ok

}  // namespace vlan
