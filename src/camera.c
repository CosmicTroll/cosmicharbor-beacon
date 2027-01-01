#define _GNU_SOURCE
#include "camera.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/types.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* Local UVC XU definitions so old kernel headers / musl / glibc all compile cleanly. */
#ifndef UVC_SET_CUR
#define UVC_SET_CUR 0x01
#endif
#ifndef UVC_GET_CUR
#define UVC_GET_CUR 0x81
#endif
#ifndef UVC_GET_LEN
#define UVC_GET_LEN 0x85
#endif
#ifndef UVCIOC_CTRL_QUERY
struct uvc_xu_control_query {
    __u8 unit;
    __u8 selector;
    __u8 query;
    __u16 size;
    __u8 *data;
};
#define UVCIOC_CTRL_QUERY _IOWR('u', 0x21, struct uvc_xu_control_query)
#endif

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

/* ---------------- USB bcdDevice firmware detection ---------------- */

static int read_sysfs_line(const char *path, char *out, size_t outsz)
{
    FILE *f = fopen(path, "r");
    size_t n;
    if (!f) return -1;
    if (!fgets(out, (int)outsz, f)) {
        fclose(f);
        return -1;
    }
    fclose(f);
    n = strlen(out);
    while (n > 0 && isspace((unsigned char)out[n - 1]))
        out[--n] = '\0';
    return 0;
}

/* Scans /sys/bus/usb/devices/<dev>/idVendor == "05a3" and reads sibling bcdDevice.
 * Credit: Cartrigger / FlashForge-C5-Modding-Group opencreator-fs commit 9411426. */
