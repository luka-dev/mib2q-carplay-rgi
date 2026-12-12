/* File-backed MFi signing, shared by the daemon and the wireless hook.
 * Implemented in qnx_filemfi.c against libcrypto via dlopen. */
#ifndef MHI2Q_FILEMFI_H
#define MHI2Q_FILEMFI_H

#include <stddef.h>
#include <stdint.h>

#define MHI2Q_FILEMFI_RSA 1
#define MHI2Q_FILEMFI_EC_P256 2

int mhi2q_filemfi_key_type(const uint8_t *key, unsigned key_len);
int mhi2q_filemfi_match(const uint8_t *cert, unsigned cert_len,
                        const uint8_t *key, unsigned key_len);
int mhi2q_filemfi_sign_rsa(const uint8_t *key, unsigned key_len,
                           const uint8_t digest[20], uint8_t sig[128],
                           unsigned *sig_len);
int mhi2q_filemfi_sign_ecdsa_raw(const uint8_t *key, unsigned key_len,
                                 const uint8_t digest[32], uint8_t sig[64]);
int mhi2q_filemfi_sha256(const uint8_t *data, size_t len, uint8_t out[32]);

#endif
