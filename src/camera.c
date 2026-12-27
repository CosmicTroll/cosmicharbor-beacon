#define _GNU_SOURCE
#include "camera.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* UVC ids, written here so old kernel headers are fine too */
#define ID_AUTO_WB 0x0098090cu
#define ID_WB_TEMP 0x0098091au
#define ID_AUTO_EXP 0x009a0901u
#define ID_EXP_ABS 0x009a0902u
#define ID_EXP_PRIO 0x009a0903u
#define ID_FOCUS_ABS 0x009a090au
#define ID_FOCUS_AUTO 0x009a090cu

static pthread_mutex_t cam_mu = PTHREAD_MUTEX_INITIALIZER;

static int xioctl(int fd, unsigned long req, void *arg)
{
    int r;
    do r = ioctl(fd, req, arg); while (r < 0 && errno == EINTR);
    return r;
}

static int get_ctl(int fd, unsigned id, int *v)
{
    struct v4l2_control g;
    memset(&g, 0, sizeof(g));
    g.id = id;
    if (xioctl(fd, VIDIOC_G_CTRL, &g)) return -1;
    *v = g.value;
    return 0;
}

static int is_mode(unsigned id)
{
    return id == ID_AUTO_WB || id == ID_AUTO_EXP || id == ID_EXP_PRIO || id == ID_FOCUS_AUTO;
}

/* older uvcvideo does not set the INACTIVE flag: work it out from the automatic modes */
static void mark_inactive(Ctl *c, int n)
{
    int wb = 0, ex = 1, fo = 0, k;
    for (k = 0; k < n; k++) {
        if (c[k].id == ID_AUTO_WB) wb = c[k].val;
        else if (c[k].id == ID_AUTO_EXP) ex = c[k].val;
        else if (c[k].id == ID_FOCUS_AUTO) fo = c[k].val;
    }
    for (k = 0; k < n; k++) {
        if (c[k].id == ID_WB_TEMP) c[k].inactive = wb != 0;
        else if (c[k].id == ID_EXP_ABS) c[k].inactive = ex != 1 && ex != 2;   /* 1 manual, 2 shutter priority */
        else if (c[k].id == ID_FOCUS_ABS) c[k].inactive = fo != 0;
    }
}

static int list_fd(int fd, Ctl *c, int max)
{
    struct v4l2_queryctrl q;
    unsigned id = V4L2_CTRL_FLAG_NEXT_CTRL, last = 0;
    int n = 0;
    while (n < max) {
        Ctl *o = &c[n];
        memset(&q, 0, sizeof(q));
        q.id = id;
        if (xioctl(fd, VIDIOC_QUERYCTRL, &q)) {
            if (errno == EINVAL) break;       /* end of the list */
            return -1;
        }
        if (q.id <= last) break;              /* a driver that does not go on: no endless loop */
        last = q.id;
        id = q.id | V4L2_CTRL_FLAG_NEXT_CTRL;
        if (q.flags & V4L2_CTRL_FLAG_DISABLED) continue;
        if (q.type != V4L2_CTRL_TYPE_INTEGER && q.type != V4L2_CTRL_TYPE_BOOLEAN && q.type != V4L2_CTRL_TYPE_MENU)
            continue;
        memset(o, 0, sizeof(*o));
        o->id = q.id;
        o->type = q.type;
        memcpy(o->name, q.name, 32);
        o->min = q.minimum;
        o->max = q.maximum;
        o->step = q.step > 0 ? q.step : 1;
        o->def = q.default_value;
        o->val = o->def;
        o->ro = (q.flags & V4L2_CTRL_FLAG_READ_ONLY) != 0;
        o->inactive = (q.flags & V4L2_CTRL_FLAG_INACTIVE) != 0;
        if (get_ctl(fd, q.id, &o->val)) {
            if (errno == ENODEV) return -1;
            o->ro = 1;
        }
        n++;
    }
    mark_inactive(c, n);
    return n;
}

static int cam_open(const char *dev) { return open(dev, O_RDWR | O_NONBLOCK | O_CLOEXEC); }

static void cam_close(int fd)
{
    int e = errno;
    close(fd);
    errno = e;
}

int cam_list(const char *dev, Ctl *c, int max)
{
    int fd, n = -1;
    pthread_mutex_lock(&cam_mu);
    if ((fd = cam_open(dev)) >= 0) {
        n = list_fd(fd, c, max);
        cam_close(fd);
    }
    pthread_mutex_unlock(&cam_mu);
    return n;
}

