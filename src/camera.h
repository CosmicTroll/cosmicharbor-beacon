/* V4L2 controls of the camera: list, set, defaults. No streaming, so ustreamer keeps the device. */
#ifndef OC_CAMERA_H
#define OC_CAMERA_H
#include "json.h"

#define CAM_MAX 64

typedef struct {
    unsigned id, type;
    char name[33];
    int min, max, step, def, val;
    int ro;       /* read only, or not readable */
    int inactive; /* driven by an automatic mode right now */
} Ctl;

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
#endif
