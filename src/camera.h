/* V4L2 controls of the camera: list, set, defaults. No streaming, so ustreamer keeps the device.
 * Also includes USB bcdDevice firmware detection and experimental UVC Extension Unit 4 (XU4)
 * live ISP register helpers documented by Cartrigger / FlashForge-C5-Modding-Group
 * (opencreator-fs commit 9411426). */
#ifndef OC_CAMERA_H
#define OC_CAMERA_H
#include <stdint.h>
#include "json.h"

#define CAM_MAX 64

typedef struct {
    unsigned id, type;
    char name[33];
    int min, max, step, def, val;
    int ro;       /* read only, or not readable */
    int inactive; /* driven by an automatic mode right now */
} Ctl;

typedef struct {
    int detected;
    char vendor[8];
    char product[8];
    char bcd_device[16];
    int patched_1268;
} CamFw;

#define XU4_UNIT 4
#define XU4_SEL_ADDR 2
#define XU4_SEL_DATA 3

typedef struct {
    uint16_t addr;
    const char *key;
    const char *name;
    int min;
    int max;
    int stock_1226;
    int tuned_1268;
    const char *note;
} Xu4RegDef;

/* number of controls, or -1 with errno */
int cam_list(const char *dev, Ctl *c, int max);
Json *cam_json(const char *dev, const Ctl *c, int n);   /* array for the page, with the menus */
Json *cam_values(const Ctl *c, int n);                  /* {"id": value} of what can be written */
/* set {"id": value}: automatic modes first, values limited to the camera's range, manual values skipped
   while their automatic mode is on. errors (may be NULL) gets {"id": "reason"}.
   Returns how many were set, or -1 with errno if the camera cannot be opened. */
int cam_set(const char *dev, const Json *values, Json *errors);
int cam_reset(const char *dev, Json *errors);
/* 1 if the camera has these values (automatic ones ignored), 0 if not, -1 if not readable */
int cam_matches(const char *dev, const Json *values);

/* Scan /sys/bus/usb/devices for idVendor == 05a3 and read bcdDevice (e.g. 1226 vs 1268). */
int cam_read_fw(CamFw *fw);
Json *cam_fw_json(const CamFw *fw);

/* Experimental UVC XU4 live ISP register access (no firmware flashing). */
const Xu4RegDef *xu4_defs(int *count);
const Xu4RegDef *xu4_find_def(uint16_t addr);
const char *xu4_blocked_reason(uint16_t addr);
int xu4_read_reg(const char *dev, uint16_t addr, int *val, int *len_out);
int xu4_write_reg(const char *dev, uint16_t addr, int val, int *readback);
/* Atomic Unicorn sequence: sets V4L2 Sharpness (9963803) to 0 FIRST, then writes
 * 0x2132=1, 0x2136=-1, 0x213A=3, 0x2185=56, 0x2186=126, 0x2160..0x2165=[18,34,56,76,92,106]. */
int xu4_apply_unicorn(const char *dev, int *sharpness_ok);
Json *xu4_state_json(const char *dev);
#endif
