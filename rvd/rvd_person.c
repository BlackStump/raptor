/*
 * rvd_person.c -- is the motion a person? (software, for HALs with no IVS)
 *
 * Software motion (rvd_swmd.c) says something moved; on a garage camera
 * that is as often a car's reflection, a neighbour's lamp or a shadow as a
 * person. While motion is on, this thread runs OpenIPC's CPU person
 * detector (cpu-models' qnet engine, qnet.c, and its person model) on the
 * sub-stream a few times a second and keeps ivs_person_count: the number
 * of people it is sure of, 0 when none. `ivs-status` reports it as
 * "persons", which wlight (person = true) and anything else can use.
 *
 * THE INPUT
 *
 * The model takes one NV21 picture of exactly qnet_width() x qnet_height()
 * (320x192). It looks where software motion last saw the largest group
 * of changed cells, grown by one cell each way: that part of the
 * sub-stream frame, widened or heightened to the model's aspect and never
 * smaller than the model (no enlarging), goes in at up to full size. The
 * model is trained on such crops (cpu-models: "a crop of the motion region
 * at the scale it was trained for"); the whole 640x360 frame squeezed into
 * 320x180 halved a distant person. With no motion area in the last 2 s
 * (someone already counted standing still), or one as big as the frame,
 * the whole frame goes in, aspect kept, the rest mid-grey. [motion]
 * person_crop = false always takes the whole frame. Boxes are mapped back
 * to frame pixels, so checks on different crops compare.
 *
 * WHAT COUNTS AS A PERSON
 *
 * Bench frames (PB4 and XM550, 2026-11-16): a person scored 55-75, an
 * empty garage up to 44 -- the car's rear, as wide boxes. So a box counts
 * when it scores at least [motion] person_score (default 50) and is
 * taller than it is wide; persons are reported after two checks in a row
 * find them, and held for PERSON_HOLD_US after the last.
 *
 * A NEW sighting must also move: between the two confirming checks the
 * best box has to shift or change size (overlap below PERSON_STILL_IOU).
 * Someone walking in does; a tinselled Christmas tree beside a shelf,
 * which scored 30 in M5's settled night picture and over 50 in the
 * frames while its lamps switched, does not (M5, 2026-11-22: white light
 * on and off every 30 s in an empty garage). Once a person is counted,
 * standing still keeps them counted -- for PERSON_STILL_MAX_US. A count
 * whose box has not moved for that long is dropped, and has to move again
 * to come back: a parked car scored as a person once and then stayed
 * counted with nobody there (h82raptor1, 2026-11-24, persons 1 for good).
 * A real person standing still loses the light after that and gets it
 * back on the next movement.
 *
 * COST
 *
 * One check takes about 0.07 s on the XM550 (NEON) and 0.5 s on the PB4
 * (ARMv6, no NEON); it runs only while motion is on, at most every
 * [motion] person_interval_ms (default 500).
 *
 * It checks while motion is on, and also while someone was seen in the
 * last PERSON_HOLD_US: a lamp that a person switched on changes the whole
 * picture, software motion rests until it settles, and without this the
 * person would drop out of view (and the lamp go off) while still there.
 *
 * THE NPU (Hi3516CV610)
 *
 * Where the SoC has an NPU and its runtime, the check runs there instead
 * (rvd_npu.c): the vendor's YOLOv8 human/vehicle model, 640x384, in
 * 20-55 ms. The sub-stream frame goes in at full width, top-aligned, the
 * rest black -- a 640x360 frame is copied, not shrunk (a person 3-5 m off
 * scored 0.63 so, 0.52 stretched). Boxes, scores and every rule above
 * stay the same; person_score is the same 0..100. [motion] person_engine
 * = auto (the NPU when it opens, else the CPU model), npu or cpu;
 * person_npu_model names its file (default
 * /usr/share/raptor/det_hv_hor.bin, the vendor's own, unwrapped on load).
 *
 * [motion] person = true turns it on (it needs the software motion path);
 * person_model names the CPU model's file.
 */

