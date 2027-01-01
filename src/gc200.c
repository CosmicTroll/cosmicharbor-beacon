#define _GNU_SOURCE
#include "gc200.h"
#include "c5_2d.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define GC200_DEV "/dev/c5_2d"
#define GC200_STRIDE_ALIGN(x) (((uint32_t)(x) + 15U) & ~15U)
#define GC200_PAGE_ALIGN(x, ps) (((size_t)(x) + ((ps) - 1U)) & ~((ps) - 1U))

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_fd = -1;
static int g_avail = 0;
static int g_enabled = 1;
static int g_hung = 0;
static struct c5_2d_info g_info;
static double g_last_blit_ms = -1.0;
static char g_err[128] = "not initialized";

static double mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}

static void gc200_close_locked(void)
{
    if (g_fd >= 0) {
        close(g_fd);
        g_fd = -1;
    }
    g_avail = 0;
}

void gc200_init(int enabled_default)
{
    pthread_mutex_lock(&g_mu);
    g_enabled = enabled_default ? 1 : 0;
    g_hung = 0;
    g_last_blit_ms = -1.0;
    memset(&g_info, 0, sizeof(g_info));
    gc200_close_locked();

    g_fd = open(GC200_DEV, O_RDWR | O_CLOEXEC);
    if (g_fd < 0) {
        snprintf(g_err, sizeof(g_err), "%s", strerror(errno));
        LOGI("gc200: %s unavailable (%s); using CPU/browser fallback", GC200_DEV, g_err);
        pthread_mutex_unlock(&g_mu);
        return;
    }
    if (ioctl(g_fd, C5_2D_IOC_INFO, &g_info) < 0) {
        snprintf(g_err, sizeof(g_err), "INFO failed: %s", strerror(errno));
        LOGW("gc200: %s", g_err);
        gc200_close_locked();
        pthread_mutex_unlock(&g_mu);
        return;
    }
    if (g_info.version < 1 || g_info.max_jobs == 0 || g_info.max_buffer == 0) {
        snprintf(g_err, sizeof(g_err), "unsupported c5_2d ABI version %u", g_info.version);
        LOGW("gc200: %s", g_err);
        gc200_close_locked();
        pthread_mutex_unlock(&g_mu);
        return;
    }
    g_avail = 1;
    g_err[0] = '\0';
    LOGI("gc200: ready (abi v%u, max_jobs=%u, max_buf=%u)",
         g_info.version, g_info.max_jobs, g_info.max_buffer);
    pthread_mutex_unlock(&g_mu);
}

void gc200_shutdown(void)
{
    pthread_mutex_lock(&g_mu);
    gc200_close_locked();
    pthread_mutex_unlock(&g_mu);
}

int gc200_is_available(void)
{
    int ok;
    pthread_mutex_lock(&g_mu);
    ok = g_avail && !g_hung;
    pthread_mutex_unlock(&g_mu);
    return ok;
}

int gc200_is_enabled(void)
{
    int en;
    pthread_mutex_lock(&g_mu);
    en = g_enabled;
    pthread_mutex_unlock(&g_mu);
    return en;
}

void gc200_set_enabled(int enabled)
{
    pthread_mutex_lock(&g_mu);
    g_enabled = enabled ? 1 : 0;
    pthread_mutex_unlock(&g_mu);
}

Json *gc200_status_json(void)
{
    Json *o = jobj();
    pthread_mutex_lock(&g_mu);
    jset(o, "device", jstr(GC200_DEV));
    jset(o, "available", jbool(g_avail && !g_hung));
    jset(o, "enabled", jbool(g_enabled));
    jset(o, "hung", jbool(g_hung));
    jset(o, "version", jint((long long)g_info.version));
    jset(o, "screen_size", jint((long long)g_info.screen_size));
    jset(o, "spare_size", jint((long long)g_info.spare_size));
    jset(o, "max_jobs", jint((long long)g_info.max_jobs));
    jset(o, "max_buffer", jint((long long)g_info.max_buffer));
    jset(o, "mode", jstr("2d-only"));
    if (g_last_blit_ms >= 0.0)
        jset(o, "last_blit_ms", jdbl(g_last_blit_ms));
    else
        jset(o, "last_blit_ms", jnull());
    if (g_err[0])
        jset(o, "error", jstr(g_err));
    pthread_mutex_unlock(&g_mu);
    return o;
}

