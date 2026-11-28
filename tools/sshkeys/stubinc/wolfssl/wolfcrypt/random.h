#pragma once
typedef struct { int unused; } WC_RNG;
int wc_InitRng(WC_RNG *r);
int wc_FreeRng(WC_RNG *r);
