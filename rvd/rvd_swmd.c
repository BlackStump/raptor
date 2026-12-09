/*
 * rvd_swmd.c -- software motion detection, for HALs with no IVS engine
 *
 * Ingenic's IVS does motion in the SDK; Xiongmai and Fullhan have nothing
 * rvd can bind to. This samples the sub-stream (stream1) a few times a
 * second through fs_get_frame -- the same raw path as `save raw` -- and
 * compares a coarse luma grid against a running background. Results land
 * in the same ivs_motion / ivs_motion_ts atomics the IVS thread fills, so
 * `ivs-status`, rmd and everything after it work unchanged.
 *
 * What it is built to ignore, since its results become phone alerts:
 *   - exposure and light changes: AE gain scales every cell by the same
 *     factor, so the background is scaled by the median ratio of the
 *     frame to it before cells are compared (a median, so a person
 *     filling up to half the picture does not skew it), and a cell must
 *     differ by a share of its brightness as well as a fixed amount;
 *   - whole-scene changes (IR-cut / day-night switch): when nearly all of
 *     the grid still differs, the background is reset and detection
 *     rests for a moment;
 *   - single-frame flicker and noise: a cell must differ by a sensitivity
 *     threshold, enough cells must differ, and on two checks in a row.
 * Motion holds for 2 s after the last positive check, as the IVS move
 * path does.
 *
 * [motion] algorithm = soft selects it on any HAL; on a HAL without
 * ivs_create_group it is used for "move" (the default) too.
 */

#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "rvd.h"

#define SWMD_CELLS (SWMD_GX * SWMD_GY)
#define SWMD_STEP 4		   /* sample every 4th pixel, both ways */
#define SWMD_HOLD_US 2000000	   /* motion stays on this long after a hit */
#define SWMD_SETTLE_US 3000000	   /* rest after a whole-scene change, at least */
#define SWMD_SETTLE_MAX_US 20000000 /* ... and while it keeps changing, at most */
#define SWMD_STILL_US 1500000	   /* the rest ends after this long without change */
#define SWMD_GLOBAL_PCT 75	   /* more of the grid than this = scene change */
#define SWMD_CONFIRM 2		   /* consecutive positive checks to report */

/* by sensitivity 0..4 (IVS's scale): a cell differs by more than
 * thr + rel% of its expected luma; motion needs min_cells of them */
static const int swmd_thr[5] = {16, 12, 9, 7, 5};
static const int swmd_rel[5] = {30, 22, 16, 12, 9};
static const int swmd_min_cells[5] = {6, 4, 3, 2, 2};

/* One raw-frame user at a time: this thread and `save raw` share the HAL's
 * per-channel grab state. */
pthread_mutex_t rvd_raw_lock = PTHREAD_MUTEX_INITIALIZER;

int rvd_swmd_init(rvd_state_t *st)
{
	if (st->stream_count < 2 || st->streams[1].is_jpeg) {
		RSS_WARN("motion: software detection needs the sub-stream (stream1)");
		return RSS_ERR;
	}
	if (!st->ops->fs_get_frame || !st->ops->fs_release_frame) {
		RSS_WARN("motion: this HAL gives no raw frames; no software detection");
		return RSS_ERR;
	}
	int sens = rss_config_get_int(st->cfg, "motion", "sensitivity", 3);
	if (sens < 0)
		sens = 0;
	if (sens > 4)
		sens = 4;
	int iv = rss_config_get_int(st->cfg, "motion", "interval_ms", 250);
	if (iv < 100)
		iv = 100;
	if (iv > 2000)
		iv = 2000;
	atomic_store(&st->swmd_sens, sens);
	atomic_store(&st->swmd_interval_ms, iv);
	atomic_store(&st->ivs_motion, false);
	atomic_store(&st->ivs_motion_ts, 0);
	st->swmd = true;
	RSS_INFO("motion: software detection on stream1 (sensitivity %d, every %d ms)", sens,
		 iv);
	return RSS_OK;
}

static int cmp_int(const void *a, const void *b)
{
	return *(const int *)a - *(const int *)b;
}

static int median(const int *v, int n)
{
	int tmp[SWMD_CELLS];
	memcpy(tmp, v, (size_t)n * sizeof(int));
	qsort(tmp, (size_t)n, sizeof(int), cmp_int);
	return tmp[n / 2];
}

/* Mean luma of each grid cell, sampled. NV12/NV21: luma plane first,
 * stride = width. */