static int gc200_alloc_map_locked(uint32_t bytes, struct c5_2d_alloc *al, void **map_out, size_t *map_len)
{
    long ps_l = sysconf(_SC_PAGESIZE);
    size_t ps = ps_l > 0 ? (size_t)ps_l : 4096U;
    size_t sz = GC200_PAGE_ALIGN(bytes, ps);
    void *m;

    memset(al, 0, sizeof(*al));
    al->size = (uint32_t)sz;
    al->flags = 0;
    if (ioctl(g_fd, C5_2D_IOC_ALLOC, al) < 0)
        return -1;
    m = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, g_fd, (off_t)al->buffer * (off_t)ps);
    if (m == MAP_FAILED)
        return -1;
    *map_out = m;
    *map_len = sz;
    return 0;
}

Json *gc200_bench_json(void)
{
    Json *out = jobj();
    const uint16_t W = 320, H = 180;
    const uint32_t stride = GC200_STRIDE_ALIGN(W * 4U);
    const uint32_t bytes = stride * H;
    struct c5_2d_alloc dst_a, src_a;
    void *dst_m = NULL, *src_m = NULL;
    size_t dst_len = 0, src_len = 0;
    struct c5_2d_job job;
    struct c5_2d_submit sub;
    double t0, dt;

    pthread_mutex_lock(&g_mu);
    if (!g_avail || g_hung || g_fd < 0) {
        jset(out, "ok", jbool(0));
        jset(out, "error", jstr(g_err[0] ? g_err : "GC200 unavailable"));
        pthread_mutex_unlock(&g_mu);
        return out;
    }
    if (bytes > g_info.max_buffer) {
        jset(out, "ok", jbool(0));
        jset(out, "error", jstr("benchmark buffer exceeds max_buffer"));
        pthread_mutex_unlock(&g_mu);
        return out;
    }
    if (gc200_alloc_map_locked(bytes, &dst_a, &dst_m, &dst_len) < 0) {
        jset(out, "ok", jbool(0));
        jset(out, "error", jstr(strerror(errno)));
        pthread_mutex_unlock(&g_mu);
        return out;
    }
    if (gc200_alloc_map_locked(bytes, &src_a, &src_m, &src_len) < 0) {
        int e = errno;
        munmap(dst_m, dst_len);
        jset(out, "ok", jbool(0));
        jset(out, "error", jstr(strerror(e)));
        pthread_mutex_unlock(&g_mu);
        return out;
    }

    memset(dst_m, 0x20, bytes);
    memset(src_m, 0x80, bytes);

    memset(&job, 0, sizeof(job));
    job.op = C5_2D_BLEND;
    job.turn = C5_2D_TURN_0;
    job.alpha = 180;
    job.dst.buffer = dst_a.buffer;
    job.dst.offset = 0;
    job.dst.stride = stride;
    job.dst.width = W;
    job.dst.height = H;
    job.dst.format = C5_2D_XRGB8888;
    job.src.buffer = src_a.buffer;
    job.src.offset = 0;
    job.src.stride = stride;
    job.src.width = W;
    job.src.height = H;
    job.src.format = C5_2D_ARGB8888;
    job.x = 0;
    job.y = 0;
    job.w = W;
    job.h = H;

    memset(&sub, 0, sizeof(sub));
    sub.jobs = (uint64_t)(uintptr_t)&job;
    sub.count = 1;

    t0 = mono_ms();
    if (ioctl(g_fd, C5_2D_IOC_SUBMIT, &sub) < 0) {
        int e = errno;
        munmap(src_m, src_len);
        munmap(dst_m, dst_len);
        jset(out, "ok", jbool(0));
        jset(out, "error", jstr(strerror(e)));
        pthread_mutex_unlock(&g_mu);
        return out;
    }
    if (ioctl(g_fd, C5_2D_IOC_WAIT, &sub.fence) < 0) {
        int e = errno;
        if (e == EIO) {
            g_hung = 1;
            snprintf(g_err, sizeof(g_err), "GC200 hang (EIO); reboot required to reset engine");
            LOGE("gc200: %s", g_err);
        }
        munmap(src_m, src_len);
        munmap(dst_m, dst_len);
        jset(out, "ok", jbool(0));
        jset(out, "error", jstr(strerror(e)));
        pthread_mutex_unlock(&g_mu);
        return out;
    }
    dt = mono_ms() - t0;
    g_last_blit_ms = dt;

    munmap(src_m, src_len);
    munmap(dst_m, dst_len);

    jset(out, "ok", jbool(1));
    jset(out, "width", jint(W));
    jset(out, "height", jint(H));
    jset(out, "op", jstr("C5_2D_BLEND"));
    jset(out, "elapsed_ms", jdbl(dt));
    pthread_mutex_unlock(&g_mu);
    return out;
}

