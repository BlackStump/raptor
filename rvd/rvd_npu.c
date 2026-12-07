/*
 * rvd_npu.c -- the person check on the Hi3516CV610's NPU (see rvd_npu.h).
 *
 * The runtime is HiSilicon's svp_acl (libsvp_acl.so, with libsvp_aicpu.so,
 * libsecurec.so, libss_mpi_sysmem.so and libprotobuf-c.so.1, which it uses
 * without naming), the driver OpenIPC's open_svp_npu.ko (/dev/svp_npu).
 * Both are optional: dlopen()ed here, and anything missing leaves the
 * person check on the CPU model.
 *
 * The model is the vendor's det_hv_hor (Vatilon H8x firmware,
 * /model/det_hv_hor.bin): YOLOv8, 640x384 NV21 in (static AIPP), strides
 * 8/16/32 out as rows of left, top, right, bottom (cells) and a logit for
 * human and for vehicle. The vendor file is the .om wrapped and shuffled:
 * a 64-character SHA-256, a header (block size in KiB XOR 0x37 at 0x44,
 * content offset and length at 0x58), the content's whole blocks in
 * reverse order, then per-model records (offset and length of the .om in
 * the content at 0x78). Either form loads: the vendor file is unwrapped
 * here (its MD5 checked against the record), a plain .om as it is.
 *
 * Measured on an H80 (2026-12-07, 640x360 sub stream padded to 640x384):
 * 20-55 ms a run; a person standing 3-5 m away 0.63, an empty garage with
 * a motorbike human 0.00 (vehicle 0.17).
 */
#include "rvd_npu.h"

#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rvd.h"

#ifdef PLATFORM_HI3516CV610

typedef int acl_err;
typedef struct {
	char name[128];
	size_t dim_count;
	int64_t dims[128];
} acl_dims; /* svp_acl_mdl_io_dims */

static struct {
	acl_err (*init)(const char *);
	acl_err (*set_device)(int32_t);
	acl_err (*reset_device)(int32_t);
	acl_err (*create_context)(void **, int32_t);
	acl_err (*destroy_context)(void *);
	acl_err (*set_current_context)(void *);
	acl_err (*malloc_)(void **, size_t, int);
	acl_err (*free_)(const void *);
	acl_err (*flush)(const void *, size_t);
	acl_err (*invalidate)(const void *, size_t);
	acl_err (*load)(const void *, size_t, uint32_t *);
	acl_err (*unload)(uint32_t);
	void *(*create_desc)(void);
	acl_err (*get_desc)(void *, uint32_t);
	acl_err (*destroy_desc)(void *);
	size_t (*num_inputs)(const void *);
	size_t (*num_outputs)(const void *);
	size_t (*input_size)(const void *, size_t);
	size_t (*input_stride)(const void *, size_t);
	size_t (*output_size)(const void *, size_t);
	size_t (*output_stride)(const void *, size_t);
	acl_err (*input_dims)(const void *, size_t, acl_dims *);
	void *(*create_dataset)(void);
	acl_err (*destroy_dataset)(const void *);
	void *(*create_buffer)(void *, size_t, size_t);
	acl_err (*destroy_buffer)(const void *);
	acl_err (*add_buffer)(void *, void *);
	acl_err (*execute)(uint32_t, const void *, const void *);
	acl_err (*finalize)(void); /* optional */
} acl;
static bool acl_ok, acl_tried;

#define NPU_MAX_IO 8
#define NPU_MAX_DETS 512
#define NPU_NMS_IOU 0.45f

struct RvdNpu {
	void *ctx;
	uint32_t id;
	bool loaded;
	void *mdl_mem;
	void *desc;
	void *in, *out;
	void *inbuf[NPU_MAX_IO], *outbuf[NPU_MAX_IO];
	size_t insize[NPU_MAX_IO], outsize[NPU_MAX_IO], outstride[NPU_MAX_IO];
	size_t nin, nout;
	size_t in_stride;
	int w, h;
	pthread_t ctx_thread; /* the thread set_current_context was done on */
	bool ctx_bound;
};

