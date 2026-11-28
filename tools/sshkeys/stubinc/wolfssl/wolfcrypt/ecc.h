#pragma once
#include "wolfssl/wolfcrypt/memory.h"
#include "wolfssl/wolfcrypt/random.h"
typedef struct { int unused; } ecc_key;
int wc_ecc_init(ecc_key *k);
int wc_ecc_make_key(WC_RNG *r, int keysize, ecc_key *k);
int wc_ecc_free(ecc_key *k);
