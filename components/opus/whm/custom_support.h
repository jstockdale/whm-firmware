/* WHM (0.76.0-rc4): libopus's allocations, routed (os_support.h includes
 * this file when CUSTOM_SUPPORT is defined - the build's only addition to
 * the upstream sources, which are unmodified; WHM-VENDOR.md).
 *
 * On the panel every allocation goes to PSRAM: the decoder's state (~26 KB
 * for 48 kHz stereo) and the pseudo-stack (NONTHREADSAFE_PSEUDOSTACK,
 * GLOBAL_STACK_SIZE bytes, allocated once at the first decode). Internal
 * RAM is what the panel is short of (rc4's SSH margin). On a computer (the
 * host tests) plain malloc - with WHM_OPUS_SCRATCH_HOOK the tests supply
 * the scratch themselves, to measure how much of it a decode uses.
 *
 * NONTHREADSAFE_PSEUDOSTACK: one global stack - only one task may decode
 * at a time (on the panel: the live audio pump, mp3_player.c, Mode L). */
#ifndef WHM_OPUS_CUSTOM_SUPPORT_H
#define WHM_OPUS_CUSTOM_SUPPORT_H
#include <stdlib.h>
#include <string.h>
#include "opus_defines.h"                 /* OPUS_INLINE */

#define OVERRIDE_OPUS_ALLOC
#define OVERRIDE_OPUS_FREE
#define OVERRIDE_OPUS_ALLOC_SCRATCH

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
static OPUS_INLINE void *opus_alloc(size_t size)
{
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
static OPUS_INLINE void *opus_alloc_scratch(size_t size)
{
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
static OPUS_INLINE void opus_free(void *ptr) { heap_caps_free(ptr); }
#else
static OPUS_INLINE void *opus_alloc(size_t size) { return malloc(size); }
#ifdef WHM_OPUS_SCRATCH_HOOK
void *whm_opus_scratch(size_t size);       /* the host test's */
static OPUS_INLINE void *opus_alloc_scratch(size_t size)
{
    return whm_opus_scratch(size);
}
#else
static OPUS_INLINE void *opus_alloc_scratch(size_t size) { return malloc(size); }
#endif
static OPUS_INLINE void opus_free(void *ptr) { free(ptr); }
#endif

#endif
