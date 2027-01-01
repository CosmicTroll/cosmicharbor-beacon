/* OC Camera Tuner - live camera controls for the Creator 5, native C.
 * The idea and the starting values come from opencreator-camera-tuner-plugin by CosmicHarbor (MIT). */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <malloc.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "camera.h"
#include "gc200.h"
#include "json.h"
#include "util.h"

#ifndef __GLIBC__
#define malloc_trim(x) ((void)(x))           /* musl gives memory back by itself */
#endif

#define VERSION "0.4.4"
#define WEB_PORT 8796
#define MAX_BODY 65536
#define MAX_CONN 12
#define MAX_PROFILES 30
#define MAX_VIEWS 20

static const char *MODE_MARKER = "/usr/data/opencreator/tunneled/tunneled.sh";
#define FPS_CACHE_TTL 1.5

static const char *DEV = "/dev/video0";
static const char *FB_DEV = "/dev/fb0";
static char ROOT[512], CFG_PATH[600], WEB_FILE[600], EMBED_FILE[600], SCREEN_FILE[600];

/* {"language","camera_port","reapply","active","profiles":{name:{"id":value}},
 *  "views":{name:{"zoom","x","y"}}, "light_host","light_port","screen_touch","touch_rot",
 *  "touch_swap_xy","touch_flip_x","touch_flip_y","touch_max_x","touch_max_y"} */
static Json *CFG;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;   /* guards CFG, conns, recheck_at, fps_cache_* */
static int conns;
static double recheck_at;
static double fps_cache_at;
static int fps_cache_ok;
static double fps_cache_val;
static long long fps_cache_port;
static double tel_cache_at;
static char *tel_cache_json;
#define TEL_CACHE_TTL 1.0

static double ov_cache_at;
static char *ov_cache_json;
#define OV_CACHE_TTL 5.0
#define MOONRAKER_PORT 7125
#define PRESET_DIFFUSED "Chamber - 60Hz - Diffused"
#define PRESET_UNI "Chamber - 60Hz - Uni"

static double mono(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}

/* ------------------------------------------------------------------ settings */

static int valid_port(long long p) { return p >= 1 && p <= 65535; }
static int valid_rot(long long r) { return r == 0 || r == 90 || r == 180 || r == 270; }
static int valid_touch_max(long long m) { return m >= 0 && m <= 65535; }

static int valid_name(const char *s)
{
    size_t n = strlen(s), k;
    if (!n || n > 60) return 0;
    for (k = 0; k < n; k++) if ((unsigned char)s[k] < 32 || s[k] == 127) return 0;
    return 1;
}

/* keeps only "number": integer; NULL if nothing is left */
static Json *clean_values(const Json *in)
{
    Json *out;
    size_t k;
    if (!in || in->t != J_OBJ) return NULL;
    out = jobj();
    for (k = 0; k < in->len && out->len < CAM_MAX; k++) {
        char *e, key[16];
        unsigned long id = strtoul(in->keys[k], &e, 10);
        const Json *v = in->items[k];
        if (*e || e == in->keys[k] || !id || id > 0x7fffffffUL) continue;
        if (v->t != J_INT && v->t != J_BOOL) continue;
        snprintf(key, sizeof(key), "%lu", id);
        jset(out, key, jint(v->t == J_BOOL ? v->b : v->i));
    }
    if (!out->len) { json_free(out); return NULL; }
    return out;
}

static double num(const Json *o, const char *k, double def)
{
    const Json *j = o ? jget(o, k) : NULL;
    double v;
    return j && !jto_double(j, &v) && isfinite(v) ? v : def;
}

/* zoom and center (0-1) of the saved views */
static Json *clean_views(const Json *in)
{
    Json *out = jobj();
    size_t k;
    for (k = 0; in && in->t == J_OBJ && k < in->len && out->len < MAX_VIEWS; k++) {
        const Json *i = in->items[k];
        Json *o;
        if (!valid_name(in->keys[k]) || i->t != J_OBJ) continue;
        o = jobj();
        jset(o, "zoom", jdbl(fmin(6, fmax(1, num(i, "zoom", 1)))));
        jset(o, "x", jdbl(fmin(1, fmax(0, num(i, "x", 0.5)))));
        jset(o, "y", jdbl(fmin(1, fmax(0, num(i, "y", 0.5)))));
        jset(out, in->keys[k], o);
    }
    return out;
}

static Json *default_views(void)   /* measured by CosmicHarbor on the Creator; the page translates the names */
{
    static const char *t = "{\"first_layer\":{\"zoom\":1.8,\"x\":0.5,\"y\":0.45},\"prime_tower\":{\"zoom\":2.2,\"x\":0.28,\"y\":0.36},"
                           "\"back_left\":{\"zoom\":2.6,\"x\":0.2,\"y\":0.33},\"tool_docks\":{\"zoom\":2.3,\"x\":0.72,\"y\":0.22}}";
    return json_parse(t, strlen(t), NULL, 0);
}

/* a name or an IPv4 address, nothing that can change the URL */
static int valid_host(const char *s)
{
    size_t n = strlen(s), k;
    if (n > 200 || s[0] == '-' || s[0] == '.') return 0;
    for (k = 0; k < n; k++)
        if (!((s[k] >= 'a' && s[k] <= 'z') || (s[k] >= 'A' && s[k] <= 'Z') || (s[k] >= '0' && s[k] <= '9') ||
              s[k] == '.' || s[k] == '-' || s[k] == '_')) return 0;
    return 1;
}

static void seed_preset_if_missing(Json *profiles, const char *name, const char *json_vals)
{
    Json *v;
    if (jget(profiles, name) || profiles->len >= MAX_PROFILES) return;
    v = json_parse(json_vals, strlen(json_vals), NULL, 0);
    if (v) jset(profiles, name, v);
}

static void seed_default_presets(Json *profiles)
{
    /* Cosmic's suggested default for stock 1226 + 0.80 mm thin-wall LED diffuser (Burnt 0.0% / Black 1.0%):
     * 60 Hz (9963800=2), Exp Manual (10094849=1), Exp 167 / 16.7 ms (10094850=167), Auto Prio off (10094851=0),
     * WB Manual (9963788=0), WB 4800 K (9963802=4800), Bri 120 (9963776), Con 30 (9963777), Sat 80 (9963778),
     * Hue 0 (9963779), Gamma 135 (9963792), Sharpness 0 (9963803), Backlight Comp 1 (9963804). */
    seed_preset_if_missing(profiles, PRESET_DIFFUSED,
        "{\"9963800\":2,\"10094849\":1,\"10094850\":167,\"10094851\":0,"
        "\"9963788\":0,\"9963802\":4800,\"9963776\":120,\"9963777\":30,"
        "\"9963778\":80,\"9963779\":0,\"9963792\":135,\"9963803\":0,\"9963804\":1}");
    /* Undiffused reference preset: Exposure 83 (8.3 ms), Brightness 135. */
    seed_preset_if_missing(profiles, PRESET_UNI,
        "{\"9963800\":2,\"10094849\":1,\"10094850\":83,\"10094851\":0,"
        "\"9963788\":0,\"9963802\":4800,\"9963776\":135,\"9963777\":30,"
        "\"9963778\":80,\"9963779\":0,\"9963792\":135,\"9963803\":0,\"9963804\":1}");
}

static Json *clean_overlays(const Json *in)
{
    static const struct { const char *k; int def; } KEYS[] = {
        {"telemetry_hud", 0},
        {"nozzle_pip", 0},
        {"safe_zones", 0},
        {"clipping_heatmap", 0},
        {"bed_mesh_ghost", 0},
        {"model_ghost", 0},
        {"watermark", 1},
        {"gc200_accel", 1},
    };
    Json *out = jobj();
    size_t i;
    for (i = 0; i < sizeof(KEYS) / sizeof(KEYS[0]); i++) {
        const Json *x = (in && in->t == J_OBJ) ? jget(in, KEYS[i].k) : NULL;
        jset(out, KEYS[i].k, jbool(x ? jtruthy(x) : KEYS[i].def));
    }
    return out;
}

static void cfg_load(void)
{
    size_t n = 0, k;
    char *t = read_file(CFG_PATH, &n, 1 << 20);
    Json *j = t ? json_parse(t, n, NULL, 0) : NULL, *p, *profiles = jobj();
    const char *s;
    long long port = 8080;
    if (t && (!j || j->t != J_OBJ)) {
        char bad[640];
        snprintf(bad, sizeof(bad), "%s.bad", CFG_PATH);
        rename(CFG_PATH, bad);
        LOGW("settings not readable, moved to %s", bad);
    }
    free(t);
    CFG = jobj();
    s = j && j->t == J_OBJ ? jstr_or(j, "language", "auto") : "auto";
    jset(CFG, "language", jstr(!strcmp(s, "it") || !strcmp(s, "en") ? s : "auto"));
    if (j && j->t == J_OBJ && (p = jget(j, "camera_port")) && (jto_int(p, &port) || !valid_port(port))) port = 8080;
    jset(CFG, "camera_port", jint(port));
    p = j && j->t == J_OBJ ? jget(j, "reapply") : NULL;
    jset(CFG, "reapply", jbool(p ? jtruthy(p) : 1));
    p = j && j->t == J_OBJ ? jget(j, "profiles") : NULL;
    if (p && p->t == J_OBJ)
        for (k = 0; k < p->len && profiles->len < MAX_PROFILES; k++) {
            Json *v = valid_name(p->keys[k]) ? clean_values(p->items[k]) : NULL;
            if (v) jset(profiles, p->keys[k], v);
        }
    seed_default_presets(profiles);
    s = j && j->t == J_OBJ ? jstr_or(j, "active", "") : "";
    if (!jget(profiles, s) && jget(profiles, PRESET_DIFFUSED))
        s = PRESET_DIFFUSED;
    jset(CFG, "active", jstr(jget(profiles, s) ? s : ""));
    jset(CFG, "profiles", profiles);
    p = j && j->t == J_OBJ ? jget(j, "views") : NULL;
    jset(CFG, "views", p && p->t == J_OBJ ? clean_views(p) : default_views());
    s = j && j->t == J_OBJ ? jstr_or(j, "light_host", "") : "";
    jset(CFG, "light_host", jstr(valid_host(s) ? s : ""));
    port = 9123;
    if (j && j->t == J_OBJ && (p = jget(j, "light_port")) && (jto_int(p, &port) || !valid_port(port))) port = 9123;
    jset(CFG, "light_port", jint(port));
    p = j && j->t == J_OBJ ? jget(j, "screen_touch") : NULL;
    jset(CFG, "screen_touch", jbool(p ? jtruthy(p) : 0));
    port = 0;
    if (j && j->t == J_OBJ && (p = jget(j, "touch_rot")) && (jto_int(p, &port) || !valid_rot(port))) port = 0;
    jset(CFG, "touch_rot", jint(port));
    /* Creator 5 Pro goodix-ts reports landscape bounds (800x480) via EVIOCGABS
     * while emitting portrait events (X: 0..480, Y: 0..800). */
    p = j && j->t == J_OBJ ? jget(j, "touch_swap_xy") : NULL;
    jset(CFG, "touch_swap_xy", jbool(p ? jtruthy(p) : 1));
    p = j && j->t == J_OBJ ? jget(j, "touch_flip_x") : NULL;
    jset(CFG, "touch_flip_x", jbool(p ? jtruthy(p) : 0));
    p = j && j->t == J_OBJ ? jget(j, "touch_flip_y") : NULL;
    jset(CFG, "touch_flip_y", jbool(p ? jtruthy(p) : 1));
    port = 0;
    if (j && j->t == J_OBJ && (p = jget(j, "touch_max_x")) && (jto_int(p, &port) || !valid_touch_max(port))) port = 0;
    jset(CFG, "touch_max_x", jint(port));
    port = 0;
    if (j && j->t == J_OBJ && (p = jget(j, "touch_max_y")) && (jto_int(p, &port) || !valid_touch_max(port))) port = 0;
    jset(CFG, "touch_max_y", jint(port));
    p = j && j->t == J_OBJ ? jget(j, "overlays") : NULL;
    jset(CFG, "overlays", clean_overlays(p));
    json_free(j);
}