Json *cam_json(const char *dev, const Ctl *c, int n)
{
    Json *a = jarr();
    int fd, k, m;
    pthread_mutex_lock(&cam_mu);
    fd = cam_open(dev);
    for (k = 0; k < n; k++) {
        Json *o = jobj();
        jset(o, "id", jint(c[k].id));
        jset(o, "name", jstr(c[k].name));
        jset(o, "type", jstr(c[k].type == V4L2_CTRL_TYPE_BOOLEAN ? "bool" : c[k].type == V4L2_CTRL_TYPE_MENU ? "menu" : "int"));
        jset(o, "min", jint(c[k].min));
        jset(o, "max", jint(c[k].max));
        jset(o, "step", jint(c[k].step));
        jset(o, "default", jint(c[k].def));
        jset(o, "value", jint(c[k].val));
        jset(o, "read_only", jbool(c[k].ro));
        jset(o, "inactive", jbool(c[k].inactive));
        if (c[k].type == V4L2_CTRL_TYPE_MENU) {
            Json *menu = jarr();
            for (m = c[k].min; fd >= 0 && m <= c[k].max && m - c[k].min < 32; m++) {
                struct v4l2_querymenu q;
                char label[33];
                Json *i;
                memset(&q, 0, sizeof(q));
                q.id = c[k].id;
                q.index = (unsigned)m;
                if (xioctl(fd, VIDIOC_QUERYMENU, &q)) continue;   /* this entry does not exist */
                memcpy(label, q.name, 32);
                label[32] = 0;
                i = jobj();
                jset(i, "value", jint(m));
                jset(i, "label", jstr(label));
                jpush(menu, i);
            }
            jset(o, "menu", menu);
        }
        jpush(a, o);
    }
    if (fd >= 0) close(fd);
    pthread_mutex_unlock(&cam_mu);
    return a;
}

Json *cam_values(const Ctl *c, int n)
{
    Json *o = jobj();
    char key[16];
    int k;
    for (k = 0; k < n; k++) {
        if (c[k].ro) continue;
        snprintf(key, sizeof(key), "%u", c[k].id);
        jset(o, key, jint(c[k].val));
    }
    return o;
}

static int limit(const Ctl *c, long long v)
{
    if (v < c->min) v = c->min;
    if (v > c->max) v = c->max;
    if (c->type == V4L2_CTRL_TYPE_INTEGER && c->step > 1) v = c->min + (v - c->min) / c->step * c->step;
    return (int)v;
}

static int wanted(const Json *values, unsigned id, long long *v)
{
    char key[16];
    const Json *j;
    snprintf(key, sizeof(key), "%u", id);
    j = values ? jget(values, key) : NULL;
    return j && jto_int(j, v) == 0;
}

static int set_fd(int fd, const Json *values, Json *errors)
{
    Ctl *c = calloc(CAM_MAX, sizeof(*c));
    int n, k, pass, done = 0;
    long long v;
    if (!c) { errno = ENOMEM; return -1; }
    if ((n = list_fd(fd, c, CAM_MAX)) < 0) { free(c); return -1; }
    for (pass = 0; pass < 2; pass++) {        /* 0: automatic modes, 1: everything else */
        for (k = 0; k < n; k++) {
            struct v4l2_control s;
            if (is_mode(c[k].id) != !pass || c[k].ro) continue;
            if (values ? !wanted(values, c[k].id, &v) : (v = c[k].def, 0)) continue;
            if (pass && c[k].inactive) continue;
            memset(&s, 0, sizeof(s));
            s.id = c[k].id;
            s.value = limit(&c[k], v);
            if (xioctl(fd, VIDIOC_S_CTRL, &s)) {
                char key[16];
                if (errno == ENODEV) { free(c); errno = ENODEV; return -1; }
                snprintf(key, sizeof(key), "%u", c[k].id);
                if (errors) jset(errors, key, jstr(strerror(errno)));
                continue;
            }
            c[k].val = s.value;
            done++;
        }
        mark_inactive(c, n);
    }
    free(c);
    return done;
}

int cam_set(const char *dev, const Json *values, Json *errors)
{
    int fd, r = -1;
    pthread_mutex_lock(&cam_mu);
    if ((fd = cam_open(dev)) >= 0) {
        r = set_fd(fd, values, errors);
        cam_close(fd);
    }
    pthread_mutex_unlock(&cam_mu);
    return r;
}

int cam_reset(const char *dev, Json *errors) { return cam_set(dev, NULL, errors); }

int cam_matches(const char *dev, const Json *values)
{
    Ctl *c = calloc(CAM_MAX, sizeof(*c));
    int n, k, ok = 1;
    long long v;
    if (!c) return -1;
    n = cam_list(dev, c, CAM_MAX);
    for (k = 0; k < n && ok; k++)
        if (!c[k].ro && !c[k].inactive && wanted(values, c[k].id, &v) && limit(&c[k], v) != c[k].val) ok = 0;
    free(c);
    return n < 0 ? -1 : ok;
}