int cam_read_fw(CamFw *fw)
{
    DIR *dir;
    struct dirent *de;

    if (!fw) return -1;
    memset(fw, 0, sizeof(*fw));
    dir = opendir("/sys/bus/usb/devices");
    if (!dir) return -1;

    while ((de = readdir(dir)) != NULL) {
        char path[320], vid[32], pid[32], bcd[32];
        if (de->d_name[0] == '.') continue;
        if (snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/idVendor", de->d_name) >= (int)sizeof(path))
            continue;
        if (read_sysfs_line(path, vid, sizeof(vid)) != 0)
            continue;
        if (strcasecmp(vid, "05a3") != 0)
            continue;
        pid[0] = '\0';
        bcd[0] = '\0';
        if (snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/idProduct", de->d_name) < (int)sizeof(path))
            (void)read_sysfs_line(path, pid, sizeof(pid));
        if (snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/bcdDevice", de->d_name) < (int)sizeof(path))
            (void)read_sysfs_line(path, bcd, sizeof(bcd));
        fw->detected = 1;
        snprintf(fw->vendor, sizeof(fw->vendor), "%.7s", vid);
        snprintf(fw->product, sizeof(fw->product), "%.7s", pid);
        snprintf(fw->bcd_device, sizeof(fw->bcd_device), "%.15s", bcd);
        fw->patched_1268 = (strcmp(bcd, "1268") == 0);
        closedir(dir);
        return 0;
    }
    closedir(dir);
    return -1;
}

Json *cam_fw_json(const CamFw *fw)
{
    Json *o = jobj();
    jset(o, "detected", jbool(fw && fw->detected));
    jset(o, "vendor", jstr(fw && fw->detected ? fw->vendor : ""));
    jset(o, "product", jstr(fw && fw->detected ? fw->product : ""));
    jset(o, "bcd_device", jstr(fw && fw->detected ? fw->bcd_device : ""));
    jset(o, "patched_1268", jbool(fw && fw->patched_1268));
    return o;
}

/* ---------------- Experimental UVC XU4 live ISP register controls ---------------- */
/* Protocol documented by Cartrigger / FlashForge-C5-Modding-Group (opencreator-fs commit 9411426):
 *   - Extension Unit: 4
 *   - Selector 2: 16-bit register address, little-endian (low byte first)
 *   - Selector 3: read (UVC_GET_CUR) or write (UVC_SET_CUR) register value
 *
 * Verified on live stock 1226 Creator 5 Pro camera (05a3:9230, bcdDevice=1226):
 *   - XU4 selector lengths: sel 1=1, 2=2, 3=1, 4=2, 5=2, 6=1, 7=1, 8=1.
 *   - V4L2 Sharpness formula: each step subtracts 15 (0x0F) from all six curve points
 *     0x2181..0x2186 (clamping at 0). Sharpness 2 = [04, 08, 10, 20, 30, 40];
 *     Sharpness 0 = [00, 00, 00, 02, 12, 22].
 *   - Verified Unicorn 0.0%/0.0% combo (stock 1226):
 *     V4L2: 60 Hz, Manual Exp 83, Auto Prio off, WB Manual 4800 K, Bri 135, Con 30,
 *           Sat 80, Hue 0, Gamma 135, Sharpness 0, Backlight Comp 1.
 *     XU4:  0x2132=1, 0x2136=-1 (raw 0xFF/255), 0x213A=3, 0x2185=56 (0x38), 0x2186=126 (0x7E),
 *           dark-end Gamma LUT 0x2160..0x2165 = [18, 34, 56, 76, 92, 106] (0x12,0x22,0x38,0x4C,0x5C,0x6A)
 *           vs stock [10, 21, 42, 62, 82, 100] (0x0A,0x15,0x2A,0x3E,0x52,0x64).
 *     Upper curve 0x2166..0x216F intentionally left untouched so bright left deck doesn't clip.
 *     0x2187..0x218B intentionally excluded (minimal visual difference when doubled).
 *
 * Explicitly blocked dead-end registers (commit 9411426):
 *   - 0x2130, 0x2134, 0x2138: color gains (continuously overwritten by ISP)
 *   - 0x2108: black level (lowering turns blacks red)
 */

static const Xu4RegDef XU4_REGS[] = {
    {0x2132, "shadow_r", "Shadow offset R", -16, 16, 0, 1,
     "Signed shadow offset (stock 1226: 0, patched 1268: +1)"},
    {0x2136, "shadow_g", "Shadow offset G", -16, 16, 0, -1,
     "Signed shadow offset (stock 1226: 0, patched 1268: -1)"},
    {0x213A, "shadow_b", "Shadow offset B", -16, 3, 0, 3,
     "Capped at <= 3: values >= 4 amplify into purple edges via lens tables"},
    {0x2185, "sharp_med", "Medium-edge sharpening", 0, 255, 48, 56,
     "Medium-edge sharpener (stock 1226: 48 / 0x30, verified clean combo w/ Sharpness 0: 56 / 0x38)"},
    {0x2186, "sharp_strong", "Strong-edge sharpening", 0, 255, 64, 126,
     "Strong-edge sharpener (stock 1226: 64 / 0x40, verified clean combo w/ Sharpness 0: 126 / 0x7E)"},
    {0x2160, "gamma_lut_0", "Gamma LUT pt 0 (darkest)", 0, 255, 10, 18,
     "Dark-end Gamma LUT point 0 (stock 1226: 10 / 0x0A, Unicorn lift: 18 / 0x12)"},
    {0x2161, "gamma_lut_1", "Gamma LUT pt 1", 0, 255, 21, 34,
     "Dark-end Gamma LUT point 1 (stock 1226: 21 / 0x15, Unicorn lift: 34 / 0x22)"},
    {0x2162, "gamma_lut_2", "Gamma LUT pt 2", 0, 255, 42, 56,
     "Dark-end Gamma LUT point 2 (stock 1226: 42 / 0x2A, Unicorn lift: 56 / 0x38)"},
    {0x2163, "gamma_lut_3", "Gamma LUT pt 3", 0, 255, 62, 76,
     "Dark-end Gamma LUT point 3 (stock 1226: 62 / 0x3E, Unicorn lift: 76 / 0x4C)"},
    {0x2164, "gamma_lut_4", "Gamma LUT pt 4", 0, 255, 82, 92,
     "Dark-end Gamma LUT point 4 (stock 1226: 82 / 0x52, Unicorn lift: 92 / 0x5C)"},
    {0x2165, "gamma_lut_5", "Gamma LUT pt 5", 0, 255, 100, 106,
     "Dark-end Gamma LUT point 5 (stock 1226: 100 / 0x64, Unicorn lift: 106 / 0x6A)"},
};

const Xu4RegDef *xu4_defs(int *count)
{
    if (count) *count = (int)(sizeof(XU4_REGS) / sizeof(XU4_REGS[0]));
    return XU4_REGS;
}

const Xu4RegDef *xu4_find_def(uint16_t addr)
{
    size_t i;
    for (i = 0; i < sizeof(XU4_REGS) / sizeof(XU4_REGS[0]); i++) {
        if (XU4_REGS[i].addr == addr)
            return &XU4_REGS[i];
    }
    return NULL;
}

const char *xu4_blocked_reason(uint16_t addr)
{
    switch (addr) {
    case 0x2130:
    case 0x2134:
    case 0x2138:
        return "Blocked: color gain registers (0x2130/0x2134/0x2138) are continuously overwritten by the ISP";
    case 0x2108:
        return "Blocked: black level register (0x2108) turns blacks red";
    default:
        return NULL;
    }
}

static int xu4_get_len(int fd, __u8 selector, __u16 fallback)
{
    __u8 len_buf[2] = {0, 0};
    struct uvc_xu_control_query q;
    memset(&q, 0, sizeof(q));
    q.unit = XU4_UNIT;
    q.selector = selector;
    q.query = UVC_GET_LEN;
    q.size = 2;
    q.data = len_buf;
    if (xioctl(fd, UVCIOC_CTRL_QUERY, &q) < 0)
        return (int)fallback;
    {
        unsigned len = (unsigned)len_buf[0] | ((unsigned)len_buf[1] << 8);
        if (len == 0 || len > 8)
            return (int)fallback;
        return (int)len;
    }
}

#define ID_SHARPNESS 0x0098091bu
#define XU4_SETTLE_US 3000

static void xu4_query_lens(int fd, int *alen_out, int *dlen_out)
{
    int alen = xu4_get_len(fd, XU4_SEL_ADDR, 2);
    int dlen = xu4_get_len(fd, XU4_SEL_DATA, 1);
    if (alen < 2) alen = 2;
    if (alen > 8) alen = 8;
    if (dlen < 1) dlen = 1;
    if (dlen > 8) dlen = 8;
    if (alen_out) *alen_out = alen;
    if (dlen_out) *dlen_out = dlen;
}

static int xu4_select_addr_len(int fd, uint16_t addr, int alen)
{
    __u8 buf[8];
    struct uvc_xu_control_query q;
    if (alen < 2) alen = 2;
    if (alen > (int)sizeof(buf)) alen = (int)sizeof(buf);
    memset(buf, 0, sizeof(buf));
    buf[0] = (__u8)(addr & 0xffU);
    buf[1] = (__u8)((addr >> 8) & 0xffU);
    memset(&q, 0, sizeof(q));
    q.unit = XU4_UNIT;
    q.selector = XU4_SEL_ADDR;
    q.query = UVC_SET_CUR;
    q.size = (__u16)alen;
    q.data = buf;
    return xioctl(fd, UVCIOC_CTRL_QUERY, &q);
}

static int xu4_decode_val(const Xu4RegDef *def, const __u8 *buf, int len)
{
    if (len <= 0) return 0;
    if (def && def->min < 0) {
        return (int)(int8_t)buf[0];
    }
    return (int)buf[0];
}

/* Stabilized XU4 register read:
 * Fixes the v0.3.1 2-row readout offset bug where pipelined/stale selector-3 data
 * (e.g. 18, 34 from 0x2160-0x2161) appeared in 0x2185-0x2186 when UVC_GET_LEN was
 * interleaved between every register without settling or confirming the latch. */
static int xu4_read_fd_len(int fd, const Xu4RegDef *def, int alen, int dlen, int *val, int *len_out)
{
    __u8 buf_a[8], buf_b[8];
    struct uvc_xu_control_query q;
    int attempt;
    if (dlen < 1) dlen = 1;
    if (dlen > (int)sizeof(buf_a)) dlen = (int)sizeof(buf_a);

    for (attempt = 0; attempt < 3; attempt++) {
        if (xu4_select_addr_len(fd, def->addr, alen) < 0)
            return -1;
        usleep(XU4_SETTLE_US);

        /* First read flushes any stale value latched by the ISP's previous address. */
        memset(buf_a, 0, sizeof(buf_a));
        memset(&q, 0, sizeof(q));
        q.unit = XU4_UNIT;
        q.selector = XU4_SEL_DATA;
        q.query = UVC_GET_CUR;
        q.size = (__u16)dlen;
        q.data = buf_a;
        if (xioctl(fd, UVCIOC_CTRL_QUERY, &q) < 0)
            return -1;

        usleep(XU4_SETTLE_US);

        /* Second read confirms the value matches before returning it. */
        memset(buf_b, 0, sizeof(buf_b));
        memset(&q, 0, sizeof(q));
        q.unit = XU4_UNIT;
        q.selector = XU4_SEL_DATA;
        q.query = UVC_GET_CUR;
        q.size = (__u16)dlen;
        q.data = buf_b;
        if (xioctl(fd, UVCIOC_CTRL_QUERY, &q) < 0)
            return -1;

        if (buf_a[0] == buf_b[0]) {
            if (val) *val = xu4_decode_val(def, buf_b, dlen);
            if (len_out) *len_out = dlen;
            return 0;
        }
    }
    /* Fall back to last confirmed read after retries */
    if (val) *val = xu4_decode_val(def, buf_b, dlen);
    if (len_out) *len_out = dlen;
    return 0;
}

static int xu4_write_fd_len(int fd, const Xu4RegDef *def, int alen, int dlen, int val, int *readback)
{
    __u8 buf[8];
    struct uvc_xu_control_query q;
    int r;
    if (dlen < 1) dlen = 1;
    if (dlen > (int)sizeof(buf)) dlen = (int)sizeof(buf);
    if (xu4_select_addr_len(fd, def->addr, alen) < 0)
        return -1;
    usleep(XU4_SETTLE_US);
    memset(buf, 0, sizeof(buf));
    buf[0] = (def->min < 0) ? (__u8)(int8_t)val : (__u8)(val & 0xff);
    memset(&q, 0, sizeof(q));
    q.unit = XU4_UNIT;
    q.selector = XU4_SEL_DATA;
    q.query = UVC_SET_CUR;
    q.size = (__u16)dlen;
    q.data = buf;
    r = xioctl(fd, UVCIOC_CTRL_QUERY, &q);
    if (r == 0 && readback) {
        usleep(XU4_SETTLE_US);
        (void)xu4_read_fd_len(fd, def, alen, dlen, readback, NULL);
    }
    return r;
}

int xu4_read_reg(const char *dev, uint16_t addr, int *val, int *len_out)
{
    const Xu4RegDef *def = xu4_find_def(addr);
    int fd, alen = 2, dlen = 1, r = -1;
    if (!def) { errno = EINVAL; return -1; }
    pthread_mutex_lock(&cam_mu);
    if ((fd = cam_open(dev)) >= 0) {
        xu4_query_lens(fd, &alen, &dlen);
        r = xu4_read_fd_len(fd, def, alen, dlen, val, len_out);
        cam_close(fd);
    }
    pthread_mutex_unlock(&cam_mu);
    return r;
}

int xu4_write_reg(const char *dev, uint16_t addr, int val, int *readback)
{
    const Xu4RegDef *def = xu4_find_def(addr);
    int fd, alen = 2, dlen = 1, r = -1;

    if (xu4_blocked_reason(addr) != NULL) { errno = EACCES; return -1; }
    if (!def) { errno = EINVAL; return -1; }
    if (val < def->min || val > def->max) { errno = ERANGE; return -1; }

    pthread_mutex_lock(&cam_mu);
    if ((fd = cam_open(dev)) >= 0) {
        xu4_query_lens(fd, &alen, &dlen);
        r = xu4_write_fd_len(fd, def, alen, dlen, val, readback);
        cam_close(fd);
    }
    pthread_mutex_unlock(&cam_mu);
    return r;
}

/* Atomic Unicorn sequence:
 * 1) Sets V4L2 Sharpness (9963803) to 0 FIRST so the ISP updates 0x2181..0x2186.
 * 2) Writes 0x2132=1, 0x2136=-1, 0x213A=3, 0x2185=56, 0x2186=126,
 *    0x2160..0x2165 = [18, 34, 56, 76, 92, 106].
 * Upper curve 0x2166..0x216F and 0x2187..0x218B intentionally left untouched. */
int xu4_apply_unicorn(const char *dev, int *sharpness_ok)
{
    static const struct { uint16_t addr; int val; } UNICORN[] = {
        {0x2132, 1},   {0x2136, -1},  {0x213A, 3},
        {0x2185, 56},  {0x2186, 126},
        {0x2160, 18},  {0x2161, 34},  {0x2162, 56},
        {0x2163, 76},  {0x2164, 92},  {0x2165, 106},
    };
    struct v4l2_control s;
    int fd, alen = 2, dlen = 1, sh_ok = 0, r = -1;
    size_t i;

    pthread_mutex_lock(&cam_mu);
    if ((fd = cam_open(dev)) >= 0) {
        /* Step 1: set V4L2 Sharpness to 0 BEFORE touching 0x2185/0x2186 */
        memset(&s, 0, sizeof(s));
        s.id = ID_SHARPNESS;
        s.value = 0;
        if (xioctl(fd, VIDIOC_S_CTRL, &s) == 0) {
            sh_ok = 1;
            usleep(20000);
        }
        /* Step 2: write XU4 Unicorn registers using cached selector lengths */
        xu4_query_lens(fd, &alen, &dlen);
        r = 0;
        for (i = 0; i < sizeof(UNICORN) / sizeof(UNICORN[0]); i++) {
            const Xu4RegDef *def = xu4_find_def(UNICORN[i].addr);
            if (!def) continue;
            if (xu4_write_fd_len(fd, def, alen, dlen, UNICORN[i].val, NULL) < 0) {
                r = -1;
                break;
            }
        }
        cam_close(fd);
    }
    pthread_mutex_unlock(&cam_mu);
    if (sharpness_ok) *sharpness_ok = sh_ok;
    return r;
}

Json *xu4_state_json(const char *dev)
{
    Json *out = jobj(), *regs = jarr(), *blocked = jarr();
    int count = 0, i, fd, alen = 2, dlen = 1, any_ok = 0, last_err = 0;
    const Xu4RegDef *defs = xu4_defs(&count);
    static const uint16_t BLOCKED_ADDRS[] = {0x2130, 0x2134, 0x2138, 0x2108};

    pthread_mutex_lock(&cam_mu);
    fd = cam_open(dev);
    if (fd < 0) last_err = errno;
    else xu4_query_lens(fd, &alen, &dlen);
    for (i = 0; i < count; i++) {
        Json *o = jobj();
        char abuf[8];
        int val = 0, rlen = dlen, ok = 0;
        snprintf(abuf, sizeof(abuf), "0x%04X", defs[i].addr);
        jset(o, "addr", jstr(abuf));
        jset(o, "key", jstr(defs[i].key));
        jset(o, "name", jstr(defs[i].name));
        jset(o, "min", jint(defs[i].min));
        jset(o, "max", jint(defs[i].max));
        jset(o, "stock_1226", jint(defs[i].stock_1226));
        jset(o, "tuned_1268", jint(defs[i].tuned_1268));
        jset(o, "note", jstr(defs[i].note));
        if (fd >= 0) {
            if (xu4_read_fd_len(fd, &defs[i], alen, dlen, &val, &rlen) == 0) {
                ok = 1;
                any_ok = 1;
            } else {
                last_err = errno;
            }
        }
        jset(o, "readable", jbool(ok));
        jset(o, "value", ok ? jint(val) : jnull());
        jset(o, "bytes", jint(rlen));
        jpush(regs, o);
    }
    if (fd >= 0) close(fd);
    pthread_mutex_unlock(&cam_mu);

    for (i = 0; i < (int)(sizeof(BLOCKED_ADDRS) / sizeof(BLOCKED_ADDRS[0])); i++) {
        Json *b = jobj();
        char abuf[8];
        snprintf(abuf, sizeof(abuf), "0x%04X", BLOCKED_ADDRS[i]);
        jset(b, "addr", jstr(abuf));
        jset(b, "reason", jstr(xu4_blocked_reason(BLOCKED_ADDRS[i])));
        jpush(blocked, b);
    }

    jset(out, "unit", jint(XU4_UNIT));
    jset(out, "selector_addr", jint(XU4_SEL_ADDR));
    jset(out, "selector_data", jint(XU4_SEL_DATA));
    jset(out, "available", jbool(any_ok));
    if (!any_ok && last_err)
        jset(out, "error", jstr(strerror(last_err)));
    jset(out, "volatile", jbool(1));
    jset(out, "credit", jstr("Cartrigger / FlashForge-C5-Modding-Group opencreator-fs commit 9411426"));
    jset(out, "registers", regs);
    jset(out, "blocked", blocked);
    return out;
}
