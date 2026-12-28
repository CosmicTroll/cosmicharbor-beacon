/* OC Camera Tuner - live camera controls for the Creator 5, native C.
 * The idea and the starting values come from opencreator-camera-tuner-plugin by CosmicHarbor (MIT). */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "camera.h"
#include "json.h"
#include "util.h"

#ifndef __GLIBC__
#define malloc_trim(x) ((void)(x))           /* musl gives memory back by itself */
#endif

#define VERSION "0.2.0"
#define WEB_PORT 8796
#define MAX_BODY 65536
#define MAX_CONN 12
#define MAX_PROFILES 30
#define MAX_VIEWS 20

static const char *MODE_MARKER = "/usr/data/opencreator/tunneled/tunneled.sh";
static const char *DEV = "/dev/video0";
static char ROOT[512], CFG_PATH[600], WEB_FILE[600], EMBED_FILE[600];

/* {"language","camera_port","reapply","active","profiles":{name:{"id":value}},
 *  "views":{name:{"zoom","x","y"}}, "light_host","light_port"} */
static Json *CFG;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;   /* guards CFG, conns, recheck_at */
static int conns;
static double recheck_at;

static double mono(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}

/* ------------------------------------------------------------------ settings */

static int valid_port(long long p) { return p >= 1 && p <= 65535; }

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
    s = j && j->t == J_OBJ ? jstr_or(j, "active", "") : "";
    jset(CFG, "active", jstr(jget(profiles, s) ? s : ""));
    jset(CFG, "profiles", profiles);
    p = j && j->t == J_OBJ ? jget(j, "views") : NULL;
    jset(CFG, "views", p && p->t == J_OBJ ? clean_views(p) : default_views());
    s = j && j->t == J_OBJ ? jstr_or(j, "light_host", "") : "";
    jset(CFG, "light_host", jstr(valid_host(s) ? s : ""));
    port = 9123;
    if (j && j->t == J_OBJ && (p = jget(j, "light_port")) && (jto_int(p, &port) || !valid_port(port))) port = 9123;
    jset(CFG, "light_port", jint(port));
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
                     code, code == 200 ? "OK" : "Error", ctype, n, extra ? extra : "");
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
    jset(j, "controls", n >= 0 ? cam_json(DEV, c, n) : jarr());
    pthread_mutex_lock(&mu);
    jset(j, "config", json_dup(CFG));
    pthread_mutex_unlock(&mu);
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

    if (!strcmp(p, "/api/light")) {
        light(q->fd, j);
        json_free(j);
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
        if (cfg_save()) bad = 2;
        pthread_mutex_unlock(&mu);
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
    if (s) *s = 0;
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
        } else if (!strcmp(q->path, "/api/state")) reply_state(q->fd, NULL);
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
    snprintf(CFG_PATH, sizeof(CFG_PATH), "%s/config.json", data);
    mkdir_p(data, 0755);
    log_open("/tmp/oc-camera-tuner.log");
    cfg_load();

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
