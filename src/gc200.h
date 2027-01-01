/* Optional Vivante GC200 2D engine wrapper for /dev/c5_2d (OpenCreator Beta 3).
 * 2D-only: fills, copies, alpha-blits, masks, lines, and nearest/smooth scaling.
 * No video decode, no 3D math. Falls back cleanly to CPU/browser if unavailable or hung. */
#ifndef OC_GC200_H
#define OC_GC200_H

#include <stdint.h>
#include "json.h"

void gc200_init(int enabled_default);
void gc200_shutdown(void);

int gc200_is_available(void);
int gc200_is_enabled(void);
void gc200_set_enabled(int enabled);

/* Status JSON for /api/gc200 and /api/state. */
Json *gc200_status_json(void);

/* Offscreen self-test / benchmark (never touches /dev/fb0). */
Json *gc200_bench_json(void);

/* Optional helper: alpha-blit an ARGB8888 sprite over an XRGB8888 buffer in RAM
 * using GC200 DMA buffers when available and enabled. Returns 0 on HW blit, -1 on fallback. */
int gc200_blit_argb_over_xrgb(uint32_t *dst, int dst_w, int dst_h,
                              const uint32_t *src, int src_w, int src_h,
                              int dx, int dy, uint8_t alpha, double *elapsed_ms);

#endif
