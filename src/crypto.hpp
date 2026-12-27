#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace hexdesk {

using Bytes = std::vector<uint8_t>;

struct Sha256 {
    uint32_t h[8];
    uint64_t len = 0;
    uint8_t buf[64];
    size_t blen = 0;
    Sha256();
    void update(const void* data, size_t n);
    void final(uint8_t out[32]);
private:
    void block(const uint8_t* p);
};

void sha256(const void* data, size_t n, uint8_t out[32]);
void hmac_sha256(const uint8_t* key, size_t klen, const uint8_t* msg, size_t mlen, uint8_t out[32]);
void pbkdf2_sha256(const std::string& password, const uint8_t* salt, size_t slen,
                   uint32_t iterations, uint8_t* out, size_t outlen);
void hkdf_sha256(const uint8_t* ikm, size_t ilen, const uint8_t* salt, size_t slen,
                 const uint8_t* info, size_t infolen, uint8_t* out, size_t outlen);

void aead_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t* aad, size_t alen,
               const uint8_t* pt, size_t n, uint8_t* out);
bool aead_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t* aad, size_t alen,
               const uint8_t* ct, size_t n_with_tag, uint8_t* out);

void x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]);
void x25519_base(uint8_t pub[32], const uint8_t priv[32]);

void random_bytes(void* out, size_t n);
bool ct_equal(const uint8_t* a, const uint8_t* b, size_t n);
void secure_zero(void* p, size_t n);

}