/* The runtime, once; libraries it needs but does not name go in first */
static bool acl_load(void)
{
	if (acl_tried)
		return acl_ok;
	acl_tried = true;
	static const char *const pre[] = {"libsecurec.so", "libss_mpi_sysmem.so",
					  "libprotobuf-c.so.1", "libsvp_aicpu.so"};
	for (size_t i = 0; i < sizeof(pre) / sizeof(pre[0]); i++)
		if (!dlopen(pre[i], RTLD_NOW | RTLD_GLOBAL))
			RSS_DEBUG("npu: %s: %s", pre[i], dlerror());
	void *h = dlopen("libsvp_acl.so", RTLD_NOW | RTLD_GLOBAL);
	if (!h) {
		RSS_INFO("npu: no svp_acl runtime (%s)", dlerror());
		return false;
	}
	struct {
		void **p;
		const char *name;
	} sym[] = {
		{(void **)&acl.init, "svp_acl_init"},
		{(void **)&acl.set_device, "svp_acl_rt_set_device"},
		{(void **)&acl.reset_device, "svp_acl_rt_reset_device"},
		{(void **)&acl.create_context, "svp_acl_rt_create_context"},
		{(void **)&acl.destroy_context, "svp_acl_rt_destroy_context"},
		{(void **)&acl.set_current_context, "svp_acl_rt_set_current_context"},
		{(void **)&acl.malloc_, "svp_acl_rt_malloc"},
		{(void **)&acl.free_, "svp_acl_rt_free"},
		{(void **)&acl.flush, "svp_acl_rt_mem_flush"},
		{(void **)&acl.invalidate, "svp_acl_rt_mem_invalidate"},
		{(void **)&acl.load, "svp_acl_mdl_load_from_mem"},
		{(void **)&acl.unload, "svp_acl_mdl_unload"},
		{(void **)&acl.create_desc, "svp_acl_mdl_create_desc"},
		{(void **)&acl.get_desc, "svp_acl_mdl_get_desc"},
		{(void **)&acl.destroy_desc, "svp_acl_mdl_destroy_desc"},
		{(void **)&acl.num_inputs, "svp_acl_mdl_get_num_inputs"},
		{(void **)&acl.num_outputs, "svp_acl_mdl_get_num_outputs"},
		{(void **)&acl.input_size, "svp_acl_mdl_get_input_size_by_index"},
		{(void **)&acl.input_stride, "svp_acl_mdl_get_input_default_stride"},
		{(void **)&acl.output_size, "svp_acl_mdl_get_output_size_by_index"},
		{(void **)&acl.output_stride, "svp_acl_mdl_get_output_default_stride"},
		{(void **)&acl.input_dims, "svp_acl_mdl_get_input_dims"},
		{(void **)&acl.create_dataset, "svp_acl_mdl_create_dataset"},
		{(void **)&acl.destroy_dataset, "svp_acl_mdl_destroy_dataset"},
		{(void **)&acl.create_buffer, "svp_acl_create_data_buffer"},
		{(void **)&acl.destroy_buffer, "svp_acl_destroy_data_buffer"},
		{(void **)&acl.add_buffer, "svp_acl_mdl_add_dataset_buffer"},
		{(void **)&acl.execute, "svp_acl_mdl_execute"},
	};
	for (size_t i = 0; i < sizeof(sym) / sizeof(sym[0]); i++) {
		*sym[i].p = dlsym(h, sym[i].name);
		if (!*sym[i].p) {
			RSS_WARN("npu: libsvp_acl.so has no %s", sym[i].name);
			return false;
		}
	}
	acl.finalize = (acl_err(*)(void))dlsym(h, "svp_acl_finalize");
	if (acl.init(NULL) != 0 || acl.set_device(0) != 0) {
		RSS_WARN("npu: svp_acl init / set_device(0) failed (is open_svp_npu loaded?)");
		return false;
	}
	acl_ok = true;
	return true;
}