#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <sys/auxv.h>
#ifndef HWCAP_NEON
#define HWCAP_NEON (1 << 12)
#endif
#endif

#include "qnet.h"
#include "rvd_npu.h"
#include "rvd.h"

#define PERSON_HOLD_US 3000000 /* persons stay reported this long after the last sighting */
#define PERSON_CONFIRM 2       /* checks in a row that must find one */
#define PERSON_MAX_BOXES 16
#define PERSON_STILL_IOU 85 /* % overlap at which a new sighting counts as not moving */
#define PERSON_STILL_MAX_US 30000000 /* a counted person who has not moved for this long is dropped */
#define PERSON_DEFAULT_MODEL "/usr/share/raptor/person.qnet"
#define PERSON_DEFAULT_NPU_MODEL "/usr/share/raptor/det_hv_hor.bin"

static QNet *g_net;
static RvdNpu *g_npu; /* instead of g_net where it opened */
static int g_score = 50;
static int g_interval_ms = 500;
static uint8_t *g_in; /* model input, NV21 */
static int g_mw, g_mh;
static bool g_crop = true; /* [motion] person_crop */

int rvd_person_init(rvd_state_t *st)
{
	if (!rss_config_get_bool(st->cfg, "motion", "person", false))
		return RSS_ERR;
	if (!st->swmd) {
		RSS_WARN("motion: person check needs the software motion path ([motion] "
			 "algorithm = soft); off");
		return RSS_ERR;
	}
	const char *engine = rss_config_get_str(st->cfg, "motion", "person_engine", "auto");
	const char *path = NULL;
	if (strcmp(engine, "cpu") != 0) {
		path = rss_config_get_str(st->cfg, "motion", "person_npu_model",
					  PERSON_DEFAULT_NPU_MODEL);
		g_npu = rvd_npu_open(path);
		if (g_npu) {
			g_mw = rvd_npu_width(g_npu);
			g_mh = rvd_npu_height(g_npu);
			g_in = rvd_npu_input(g_npu); /* frames go straight into its buffer */
		} else if (strcmp(engine, "npu") == 0) {
			RSS_WARN("motion: person_engine = npu and the NPU did not open; person "
				 "check off");
			return RSS_ERR;
		}
	}
	if (!g_npu) {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
		if (!(getauxval(AT_HWCAP) & HWCAP_NEON)) {
			RSS_WARN("motion: person check built for NEON, and this CPU has none; off");
			return RSS_ERR;
		}
#endif
		path = rss_config_get_str(st->cfg, "motion", "person_model", PERSON_DEFAULT_MODEL);
		g_net = qnet_open(path);
		if (!g_net) {
			RSS_WARN("motion: cannot load the person model %s; person check off", path);
			return RSS_ERR;
		}
		g_mw = qnet_width(g_net);
		g_mh = qnet_height(g_net);
		g_in = malloc((size_t)g_mw * g_mh * 3 / 2);
		if (!g_in) {
			qnet_close(g_net);
			g_net = NULL;
			return RSS_ERR;
		}
	}
	g_score = rss_config_get_int(st->cfg, "motion", "person_score", 50);
	if (g_score < 1)
		g_score = 1;
	if (g_score > 100)
		g_score = 100;
	g_crop = rss_config_get_bool(st->cfg, "motion", "person_crop", true);
	g_interval_ms = rss_config_get_int(st->cfg, "motion", "person_interval_ms", 500);
	if (g_interval_ms < 100)
		g_interval_ms = 100;
	st->ivs_persondet = true; /* ivs-status reports "persons" from here on */
	atomic_store(&st->ivs_person_count, 0);
	RSS_INFO("motion: person check on (%s %s, %dx%d input%s, score >= %d, every %d ms while "
		 "motion)",
		 g_npu ? "NPU," : "CPU,", path, g_mw, g_mh, g_crop ? " around the motion" : "",
		 g_score, g_interval_ms);
	return RSS_OK;
}