static void swmd_cells(const uint8_t *y, int w, int h, int *out)
{
	for (int gy = 0; gy < SWMD_GY; gy++) {
		int y0 = gy * h / SWMD_GY, y1 = (gy + 1) * h / SWMD_GY;
		for (int gx = 0; gx < SWMD_GX; gx++) {
			int x0 = gx * w / SWMD_GX, x1 = (gx + 1) * w / SWMD_GX;
			unsigned sum = 0, n = 0;
			for (int yy = y0; yy < y1; yy += SWMD_STEP) {
				const uint8_t *row = y + (size_t)yy * w;
				for (int xx = x0; xx < x1; xx += SWMD_STEP) {
					sum += row[xx];
					n++;
				}
			}
			out[gy * SWMD_GX + gx] = n ? (int)(sum / n) : 0;
		}
	}
}

static int swmd_grab(rvd_state_t *st, int chn, int *cells)
{
	rss_frame_info_t info = {0};
	void *frame = NULL;
	int ret;

	pthread_mutex_lock(&rvd_raw_lock);
	RSS_HAL_CALL(st->ops, fs_set_frame_depth, st->hal_ctx, chn, 1);
	ret = RSS_HAL_CALL(st->ops, fs_get_frame, st->hal_ctx, chn, &frame, &info);
	if (ret == 0 && frame && info.virt_addr && info.width >= SWMD_GX * SWMD_STEP &&
	    info.height >= SWMD_GY * SWMD_STEP &&
	    info.size >= (uint32_t)info.width * info.height)
		swmd_cells(info.virt_addr, info.width, info.height, cells);
	else if (ret == 0)
		ret = RSS_ERR_IO;
	if (frame)
		RSS_HAL_CALL(st->ops, fs_release_frame, st->hal_ctx, chn, frame);
	RSS_HAL_CALL(st->ops, fs_set_frame_depth, st->hal_ctx, chn, 0);
	pthread_mutex_unlock(&rvd_raw_lock);
	return ret;
}

/* The largest 8-connected group of changed cells, packed for swmd_box */
static uint32_t swmd_group(const bool *changed)
{
	int8_t seen[SWMD_CELLS] = {0};
	int stack[SWMD_CELLS];
	int best = 0;
	uint32_t box = 0;
	for (int i = 0; i < SWMD_CELLS; i++) {
		if (!changed[i] || seen[i])
			continue;
		int sp = 0, n = 0;
		int x0 = SWMD_GX, y0 = SWMD_GY, x1 = -1, y1 = -1;
		stack[sp++] = i;
		seen[i] = 1;
		while (sp) {
			int c = stack[--sp], cx = c % SWMD_GX, cy = c / SWMD_GX;
			n++;
			x0 = cx < x0 ? cx : x0, x1 = cx > x1 ? cx : x1;
			y0 = cy < y0 ? cy : y0, y1 = cy > y1 ? cy : y1;
			for (int dy = -1; dy <= 1; dy++)
				for (int dx = -1; dx <= 1; dx++) {
					int nx = cx + dx, ny = cy + dy;
					if (nx < 0 || ny < 0 || nx >= SWMD_GX || ny >= SWMD_GY)
						continue;
					int j = ny * SWMD_GX + nx;
					if (changed[j] && !seen[j]) {
						seen[j] = 1;
						stack[sp++] = j;
					}
				}
		}
		if (n > best) {
			best = n;
			box = (uint32_t)x0 | (uint32_t)y0 << 8 | (uint32_t)x1 << 16 | (uint32_t)y1 << 24;
		}
	}
	return box;
}

/* motion still on but nothing seen for the hold time: off */
static void swmd_expire(rvd_state_t *st, int64_t now, int64_t last_hit)
{
	if (atomic_load(&st->ivs_motion) && now - last_hit > SWMD_HOLD_US) {
		atomic_store(&st->ivs_motion, false);
		RSS_DEBUG("motion: stopped");
	}
}

