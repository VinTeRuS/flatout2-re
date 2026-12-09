// ChaCha20-Poly1305 (RFC 8439), dependency free.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace vlan {

void chacha_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t out[64]);
// out = ciphertext || 16 byte tag
std::vector<uint8_t> aead_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t* aad, size_t aadn,
                               const uint8_t* pt, size_t n);
// returns false when authentication fails
bool aead_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t* aad, size_t aadn,
               const uint8_t* ct, size_t n, std::vector<uint8_t>& pt);
void poly1305(const uint8_t key[32], const uint8_t* m, size_t n, uint8_t tag[16]);
void random_bytes(void* p, size_t n);

}  // namespace vlan
