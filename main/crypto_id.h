/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 John Stockdale (jstockdale@gmail.com)
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
void        whm_id_init(void);
bool        whm_id_ready(void);                 /* (rc9) identity + pins loaded */
const uint8_t *whm_id_pk(void);                 /* ed 32B */
const uint8_t *whm_id_xpk(void);                /* x25519 32B */
void        whm_id_xshared(const uint8_t their_xpk[32],
                           uint8_t out[32]);
void        whm_id_sign(const uint8_t *m, size_t n, uint8_t sig[64]);
bool        whm_id_verify(const uint8_t pk[32], const uint8_t *m,
                          size_t n, const uint8_t sig[64]);
void        whm_id_fp(const uint8_t pk[32], char out[17]);
void        whm_id_hex(const uint8_t k[32], char out[65]);
bool        whm_id_unhex(const char *s, uint8_t k[32]);   /* 64 hex digits */
/* (rc9) THE VERIFY BUDGET: the receive task's Ed25519 checks, 10 a second
   (20 at once); false = over it, the datagram is dropped and counted */
bool        whm_id_verify_budget(void);
uint32_t    whm_id_verify_refused(void);

/* ---- the pin store (rc9: approved pins in NVS, pending ones in RAM) ---- */
#define WHM_PIN_MAX  8
#define WHM_PEND_MAX 8
bool        whm_pin_get(const char *name, uint8_t pk[32]);     /* approved */
bool        whm_pinx_get(const char *name, uint8_t xpk[32]);   /* approved, with
                                                                  an exchange key */
bool        whm_pin_approved(const char *name);
bool        whm_pin_approved_ci(const char *name);   /* any case (mDNS) */
int         whm_pin_count(void);
/* an IDENT heard (the receive task): name, its keys, and - a signed (rc9)
   IDENT - the signed bytes and the signature; NULL sig = an unsigned rc8
   IDENT. Checks the signature only when the answer depends on it. */
enum {
    WHM_PI_SAME,        /* approved, nothing new */
    WHM_PI_CONFIRMED,   /* approved: a signed IDENT confirmed its exchange key */
    WHM_PI_XLEARNED,    /* approved: its exchange key, first known (signed) */
    WHM_PI_XUPDATED,    /* approved: its exchange key replaced (signed) */
    WHM_PI_XREFUSED,    /* approved: an unsigned IDENT with another exchange key */
    WHM_PI_MISMATCH,    /* approved with another Ed25519 key: refused */
    WHM_PI_PEND_NEW,    /* not approved: now pending */
    WHM_PI_PEND_SEEN,   /* pending already */
    WHM_PI_PEND_SIGNED, /* pending: a signed IDENT confirmed its exchange key */
    WHM_PI_PEND_DISPUTED, /* pending: unsigned IDENTs disagree on its exchange key */
    WHM_PI_PEND_FULL,   /* not approved; the pending list is full of live ones */
    WHM_PI_BADSIG,      /* the signature fails: nothing changed */
    WHM_PI_BUSY,        /* over the verify budget: nothing changed */
    WHM_PI_BADNAME,     /* not a name a pin can have */
};
int         whm_pin_ident(const char *name, const uint8_t pk[32],
                          const uint8_t xpk[32], const uint8_t *msg,
                          size_t mlen, const uint8_t *sig);
/* approve: key = NULL (the one pending identity of that name), a 16-digit
   fingerprint, or the whole Ed25519 key in 64 hex digits; replace = an
   approved pin with another key may be replaced (the anchor's line).
   0 = approved; 1 = already approved with that key; < 0 = refused. It
   prints what happened either way, then tail. */
int         whm_pin_approve(const char *name, const char *key, bool replace,
                            uint8_t pk_out[32], const char *tail);
/* forget an approved pin and every pending identity of the name: what it
   dropped - WHM_FORGOT_NONE, _PENDING (heard only: it never had the fleet
   key, so the anchor mints no new one), or _APPROVED */
enum { WHM_FORGOT_NONE = 0, WHM_FORGOT_PENDING = 1, WHM_FORGOT_APPROVED = 2 };
int         whm_pin_forget(const char *name);
typedef struct { char name[16]; uint8_t pk[32]; bool x, xs; } whm_pin_info_t;
typedef struct { char name[16]; uint8_t pk[32]; uint8_t xst;
                 uint32_t heard; int64_t first_us, last_us; } whm_pend_info_t;
enum { WHM_XS_NONE, WHM_XS_UNSIGNED, WHM_XS_SIGNED, WHM_XS_DISPUTED };
int         whm_pin_snapshot(whm_pin_info_t *out, int max);
int         whm_pend_snapshot(whm_pend_info_t *out, int max);
int         whm_pend_count(void);
bool        whm_pin_at(int i, whm_pin_info_t *out);    /* one at a time */
bool        whm_pend_at(int i, whm_pend_info_t *out);