static int cfg_save(void)   /* mu held */
{
    size_t n;
    char *t = json_dump(CFG, 2, 0, &n);
    int r = write_file_atomic(CFG_PATH, t, n, 0644);
    free(t);
    if (r) LOGE("cannot save %s: %s", CFG_PATH, strerror(errno));
    return r;
}

/* a copy of the profile applied at boot, or NULL */
static Json *active_values(int only_if_reapply)
{
    Json *v = NULL;
    const Json *p;
    pthread_mutex_lock(&mu);
    if (!only_if_reapply || jtruthy(jget(CFG, "reapply")))
        if ((p = jget(jget(CFG, "profiles"), jstr_or(CFG, "active", "")))) v = json_dup(p);
    pthread_mutex_unlock(&mu);
    return v;
}

static void set_recheck(double t)
{
    pthread_mutex_lock(&mu);
    recheck_at = t;
    pthread_mutex_unlock(&mu);
}

/* ------------------------------------------------------------------ boot and unplugged camera */

/* The camera forgets everything when it loses power: the active profile is written again when its device
 * appears (boot, cable, USB reset), and checked once more 15 s later, when the streamer is up. */
static void *watch_thread(void *arg)
{
    ino_t seen = 0;
    int warned = 0;
    (void)arg;
    for (;;) {
        struct stat st;
        double due;
        if (stat(DEV, &st)) {
            if (seen) LOGW("camera disconnected");
            seen = 0;
        } else {
            pthread_mutex_lock(&mu);
            due = recheck_at;
            pthread_mutex_unlock(&mu);
            if (st.st_ino != seen || (due > 0 && mono() >= due)) {
                int again = st.st_ino == seen, r = 0;
                Json *v = active_values(1);
                if (again) set_recheck(0);
                if (v && !(again && cam_matches(DEV, v) != 0)) r = cam_set(DEV, v, NULL);
                if (v && r > 0) LOGI("profile written to the camera (%d controls)%s", r, again ? ", second pass" : "");
                if (r < 0) {
                    if (!warned) LOGW("camera not ready: %s", strerror(errno));
                    warned = 1;               /* tried again at the next round */
                } else {
                    if (!again) set_recheck(v ? mono() + 15 : 0);
                    seen = st.st_ino;
                    warned = 0;
                }
                json_free(v);
                malloc_trim(0);
            }
        }
        sleep(3);
    }
    return NULL;
}

/* ------------------------------------------------------------------ web */

typedef struct {
    int fd;
    char method[8], path[256];
    char *body;
    size_t blen;
    int is_json;
} Req;

static void send_all(int fd, const char *p, size_t n)
{
    while (n) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return;
        p += w;
        n -= (size_t)w;
    }
}

static void reply_hdr(int fd, int code, const char *ctype, const char *extra, const char *body, size_t n)
{
    char h[384];
    int k = snprintf(h, sizeof(h),
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n"
                     "X-Content-Type-Options: nosniff\r\n%sConnection: close\r\n\r\n",
                     code,
                     code == 200 ? "OK" :
                     code == 400 ? "Bad Request" :
                     code == 403 ? "Forbidden" :
                     code == 404 ? "Not Found" :
                     code == 405 ? "Method Not Allowed" :
                     code == 413 ? "Payload Too Large" :
                     code == 415 ? "Unsupported Media Type" :
                     code == 429 ? "Too Many Requests" :
                     code == 500 ? "Internal Server Error" :
                     code == 502 ? "Bad Gateway" :
                     code == 503 ? "Service Unavailable" : "Error",
                     ctype, n, extra ? extra : "");
    send_all(fd, h, (size_t)k);
    send_all(fd, body, n);
}

static void reply(int fd, int code, const char *ctype, const char *body, size_t n)
{
    reply_hdr(fd, code, ctype, NULL, body, n);
}

static void reply_json(int fd, int code, Json *j)
{
    size_t n;
    char *t = json_dump(j, -1, 0, &n);
    reply(fd, code, "application/json; charset=utf-8", t, n);
    free(t);
    json_free(j);
}

static void reply_err(int fd, int code, const char *msg)
{
    Json *j = jobj();
    jset(j, "error", jstr(msg));
    reply_json(fd, code, j);
}

/* everything the page needs, after every action too. errors is taken */
static int touch_available(void);
static void touch_release_if_active(void);

static void reply_state(int fd, Json *errors)
{
    Ctl *c = calloc(CAM_MAX, sizeof(*c));
    int n = c ? cam_list(DEV, c, CAM_MAX) : -1, e = errno;
    Json *j = jobj();
    jset(j, "version", jstr(VERSION));
    jset(j, "mode", jstr(access(MODE_MARKER, X_OK) ? "soc" : "tunneled"));
    jset(j, "device", jstr(DEV));
    jset(j, "camera", jbool(n >= 0));
    if (n < 0) jset(j, "camera_error", jstr(strerror(e)));
    {
        CamFw fw;
        (void)cam_read_fw(&fw);
        jset(j, "firmware", cam_fw_json(&fw));
    }
    jset(j, "controls", n >= 0 ? cam_json(DEV, c, n) : jarr());
    pthread_mutex_lock(&mu);
    jset(j, "config", json_dup(CFG));
    jset(j, "screen_touch", jbool(jtruthy(jget(CFG, "screen_touch"))));
    pthread_mutex_unlock(&mu);
    jset(j, "screen_touch_available", jbool(touch_available()));
    jset(j, "gc200", gc200_status_json());
    if (errors) jset(j, "errors", errors);
    free(c);
    reply_json(fd, 200, j);
}

static void frame(int fd)
{
    HttpResp r;
    char url[96];
    long long port = 8080;
    pthread_mutex_lock(&mu);
    jto_int(jget(CFG, "camera_port"), &port);
    pthread_mutex_unlock(&mu);
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/?action=snapshot", (int)port);
    if (http_request("GET", url, NULL, NULL, 0, 5, 4 << 20, &r)) { reply_err(fd, 502, "stream not answering"); return; }
    if (r.status == 200 && r.len > 100 && r.len <= (4 << 20) && (unsigned char)r.body[0] == 0xff &&
        (unsigned char)r.body[1] == 0xd8)
        reply(fd, 200, "image/jpeg", r.body, r.len);
    else
        reply_err(fd, 502, "no image from the stream");
    http_resp_free(&r);
}

static int extract_fps(const Json *j, double *out)
{
    const Json *res, *src, *v = NULL;
    double d;
    if (!j || j->t != J_OBJ) return 0;
    if ((res = jget(j, "result")) && res->t == J_OBJ) {
        if ((src = jget(res, "source")) && src->t == J_OBJ)
            v = jget(src, "captured_fps");
        if (!v) v = jget(res, "captured_fps");
    }
    if (!v && (src = jget(j, "source")) && src->t == J_OBJ)
        v = jget(src, "captured_fps");
    if (!v) v = jget(j, "captured_fps");
    if (!v || (v->t != J_INT && v->t != J_DBL) || jto_double(v, &d) || !isfinite(d) || d < 0)
        return 0;
    *out = d;
    return 1;
}

static void reply_fps(int fd)
{
    long long port = 8080;
    double now = mono(), val = 0;
    int ok = 0, hit = 0;
    Json *out;

    pthread_mutex_lock(&mu);
    jto_int(jget(CFG, "camera_port"), &port);
    if (fps_cache_at > 0 && fps_cache_port == port && (now - fps_cache_at) < FPS_CACHE_TTL) {
        ok = fps_cache_ok;
        val = fps_cache_val;
        hit = 1;
    }
    pthread_mutex_unlock(&mu);

    if (!hit) {
        HttpResp r;
        char url[96];
        snprintf(url, sizeof(url), "http://127.0.0.1:%d/state", (int)port);
        if (http_request("GET", url, "Accept: application/json\r\n", NULL, 0, 1, 65536, &r) == 0) {
            if (r.status == 200 && r.len > 0 && r.len <= 65536) {
                Json *j = json_parse(r.body, r.len, NULL, 0);
                ok = extract_fps(j, &val);
                json_free(j);
            }
            http_resp_free(&r);
        }
        pthread_mutex_lock(&mu);
        fps_cache_at = mono();
        fps_cache_ok = ok;
        fps_cache_val = val;
        fps_cache_port = port;
        pthread_mutex_unlock(&mu);
    }

    out = jobj();
    jset(out, "ok", jbool(ok));
    if (ok)
        jset(out, "fps", fabs(val - round(val)) < 1e-6 ? jint((long long)llround(val)) : jdbl(val));
    else
        jset(out, "fps", jnull());
    reply_json(fd, 200, out);
}