void *rvd_swmd_thread(void *arg)
{
	rvd_state_t *st = arg;
	int chn = st->streams[1].fs_chn;
	int cur[SWMD_CELLS], bg[SWMD_CELLS]; /* bg in 1/16 luma */
	bool have_bg = false;
	int hits = 0, fails = 0, checks = 0;
	int64_t settle_until = 0, settle_cap = 0, last_hit = 0;

	RSS_INFO("motion: software detection thread started (fs %d)", chn);

	while (rss_running(st->running) && atomic_load(&st->swmd_active)) {
		usleep((useconds_t)atomic_load(&st->swmd_interval_ms) * 1000);
		if (!rss_running(st->running) || !atomic_load(&st->swmd_active))
			break;

		int ret = swmd_grab(st, chn, cur);
		if (ret != 0) {
			/* stream restarts and the first frames are expected; say
			 * so once in a while, not every check */
			if (fails++ % 40 == 0)
				RSS_DEBUG("motion: no frame from fs %d (%d)", chn, ret);
			have_bg = false;
			continue;
		}
		fails = 0;
		int64_t now = rss_timestamp_us();

		if (!have_bg) {
			for (int i = 0; i < SWMD_CELLS; i++)
				bg[i] = cur[i] << 4;
			have_bg = true;
			hits = 0;
			continue;
		}

		/* exposure / light: scale the background by the frame's median
		 * ratio to it (x256) before comparing */
		int bgl[SWMD_CELLS];
		for (int i = 0; i < SWMD_CELLS; i++)
			bgl[i] = bg[i] >> 4;
		int mc = median(cur, SWMD_CELLS), mb = median(bgl, SWMD_CELLS);
		int ratio = 256;
		if (mb >= 4 && mc >= 4)
			ratio = mc * 256 / mb;

		int sens = atomic_load(&st->swmd_sens);
		int changed = 0;
		bool cell_changed[SWMD_CELLS];
		for (int i = 0; i < SWMD_CELLS; i++) {
			int expect = bgl[i] * ratio / 256;
			int d = abs(cur[i] - expect);
			cell_changed[i] = d > swmd_thr[sens] + expect * swmd_rel[sens] / 100;
			changed += cell_changed[i];
		}

		/* for tuning: what the checks see, every ~5 s at -d */
		if (++checks % (5000 / atomic_load(&st->swmd_interval_ms) + 1) == 0)
			RSS_DEBUG("motion: %d/%d cells over, light x%d.%02d, median %d", changed,
				  SWMD_CELLS, ratio / 256, (ratio % 256) * 100 / 256, mc);

		bool motion_now = false;
		if (changed * 100 > SWMD_GLOBAL_PCT * SWMD_CELLS) {
			/* the whole scene moved: IR-cut, a light, AE. Start over. */
			for (int i = 0; i < SWMD_CELLS; i++)
				bg[i] = cur[i] << 4;
			settle_until = now + SWMD_SETTLE_US;
			settle_cap = now + SWMD_SETTLE_MAX_US;
			hits = 0;
			RSS_DEBUG("motion: scene change (%d/%d cells), resting", changed,
				  SWMD_CELLS);
			swmd_expire(st, now, last_hit);
			continue;
		}
		if (now < settle_until) {
			/* After a lamp or IR-cut switch the exposure keeps moving
			 * for many seconds, and not evenly (near walls, a glossy
			 * car, chrome): rest until the picture has been still for
			 * a moment, up to 20 s, re-baselining as it goes. A fixed
			 * 3 s let a white light's own switch-off read as motion
			 * and switch it back on (PB4, 2026-11-16). */
			if (changed >= swmd_min_cells[sens]) {
				int64_t until = now + SWMD_STILL_US;
				if (until > settle_cap)
					until = settle_cap;
				if (until > settle_until)
					settle_until = until;
			}
			for (int i = 0; i < SWMD_CELLS; i++)
				bg[i] = cur[i] << 4;
			hits = 0;
			swmd_expire(st, now, last_hit);
			continue;
		}
		motion_now = changed >= swmd_min_cells[sens];
		if (motion_now) {
			atomic_store(&st->swmd_box, swmd_group(cell_changed));
			atomic_store(&st->swmd_box_ts, now);
		}

		/* background: quick where still, slow where something is, so
		 * a parked car or a moved chair fades in over ~10 s. It tracks
		 * the frame's brightness too, so the ratio returns to 1. */
		for (int i = 0; i < SWMD_CELLS; i++) {
			int target = cur[i] << 4;
			bg[i] += (target - bg[i]) >> (cell_changed[i] ? 5 : 3);
		}

		hits = motion_now ? hits + 1 : 0;
		bool prev = atomic_load(&st->ivs_motion);
		if (hits >= SWMD_CONFIRM) {
			last_hit = now;
			atomic_store(&st->ivs_motion_ts, now);
			if (!prev) {
				atomic_store(&st->ivs_motion, true);
				RSS_DEBUG("motion: detected (%d cells)", changed);
			}
		} else if (prev && now - last_hit > SWMD_HOLD_US) {
			atomic_store(&st->ivs_motion, false);
			RSS_DEBUG("motion: stopped");
		}
	}

	atomic_store(&st->ivs_motion, false);
	RSS_INFO("motion: software detection thread exiting");
	return NULL;
}