/* Where the model's input came from in the frame: frame x = cx + (model
 * x - ox) * 1024 / s, likewise y. Boxes go back to frame pixels with it, so
 * checks on different crops compare. */
static struct {
	int cx, cy, ox, oy, s;
} g_map;

#define PERSON_CROP_AGE_US 2000000 /* a motion area older than this: whole frame */

/*
 * The part of a w x h frame to look at: around the last motion area, grown
 * by a cell each way, in the model's aspect, never smaller than the model
 * (no upscaling), else the whole frame. Even coordinates (chroma).
 */
static void person_crop(rvd_state_t *st, int w, int h, int *cx, int *cy, int *cw, int *ch)
{
	*cx = 0, *cy = 0, *cw = w, *ch = h;
	if (!g_crop)
		return;
	int64_t ts = atomic_load(&st->swmd_box_ts);
	if (!ts || rss_timestamp_us() - ts > PERSON_CROP_AGE_US)
		return;
	uint32_t b = atomic_load(&st->swmd_box);
	int gx0 = (int)(b & 0xff) - 1, gy0 = (int)(b >> 8 & 0xff) - 1;
	int gx1 = (int)(b >> 16 & 0xff) + 1, gy1 = (int)(b >> 24 & 0xff) + 1;
	gx0 = gx0 < 0 ? 0 : gx0, gy0 = gy0 < 0 ? 0 : gy0;
	gx1 = gx1 >= SWMD_GX ? SWMD_GX - 1 : gx1, gy1 = gy1 >= SWMD_GY ? SWMD_GY - 1 : gy1;
	int x0 = gx0 * w / SWMD_GX, x1 = (gx1 + 1) * w / SWMD_GX;
	int y0 = gy0 * h / SWMD_GY, y1 = (gy1 + 1) * h / SWMD_GY;
	int bw = x1 - x0, bh = y1 - y0;
	/* the model's aspect, then at least its size */
	if ((int64_t)bw * g_mh < (int64_t)bh * g_mw)
		bw = (int)((int64_t)bh * g_mw / g_mh);
	else
		bh = (int)((int64_t)bw * g_mh / g_mw);
	if (bw < g_mw || bh < g_mh)
		bw = g_mw, bh = g_mh;
	if (bw >= w || bh >= h)
		return; /* as big as the frame: the whole of it */
	int x = (x0 + x1) / 2 - bw / 2, y = (y0 + y1) / 2 - bh / 2;
	x = x < 0 ? 0 : x + bw > w ? w - bw : x;
	y = y < 0 ? 0 : y + bh > h ? h - bh : y;
	*cx = x & ~1, *cy = y & ~1, *cw = bw & ~1, *ch = bh & ~1;
}

/* A cw x ch part of the frame at cx,cy, scaled into the model's input with
 * its aspect kept, nearest pixel, never enlarged; the border mid-grey.
 * NV12 sources get U and V swapped. */
static void person_scale(const uint8_t *src, int w, int h, bool nv12, int cx, int cy, int cw,
			 int ch)
{
	/* scale (x1024) that fits cw x ch into g_mw x g_mh */
	int sx = g_mw * 1024 / cw, sy = g_mh * 1024 / ch;
	int s = sx < sy ? sx : sy;
	if (s > 1024)
		s = 1024;
	int dw = cw * s / 1024, dh = ch * s / 1024;
	int ox = (g_mw - dw) / 2 & ~1, oy = (g_mh - dh) / 2 & ~1;
	uint8_t *y = g_in, *vu = g_in + (size_t)g_mw * g_mh;
	const uint8_t *suv = src + (size_t)w * h;

	/* the NPU model: top-aligned, black below (as measured best) */
	if (g_npu)
		oy = 0;
	g_map.cx = cx, g_map.cy = cy, g_map.ox = ox, g_map.oy = oy, g_map.s = s;
	memset(y, g_npu ? 16 : 128, (size_t)g_mw * g_mh);
	memset(vu, 128, (size_t)g_mw * g_mh / 2);
	for (int dy = 0; dy < dh; dy++) {
		const uint8_t *row = src + (size_t)(cy + dy * 1024 / s) * w + cx;
		uint8_t *d = y + (size_t)(oy + dy) * g_mw + ox;
		for (int dx = 0; dx < dw; dx++)
			d[dx] = row[dx * 1024 / s];
	}
	for (int dy = 0; dy < dh / 2; dy++) {
		int sy2 = (cy + dy * 2 * 1024 / s) / 2;
		const uint8_t *row = suv + (size_t)sy2 * w;
		uint8_t *d = vu + (size_t)(oy / 2 + dy) * g_mw + ox;
		for (int dx = 0; dx < dw / 2; dx++) {
			int sx2 = (cx + dx * 2 * 1024 / s) / 2;
			uint8_t a = row[sx2 * 2], b = row[sx2 * 2 + 1];
			d[dx * 2] = nv12 ? b : a; /* V */
			d[dx * 2 + 1] = nv12 ? a : b; /* U */
		}
	}
}