/* ------------------------------------------------------------------ Moonraker telemetry proxy (Beta 3 Pro fan RPM) */

static void copy_num_field(Json *dst, const char *dk, const Json *src, const char *sk)
{
    const Json *v = (src && src->t == J_OBJ) ? jget(src, sk) : NULL;
    double d;
    if (!v || v->t == J_NULL) return;
    if (v->t == J_INT) jset(dst, dk, jint(v->i));
    else if (v->t == J_DBL && isfinite(v->d)) jset(dst, dk, jdbl(v->d));
    else if (jto_double(v, &d) == 0 && isfinite(d)) jset(dst, dk, jdbl(d));
}

static void add_fan_entry(Json *arr, const Json *status, const char *obj_key, const char *label)
{
    const Json *fo = jget(status, obj_key);
    Json *e;
    if (!fo || fo->t != J_OBJ) return;
    e = jobj();
    jset(e, "key", jstr(obj_key));
    jset(e, "label", jstr(label));
    jset(e, "speed", jnull());
    jset(e, "rpm", jnull());
    copy_num_field(e, "speed", fo, "speed");
    copy_num_field(e, "rpm", fo, "rpm");
    jpush(arr, e);
}

static void reply_telemetry(int fd)
{
    double now = mono();
    char *cached = NULL;
    pthread_mutex_lock(&mu);
    if (tel_cache_json && tel_cache_at > 0 && (now - tel_cache_at) < TEL_CACHE_TTL)
        cached = xstrdup(tel_cache_json);
    pthread_mutex_unlock(&mu);
    if (cached) {
        reply(fd, 200, "application/json; charset=utf-8", cached, strlen(cached));
        free(cached);
        return;
    }

    {
        HttpResp r;
        Json *out = jobj();
        char url[768];
        const char *q =
            "extruder&extruder1&extruder2&extruder3"
            "&heater_bed&heater_generic%20chamber_heater&temperature_sensor%20chamber"
            "&fan&fanM106&fan_generic%20pcb_fan&fan_generic%20heat_ctl_fan"
            "&fan_generic%20chamber_fan&fan_generic%20chamber_loop_fan"
            "&fan_generic%20chamber_cool_fan&fan_generic%20chamber_heat_fan"
            "&print_stats&display_status&virtual_sdcard&toolhead";
        snprintf(url, sizeof(url), "http://127.0.0.1:%d/printer/objects/query?%s", MOONRAKER_PORT, q);

        jset(out, "ok", jbool(0));
        if (http_request("GET", url, "Accept: application/json\r\n", NULL, 0, 2, 131072, &r) == 0) {
            if (r.status == 200 && r.len > 0 && r.len <= 131072) {
                Json *j = json_parse(r.body, r.len, NULL, 0);
                const Json *res = j ? jget(j, "result") : NULL;
                const Json *st = res ? jget(res, "status") : NULL;
                if (st && st->t == J_OBJ) {
                    const Json *th = jget(st, "toolhead");
                    const Json *ps = jget(st, "print_stats");
                    const Json *ds = jget(st, "display_status");
                    const Json *vs = jget(st, "virtual_sdcard");
                    const Json *info = ps ? jget(ps, "info") : NULL;
                    const Json *hb = jget(st, "heater_bed");
                    const Json *ch = jget(st, "heater_generic chamber_heater");
                    const Json *cs = jget(st, "temperature_sensor chamber");
                    const char *active_ext = th ? jstr_or(th, "extruder", "extruder") : "extruder";
                    const Json *ext = jget(st, active_ext);
                    Json *temps = jobj(), *fans = jarr(), *job = jobj();
                    double prog = 0.0, pdur = 0.0, eta = -1.0;
                    const Json *jv;

                    if (!ext) ext = jget(st, "extruder");
                    jset(out, "ok", jbool(1));
                    jset(out, "active_tool", jstr(active_ext));
                    {
                        const Json *pos = th ? jget(th, "position") : NULL;
                        double xmm = 0.0, ymm = 0.0, zmm = 0.0;
                        if (pos && pos->t == J_ARR && pos->len >= 1 &&
                            jto_double(pos->items[0], &xmm) == 0 && isfinite(xmm))
                            jset(out, "x_mm", jdbl(xmm));
                        else
                            jset(out, "x_mm", jnull());
                        if (pos && pos->t == J_ARR && pos->len >= 2 &&
                            jto_double(pos->items[1], &ymm) == 0 && isfinite(ymm))
                            jset(out, "y_mm", jdbl(ymm));
                        else
                            jset(out, "y_mm", jnull());
                        if (pos && pos->t == J_ARR && pos->len >= 3 &&
                            jto_double(pos->items[2], &zmm) == 0 && isfinite(zmm))
                            jset(out, "z_mm", jdbl(zmm));
                        else
                            jset(out, "z_mm", jnull());
                    }

                    {
                        Json *nt = jobj(), *bt = jobj(), *ct = jobj();
                        copy_num_field(nt, "temp", ext, "temperature");
                        copy_num_field(nt, "target", ext, "target");
                        jset(temps, "nozzle", nt);

                        copy_num_field(bt, "temp", hb, "temperature");
                        copy_num_field(bt, "target", hb, "target");
                        jset(temps, "bed", bt);

                        if (ch) {
                            copy_num_field(ct, "temp", ch, "temperature");
                            copy_num_field(ct, "target", ch, "target");
                        } else if (cs) {
                            copy_num_field(ct, "temp", cs, "temperature");
                        }
                        jset(temps, "chamber", ct);
                    }
                    jset(out, "temps", temps);

                    add_fan_entry(fans, st, "fanM106", "Part");
                    if (!jget(st, "fanM106")) add_fan_entry(fans, st, "fan", "Part");
                    add_fan_entry(fans, st, "fan_generic pcb_fan", "PCB");
                    add_fan_entry(fans, st, "fan_generic heat_ctl_fan", "PSU");
                    add_fan_entry(fans, st, "fan_generic chamber_fan", "Chamber");
                    add_fan_entry(fans, st, "fan_generic chamber_loop_fan", "Loop");
                    add_fan_entry(fans, st, "fan_generic chamber_cool_fan", "Cool");
                    add_fan_entry(fans, st, "fan_generic chamber_heat_fan", "Heat");
                    jset(out, "fans", fans);

                    jset(job, "state", jstr(ps ? jstr_or(ps, "state", "standby") : "standby"));
                    jset(job, "filename", jstr(ps ? jstr_or(ps, "filename", "") : ""));
                    if (vs && (jv = jget(vs, "progress")) && jto_double(jv, &prog) == 0 && isfinite(prog))
                        jset(job, "progress", jdbl(fmin(1.0, fmax(0.0, prog))));
                    else if (ds && (jv = jget(ds, "progress")) && jto_double(jv, &prog) == 0 && isfinite(prog))
                        jset(job, "progress", jdbl(fmin(1.0, fmax(0.0, prog))));
                    else
                        jset(job, "progress", jdbl(0.0));

                    copy_num_field(job, "print_duration", ps, "print_duration");
                    copy_num_field(job, "current_layer", info, "current_layer");
                    copy_num_field(job, "total_layer", info, "total_layer");
                    if (ps && (jv = jget(ps, "print_duration")) && jto_double(jv, &pdur) == 0 && prog > 0.02 && prog < 1.0 && pdur > 5.0)
                        eta = pdur * (1.0 - prog) / prog;
                    jset(job, "eta_s", eta >= 0.0 ? jdbl(eta) : jnull());
                    jset(out, "job", job);
                }
                json_free(j);
            }
            http_resp_free(&r);
        } else {
            jset(out, "error", jstr("moonraker unavailable"));
        }

        {
            size_t n = 0;
            char *txt = json_dump(out, -1, 0, &n);
            pthread_mutex_lock(&mu);
            free(tel_cache_json);
            tel_cache_json = xstrdup(txt);
            tel_cache_at = mono();
            pthread_mutex_unlock(&mu);
            reply(fd, 200, "application/json; charset=utf-8", txt, n);
            free(txt);
            json_free(out);
        }
    }
}

static size_t url_encode_q(const char *s, char *out, size_t outsz)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t j = 0;
    if (!out || outsz == 0) return 0;
    for (size_t i = 0; s && s[i] && j + 4 < outsz; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out[j++] = (char)c;
        } else {
            out[j++] = '%';
            out[j++] = hex[c >> 4];
            out[j++] = hex[c & 15];
        }
    }
    out[j] = '\0';
    return j;
}

