#pragma once
#include <stdint.h>
/* RM67162 init sequence reproduced VERBATIM from
 * LilyGo-AMOLED-Series src/initSequence.cpp
 * MIT License, Copyright (c) 2023 TTGO
 * (landscape 0x36=0x60, RGB565 0x3A=0x55, brightness ramp baked in)
 */
#define AMOLED_DEFAULT_BRIGHTNESS 175
typedef struct { uint8_t cmd; uint8_t data[4]; uint8_t len; } rm_cmd_t;
static const rm_cmd_t rm67162_cmd[] = {
    {0xFE, {0x00}, 0x01},
    {0x11, {0x00}, 0x80},
    {0xFE, {0x05}, 0x01},
    {0x05, {0x05}, 0x01},
    {0xFE, {0x01}, 0x01},
    {0x73, {0x25}, 0x01},
    {0xFE, {0x00}, 0x01},
    {0x36, {0x60}, 0x01},
    {0x3A, {0x55}, 0x01},
    {0x51, {0x00}, 0x01},
    {0x35, {0x00}, 0x01},   /* TEON, vblank-only - the port-doc's
                                deferred line, cashed (tearing fix) */
    {0x29, {0x00}, 0x80},
    {0x51, {AMOLED_DEFAULT_BRIGHTNESS}, 0x01},
};
