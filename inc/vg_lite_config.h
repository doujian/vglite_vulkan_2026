#ifndef VG_LITE_CONFIG_H
#define VG_LITE_CONFIG_H

/*
 * vg_lite_config.h — central compile-time configuration for VGLite Vulkan backend.
 *
 * Override any macro with -D on the compile command line, e.g.:
 *   cmake -DCMAKE_C_FLAGS="-DVGLITE_BLIT_PERF=0" ...
 *
 * NOTE: the former feature axes VGLITE_TARGET_OPTIMAL / VGLITE_BLIT_MSAA /
 * VGLITE_BLIT_OBB are NO LONGER compile-time macros. They are runtime
 * switches now (single build covers all combinations):
 *   - initial value:   env VGLITE_TARGET_OPTIMAL / VGLITE_BLIT_MSAA /
 *                      VGLITE_BLIT_OBB (0|1), read at vg_lite_init
 *   - runtime switch:  vg_lite_set_target_tiling() / vg_lite_set_blit_msaa()
 *                      / vg_lite_set_blit_obb_mode()
 *   - query:           vg_lite_get_target_tiling() / vg_lite_get_blit_msaa()
 *                      / vg_lite_get_blit_obb_mode()
 */

/* =========================================================================
 * Performance profiling
 * ========================================================================= */

/* Wrap every vkCmdDraw in vg_lite_blit() with GPU timestamps.
 * Auto-falls back to CPU wall-clock timer if GPU timestamps are unavailable.
 * 1 = enable (default), 0 = disable (zero overhead). */
#ifndef VGLITE_BLIT_PERF
#define VGLITE_BLIT_PERF 1
#endif

/* Number of timestamp query slots in the query pool.
 * Each blit consumes 2 slots. Must be >= 2. */
#ifndef VGLITE_TIMESTAMP_QUERY_COUNT
#define VGLITE_TIMESTAMP_QUERY_COUNT 4096
#endif

/* =========================================================================
 * Internal limits
 * ========================================================================= */

#ifndef MAX_PIPELINE_CACHE
#define MAX_PIPELINE_CACHE 64
#endif

#ifndef MAX_SCISSOR_RECTS
#define MAX_SCISSOR_RECTS 16
#endif

#ifndef MAX_PENDING_FB
#define MAX_PENDING_FB 32
#endif

#ifndef MAX_PENDING_DESC
#define MAX_PENDING_DESC 64
#endif

/* Former buffer-tiling axis (VGLITE_TARGET_OPTIMAL / VGLITE_TARGET_TILING)
 * removed — runtime switch now: vg_lite_set_target_tiling() /
 * vg_lite_get_target_tiling(), env VGLITE_TARGET_OPTIMAL=0|1. */

#endif /* VG_LITE_CONFIG_H */