static void reply_print_overlays(int fd)
{
    double now = mono();
    char *cached = NULL;
    pthread_mutex_lock(&mu);
    if (ov_cache_json && ov_cache_at > 0 && (now - ov_cache_at) < OV_CACHE_TTL)
        cached = xstrdup(ov_cache_json);
    pthread_mutex_unlock(&mu);
    if (cached) {
        reply(fd, 200, "application/json; charset=utf-8", cached, strlen(cached));
        free(cached);
        return;
    }

    {
        HttpResp r;
        Json *out = jobj();
        char url[2048];
        char fname[512] = "";
        jset(out, "ok", jbool(0));
        jset(out, "filename", jnull());
        jset(out, "object_height", jnull());
        jset(out, "layer_height", jnull());
        jset(out, "layer_count", jnull());
        jset(out, "first_layer_height", jnull());
        jset(out, "bed_mesh", jnull());
        jset(out, "objects", jarr());

        snprintf(url, sizeof(url),
                 "http://127.0.0.1:%d/printer/objects/query?bed_mesh&exclude_object&print_stats",
                 MOONRAKER_PORT);

        if (http_request("GET", url, "Accept: application/json\r\n", NULL, 0, 2, 262144, &r) == 0) {
            if (r.status == 200 && r.len > 0 && r.len <= 262144) {
                Json *j = json_parse(r.body, r.len, NULL, 0);
                const Json *res = j ? jget(j, "result") : NULL;
                const Json *st = res ? jget(res, "status") : NULL;
                if (st && st->t == J_OBJ) {
                    const Json *ps = jget(st, "print_stats");
                    const Json *bm = jget(st, "bed_mesh");
                    const Json *eo = jget(st, "exclude_object");
                    jset(out, "ok", jbool(1));

                    if (ps && ps->t == J_OBJ) {
                        const char *fn = jstr_or(ps, "filename", "");
                        if (fn && fn[0]) {
                            snprintf(fname, sizeof(fname), "%s", fn);
                            jset(out, "filename", jstr(fname));
                        }
                    }

                    if (bm && bm->t == J_OBJ) {
                        const Json *mat = jget(bm, "probed_matrix");
                        if (!mat || mat->t != J_ARR || mat->len == 0)
                            mat = jget(bm, "mesh_matrix");
                        if (mat && mat->t == J_ARR && mat->len > 0) {
                            Json *bmo = jobj();
                            const char *pn = jstr_or(bm, "profile_name", "");
                            const Json *bmin = jget(bm, "mesh_min");
                            const Json *bmax = jget(bm, "mesh_max");
                            jset(bmo, "profile_name", (pn && pn[0]) ? jstr(pn) : jnull());
                            jset(bmo, "mesh_min", (bmin && bmin->t == J_ARR && bmin->len >= 2) ? json_dup(bmin) : jnull());
                            jset(bmo, "mesh_max", (bmax && bmax->t == J_ARR && bmax->len >= 2) ? json_dup(bmax) : jnull());
                            jset(bmo, "probed_matrix", json_dup(mat));
                            jset(out, "bed_mesh", bmo);
                        }
                    }

                    if (eo && eo->t == J_OBJ) {
                        const Json *objs = jget(eo, "objects");
                        if (objs && objs->t == J_ARR && objs->len > 0) {
                            Json *oarr = jarr();
                            for (size_t i = 0; i < objs->len; i++) {
                                const Json *item = objs->items[i];
                                if (!item || item->t != J_OBJ) continue;
                                Json *o = jobj();
                                const char *oname = jstr_or(item, "name", "");
                                const Json *center = jget(item, "center");
                                const Json *poly = jget(item, "polygon");
                                jset(o, "name", jstr(oname));
                                jset(o, "center", (center && center->t == J_ARR) ? json_dup(center) : jnull());
                                jset(o, "polygon", (poly && poly->t == J_ARR) ? json_dup(poly) : jarr());
                                jpush(oarr, o);
                            }
                            jset(out, "objects", oarr);
                        }
                    }
                }
                json_free(j);
            }
            http_resp_free(&r);
        } else {
            jset(out, "error", jstr("moonraker unavailable"));
        }

        if (fname[0]) {
            char enc[1536];
            HttpResp mr;
            url_encode_q(fname, enc, sizeof(enc));
            snprintf(url, sizeof(url),
                     "http://127.0.0.1:%d/server/files/metadata?filename=%s",
                     MOONRAKER_PORT, enc);
            if (http_request("GET", url, "Accept: application/json\r\n", NULL, 0, 2, 65536, &mr) == 0) {
                if (mr.status == 200 && mr.len > 0 && mr.len <= 65536) {
                    Json *mj = json_parse(mr.body, mr.len, NULL, 0);
                    const Json *mres = mj ? jget(mj, "result") : NULL;
                    if (mres && mres->t == J_OBJ) {
                        copy_num_field(out, "object_height", mres, "object_height");
                        copy_num_field(out, "layer_height", mres, "layer_height");
                        copy_num_field(out, "layer_count", mres, "layer_count");
                        copy_num_field(out, "first_layer_height", mres, "first_layer_height");
                    }
                    json_free(mj);
                }
                http_resp_free(&mr);
            }
        }

        {
            size_t n = 0;
            char *txt = json_dump(out, -1, 0, &n);
            pthread_mutex_lock(&mu);
            free(ov_cache_json);
            ov_cache_json = xstrdup(txt);
            ov_cache_at = mono();
            pthread_mutex_unlock(&mu);
            reply(fd, 200, "application/json; charset=utf-8", txt, n);
            free(txt);
            json_free(out);
        }
    }
}

/* ------------------------------------------------------------------ read-only framebuffer mirror */

static void put_le16(unsigned char *p, uint16_t v)
{
    p[0] = (unsigned char)(v & 0xffU);
    p[1] = (unsigned char)((v >> 8) & 0xffU);
}

static void put_le32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v & 0xffU);
    p[1] = (unsigned char)((v >> 8) & 0xffU);
    p[2] = (unsigned char)((v >> 16) & 0xffU);
    p[3] = (unsigned char)((v >> 24) & 0xffU);
}

static unsigned char fb_chan(uint32_t px, uint32_t off, uint32_t len)
{
    uint32_t mask, v;
    if (len == 0 || len > 8 || off >= 32 || off + len > 32) return 0;
    mask = (1U << len) - 1U;
    v = (px >> off) & mask;
    if (len == 8) return (unsigned char)v;
    if (len > 4) return (unsigned char)((v << (8U - len)) | (v >> (2U * len - 8U)));
    return (unsigned char)((v * 255U + (mask / 2U)) / mask);
}

/* Encodes a 16-bpp (RGB565) or 32-bpp (XRGB8888/BGRA) framebuffer slice as a 24-bit bottom-up BMP.
 * rot: clockwise rotation in degrees (0, 90, 180, or 270; any other value defaults to 90). */
static unsigned char *fb_encode_bmp(const unsigned char *fb, size_t fb_len,
                                    uint32_t xres, uint32_t yres,
                                    uint32_t xoff, uint32_t yoff,
                                    uint32_t line_len, uint32_t bpp,
                                    const struct fb_bitfield *rf,
                                    const struct fb_bitfield *gf,
                                    const struct fb_bitfield *bf,
                                    int rot, size_t *out_len)
{
    uint32_t bytes_pp, dst_w, dst_h, row_bytes, y, x;
    uint32_t r_off, r_len, g_off, g_len, b_off, b_len;
    size_t img_size, total;
    unsigned char *bmp;
    uint64_t need;

    if (!fb || !out_len || xres == 0 || yres == 0 || xres > 4096 || yres > 4096) return NULL;
    if (bpp != 16 && bpp != 32) return NULL;
    if (rot != 0 && rot != 90 && rot != 180 && rot != 270) rot = 90;
    bytes_pp = bpp / 8U;
    if (line_len == 0) return NULL;
    need = (uint64_t)(yoff + yres - 1U) * line_len + (uint64_t)(xoff + xres) * bytes_pp;
    if (need > fb_len) return NULL;

    if (rf && gf && bf && rf->length > 0 && gf->length > 0 && bf->length > 0 &&
        rf->offset + rf->length <= bpp && gf->offset + gf->length <= bpp && bf->offset + bf->length <= bpp) {
        r_off = rf->offset; r_len = rf->length;
        g_off = gf->offset; g_len = gf->length;
        b_off = bf->offset; b_len = bf->length;
    } else if (bpp == 16) {
        r_off = 11; r_len = 5;
        g_off = 5;  g_len = 6;
        b_off = 0;  b_len = 5;
    } else {
        r_off = 16; r_len = 8;
        g_off = 8;  g_len = 8;
        b_off = 0;  b_len = 8;
    }

    dst_w = (rot == 90 || rot == 270) ? yres : xres;
    dst_h = (rot == 90 || rot == 270) ? xres : yres;
    row_bytes = (dst_w * 3U + 3U) & ~3U;
    img_size = (size_t)row_bytes * dst_h;
    total = 54U + img_size;
    bmp = malloc(total);
    if (!bmp) return NULL;

    memset(bmp, 0, 54);
    bmp[0] = 'B';
    bmp[1] = 'M';
    put_le32(bmp + 2, (uint32_t)total);
    put_le32(bmp + 10, 54U);
    put_le32(bmp + 14, 40U);
    put_le32(bmp + 18, dst_w);
    put_le32(bmp + 22, dst_h);
    put_le16(bmp + 26, 1U);
    put_le16(bmp + 28, 24U);
    put_le32(bmp + 34, (uint32_t)img_size);

    for (y = 0; y < yres; y++) {
        const unsigned char *src = fb + (size_t)(yoff + y) * line_len + (size_t)xoff * bytes_pp;
        for (x = 0; x < xres; x++) {
            uint32_t px, dx, dy;
            unsigned char *p;
            if (bytes_pp == 4) {
                memcpy(&px, src + (size_t)x * 4U, 4);
            } else {
                uint16_t px16;
                memcpy(&px16, src + (size_t)x * 2U, 2);
                px = px16;
            }
            if (rot == 90) {
                dx = yres - 1U - y;
                dy = x;
            } else if (rot == 180) {
                dx = xres - 1U - x;
                dy = yres - 1U - y;
            } else if (rot == 270) {
                dx = y;
                dy = xres - 1U - x;
            } else {
                dx = x;
                dy = y;
            }
            p = bmp + 54U + (size_t)(dst_h - 1U - dy) * row_bytes + (size_t)dx * 3U;
            p[0] = fb_chan(px, b_off, b_len);
            p[1] = fb_chan(px, g_off, g_len);
            p[2] = fb_chan(px, r_off, r_len);
        }
    }
    if (row_bytes > dst_w * 3U) {
        uint32_t dy;
        for (dy = 0; dy < dst_h; dy++)
            memset(bmp + 54U + (size_t)dy * row_bytes + (size_t)dst_w * 3U, 0, row_bytes - dst_w * 3U);
    }

    *out_len = total;
    return bmp;
}

