/* The REAL main/whm_media.c, unmodified, plus read-only accessors for the
 * video harness. run_video_harness.sh renames every global symbol per
 * panel (u0_, u1_, u2_): N panels in one process, each with its statics. */
#include "whm_media.c"
#if HV_LVL
#include "whm_jpeg.c"                 /* (rc3) its frames' decoder and dither */
#include "whm_color.c"
#endif
#if HV_SND
#include "whm_la_pkt.c"               /* (rc4) the sound's packet check */
#endif
#include "hv.h"

#if !HV_OLD
int     hv_media_state(void) { return s_state; }
int64_t hv_media_shown_due(void) { return s_shown_due; }
uint32_t hv_media_nidx(void) { return s_fp.nidx; }
uint32_t hv_media_nframes(void) { return s_fp.nframes; }
int32_t hv_media_shown_fi(void) { return s_fp.shown; }
int     hv_media_file_open(void) { return s_fp.f != NULL; }
int64_t hv_media_start(void) { return s_fp.start; }
int     hv_media_ring_alloc(void) { return s_arena != NULL; }
int     hv_media_cache_ok(void) { return s_cache_ok; }
uint32_t hv_media_drop(int rc)
{
    return rc < 0 && -rc < (int)(sizeof(s_st.drop) / sizeof(s_st.drop[0]))
           ? s_st.drop[-rc] : 0;
}
uint32_t hv_media_shown(void) { return s_st.frames_shown; }
uint32_t hv_media_reanchors(void) { return s_st.reanchors; }
#else   /* a pre-0.74.1 tree: the same questions, its own statics */
int     hv_media_state(void) { return s_f ? 1 : s_live ? 2 : 0; }
int64_t hv_media_shown_due(void) { return 0; }
uint32_t hv_media_nidx(void) { return s_f ? s_h.nframes : 0; }
uint32_t hv_media_nframes(void) { return s_f ? s_h.nframes : 0; }
int32_t hv_media_shown_fi(void) { return s_last_fi; }
int     hv_media_file_open(void) { return s_f != NULL; }
int64_t hv_media_start(void) { return s_start; }
int     hv_media_ring_alloc(void) { return s_lv[0].buf != NULL; }
int     hv_media_cache_ok(void) { return 0; }
uint32_t hv_media_drop(int rc) { (void)rc; return 0; }
uint32_t hv_media_shown(void) { return 0; }
uint32_t hv_media_reanchors(void) { return 0; }
#endif
