/* The walker harness's sdkconfig: only what main/display_hal.h reads.
   8 planes (the panels run 7): with the harness's identity gamma table the
   direct write's bit planes give back the exact 8-bit colour, so a frame
   drawn through them hashes like one drawn pixel by pixel (HX_DIRECT). */
#pragma once
#define CONFIG_HUB75_BIT_DEPTH 8
