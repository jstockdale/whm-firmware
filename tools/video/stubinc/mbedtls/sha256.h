/* video harness: a NON-cryptographic stand-in (equal input -> equal
 * digest is all the manifest code needs on the host) */
#pragma once
#include <stdint.h>
#include <stddef.h>
typedef struct { uint64_t h[4]; } mbedtls_sha256_context;
void mbedtls_sha256_init(mbedtls_sha256_context *c);
int mbedtls_sha256_starts(mbedtls_sha256_context *c, int is224);
int mbedtls_sha256_update(mbedtls_sha256_context *c, const unsigned char *in, size_t n);
int mbedtls_sha256_finish(mbedtls_sha256_context *c, unsigned char out[32]);
void mbedtls_sha256_free(mbedtls_sha256_context *c);