static int parse_screen_rot(const char *qs)
{
    const char *p = qs;
    while (p && *p) {
        if (!strncmp(p, "rot=", 4)) {
            const char *v = p + 4;
            const char *end = strchr(v, '&');
            size_t len = end ? (size_t)(end - v) : strlen(v);
            if (len == 1 && v[0] == '0') return 0;
            if (len == 2 && !strncmp(v, "90", 2)) return 90;
            if (len == 3 && !strncmp(v, "180", 3)) return 180;
            if (len == 3 && !strncmp(v, "270", 3)) return 270;
            return 90;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return 90;
}

static void reply_screen_frame(int fd, int rot)
{
    struct fb_var_screeninfo vi;
    struct fb_fix_screeninfo fi;
    void *map = MAP_FAILED;
    unsigned char *bmp = NULL;
    size_t bmp_len = 0;
    int fbfd = open(FB_DEV, O_RDONLY | O_CLOEXEC);

    if (fbfd < 0) {
        reply_err(fd, 503, "framebuffer not available");
        return;
    }
    if (ioctl(fbfd, FBIOGET_VSCREENINFO, &vi) < 0 || ioctl(fbfd, FBIOGET_FSCREENINFO, &fi) < 0 ||
        fi.smem_len == 0 || (vi.bits_per_pixel != 16 && vi.bits_per_pixel != 32)) {
        close(fbfd);
        reply_err(fd, 503, "unsupported framebuffer format");
        return;
    }
    map = mmap(NULL, fi.smem_len, PROT_READ, MAP_SHARED, fbfd, 0);
    if (map == MAP_FAILED) {
        close(fbfd);
        reply_err(fd, 503, "cannot map framebuffer");
        return;
    }
    bmp = fb_encode_bmp((const unsigned char *)map, fi.smem_len,
                        vi.xres, vi.yres, vi.xoffset, vi.yoffset,
                        fi.line_length, vi.bits_per_pixel,
                        &vi.red, &vi.green, &vi.blue, rot, &bmp_len);
    munmap(map, fi.smem_len);
    close(fbfd);

    if (!bmp) {
        reply_err(fd, 503, "framebuffer read failed");
        return;
    }
    reply(fd, 200, "image/bmp", (const char *)bmp, bmp_len);
    free(bmp);
}

/* ------------------------------------------------------------------ opt-in Goodix-TS touch injection */

#define OC_BIT_TEST(arr, bit) (((arr)[(bit) / 8U] >> ((bit) % 8U)) & 1U)
#define TOUCH_MOVE_MIN_INTERVAL 0.025

typedef struct {
    char path[64];
    int has_mt;
    int has_mt_slot;
    int has_mt_track;
    int has_btn_touch;
    int32_t min_x, max_x;
    int32_t min_y, max_y;
    int score;
} TouchDev;

static pthread_mutex_t touch_mu = PTHREAD_MUTEX_INITIALIZER;
static int touch_fd = -1;
static int touch_active = 0;
static int32_t touch_track_id = 1;
static TouchDev touch_cur;
static double touch_last_move = 0.0;

static int is_event_node(const char *name)
{
    const char *p;
    if (strncmp(name, "event", 5) != 0 || !name[5]) return 0;
    for (p = name + 5; *p; p++)
        if (*p < '0' || *p > '9') return 0;
    return 1;
}

static int str_contains_ci(const char *hay, const char *needle)
{
    size_t nlen = strlen(needle);
    if (!hay || !needle || !nlen) return 0;
    for (; *hay; hay++) {
        if (!strncasecmp(hay, needle, nlen)) return 1;
    }
    return 0;
}

static int touch_discover(TouchDev *out)
{
    DIR *dir;
    struct dirent *de;
    TouchDev best;
    int found = 0;

    memset(&best, 0, sizeof(best));
    dir = opendir("/dev/input");
    if (!dir) return -1;

    while ((de = readdir(dir)) != NULL) {
        unsigned char ev_bits[(EV_MAX + 8) / 8];
        unsigned char abs_bits[(ABS_MAX + 8) / 8];
        unsigned char key_bits[(KEY_MAX + 8) / 8];
        struct input_absinfo ax, ay;
        char path[64], name[128];
        int fd, has_mt, has_st, has_mt_slot, has_mt_track, has_btn_touch, score;
        TouchDev cand;

        if (!is_event_node(de->d_name)) continue;
        if (snprintf(path, sizeof(path), "/dev/input/%s", de->d_name) >= (int)sizeof(path)) continue;

        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        memset(ev_bits, 0, sizeof(ev_bits));
        memset(abs_bits, 0, sizeof(abs_bits));
        memset(key_bits, 0, sizeof(key_bits));
        memset(name, 0, sizeof(name));

        if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0 || !OC_BIT_TEST(ev_bits, EV_ABS)) {
            close(fd);
            continue;
        }
        if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) < 0) {
            close(fd);
            continue;
        }
        (void)ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits);
        (void)ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);

        has_mt = OC_BIT_TEST(abs_bits, ABS_MT_POSITION_X) && OC_BIT_TEST(abs_bits, ABS_MT_POSITION_Y);
        has_st = OC_BIT_TEST(abs_bits, ABS_X) && OC_BIT_TEST(abs_bits, ABS_Y);
        has_mt_slot = OC_BIT_TEST(abs_bits, ABS_MT_SLOT);
        has_mt_track = OC_BIT_TEST(abs_bits, ABS_MT_TRACKING_ID);
        has_btn_touch = OC_BIT_TEST(key_bits, BTN_TOUCH);

        if (!has_mt && !(has_st && has_btn_touch)) {
            close(fd);
            continue;
        }

        memset(&ax, 0, sizeof(ax));
        memset(&ay, 0, sizeof(ay));
        if (ioctl(fd, EVIOCGABS(has_mt ? ABS_MT_POSITION_X : ABS_X), &ax) < 0 ||
            ioctl(fd, EVIOCGABS(has_mt ? ABS_MT_POSITION_Y : ABS_Y), &ay) < 0 ||
            ax.maximum <= ax.minimum || ay.maximum <= ay.minimum) {
            close(fd);
            continue;
        }
        close(fd);

        score = 0;
        if (str_contains_ci(name, "goodix") || str_contains_ci(name, "gt9xx")) score += 100;
        if (has_mt) score += 20;
        if (has_mt_slot && has_mt_track) score += 10;
        if (has_btn_touch) score += 5;
        if (str_contains_ci(name, "touch")) score += 5;

        memset(&cand, 0, sizeof(cand));
        snprintf(cand.path, sizeof(cand.path), "%s", path);
        cand.has_mt = has_mt;
        cand.has_mt_slot = has_mt_slot;
        cand.has_mt_track = has_mt_track;
        cand.has_btn_touch = has_btn_touch;
        cand.min_x = ax.minimum;
        cand.max_x = ax.maximum;
        cand.min_y = ay.minimum;
        cand.max_y = ay.maximum;
        cand.score = score;

        if (!found || cand.score > best.score) {
            best = cand;
            found = 1;
        }
    }

    closedir(dir);
    if (!found) {
        errno = ENOENT;
        return -1;
    }
    if (out) *out = best;
    return 0;
}

static int touch_available(void)
{
    TouchDev d;
    return touch_discover(&d) == 0;
}

/* Resolves effective axis bounds for touch injection.
 * When cfg_max_x / cfg_max_y are 0 (auto) and swap_xy is enabled while EVIOCGABS
 * reports landscape bounds (max_x > max_y), swap the bounds to match portrait raw events
 * (e.g. Creator 5 Pro goodix-ts reports 0..800 x 0..480 but emits 0..480 x 0..800).
 */
static void touch_effective_bounds(int32_t dev_min_x, int32_t dev_max_x,
                                   int32_t dev_min_y, int32_t dev_max_y,
                                   int swap_xy,
                                   int32_t cfg_max_x, int32_t cfg_max_y,
                                   int32_t *out_min_x, int32_t *out_max_x,
                                   int32_t *out_min_y, int32_t *out_max_y)
{
    int32_t min_x = dev_min_x, max_x = dev_max_x;
    int32_t min_y = dev_min_y, max_y = dev_max_y;

    if (cfg_max_x > 0 && cfg_max_y > 0) {
        min_x = 0;
        max_x = cfg_max_x;
        min_y = 0;
        max_y = cfg_max_y;
    } else {
        if (swap_xy && (max_x - min_x) > (max_y - min_y)) {
            int32_t tmin = min_x, tmax = max_x;
            min_x = min_y;
            max_x = max_y;
            min_y = tmin;
            max_y = tmax;
        }
        if (cfg_max_x > 0) { min_x = 0; max_x = cfg_max_x; }
        if (cfg_max_y > 0) { min_y = 0; max_y = cfg_max_y; }
    }

    *out_min_x = min_x;
    *out_max_x = max_x;
    *out_min_y = min_y;
    *out_max_y = max_y;
}

/* Inverse-maps normalized displayed image coords (u, v in [0, 1]) to raw touch axis coords.
 * Pipeline: rot -> swap_xy -> flip_x -> flip_y -> scale to [min, max].
 * With Creator 5 Pro defaults (rot=0, swap_xy=1, flip_x=0, flip_y=1, bounds 480x800):
 *   X = v * 480, Y = (1.0 - u) * 800
 */
static void screen_touch_map(double u, double v, int rot,
                             int swap_xy, int flip_x, int flip_y,
                             int32_t min_x, int32_t max_x,
                             int32_t min_y, int32_t max_y,
                             int32_t *out_x, int32_t *out_y)
{
    double nx, ny, t;
    if (!isfinite(u)) u = 0.0;
    if (!isfinite(v)) v = 0.0;
    u = fmin(1.0, fmax(0.0, u));
    v = fmin(1.0, fmax(0.0, v));

    if (rot == 90) {
        nx = v;
        ny = 1.0 - u;
    } else if (rot == 180) {
        nx = 1.0 - u;
        ny = 1.0 - v;
    } else if (rot == 270) {
        nx = 1.0 - v;
        ny = u;
    } else {
        nx = u;
        ny = v;
    }

    if (swap_xy) {
        t = nx;
        nx = ny;
        ny = t;
    }
    if (flip_x) nx = 1.0 - nx;
    if (flip_y) ny = 1.0 - ny;

    *out_x = min_x + (int32_t)llround(nx * (double)(max_x - min_x));
    *out_y = min_y + (int32_t)llround(ny * (double)(max_y - min_y));
}

static int touch_emit(int fd, uint16_t type, uint16_t code, int32_t value)
{
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.code = code;
    ev.value = value;
    while (write(fd, &ev, sizeof(ev)) < 0) {
        if (errno == EINTR) continue;
        return -1;
    }
    return 0;
}

