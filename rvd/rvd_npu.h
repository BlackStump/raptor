/*
 * rvd_npu.h -- the person check on the Hi3516CV610's NPU.
 *
 * A YOLOv8-class detector compiled for the SVP NPU (an .om that starts
 * "PICO"), run through HiSilicon's svp_acl runtime, loaded at run time so
 * rvd neither links nor needs it where there is no NPU. Same shape as
 * qnet: open, the input size, detect into QBox (input coordinates, score
 * 0..100), close.
 */
#ifndef RVD_NPU_H
#define RVD_NPU_H

#include <stdint.h>

#include "qnet.h"

typedef struct RvdNpu RvdNpu;

/* NULL (and a log line saying why) when the runtime, the device or the
 * model is missing */
RvdNpu *rvd_npu_open(const char *model_path);
void rvd_npu_close(RvdNpu *n);
/* Release the NPU device after the last close */
void rvd_npu_exit(void);
int rvd_npu_width(const RvdNpu *n);
int rvd_npu_height(const RvdNpu *n);

/*
 * Write one NV21 picture of exactly width x height into the model's input
 * buffer: the luma plane and the interleaved VU plane, each with its own
 * stride. Returns the buffer to fill (luma at 0, VU after width*height).
 */
uint8_t *rvd_npu_input(RvdNpu *n);

/* People (class 0) in the input over min_score, overlaps merged; up to
 * max boxes; returns how many, -1 on a failed run */
int rvd_npu_detect(RvdNpu *n, QBox *boxes, int max, int min_score);

#endif
