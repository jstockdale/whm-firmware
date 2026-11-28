#pragma once
#include "wolfssl/wolfcrypt/ecc.h"
int wc_EccKeyToDer(ecc_key *k, byte *out, word32 inLen);