static int touch_release_locked(void)
{
    int err = 0;
    if (touch_fd >= 0 && touch_active) {
        if (touch_cur.has_mt) {
            if (touch_cur.has_mt_slot)
                err |= touch_emit(touch_fd, EV_ABS, ABS_MT_SLOT, 0);
            if (touch_cur.has_mt_track)
                err |= touch_emit(touch_fd, EV_ABS, ABS_MT_TRACKING_ID, -1);
            if (touch_cur.has_btn_touch)
                err |= touch_emit(touch_fd, EV_KEY, BTN_TOUCH, 0);
        } else {
            err |= touch_emit(touch_fd, EV_KEY, BTN_TOUCH, 0);
        }
        err |= touch_emit(touch_fd, EV_SYN, SYN_REPORT, 0);
    }
    touch_active = 0;
    if (touch_fd >= 0) {
        close(touch_fd);
        touch_fd = -1;
    }
    return err ? -1 : 0;
}

static void touch_release_if_active(void)
{
    pthread_mutex_lock(&touch_mu);
    (void)touch_release_locked();
    pthread_mutex_unlock(&touch_mu);
}

static void reply_screen_status(int fd)
{
    int enabled, avail, swap_xy, flip_x, flip_y;
    long long trot = 0, tmax_x = 0, tmax_y = 0;
    TouchDev d;
    Json *out = jobj();

    pthread_mutex_lock(&mu);
    enabled = jtruthy(jget(CFG, "screen_touch"));
    if (jto_int(jget(CFG, "touch_rot"), &trot) || !valid_rot(trot)) trot = 0;
    swap_xy = jget(CFG, "touch_swap_xy") ? jtruthy(jget(CFG, "touch_swap_xy")) : 1;
    flip_x = jget(CFG, "touch_flip_x") ? jtruthy(jget(CFG, "touch_flip_x")) : 0;
    flip_y = jget(CFG, "touch_flip_y") ? jtruthy(jget(CFG, "touch_flip_y")) : 1;
    if (jto_int(jget(CFG, "touch_max_x"), &tmax_x) || !valid_touch_max(tmax_x)) tmax_x = 0;
    if (jto_int(jget(CFG, "touch_max_y"), &tmax_y) || !valid_touch_max(tmax_y)) tmax_y = 0;
    pthread_mutex_unlock(&mu);

    avail = (touch_discover(&d) == 0);
    jset(out, "enabled", jbool(enabled));
    jset(out, "available", jbool(avail));
    jset(out, "protocol", jstr(avail ? (d.has_mt ? "mt" : "st") : "none"));
    jset(out, "touch_rot", jint(trot));
    jset(out, "touch_swap_xy", jbool(swap_xy));
    jset(out, "touch_flip_x", jbool(flip_x));
    jset(out, "touch_flip_y", jbool(flip_y));
    jset(out, "touch_max_x", jint(tmax_x));
    jset(out, "touch_max_y", jint(tmax_y));
    reply_json(fd, 200, out);
}

static int parse_touch_rot(const Json *j, int def_rot)
{
    const Json *r = jget(j, "touch_rot");
    long long v;
    if (!r || jto_int(r, &v)) return def_rot;
    if (valid_rot(v)) return (int)v;
    return def_rot;
}

