/* File-backed MFi signing, shared by the daemon and the wireless hook.
 * Implemented in file_mfi.c against libcrypto via dlopen. */
#ifndef FILE_MFI_H
#define FILE_MFI_H

#include <stddef.h>
#include <stdint.h>

#define FILE_MFI_RSA 1
#define FILE_MFI_EC_P256 2

int file_mfi_key_type(const uint8_t *key, unsigned key_len);
int file_mfi_match(const uint8_t *cert, unsigned cert_len,
                   const uint8_t *key, unsigned key_len);
int file_mfi_sign_rsa(const uint8_t *key, unsigned key_len,
                      const uint8_t digest[20], uint8_t sig[128],
                      unsigned *sig_len);
int file_mfi_sign_ecdsa_raw(const uint8_t *key, unsigned key_len,
                            const uint8_t digest[32], uint8_t sig[64]);
int file_mfi_sha256(const uint8_t *data, size_t len, uint8_t out[32]);

#endif
