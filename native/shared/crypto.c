#include "transport.h"
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
int cn_random(void *out, size_t n) {
    return n <= UINT32_MAX && BCryptGenRandom(NULL, out, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

int cn_hmac(const uint8_t key[32], const void *data, size_t n, uint8_t out[32]) {
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    int ok = n <= UINT32_MAX && BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG) == 0 &&
        BCryptCreateHash(alg, &hash, NULL, 0, (PUCHAR)key, 32, 0) == 0 &&
        BCryptHashData(hash, (PUCHAR)data, (ULONG)n, 0) == 0 && BCryptFinishHash(hash, out, 32, 0) == 0;
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

int cn_aes(int encrypt, const uint8_t key[32], const uint8_t iv[16], const uint8_t *in,
           uint32_t n, uint8_t *out, uint32_t cap, uint32_t *written) {
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_KEY_HANDLE k = NULL;
    uint8_t ivcopy[16];
    ULONG len = 0;
    memcpy(ivcopy, iv, 16);
    int ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, NULL, 0) == 0 &&
        BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_CBC, sizeof(BCRYPT_CHAIN_MODE_CBC), 0) == 0 &&
        BCryptGenerateSymmetricKey(alg, &k, NULL, 0, (PUCHAR)key, 32, 0) == 0;
    if (ok) ok = (encrypt ? BCryptEncrypt(k, (PUCHAR)in, n, NULL, ivcopy, 16, out, cap, &len, BCRYPT_BLOCK_PADDING)
                      : BCryptDecrypt(k, (PUCHAR)in, n, NULL, ivcopy, 16, out, cap, &len, BCRYPT_BLOCK_PADDING)) == 0;
    if (k) BCryptDestroyKey(k);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    *written = len;
    return ok;
}
#elif defined(__APPLE__)
#include <Security/Security.h>
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonHMAC.h>
int cn_random(void *out, size_t n) {
    return SecRandomCopyBytes(kSecRandomDefault, n, out) == errSecSuccess;
}

int cn_hmac(const uint8_t key[32], const void *data, size_t n, uint8_t out[32]) {
    CCHmac(kCCHmacAlgSHA256, key, 32, data, n, out);
    return 1;
}

int cn_aes(int encrypt, const uint8_t key[32], const uint8_t iv[16], const uint8_t *in,
           uint32_t n, uint8_t *out, uint32_t cap, uint32_t *written) {
    size_t len = 0;
    CCCryptorStatus status = CCCrypt(encrypt ? kCCEncrypt : kCCDecrypt, kCCAlgorithmAES, kCCOptionPKCS7Padding,
        key, 32, iv, in, n, out, cap, &len);
    *written = (uint32_t)len;
    return status == kCCSuccess;
}
#else
// Test-only adapter; not shipped in either application.
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
int cn_random(void *out, size_t n) {
    return n <= 2147483647 && RAND_bytes(out, (int)n) == 1;
}

int cn_hmac(const uint8_t key[32], const void *data, size_t n, uint8_t out[32]) {
    unsigned len = 0;
    return HMAC(EVP_sha256(), key, 32, data, n, out, &len) != NULL && len == 32;
}

int cn_aes(int encrypt, const uint8_t key[32], const uint8_t iv[16], const uint8_t *in,
           uint32_t n, uint8_t *out, uint32_t cap, uint32_t *written) {
    if (cap < n + 16 || n > CN_LIMIT + 16) return 0;
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    int a = 0, b = 0;
    int ok = ctx && EVP_CipherInit_ex(ctx, EVP_aes_256_cbc(), NULL, key, iv, encrypt) == 1 &&
        EVP_CipherUpdate(ctx, out, &a, in, (int)n) == 1 && EVP_CipherFinal_ex(ctx, out + a, &b) == 1;
    EVP_CIPHER_CTX_free(ctx);
    *written = (uint32_t)(a + b);
    return ok;
}
#endif
void cn_zero(void *p, size_t n) {
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (n--) *v++ = 0;
}