static void handle_screen_touch(int fd, const Json *j)
{
    const char *action;
    const Json *jx, *jy;
    double x = 0.0, y = 0.0, now;
    int enabled, def_touch_rot = 0, rot, err = 0;
    int def_swap_xy = 1, def_flip_x = 0, def_flip_y = 1;
    int swap_xy, flip_x, flip_y;
    long long cfg_trot = 0, cfg_max_x = 0, cfg_max_y = 0;
    int32_t emin_x, emax_x, emin_y, emax_y, px, py;
    const Json *jb;
    Json *out;

    pthread_mutex_lock(&mu);
    enabled = jtruthy(jget(CFG, "screen_touch"));
    if (!jto_int(jget(CFG, "touch_rot"), &cfg_trot) && valid_rot(cfg_trot))
        def_touch_rot = (int)cfg_trot;
    def_swap_xy = jget(CFG, "touch_swap_xy") ? jtruthy(jget(CFG, "touch_swap_xy")) : 1;
    def_flip_x = jget(CFG, "touch_flip_x") ? jtruthy(jget(CFG, "touch_flip_x")) : 0;
    def_flip_y = jget(CFG, "touch_flip_y") ? jtruthy(jget(CFG, "touch_flip_y")) : 1;
    if (jto_int(jget(CFG, "touch_max_x"), &cfg_max_x) || !valid_touch_max(cfg_max_x)) cfg_max_x = 0;
    if (jto_int(jget(CFG, "touch_max_y"), &cfg_max_y) || !valid_touch_max(cfg_max_y)) cfg_max_y = 0;
    pthread_mutex_unlock(&mu);

    if (!enabled) {
        touch_release_if_active();
        reply_err(fd, 403, "screen touch disabled");
        return;
    }

    action = jstr_or(j, "action", "");
    if (strcmp(action, "down") && strcmp(action, "move") && strcmp(action, "up")) {
        reply_err(fd, 400, "invalid action");
        return;
    }

    if (!strcmp(action, "up")) {
        pthread_mutex_lock(&touch_mu);
        err = touch_release_locked();
        pthread_mutex_unlock(&touch_mu);
        if (err) {
            reply_err(fd, 503, "touch release failed");
            return;
        }
        out = jobj();
        jset(out, "ok", jbool(1));
        reply_json(fd, 200, out);
        return;
    }

    jx = jget(j, "x");
    jy = jget(j, "y");
    if (!jx || !jy || jto_double(jx, &x) || jto_double(jy, &y) || !isfinite(x) || !isfinite(y)) {
        reply_err(fd, 400, "invalid coordinates");
        return;
    }
    rot = parse_touch_rot(j, def_touch_rot);
    jb = jget(j, "touch_swap_xy");
    swap_xy = jb ? jtruthy(jb) : def_swap_xy;
    jb = jget(j, "touch_flip_x");
    flip_x = jb ? jtruthy(jb) : def_flip_x;
    jb = jget(j, "touch_flip_y");
    flip_y = jb ? jtruthy(jb) : def_flip_y;
    now = mono();

    pthread_mutex_lock(&touch_mu);
    if (!strcmp(action, "move")) {
        if (!touch_active || touch_fd < 0) {
            pthread_mutex_unlock(&touch_mu);
            out = jobj();
            jset(out, "ok", jbool(1));
            jset(out, "ignored", jbool(1));
            reply_json(fd, 200, out);
            return;
        }
        if ((now - touch_last_move) < TOUCH_MOVE_MIN_INTERVAL) {
            pthread_mutex_unlock(&touch_mu);
            out = jobj();
            jset(out, "ok", jbool(1));
            jset(out, "throttled", jbool(1));
            reply_json(fd, 200, out);
            return;
        }
    } else {
        /* Fresh down: cleanly lift any previous touch before opening again. */
        if (touch_fd >= 0 || touch_active) (void)touch_release_locked();
        if (touch_discover(&touch_cur) < 0) {
            pthread_mutex_unlock(&touch_mu);
            reply_err(fd, 503, "touchscreen not found");
            return;
        }
        touch_fd = open(touch_cur.path, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (touch_fd < 0) {
            pthread_mutex_unlock(&touch_mu);
            reply_err(fd, 503, "cannot open touchscreen");
            return;
        }
    }

    touch_effective_bounds(touch_cur.min_x, touch_cur.max_x,
                           touch_cur.min_y, touch_cur.max_y,
                           swap_xy, (int32_t)cfg_max_x, (int32_t)cfg_max_y,
                           &emin_x, &emax_x, &emin_y, &emax_y);
    screen_touch_map(x, y, rot, swap_xy, flip_x, flip_y,
                     emin_x, emax_x, emin_y, emax_y,
                     &px, &py);

    if (touch_cur.has_mt) {
        if (touch_cur.has_mt_slot)
            err |= touch_emit(touch_fd, EV_ABS, ABS_MT_SLOT, 0);
        if (!strcmp(action, "down") && touch_cur.has_mt_track) {
            touch_track_id = (touch_track_id >= 65535) ? 1 : touch_track_id + 1;
            err |= touch_emit(touch_fd, EV_ABS, ABS_MT_TRACKING_ID, touch_track_id);
        }
        err |= touch_emit(touch_fd, EV_ABS, ABS_MT_POSITION_X, px);
        err |= touch_emit(touch_fd, EV_ABS, ABS_MT_POSITION_Y, py);
        if (!strcmp(action, "down") && touch_cur.has_btn_touch)
            err |= touch_emit(touch_fd, EV_KEY, BTN_TOUCH, 1);
    } else {
        err |= touch_emit(touch_fd, EV_ABS, ABS_X, px);
        err |= touch_emit(touch_fd, EV_ABS, ABS_Y, py);
        if (!strcmp(action, "down"))
            err |= touch_emit(touch_fd, EV_KEY, BTN_TOUCH, 1);
    }
    err |= touch_emit(touch_fd, EV_SYN, SYN_REPORT, 0);

    if (err) {
        (void)touch_release_locked();
        pthread_mutex_unlock(&touch_mu);
        reply_err(fd, 503, "touch write failed");
        return;
    }

    touch_active = 1;
    touch_last_move = now;
    pthread_mutex_unlock(&touch_mu);

    out = jobj();
    jset(out, "ok", jbool(1));
    reply_json(fd, 200, out);
}

/* Elgato Key Light: the page cannot call it (CORS), so it goes through here. change == NULL: only read.
 * The lamp counts colour in mired (143-344), the page in kelvin. */
static void light(int fd, const Json *change)
{
    char host[256], url[320], why[160] = "";
    long long port = 9123, v;
    double d;
    HttpResp r;
    Json *out = jobj(), *in = NULL, *l = NULL, *p;
    char *body = NULL;
    size_t n = 0;
    int ok = 0;

    pthread_mutex_lock(&mu);
    snprintf(host, sizeof(host), "%s", jstr_or(CFG, "light_host", ""));
    jto_int(jget(CFG, "light_port"), &port);
    pthread_mutex_unlock(&mu);
    jset(out, "configured", jbool(host[0] != 0));
    jset(out, "reachable", jbool(0));
    if (!host[0]) { reply_json(fd, 200, out); return; }

    if (change) {
        Json *o = jobj(), *a = jarr(), *all = jobj();
        if ((p = jget(change, "on"))) jset(o, "on", jint(jtruthy(p)));
        if ((p = jget(change, "brightness")) && !jto_double(p, &d) && isfinite(d))
            jset(o, "brightness", jint((long long)lround(fmin(100, fmax(3, d)))));
        if ((p = jget(change, "kelvin")) && !jto_double(p, &d) && isfinite(d))
            jset(o, "temperature", jint((long long)fmin(344, fmax(143, round(1e6 / fmin(7000, fmax(2900, d)))))));
        if (!o->len) { json_free(o); json_free(a); json_free(all); json_free(out); reply_err(fd, 400, "no values"); return; }
        jpush(a, o);
        jset(all, "numberOfLights", jint(1));
        jset(all, "lights", a);
        body = json_dump(all, -1, 0, &n);
        json_free(all);
    }
    snprintf(url, sizeof(url), "http://%s:%d/elgato/lights", host, (int)port);
    if (http_request(body ? "PUT" : "GET", url,
                     body ? "Accept: application/json\r\nContent-Type: application/json\r\n"
                          : "Accept: application/json\r\n",
                     body, n, 3,
                     16384, &r))
        snprintf(why, sizeof(why), "%s", r.err);
    else {
        if (r.status == 200 && r.len <= 16384) in = json_parse(r.body, r.len, NULL, 0);
        l = in && in->t == J_OBJ ? jget(in, "lights") : NULL;
        l = l && l->t == J_ARR && l->len ? l->items[0] : NULL;
        if (l && l->t == J_OBJ) {
            jset(out, "on", jbool(jtruthy(jget(l, "on"))));
            jset(out, "brightness", jint((p = jget(l, "brightness")) && !jto_int(p, &v) ? v : 50));
            d = (p = jget(l, "temperature")) && !jto_double(p, &d) && d >= 1 ? d : 200;
            jset(out, "kelvin", jint((long long)fmin(7000, fmax(2900, round(1e6 / d / 50) * 50))));
            ok = 1;
        } else snprintf(why, sizeof(why), "unexpected answer (%d)", r.status);
        http_resp_free(&r);
    }
    jset(out, "reachable", jbool(ok));
    if (!ok) jset(out, "error", jstr(why));
    json_free(in);
    free(body);
    reply_json(fd, 200, out);
}

static void post(Req *q)
{
    const char *p = q->path;
    Json *j = q->body ? json_parse(q->body, q->blen, NULL, 0) : NULL, *v = NULL, *errors = NULL, *profiles;
    char name[128];
    int r = 0, bad = 0;

    if (!j || j->t != J_OBJ) { json_free(j); reply_err(q->fd, 400, "bad json"); return; }
    snprintf(name, sizeof(name), "%s", jstr_or(j, "name", ""));
    str_trim(name);

    if (!strcmp(p, "/screen/touch")) {
        handle_screen_touch(q->fd, j);
        json_free(j);
        return;
    }
    if (!strcmp(p, "/api/light")) {
        light(q->fd, j);
        json_free(j);
        return;
    }
    if (!strcmp(p, "/api/xu4/unicorn")) {
        int sh_ok = 0;
        json_free(j);
        if (xu4_apply_unicorn(DEV, &sh_ok) < 0) {
            int err = errno;
            reply_err(q->fd, err == ENOENT || err == ENODEV ? 503 : 502, strerror(err));
            return;
        }
        {
            Json *out = xu4_state_json(DEV);
            jset(out, "ok", jbool(1));
            jset(out, "sharpness_zeroed", jbool(sh_ok));
            reply_json(q->fd, 200, out);
        }
        return;
    }
    if (!strcmp(p, "/api/gc200/bench")) {
        json_free(j);
        reply_json(q->fd, 200, gc200_bench_json());
        return;
    }
    if (!strcmp(p, "/api/gc200")) {
        const Json *je = jget(j, "enabled");
        if (je) {
            int en = jtruthy(je);
            gc200_set_enabled(en);
            pthread_mutex_lock(&mu);
            if (!jget(CFG, "overlays") || jget(CFG, "overlays")->t != J_OBJ)
                jset(CFG, "overlays", clean_overlays(NULL));
            jset(jget(CFG, "overlays"), "gc200_accel", jbool(en));
            (void)cfg_save();
            pthread_mutex_unlock(&mu);
        }
        json_free(j);
        reply_json(q->fd, 200, gc200_status_json());
        return;
    }
    if (!strcmp(p, "/api/xu4")) {
        const Json *ja = jget(j, "addr"), *jv = jget(j, "value");
        const Xu4RegDef *def;
        const char *why;
        unsigned long parsed = 0;
        long long val = 0;
        int rb = 0, has_rb = 0;
        char *ep = NULL;

        if (!ja || !jv || jto_int(jv, &val)) {
            json_free(j);
            reply_err(q->fd, 400, "addr and integer value required");
            return;
        }
        if (ja->t == J_STR && ja->s) {
            parsed = strtoul(ja->s, &ep, 0);
            if (!ep || *ep || ep == ja->s || parsed > 0xffffUL) {
                json_free(j);
                reply_err(q->fd, 400, "invalid register address");
                return;
            }
        } else if (ja->t == J_INT && ja->i >= 0 && ja->i <= 0xffffLL) {
            parsed = (unsigned long)ja->i;
        } else {
            json_free(j);
            reply_err(q->fd, 400, "invalid register address");
            return;
        }
        if ((why = xu4_blocked_reason((uint16_t)parsed)) != NULL) {
            json_free(j);
            reply_err(q->fd, 403, why);
            return;
        }
        if (!(def = xu4_find_def((uint16_t)parsed))) {
            json_free(j);
            reply_err(q->fd, 403, "register is not in the experimental XU4 allowlist");
            return;
        }
        if (val < def->min || val > def->max) {
            char msg[128];
            snprintf(msg, sizeof(msg), "value out of range for 0x%04X (%d..%d)", def->addr, def->min, def->max);
            json_free(j);
            reply_err(q->fd, 400, msg);
            return;
        }
        if (xu4_write_reg(DEV, def->addr, (int)val, &rb) < 0) {
            int err = errno;
            json_free(j);
            reply_err(q->fd, err == ENOENT || err == ENODEV ? 503 : 502, strerror(err));
            return;
        }
        has_rb = 1;
        json_free(j);
        {
            Json *out = xu4_state_json(DEV);
            jset(out, "ok", jbool(1));
            if (has_rb) jset(out, "readback", jint(rb));
            reply_json(q->fd, 200, out);
        }
        return;
    }
    if (!strcmp(p, "/api/set")) {                          /* {"controls":{"id":value}}: only on the camera */
        if (!(v = clean_values(jget(j, "controls")))) { json_free(j); reply_err(q->fd, 400, "no values"); return; }
        set_recheck(0);
        r = cam_set(DEV, v, errors = jobj());
    } else if (!strcmp(p, "/api/reset")) {                 /* the camera's own defaults */
        set_recheck(0);
        r = cam_reset(DEV, errors = jobj());
    } else if (!strcmp(p, "/api/profile/save") || !strcmp(p, "/api/profile/import")) {
        if (!valid_name(name)) { json_free(j); reply_err(q->fd, 400, "bad name"); return; }
        if (!strcmp(p, "/api/profile/save")) {             /* what the camera has now */
            Ctl *c = calloc(CAM_MAX, sizeof(*c));
            int n = c ? cam_list(DEV, c, CAM_MAX) : -1;
            if (n > 0) v = cam_values(c, n);
            else r = -1;
            free(c);
        } else if (!(v = clean_values(jget(j, "controls")))) {
            json_free(j);
            reply_err(q->fd, 400, "no values");
            return;
        }
        if (v) {
            pthread_mutex_lock(&mu);
            profiles = jget(CFG, "profiles");
            if (!jget(profiles, name) && profiles->len >= MAX_PROFILES) bad = 1;
            else {
                jset(profiles, name, json_dup(v));
                if (!strcmp(p, "/api/profile/save")) jset(CFG, "active", jstr(name));
                if (cfg_save()) bad = 2;
            }
            pthread_mutex_unlock(&mu);
            if (!bad) LOGI("profile \"%s\" saved", name);
        }
    } else if (!strcmp(p, "/api/profile/apply")) {         /* also from a script: it becomes the boot one */
        const Json *x;
        pthread_mutex_lock(&mu);
        if ((x = jget(jget(CFG, "profiles"), name))) v = json_dup(x);
        pthread_mutex_unlock(&mu);
        if (!v) { json_free(j); reply_err(q->fd, 404, "no such profile"); return; }
        set_recheck(0);
        r = cam_set(DEV, v, errors = jobj());
        if (r >= 0) {
            pthread_mutex_lock(&mu);
            if (strcmp(jstr_or(CFG, "active", ""), name)) {
                jset(CFG, "active", jstr(name));
                if (cfg_save()) bad = 2;
            }
            pthread_mutex_unlock(&mu);
        }
    } else if (!strcmp(p, "/api/profile/delete")) {
        pthread_mutex_lock(&mu);
        jdel(jget(CFG, "profiles"), name);
        if (!strcmp(jstr_or(CFG, "active", ""), name)) jset(CFG, "active", jstr(""));
        if (cfg_save()) bad = 2;
        pthread_mutex_unlock(&mu);
    } else if (!strcmp(p, "/api/config")) {
        const char *l = jstr_or(j, "language", "");
        long long port;
        const Json *x;
        if ((x = jget(j, "light_host")) && (x->t != J_STR || !valid_host(x->s))) {
            json_free(j);
            reply_err(q->fd, 400, "bad address");
            return;
        }
        pthread_mutex_lock(&mu);
        if (x) jset(CFG, "light_host", jstr(x->s));
        if ((x = jget(j, "light_port")) && !jto_int(x, &port) && valid_port(port)) jset(CFG, "light_port", jint(port));
        if ((x = jget(j, "views")) && x->t == J_OBJ) jset(CFG, "views", clean_views(x));
        if (!strcmp(l, "auto") || !strcmp(l, "it") || !strcmp(l, "en")) jset(CFG, "language", jstr(l));
        if ((x = jget(j, "camera_port")) && !jto_int(x, &port) && valid_port(port)) jset(CFG, "camera_port", jint(port));
        if ((x = jget(j, "reapply"))) jset(CFG, "reapply", jbool(jtruthy(x)));
        if ((x = jget(j, "touch_rot")) && !jto_int(x, &port) && valid_rot(port)) jset(CFG, "touch_rot", jint(port));
        if ((x = jget(j, "touch_swap_xy"))) jset(CFG, "touch_swap_xy", jbool(jtruthy(x)));
        if ((x = jget(j, "touch_flip_x"))) jset(CFG, "touch_flip_x", jbool(jtruthy(x)));
        if ((x = jget(j, "touch_flip_y"))) jset(CFG, "touch_flip_y", jbool(jtruthy(x)));
        if ((x = jget(j, "touch_max_x")) && !jto_int(x, &port) && valid_touch_max(port)) jset(CFG, "touch_max_x", jint(port));
        if ((x = jget(j, "touch_max_y")) && !jto_int(x, &port) && valid_touch_max(port)) jset(CFG, "touch_max_y", jint(port));
        if ((x = jget(j, "overlays")) && x->t == J_OBJ) {
            Json *ov = clean_overlays(x);
            jset(CFG, "overlays", ov);
            gc200_set_enabled(jtruthy(jget(ov, "gc200_accel")));
        }
        if ((x = jget(j, "screen_touch"))) jset(CFG, "screen_touch", jbool(jtruthy(x)));
        if (cfg_save()) bad = 2;
        if (x && !jtruthy(x)) { pthread_mutex_unlock(&mu); touch_release_if_active(); }
        else pthread_mutex_unlock(&mu);
    } else {
        json_free(j);
        reply_err(q->fd, 404, "not found");
        return;
    }
    json_free(j);
    json_free(v);
    if (r < 0) { json_free(errors); reply_err(q->fd, 503, "camera not available"); return; }
    if (bad) { json_free(errors); reply_err(q->fd, bad == 1 ? 400 : 500, bad == 1 ? "too many profiles" : "cannot save"); return; }
    reply_state(q->fd, errors);
}

static void handle(Req *q)
{
    char *s = strchr(q->path, '?');
    const char *qs = "";
    if (s) { *s = 0; qs = s + 1; }
    if (!strcmp(q->method, "GET")) {
        if (!strcmp(q->path, "/") || !strcmp(q->path, "/index.html")) {
            size_t n;
            char *t = read_file(WEB_FILE, &n, 1 << 20);
            if (t) reply(q->fd, 200, "text/html; charset=utf-8", t, n);
            else reply_err(q->fd, 404, "page missing");
            free(t);
        } else if (!strcmp(q->path, "/embed") || !strcmp(q->path, "/embed.html")) {
            size_t n;
            char *t = read_file(EMBED_FILE, &n, 1 << 20);
            /* Allow LAN iframe embedding (Fluidd / Mainsail panels) without X-Frame-Options denial. */
            if (t) reply_hdr(q->fd, 200, "text/html; charset=utf-8",
                             "Content-Security-Policy: frame-ancestors *\r\n", t, n);
            else reply_err(q->fd, 404, "page missing");
            free(t);
        } else if (!strcmp(q->path, "/screen") || !strcmp(q->path, "/screen.html")) {
            size_t n;
            char *t = read_file(SCREEN_FILE, &n, 1 << 20);
            /* Same iframe-friendly headers as /embed; read-only by default, opt-in touch. */
            if (t) reply_hdr(q->fd, 200, "text/html; charset=utf-8",
                             "Content-Security-Policy: frame-ancestors *\r\n", t, n);
            else reply_err(q->fd, 404, "page missing");
            free(t);
        } else if (!strcmp(q->path, "/screen/frame")) reply_screen_frame(q->fd, parse_screen_rot(qs));
        else if (!strcmp(q->path, "/screen/status")) reply_screen_status(q->fd);
        else if (!strcmp(q->path, "/api/fps")) reply_fps(q->fd);
        else if (!strcmp(q->path, "/api/telemetry")) reply_telemetry(q->fd);
        else if (!strcmp(q->path, "/api/print_overlays")) reply_print_overlays(q->fd);
        else if (!strcmp(q->path, "/api/gc200")) reply_json(q->fd, 200, gc200_status_json());
        else if (!strcmp(q->path, "/api/xu4")) reply_json(q->fd, 200, xu4_state_json(DEV));
        else if (!strcmp(q->path, "/api/state")) reply_state(q->fd, NULL);
        else if (!strcmp(q->path, "/api/light")) light(q->fd, NULL);
        else if (!strcmp(q->path, "/frame")) frame(q->fd);
        else reply_err(q->fd, 404, "not found");
    } else if (!strcmp(q->method, "POST")) {
        /* a page of another site can only send "simple" types without asking: JSON is refused by the browser */
        if (!q->is_json) reply_err(q->fd, 415, "Content-Type: application/json needed");
        else post(q);
    } else reply_err(q->fd, 405, "method");
}

static const char *header(const char *req, const char *name)   /* "\r\nName:" */
{
    const char *h = strcasestr(req, name);
    if (!h) return NULL;
    h += strlen(name);
    while (*h == ' ') h++;
    return h;
}

static void *conn_thread(void *arg)
{
    Req q;
    struct timeval tv = {5, 0};
    size_t cap = MAX_BODY + 8192, used = 0, hl = 0, blen = 0;
    char *buf = malloc(cap + 1), *end = NULL;
    ssize_t n;
    memset(&q, 0, sizeof(q));
    q.fd = (int)(intptr_t)arg;
    setsockopt(q.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(q.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    while (buf && used < cap && (n = recv(q.fd, buf + used, cap - used, 0)) > 0) {
        used += (size_t)n;
        buf[used] = 0;
        if (!end) {
            const char *h;
            if (!(end = strstr(buf, "\r\n\r\n"))) { if (used > 8192) break; continue; }
            hl = (size_t)(end - buf) + 4;
            *end = 0;                                   /* headers only, for the searches */
            if ((h = header(buf, "\r\nContent-Length:"))) blen = strtoul(h, NULL, 10);
            if ((h = header(buf, "\r\nContent-Type:"))) q.is_json = !strncasecmp(h, "application/json", 16);
            if (blen > MAX_BODY || hl > 8192) { reply_err(q.fd, 413, "too big"); break; }
        }
        if (used >= hl + blen) {
            if (sscanf(buf, "%7s %255s", q.method, q.path) == 2) {
                q.body = blen ? buf + hl : NULL;
                q.blen = blen;
                handle(&q);
            }
            break;
        }
    }
    free(buf);
    close(q.fd);
    pthread_mutex_lock(&mu);
    conns--;
    pthread_mutex_unlock(&mu);
    malloc_trim(0);
    return NULL;
}

static int spawn(void *(*fn)(void *), void *arg)
{
    pthread_t t;
    pthread_attr_t at;
    int r;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 256 * 1024);
    r = pthread_create(&t, &at, fn, arg);
    pthread_attr_destroy(&at);
    return r;
}

int main(int argc, char **argv)
{
    const char *data = "/usr/data/opencreator/oc_camera_tuner_data";
    int ls, one = 1, port = WEB_PORT, k;
    struct sockaddr_in sa;
    ssize_t n;
    char *s;

    for (k = 1; k < argc; k++) {
        if (!strcmp(argv[k], "--data-dir") && k + 1 < argc) data = argv[++k];
        else if (!strcmp(argv[k], "--port") && k + 1 < argc) port = atoi(argv[++k]);
        else if (!strcmp(argv[k], "--device") && k + 1 < argc) DEV = argv[++k];
        else if (!strcmp(argv[k], "--version")) { puts(VERSION); return 0; }
    }
#ifdef __GLIBC__
    mallopt(M_ARENA_MAX, 1);                 /* one heap for all threads */
    mallopt(M_TRIM_THRESHOLD, 64 * 1024);
#endif
    signal(SIGPIPE, SIG_IGN);

    /* plugin root = parent of the folder holding this binary */
    if ((n = readlink("/proc/self/exe", ROOT, sizeof(ROOT) - 1)) <= 0) return 1;
    ROOT[n] = 0;
    if ((s = strrchr(ROOT, '/'))) *s = 0;
    if ((s = strrchr(ROOT, '/'))) *s = 0;
    snprintf(WEB_FILE, sizeof(WEB_FILE), "%s/web/index.html", ROOT);
    snprintf(EMBED_FILE, sizeof(EMBED_FILE), "%s/web/embed.html", ROOT);
    snprintf(SCREEN_FILE, sizeof(SCREEN_FILE), "%s/web/screen.html", ROOT);
    snprintf(CFG_PATH, sizeof(CFG_PATH), "%s/config.json", data);
    mkdir_p(data, 0755);
    log_open("/tmp/oc-camera-tuner.log");
    cfg_load();
    {
        const Json *ov = jget(CFG, "overlays");
        const Json *ga = ov ? jget(ov, "gc200_accel") : NULL;
        gc200_init(ga ? jtruthy(ga) : 1);
    }

    ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(ls, (struct sockaddr *)&sa, sizeof(sa)) || listen(ls, 16)) {
        LOGE("cannot listen on port %d: %s", port, strerror(errno));
        fprintf(stderr, "cannot listen on port %d\n", port);
        return 1;
    }
    LOGI("oc-camera-tuner %s started, web on port %d", VERSION, port);
    printf("oc-camera-tuner %s listening on port %d\n", VERSION, port);
    fflush(stdout);
    if (spawn(watch_thread, NULL)) LOGE("no thread: the profile is not written at boot");
    for (;;) {
        int c = accept(ls, NULL, NULL), full;
        if (c < 0) { if (errno == EMFILE || errno == ENFILE) sleep(1); continue; }
        pthread_mutex_lock(&mu);
        full = conns >= MAX_CONN;
        if (!full) conns++;
        pthread_mutex_unlock(&mu);
        if (full) { close(c); continue; }
        if (spawn(conn_thread, (void *)(intptr_t)c)) {
            close(c);
            pthread_mutex_lock(&mu);
            conns--;
            pthread_mutex_unlock(&mu);
        }
    }
}