/* ---- the vendor wrapper ---- */

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* RFC 1321, enough to check the vendor record */
static void md5(const uint8_t *msg, size_t len, uint8_t out[16])
{
	static const uint32_t K[64] = {
		0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613,
		0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193,
		0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d,
		0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
		0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122,
		0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa,
		0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244,
		0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
		0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb,
		0xeb86d391};
	static const uint8_t R[64] = {7,  12, 17, 22, 7,  12, 17, 22, 7,  12, 17, 22, 7,  12, 17, 22,
				      5,  9,  14, 20, 5,  9,  14, 20, 5,  9,  14, 20, 5,  9,  14, 20,
				      4,  11, 16, 23, 4,  11, 16, 23, 4,  11, 16, 23, 4,  11, 16, 23,
				      6,  10, 15, 21, 6,  10, 15, 21, 6,  10, 15, 21, 6,  10, 15, 21};
	uint32_t h0 = 0x67452301, h1 = 0xefcdab89, h2 = 0x98badcfe, h3 = 0x10325476;
	size_t total = ((len + 8) / 64 + 1) * 64;
	for (size_t off = 0; off < total; off += 64) {
		uint8_t blk[64];
		for (int i = 0; i < 64; i++) {
			size_t p = off + (size_t)i;
			blk[i] = p < len ? msg[p] : p == len ? 0x80 : 0;
		}
		if (off + 64 == total)
			for (int i = 0; i < 8; i++)
				blk[56 + i] = (uint8_t)(((uint64_t)len * 8) >> (8 * i));
		uint32_t a = h0, b = h1, c = h2, d = h3;
		for (int i = 0; i < 64; i++) {
			uint32_t f;
			int g;
			if (i < 16)
				f = (b & c) | (~b & d), g = i;
			else if (i < 32)
				f = (d & b) | (~d & c), g = (5 * i + 1) % 16;
			else if (i < 48)
				f = b ^ c ^ d, g = (3 * i + 5) % 16;
			else
				f = c ^ (b | ~d), g = (7 * i) % 16;
			uint32_t t = d;
			d = c;
			c = b;
			uint32_t x = a + f + K[i] + le32(blk + 4 * g);
			b = b + ((x << R[i]) | (x >> (32 - R[i])));
			a = t;
		}
		h0 += a, h1 += b, h2 += c, h3 += d;
	}
	uint32_t hv[4] = {h0, h1, h2, h3};
	for (int i = 0; i < 16; i++)
		out[i] = (uint8_t)(hv[i / 4] >> (8 * (i % 4)));
}

/*
 * The .om inside a vendor file, in place at the start of buf; its length,
 * or 0 when buf is not one (or its MD5 does not match)
 */
static size_t unwrap_vendor(uint8_t *buf, size_t len)
{
	if (len < 0xa0 || !memcmp(buf, "PICO", 4))
		return 0;
	uint32_t blk = (le32(buf + 0x44) ^ 0x37) * 1024u;
	uint32_t coff = le32(buf + 0x58), clen = le32(buf + 0x5c);
	uint32_t ooff = le32(buf + 0x78), olen = le32(buf + 0x7c);
	if (!blk || coff < 0xa0 || (uint64_t)coff + clen > len || (uint64_t)ooff + olen > clen)
		return 0;
	uint8_t *c = buf + coff, *tmp = malloc(blk);
	if (!tmp)
		return 0;
	uint32_t n = (clen - 1) / blk; /* whole blocks; the rest stays */
	for (uint32_t i = 0; i < n / 2; i++) {
		memcpy(tmp, c + (size_t)i * blk, blk);
		memcpy(c + (size_t)i * blk, c + (size_t)(n - 1 - i) * blk, blk);
		memcpy(c + (size_t)(n - 1 - i) * blk, tmp, blk);
	}
	free(tmp);
	uint8_t sum[16];
	char hex[33];
	md5(c + ooff, olen, sum);
	for (int i = 0; i < 16; i++)
		snprintf(hex + 2 * i, 3, "%02x", sum[i]);
	if (memcmp(hex, buf + 0x80, 32) != 0) {
		RSS_WARN("npu: the vendor model's MD5 does not match after unwrapping");
		return 0;
	}
	memmove(buf, c + ooff, olen);
	return olen;
}

/* ---- open, detect, close ---- */

void rvd_npu_close(RvdNpu *n)
{
	if (!n)
		return;
	/* the calls below act on the current context; it may be another
	 * thread's (the person thread ran detect) */
	if (n->ctx)
		acl.set_current_context(n->ctx);
	if (n->in) {
		acl.destroy_dataset(n->in);
	}
	if (n->out)
		acl.destroy_dataset(n->out);
	for (size_t i = 0; i < NPU_MAX_IO; i++) {
		if (n->inbuf[i])
			acl.free_(n->inbuf[i]);
		if (n->outbuf[i])
			acl.free_(n->outbuf[i]);
	}
	if (n->desc)
		acl.destroy_desc(n->desc);
	if (n->loaded)
		acl.unload(n->id);
	if (n->mdl_mem)
		acl.free_(n->mdl_mem);
	if (n->ctx)
		acl.destroy_context(n->ctx);
	free(n);
}