/* One sub-stream frame into g_in; false when none came */
static bool person_grab(rvd_state_t *st, int chn)
{
	rss_frame_info_t info = {0};
	void *frame = NULL;
	bool ok = false;

	pthread_mutex_lock(&rvd_raw_lock);
	RSS_HAL_CALL(st->ops, fs_set_frame_depth, st->hal_ctx, chn, 1);
	int ret = RSS_HAL_CALL(st->ops, fs_get_frame, st->hal_ctx, chn, &frame, &info);
	if (ret == 0 && frame && info.virt_addr && info.width >= 64 && info.height >= 64 &&
	    (info.pixfmt == RSS_PIXFMT_NV12 || info.pixfmt == RSS_PIXFMT_NV21) &&
	    info.size >= (uint32_t)info.width * info.height * 3 / 2) {
		int cx, cy, cw, ch;
		person_crop(st, info.width, info.height, &cx, &cy, &cw, &ch);
		person_scale(info.virt_addr, info.width, info.height,
			     info.pixfmt == RSS_PIXFMT_NV12, cx, cy, cw, ch);
		if (cw != info.width || ch != info.height)
			RSS_DEBUG("person: looking at %dx%d at %d,%d of %dx%d", cw, ch, cx, cy,
				  info.width, info.height);
		ok = true;
	}
	if (frame)
		RSS_HAL_CALL(st->ops, fs_release_frame, st->hal_ctx, chn, frame);
	RSS_HAL_CALL(st->ops, fs_set_frame_depth, st->hal_ctx, chn, 0);
	pthread_mutex_unlock(&rvd_raw_lock);
	return ok;
}

/* People in g_in: boxes over the score, taller than wide; *best gets the
 * highest-scoring of them */
static int person_count(QBox *best)
{
	QBox box[PERSON_MAX_BOXES];
	int k = g_npu ? rvd_npu_detect(g_npu, box, PERSON_MAX_BOXES, g_score)
		      : qnet_detect(g_net, g_in, g_mw, g_in + (size_t)g_mw * g_mh, g_mw, box,
				    PERSON_MAX_BOXES, g_score);
	int n = 0;

	/* model pixels to frame pixels */
	for (int i = 0; i < k; i++) {
		box[i].x = g_map.cx + (box[i].x - g_map.ox) * 1024 / g_map.s;
		box[i].y = g_map.cy + (box[i].y - g_map.oy) * 1024 / g_map.s;
		box[i].w = box[i].w * 1024 / g_map.s;
		box[i].h = box[i].h * 1024 / g_map.s;
	}
	for (int i = 0; i < k; i++) {
		if (box[i].score >= g_score && box[i].h > box[i].w) {
			if (!n || box[i].score > best->score)
				*best = box[i];
			n++;
		}
		RSS_DEBUG("person: box %d,%d %dx%d score %d%s", box[i].x, box[i].y, box[i].w,
			  box[i].h, box[i].score,
			  box[i].score >= g_score && box[i].h > box[i].w ? "" : " (not counted)");
	}
	return k < 0 ? 0 : n;
}