int gc200_blit_argb_over_xrgb(uint32_t *dst, int dst_w, int dst_h,
                              const uint32_t *src, int src_w, int src_h,
                              int dx, int dy, uint8_t alpha, double *elapsed_ms)
{
    uint32_t dst_stride, src_stride, dst_bytes, src_bytes;
    struct c5_2d_alloc dst_a, src_a;
    void *dst_m = NULL, *src_m = NULL;
    size_t dst_len = 0, src_len = 0;
    struct c5_2d_job job;
    struct c5_2d_submit sub;
    int y, w, h;
    double t0, dt;

    if (!dst || !src || dst_w <= 0 || dst_h <= 0 || src_w <= 0 || src_h <= 0)
        return -1;
    if (dx < 0 || dy < 0 || dx >= dst_w || dy >= dst_h)
        return -1;
    w = src_w;
    h = src_h;
    if (dx + w > dst_w) w = dst_w - dx;
    if (dy + h > dst_h) h = dst_h - dy;

    dst_stride = GC200_STRIDE_ALIGN((uint32_t)dst_w * 4U);
    src_stride = GC200_STRIDE_ALIGN((uint32_t)src_w * 4U);
    dst_bytes = dst_stride * (uint32_t)dst_h;
    src_bytes = src_stride * (uint32_t)src_h;

    pthread_mutex_lock(&g_mu);
    if (!g_avail || !g_enabled || g_hung || g_fd < 0) {
        pthread_mutex_unlock(&g_mu);
        return -1;
    }
    if (dst_bytes > g_info.max_buffer || src_bytes > g_info.max_buffer) {
        pthread_mutex_unlock(&g_mu);
        return -1;
    }
    if (gc200_alloc_map_locked(dst_bytes, &dst_a, &dst_m, &dst_len) < 0) {
        pthread_mutex_unlock(&g_mu);
        return -1;
    }
    if (gc200_alloc_map_locked(src_bytes, &src_a, &src_m, &src_len) < 0) {
        munmap(dst_m, dst_len);
        pthread_mutex_unlock(&g_mu);
        return -1;
    }

    for (y = 0; y < dst_h; y++)
        memcpy((uint8_t *)dst_m + (size_t)y * dst_stride, dst + (size_t)y * dst_w, (size_t)dst_w * 4U);
    for (y = 0; y < src_h; y++)
        memcpy((uint8_t *)src_m + (size_t)y * src_stride, src + (size_t)y * src_w, (size_t)src_w * 4U);

    memset(&job, 0, sizeof(job));
    job.op = C5_2D_BLEND;
    job.turn = C5_2D_TURN_0;
    job.alpha = alpha;
    job.dst.buffer = dst_a.buffer;
    job.dst.offset = 0;
    job.dst.stride = dst_stride;
    job.dst.width = (uint16_t)dst_w;
    job.dst.height = (uint16_t)dst_h;
    job.dst.format = C5_2D_XRGB8888;
    job.src.buffer = src_a.buffer;
    job.src.offset = 0;
    job.src.stride = src_stride;
    job.src.width = (uint16_t)src_w;
    job.src.height = (uint16_t)src_h;
    job.src.format = C5_2D_ARGB8888;
    job.x = (uint16_t)dx;
    job.y = (uint16_t)dy;
    job.w = (uint16_t)w;
    job.h = (uint16_t)h;

    memset(&sub, 0, sizeof(sub));
    sub.jobs = (uint64_t)(uintptr_t)&job;
    sub.count = 1;

    t0 = mono_ms();
    if (ioctl(g_fd, C5_2D_IOC_SUBMIT, &sub) < 0 || ioctl(g_fd, C5_2D_IOC_WAIT, &sub.fence) < 0) {
        if (errno == EIO) {
            g_hung = 1;
            snprintf(g_err, sizeof(g_err), "GC200 hang (EIO); reboot required to reset engine");
            LOGE("gc200: %s", g_err);
        }
        munmap(src_m, src_len);
        munmap(dst_m, dst_len);
        pthread_mutex_unlock(&g_mu);
        return -1;
    }
    dt = mono_ms() - t0;
    g_last_blit_ms = dt;
    if (elapsed_ms) *elapsed_ms = dt;

    for (y = 0; y < dst_h; y++)
        memcpy(dst + (size_t)y * dst_w, (const uint8_t *)dst_m + (size_t)y * dst_stride, (size_t)dst_w * 4U);

    munmap(src_m, src_len);
    munmap(dst_m, dst_len);
    pthread_mutex_unlock(&g_mu);
    return 0;
}