RvdNpu *rvd_npu_open(const char *path)
{
	if (!acl_load())
		return NULL;
	FILE *f = fopen(path, "rb");
	if (!f) {
		RSS_INFO("npu: no model at %s", path);
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	long fl = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *raw = fl > 0 ? malloc((size_t)fl) : NULL;
	if (!raw || fread(raw, 1, (size_t)fl, f) != (size_t)fl) {
		fclose(f);
		free(raw);
		RSS_WARN("npu: cannot read %s", path);
		return NULL;
	}
	fclose(f);
	size_t len = (size_t)fl;
	size_t om = unwrap_vendor(raw, len);
	if (om)
		len = om;
	if (len < 4 || memcmp(raw, "PICO", 4) != 0) {
		RSS_WARN("npu: %s is neither an .om nor a vendor-wrapped one", path);
		free(raw);
		return NULL;
	}

	RvdNpu *n = calloc(1, sizeof(*n));
	if (!n) {
		free(raw);
		return NULL;
	}
	if (acl.create_context(&n->ctx, 0) != 0 ||
	    acl.malloc_(&n->mdl_mem, len, 2 /* NORMAL_ONLY */) != 0) {
		RSS_WARN("npu: no context or memory for the model");
		free(raw);
		rvd_npu_close(n);
		return NULL;
	}
	memcpy(n->mdl_mem, raw, len);
	free(raw);
	acl.flush(n->mdl_mem, len);
	if (acl.load(n->mdl_mem, len, &n->id) != 0) {
		RSS_WARN("npu: the runtime refused %s", path);
		rvd_npu_close(n);
		return NULL;
	}
	n->loaded = true;
	n->desc = acl.create_desc();
	if (!n->desc || acl.get_desc(n->desc, n->id) != 0) {
		rvd_npu_close(n);
		return NULL;
	}
	n->nin = acl.num_inputs(n->desc);
	n->nout = acl.num_outputs(n->desc);
	acl_dims d;
	memset(&d, 0, sizeof(d));
	acl.input_dims(n->desc, 0, &d);
	if (n->nin < 1 || n->nin > NPU_MAX_IO || n->nout < 1 || n->nout > NPU_MAX_IO ||
	    d.dim_count < 4) {
		RSS_WARN("npu: unexpected model shape (%zu in, %zu out)", n->nin, n->nout);
		rvd_npu_close(n);
		return NULL;
	}
	n->h = (int)d.dims[2];
	n->w = (int)d.dims[3];
	n->in = acl.create_dataset();
	n->out = acl.create_dataset();
	for (size_t i = 0; i < n->nin; i++) {
		n->insize[i] = acl.input_size(n->desc, i);
		size_t stride = acl.input_stride(n->desc, i);
		if (i == 0)
			n->in_stride = stride;
		if (acl.malloc_(&n->inbuf[i], n->insize[i], 2) != 0) {
			rvd_npu_close(n);
			return NULL;
		}
		memset(n->inbuf[i], 0, n->insize[i]);
		acl.add_buffer(n->in, acl.create_buffer(n->inbuf[i], n->insize[i], stride));
	}
	for (size_t i = 0; i < n->nout; i++) {
		n->outsize[i] = acl.output_size(n->desc, i);
		n->outstride[i] = acl.output_stride(n->desc, i);
		if (acl.malloc_(&n->outbuf[i], n->outsize[i], 2) != 0) {
			rvd_npu_close(n);
			return NULL;
		}
		acl.add_buffer(n->out,
			       acl.create_buffer(n->outbuf[i], n->outsize[i], n->outstride[i]));
	}
	if (n->in_stride != (size_t)n->w || n->insize[0] < (size_t)n->w * n->h * 3 / 2) {
		RSS_WARN("npu: input 0 is not one %dx%d NV21 picture (stride %zu, %zu bytes)", n->w,
			 n->h, n->in_stride, n->insize[0]);
		rvd_npu_close(n);
		return NULL;
	}
	RSS_INFO("npu: %s%s loaded, %dx%d in, %zu outputs", path, om ? " (vendor wrapper)" : "",
		 n->w, n->h, n->nout);
	return n;
}

/* After the last close: give the device back, so the driver has nothing
 * to clean up when rvd exits (it logged a trace and MMB LEAK lines) */
void rvd_npu_exit(void)
{
	if (!acl_ok)
		return;
	acl.reset_device(0);
	if (acl.finalize)
		acl.finalize();
	acl_ok = false;
	acl_tried = false;
}

int rvd_npu_width(const RvdNpu *n) { return n ? n->w : 0; }
int rvd_npu_height(const RvdNpu *n) { return n ? n->h : 0; }
uint8_t *rvd_npu_input(RvdNpu *n) { return n ? n->inbuf[0] : NULL; }

typedef struct {
	float x0, y0, x1, y1, p;
} npu_det;

int rvd_npu_detect(RvdNpu *n, QBox *boxes, int max, int min_score)
{
	static npu_det det[NPU_MAX_DETS];
	if (!n)
		return -1;
	if (!n->ctx_bound || !pthread_equal(n->ctx_thread, pthread_self())) {
		/* a context belongs to a thread; the person thread runs this */
		if (acl.set_current_context(n->ctx) != 0)
			return -1;
		n->ctx_thread = pthread_self();
		n->ctx_bound = true;
	}
	acl.flush(n->inbuf[0], n->insize[0]);
	if (acl.execute(n->id, n->in, n->out) != 0)
		return -1;
	float thr = (float)min_score / 100.0f;
	float lthr = logf(thr / (1.0f - thr)); /* compare logits, sigmoid only the hits */
	int nd = 0;
	for (size_t i = 0; i < n->nout; i++) {
		acl.invalidate(n->outbuf[i], n->outsize[i]);
		size_t rows = n->outstride[i] ? n->outsize[i] / n->outstride[i] : 0;
		/* the stride from the grid: rows = (w / s) * (h / s) */
		int s = 0;
		for (int t = 8; t <= 64; t *= 2)
			if ((size_t)(n->w / t) * (size_t)(n->h / t) == rows)
				s = t;
		if (!s)
			continue;
		int gw = n->w / s;
		for (size_t r = 0; r < rows && nd < NPU_MAX_DETS; r++) {
			const float *v =
				(const float *)((const uint8_t *)n->outbuf[i] + r * n->outstride[i]);
			if (v[4] < lthr) /* class 0: human */
				continue;
			float cx = (float)(r % (size_t)gw) + 0.5f, cy = (float)(r / (size_t)gw) + 0.5f;
			det[nd++] = (npu_det){(cx - v[0]) * s, (cy - v[1]) * s, (cx + v[2]) * s,
					      (cy + v[3]) * s, 1.0f / (1.0f + expf(-v[4]))};
		}
	}
	/* highest first, then merge overlaps */
	for (int a = 1; a < nd; a++) {
		npu_det t = det[a];
		int b = a - 1;
		while (b >= 0 && det[b].p < t.p) {
			det[b + 1] = det[b];
			b--;
		}
		det[b + 1] = t;
	}
	int k = 0;
	for (int a = 0; a < nd && k < max; a++) {
		if (det[a].p <= 0)
			continue;
		float x0 = fmaxf(det[a].x0, 0), y0 = fmaxf(det[a].y0, 0);
		float x1 = fminf(det[a].x1, (float)n->w), y1 = fminf(det[a].y1, (float)n->h);
		boxes[k++] = (QBox){(int)x0, (int)y0, (int)(x1 - x0), (int)(y1 - y0),
				    (int)(det[a].p * 100.0f + 0.5f)};
		for (int b = a + 1; b < nd; b++) {
			if (det[b].p <= 0)
				continue;
			float ix = fminf(det[a].x1, det[b].x1) - fmaxf(det[a].x0, det[b].x0);
			float iy = fminf(det[a].y1, det[b].y1) - fmaxf(det[a].y0, det[b].y0);
			if (ix <= 0 || iy <= 0)
				continue;
			float in = ix * iy;
			float u = (det[a].x1 - det[a].x0) * (det[a].y1 - det[a].y0) +
				  (det[b].x1 - det[b].x0) * (det[b].y1 - det[b].y0) - in;
			if (u > 0 && in / u > NPU_NMS_IOU)
				det[b].p = 0;
		}
	}
	return k;
}

#else /* no NPU on this platform */

RvdNpu *rvd_npu_open(const char *model_path)
{
	(void)model_path;
	return NULL;
}
void rvd_npu_close(RvdNpu *n) { (void)n; }
void rvd_npu_exit(void) {}
int rvd_npu_width(const RvdNpu *n) { (void)n; return 0; }
int rvd_npu_height(const RvdNpu *n) { (void)n; return 0; }
uint8_t *rvd_npu_input(RvdNpu *n) { (void)n; return NULL; }
int rvd_npu_detect(RvdNpu *n, QBox *boxes, int max, int min_score)
{
	(void)n, (void)boxes, (void)max, (void)min_score;
	return -1;
}

#endif