/* overlap of two boxes, % of their union */
static int iou_pct(const QBox *a, const QBox *b)
{
	int x0 = a->x > b->x ? a->x : b->x, y0 = a->y > b->y ? a->y : b->y;
	int x1 = a->x + a->w < b->x + b->w ? a->x + a->w : b->x + b->w;
	int y1 = a->y + a->h < b->y + b->h ? a->y + a->h : b->y + b->h;
	long in = (x1 > x0 && y1 > y0) ? (long)(x1 - x0) * (y1 - y0) : 0;
	long un = (long)a->w * a->h + (long)b->w * b->h - in;
	return un > 0 ? (int)(in * 100 / un) : 0;
}

/* After the person thread has been joined: unload the NPU model */
void rvd_person_deinit(void)
{
	if (g_npu) {
		rvd_npu_close(g_npu);
		g_npu = NULL;
		g_in = NULL;
		rvd_npu_exit();
		RSS_INFO("motion: NPU model unloaded");
	}
}

void *rvd_person_thread(void *arg)
{
	rvd_state_t *st = arg;
	int chn = st->streams[1].fs_chn;
	int hits = 0, last_n = 0, fails = 0;
	QBox prev = {0};
	int64_t last_seen = 0, moved_at = 0;

	RSS_INFO("motion: person check thread started (fs %d)", chn);
	while (rss_running(st->running) && atomic_load(&st->swmd_active)) {
		usleep((useconds_t)g_interval_ms * 1000);
		int64_t now = rss_timestamp_us();

		if (!atomic_load(&st->ivs_motion) && !atomic_load(&st->ivs_person_count)) {
			hits = 0;
			if (atomic_load(&st->ivs_person_count) && now - last_seen > PERSON_HOLD_US) {
				atomic_store(&st->ivs_person_count, 0);
				RSS_DEBUG("person: gone");
			}
			continue;
		}
		if (!person_grab(st, chn)) {
			if (fails++ % 40 == 0)
				RSS_DEBUG("person: no frame from fs %d", chn);
			continue;
		}
		fails = 0;
		QBox best = {0};
		int n = person_count(&best);
		if (n > 0) {
			/* a new sighting has to move between its checks; someone
			 * already counted may stand still */
			/* against the last box seen, also across checks that saw
			 * nothing: a false box that comes and goes in one place
			 * must not count as moving each time it comes back */
			bool moved = prev.w == 0 || iou_pct(&best, &prev) < PERSON_STILL_IOU;
			if (moved)
				moved_at = now;
			if (hits > 0 && !atomic_load(&st->ivs_person_count) && !moved) {
				RSS_DEBUG("person: box at %d,%d %dx%d did not move; not counted", best.x,
					  best.y, best.w, best.h);
				hits = 1; /* keep it as the first sighting */
			} else if (atomic_load(&st->ivs_person_count) &&
				   now - moved_at > PERSON_STILL_MAX_US) {
				RSS_INFO("person: box at %d,%d %dx%d has not moved for %d s; dropped",
					 best.x, best.y, best.w, best.h, PERSON_STILL_MAX_US / 1000000);
				atomic_store(&st->ivs_person_count, 0);
				hits = 1; /* as a new sighting: it must move to count again */
				last_n = 0;
			} else {
				hits++;
			}
			prev = best;
			last_n = n;
		} else {
			hits = 0;
		}
		if (hits >= PERSON_CONFIRM) {
			last_seen = now;
			if (atomic_exchange(&st->ivs_person_count, last_n) == 0)
				RSS_INFO("person: %d in view", last_n);
		} else if (atomic_load(&st->ivs_person_count) && now - last_seen > PERSON_HOLD_US) {
			atomic_store(&st->ivs_person_count, 0);
			RSS_DEBUG("person: gone");
		}
	}
	atomic_store(&st->ivs_person_count, 0);
	RSS_INFO("motion: person check thread exiting");
	return NULL;
}
