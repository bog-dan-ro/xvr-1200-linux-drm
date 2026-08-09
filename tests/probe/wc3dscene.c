// SPDX-License-Identifier: MIT
/*
 * wc3dscene -- how fast is the geometry engine, on a Quake-3-shaped workload?
 *
 * Goes straight to the DRM ABI: no Mesa, no X, no game.  So this measures the
 * HARDWARE, not our CPU path -- which matters, because the profile
 * (findings/profile/profile_2026-08-09.md) showed 79.9% of an ioquake3 frame is
 * CPU work and told us almost nothing about what the GPU can do.
 *
 * The headline comparison, now that wc3dmvp proved execution function 0x10
 * applies the 0x1d000010 matrix and the hardware does the perspective divide:
 *
 *   -m pre    pre-transformed NDC vertices + identity matrix   (what we ship)
 *   -m hwtl   object-space vertices + the real MVP             (hardware T&L)
 *
 * Both modes transform by the SAME matrix -- `pre` just does it on the CPU
 * first -- so both rasterise identical pixels.  The difference is what moving
 * transform onto the geometry engine actually costs or saves.
 *
 * Also yields the two numbers the performance handoff records as never
 * measured: fill rate (few large triangles) and triangle rate (many small
 * ones), against the Wildcat 4 spec of 400 MPixel/s and 35.1 Mtri/s.
 *
 * Needs DRM master: stop X.  Run it under benchlock.sh.
 *
 *   gcc -O2 -Wall -I/usr/include/libdrm -o wc3dscene wc3dscene.c -ldrm -lm
 *   ./wc3dscene [-t tris] [-s size] [-m pre|hwtl] [-a] [-A] [-R]
 *               [-Q depth] [-d /dev/dri/card0]
 */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/mman.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../wildcat_drm.h"

#define MAX_WORDS	(1u << 20)	/* 4 MB of command words */
#define VERTS_PER_PRIM	510u		/* WC3C_MAX_PRIM_TRI_VERTICES */
#define RGB_FLOATS_PER_VERT	6u	/* r,g,b,x,y,z (IVA 0x70003400) */
#define RGBA_FLOATS_PER_VERT	7u	/* r,g,b,a,x,y,z (IVA 0x70004400) */

static int fd;
static unsigned W, H;
/* -a adds an alpha float to every vertex without changing the triangle count.
 * This distinguishes a byte-rate limit from a fixed per-triangle cost. */
static int rgba;
/* -A uses SPARC's primary-little ASI on the destination store, fusing the
 * required byte reversal with the write instead of calling __bswapsi2. */
static int asi_swap;
/* -c: GL backface culling (cull BACK, front CCW), which is what the Mesa
 * driver now emits whenever the application enables GL_CULL_FACE.  It changes
 * three state words AND the vertex execution function -- 0x1a instead of 0x10,
 * __TC3VertexFunctionTable[8] -- so it is the one part of the shipped hardware
 * T&L configuration this benchmark could not otherwise reach. */
static int cull;
static uint32_t *cmd;
static uint32_t ncmd;
static struct drm_wildcat_cmd_entry ent[DRM_WILDCAT_SUBMIT_MAX_ENTRIES];
static uint32_t nent;

static void emit(uint32_t w) { if (ncmd < MAX_WORDS) cmd[ncmd++] = w; }
static void emit_f(float f) { union { float f; uint32_t u; } u; u.f = f; emit(u.u); }
static void begin_entry(uint32_t t)
{
	ent[nent].type = t; ent[nent].offset_words = ncmd; ent[nent].flags = 0;
}
static void end_entry(void) { ent[nent].words = ncmd - ent[nent].offset_words; nent++; }

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ---- scene ---------------------------------------------------------------- */

struct tri { float v[3][6]; };		/* per vertex: r,g,b,x,y,z (object space) */
static struct tri *scene;
static unsigned ntris;
static unsigned long behind_total;	/* vertices not safely in front of the eye */

static uint64_t rng_s = 0x2545f4914f6cdd1dull;
static double rnd(void)			/* deterministic, in [0,1) */
{
	rng_s ^= rng_s << 13; rng_s ^= rng_s >> 7; rng_s ^= rng_s << 17;
	return (double)((rng_s >> 11) & 0xffffffffu) / 4294967296.0;
}

/*
 * A Quake-3-shaped workload: many small independent triangles spread through a
 * view volume, not one big fan.  `size` is the triangle's extent in object
 * space; small values measure triangle rate, large values measure fill rate.
 */
static void build_scene(unsigned n, float size)
{
	unsigned i, v;

	scene = calloc(n, sizeof(*scene));
	ntris = n;
	for (i = 0; i < n; i++) {
		float cx = (float)(rnd() * 4.0 - 2.0);
		float cy = (float)(rnd() * 3.0 - 1.5);
		float cz = (float)(rnd() * 4.0 - 2.0);	/* -2 .. +2, centred */

		for (v = 0; v < 3; v++) {
			scene[i].v[v][0] = (float)rnd();
			scene[i].v[v][1] = (float)rnd();
			scene[i].v[v][2] = (float)rnd();
			scene[i].v[v][3] = cx + (float)((rnd() - 0.5) * 2.0) * size;
			scene[i].v[v][4] = cy + (float)((rnd() - 0.5) * 2.0) * size;
			scene[i].v[v][5] = cz;
		}
	}
}

/* row-major, column-vector: v' = M * v, exactly the convention wc3dmvp proved */
static void mat_mul(float r[16], const float a[16], const float b[16])
{
	int i, j, k;

	for (i = 0; i < 4; i++)
		for (j = 0; j < 4; j++) {
			float s = 0;

			for (k = 0; k < 4; k++) s += a[i * 4 + k] * b[k * 4 + j];
			r[i * 4 + j] = s;
		}
}

static void mat_identity(float m[16])
{
	int i;

	for (i = 0; i < 16; i++) m[i] = (i % 5) == 0 ? 1.0f : 0.0f;
}

/* symmetric perspective frustum, row-major */
static void mat_perspective(float m[16], float fovy_deg, float aspect,
			    float zn, float zf)
{
	float f = 1.0f / tanf(fovy_deg * 3.14159265f / 360.0f);

	memset(m, 0, 16 * sizeof(float));
	m[0] = f / aspect;
	m[5] = f;
	m[10] = (zf + zn) / (zn - zf);
	m[11] = 2.0f * zf * zn / (zn - zf);
	m[14] = -1.0f;
}

static void mat_translate(float m[16], float x, float y, float z)
{
	mat_identity(m);
	m[3] = x; m[7] = y; m[11] = z;
}

static void mat_rotate_y(float m[16], float a)
{
	mat_identity(m);
	m[0] = cosf(a);  m[2] = sinf(a);
	m[8] = -sinf(a); m[10] = cosf(a);
}

/* ---- stream --------------------------------------------------------------- */

static void emit_state(const float mvp[16])
{
	float xscale = (float)W * 0.5f;
	float yscale = (float)H * 0.5f;
	float zscale = (float)(0.5 * 2147483647.0);
	int i;

	begin_entry(DRM_WILDCAT_CMD_STATE_TRANSFORM);
	emit(0x1d000010);
	for (i = 0; i < 16; i++) emit_f(mvp[i]);
	end_entry();

	begin_entry(DRM_WILDCAT_CMD_STATE_VIEWPORT);
	emit(0x10808006);
	emit_f(xscale); emit_f((float)((double)xscale + 4096.005));
	emit_f(yscale); emit_f((float)((double)yscale + 4096.005));
	emit_f(zscale); emit_f(zscale);
	emit(0x0040000b); emit(0x5b000002); emit(0x5a000000);
	emit(0x61000006); emit(0xfffffc00); emit(0xfffffc00);
	emit(0x64000001); emit((H - 1) << 16);
	emit(0x61000001); emit(0x80201000);
	emit(0x5a000001); emit(0x5b000001);
	end_entry();

	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c010001); emit(0x000000da); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c012801); emit(cull ? 0x408150f8 : 0x00000000); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c811003); emit(0x000000d0);
	emit(cull ? 0x000000d3 : 0x000000d1);
	emit(cull ? 0x000000d3 : 0x000000d1);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c014001); emit(cull ? 0x000000d8 : 0x00000048); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c01d801); emit(0x00000000); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c41c002); emit(0x00000000); emit(0x00000000); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c421002); emit(0x3f000000); emit(0x0000000c); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_VMODES);
	emit(0x1080b005);
	emit(rgba ? 0x2000c302 : 0x20004302);
	emit(rgba ? 0x2000c302 : 0x20004302);
	emit(rgba ? 0x2000c302 : 0x20004302);
	emit(rgba ? 0x2000c302 : 0x20004302);
	emit(rgba ? 0x2000c300 : 0x20004300);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c016801); emit(0x000000bc); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c40e002); emit(0x000000b4); emit(0x000000b4); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c40f002); emit(0x0000008f); emit(0x0000008f); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c01d001); emit(0x0000001a); end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c413002); emit(0x000000c4); emit(0x000000c4); end_entry();
}

static void emit_trailer(void)
{
	begin_entry(DRM_WILDCAT_CMD_FLUSH_TRAILER);
	emit(0x00400006); emit(0x5b000002); emit(0x5a000000); emit(0x63800000);
	emit(0x00000000); emit(0x5a000001); emit(0x5b000001);
	end_entry();
}

/*
 * Emit `count` triangles starting at `first`, either object-space (hwtl) or
 * CPU-transformed to NDC (pre).  Returns the summed screen-space area, which is
 * the pixel count the rasteriser has to cover (overdraw included).
 */
static double emit_prim(unsigned first, unsigned count, int hwtl,
			const float mvp[16])
{
	uint32_t exec_word = ((cull ? 0x1au : 0x10u) << 22) | 0x70000401;
	uint32_t iva = rgba ? 0x70004400u : 0x70003400u;
	uint32_t begin1 = (exec_word & 0x8ffffbfe) | iva | (count * 3);
	double area = 0;
	unsigned i, v;
	unsigned behind_local = 0;

	begin_entry(DRM_WILDCAT_CMD_PRIM_TRIANGLES);
	emit(0x6201433a); emit(begin1);
	for (i = 0; i < count; i++) {
		float sx[3], sy[3];

		for (v = 0; v < 3; v++) {
			const float *p = scene[first + i].v[v];
			float x = p[3], y = p[4], z = p[5];
			float ox, oy, ow;

			ox = mvp[0] * x + mvp[1] * y + mvp[2] * z + mvp[3];
			oy = mvp[4] * x + mvp[5] * y + mvp[6] * z + mvp[7];
			ow = mvp[12] * x + mvp[13] * y + mvp[14] * z + mvp[15];
			if (ow < 1e-3f) { ow = 1e-3f; behind_local++; }
			sx[v] = (ox / ow + 1.0f) * 0.5f * (float)W;
			sy[v] = (oy / ow + 1.0f) * 0.5f * (float)H;

			emit_f(p[0]); emit_f(p[1]); emit_f(p[2]);
			if (rgba)
				emit_f(1.0f);
			if (hwtl) {
				emit_f(x); emit_f(y); emit_f(z);
			} else {
				float oz = mvp[8] * x + mvp[9] * y +
					   mvp[10] * z + mvp[11];

				emit_f(ox / ow); emit_f(oy / ow); emit_f(oz / ow);
			}
		}
		area += fabs((double)(sx[1] - sx[0]) * (sy[2] - sy[0]) -
			     (double)(sx[2] - sx[0]) * (sy[1] - sy[0])) * 0.5;
	}
	emit(0x61c00000);
	end_entry();
	behind_total += behind_local;
	return area;
}

/* ---- submission ----------------------------------------------------------- */

static uint32_t bo_handle;
static uint32_t *bo_map;
static uint64_t bo_size;
static double swap_ns;

static int make_bo(uint64_t words)
{
	struct drm_mode_create_dumb creq = { .width = (uint32_t)words,
					     .height = 1, .bpp = 32 };
	struct drm_mode_map_dumb mreq = { 0 };

	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq)) return -1;
	mreq.handle = creq.handle;
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq)) return -1;
	bo_map = mmap(NULL, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		      mreq.offset);
	if (bo_map == MAP_FAILED) return -1;
	bo_handle = creq.handle;
	bo_size = creq.size;
	return 0;
}

static void copy_stream_to_bo(void)
{
	double t0 = now_s();
	unsigned i;

	/* Keep selection outside the hot loop: this probe also measures the
	 * original scalar path, which must not pay one diagnostic branch/word. */
#if defined(__sparc__) && defined(__arch64__)
	if (asi_swap) {
		for (i = 0; i < ncmd; i++)
			__asm__ volatile("stwa %0, [%1] 0x88" : : "r"(cmd[i]),
					 "r"(&bo_map[i]) : "memory");
		swap_ns += (now_s() - t0) * 1e9;
		return;
	}
#endif
	for (i = 0; i < ncmd; i++)
		bo_map[i] = htole32(cmd[i]);
	swap_ns += (now_s() - t0) * 1e9;
}

static int wait_draw(uint64_t sequence)
{
	struct drm_wildcat_wait w = { .size = sizeof(w),
		.sequence = sequence, .timeout_ns = 5000000000ULL };

	return sequence ? drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &w) : 0;
}

static int submit_draw(int refresh_bo, int wait, uint64_t *sequence)
{
	struct drm_wildcat_submit s = { .size = sizeof(s),
		.op = DRM_WILDCAT_SUBMIT_DRAW, .command_handle = bo_handle,
		.command_words = ncmd, .num_entries = nent,
		.entries = (uint64_t)(uintptr_t)ent };
	int r;

	if (refresh_bo)
		copy_stream_to_bo();
	r = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s);
	if (sequence)
		*sequence = r ? 0 : s.out_sequence;
	if (!r && wait)
		r = wait_draw(s.out_sequence);
	return r;
}

static int finish_drain(void)
{
	struct drm_wildcat_submit s = { .size = sizeof(s),
		.op = DRM_WILDCAT_SUBMIT_FINISH };
	int r = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s);

	if (!r && s.out_sequence) {
		struct drm_wildcat_wait w = { .size = sizeof(w),
			.flags = DRM_WILDCAT_WAIT_RENDER, .sequence = s.out_sequence,
			.timeout_ns = 5000000000ULL };
		r = drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &w);
	}
	return r;
}

int main(int argc, char **argv)
{
	const char *node = "/dev/dri/card0";
	unsigned tris = 4000, i;
	double min_s = 10.0;
	int reps = 3, rep;
	double per_frame[16], tri_rate[16], px_rate[16];
	float size = 0.05f;
	int hwtl = 1;
	int resubmit = 0;
	unsigned queue_depth = 1;
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	drmModeRes *res;
	unsigned max_words, per_prim, prims_per_sub, tris_per_sub;
	double t0, build_ns = 0, area_total = 0, cached_area = 0;
	float proj[16], rot[16], mvp[16], view[16], vr[16];


	for (i = 1; i < (unsigned)argc; i++) {
		if (!strcmp(argv[i], "-t") && i + 1 < (unsigned)argc) tris = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-T") && i + 1 < (unsigned)argc) min_s = atof(argv[++i]);
		else if (!strcmp(argv[i], "-r") && i + 1 < (unsigned)argc) reps = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-s") && i + 1 < (unsigned)argc) size = atof(argv[++i]);
		else if (!strcmp(argv[i], "-d") && i + 1 < (unsigned)argc) node = argv[++i];
		else if (!strcmp(argv[i], "-m") && i + 1 < (unsigned)argc) hwtl = !strcmp(argv[++i], "hwtl");
		else if (!strcmp(argv[i], "-c")) cull = 1;
		else if (!strcmp(argv[i], "-a")) rgba = 1;
		else if (!strcmp(argv[i], "-A")) asi_swap = 1;
		else if (!strcmp(argv[i], "-R")) resubmit = 1;
		else if (!strcmp(argv[i], "-Q") && i + 1 < (unsigned)argc)
			queue_depth = atoi(argv[++i]);
		else { fprintf(stderr, "usage: %s [-t tris] [-s size] "
				"[-m pre|hwtl] [-c] [-a] [-A] [-R] [-Q depth] [-d node]\n"
				"       -T min seconds per rep (default 10), "
				"-r reps (default 3)\n"
				"       -a emits RGBA4+XYZ3 instead of RGB3+XYZ3\n"
				"       -A uses a fused SPARC ASI little-endian store\n"
				"       -R builds/copies once, then resubmits the unchanged BO\n"
				"       -Q queues depth DRAWs before waiting (requires -R)\n",
				argv[0]); return 2; }
	}

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) { perror(node); return 1; }
	if (drmSetMaster(fd) && errno != EINVAL && errno != EACCES) perror("drmSetMaster");
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) { perror("GET_INFO"); return 1; }
	res = drmModeGetResources(fd);
	if (res) {
		for (i = 0; i < (unsigned)res->count_crtcs && !W; i++) {
			drmModeCrtc *c = drmModeGetCrtc(fd, res->crtcs[i]);

			if (c && c->mode_valid) { W = c->mode.hdisplay; H = c->mode.vdisplay; }
			if (c) drmModeFreeCrtc(c);
		}
		drmModeFreeResources(res);
	}
	if (!W) { fprintf(stderr, "no active CRTC mode\n"); return 1; }

	/* One submission's capacity, bounded by BOTH the entry count and the
	 * kernel's command-byte limit -- never silently truncate the scene. */
	max_words = (unsigned)(info.max_command_bytes / 4);
	if (max_words > MAX_WORDS) max_words = MAX_WORDS;
	per_prim = 2 + VERTS_PER_PRIM *
		(rgba ? RGBA_FLOATS_PER_VERT : RGB_FLOATS_PER_VERT) + 1;
	prims_per_sub = DRM_WILDCAT_SUBMIT_MAX_ENTRIES - 16;	/* 15 state + trailer */
	while (prims_per_sub && 200 + prims_per_sub * per_prim > max_words)
		prims_per_sub--;
	if (!prims_per_sub) { fprintf(stderr, "command budget too small\n"); return 1; }
	tris_per_sub = prims_per_sub * (VERTS_PER_PRIM / 3);
	if (!queue_depth || queue_depth > 64 || (queue_depth > 1 && !resubmit)) {
		fprintf(stderr, "-Q depth must be 1..64 and is valid only with -R\n");
		return 1;
	}
	if (resubmit && tris > tris_per_sub) {
		fprintf(stderr, "-R needs one submission: %u triangles requested, "
			"limit is %u\n", tris, tris_per_sub);
		return 1;
	}

	cmd = malloc(MAX_WORDS * 4);
	if (!cmd || make_bo(max_words)) { fprintf(stderr, "alloc failed\n"); return 1; }
	build_scene(tris, size);

	mat_perspective(proj, 60.0f, (float)W / (float)H, 1.0f, 20.0f);

	if (reps > 16) reps = 16;
	printf("wc3dscene: %s%s%s%s%s, %u triangles/frame, size %.3f, %ux%u\n",
	       hwtl ? "hwtl (object space + real MVP)" :
		      "pre (CPU-transformed NDC + identity)",
	       cull ? " + cull BACK (exec 0x1a)" : "",
	       rgba ? " + RGBA4+XYZ3" : " + RGB3+XYZ3",
	       asi_swap ? " + ASI store" : "",
	       resubmit ? " + unchanged-BO resubmit" : "",
	       tris, size, W, H);
	printf("  %d reps of >=%.1f s each\n", reps, min_s);
	if (queue_depth > 1)
		printf("  queue depth %u (wait for the last DRAW, then one FINISH)\n",
		       queue_depth);
	printf("  max_command_bytes %llu -> %u prims/submit, %u tris/submit\n\n",
	       (unsigned long long)info.max_command_bytes, prims_per_sub,
	       tris_per_sub);

	mat_translate(view, 0.0f, 0.0f, -8.0f);
	if (resubmit) {
		float m_hw[16];
		unsigned k;

		mat_rotate_y(rot, 0.0f);
		mat_mul(vr, view, rot);
		mat_mul(mvp, proj, vr);
		if (hwtl)
			memcpy(m_hw, mvp, sizeof(m_hw));
		else
			mat_identity(m_hw);
		ncmd = nent = 0;
		emit_state(m_hw);
		for (k = 0; k < tris; k += VERTS_PER_PRIM / 3) {
			unsigned count = tris - k;

			if (count > VERTS_PER_PRIM / 3)
				count = VERTS_PER_PRIM / 3;
			cached_area += emit_prim(k, count, hwtl, mvp);
		}
		emit_trailer();
		copy_stream_to_bo();
		/* The preparation is deliberately outside every timed rep. */
		build_ns = swap_ns = 0;
	}

	for (rep = 0; rep < reps; rep++) {
		double dt, cpu0 = build_ns, swap0 = swap_ns, area0 = area_total;
		unsigned frames = 0;

		t0 = now_s();
		do {
			unsigned done = 0;
			unsigned frame_batch = 1;
			float m_hw[16];
			double b0;

			if (resubmit) {
				uint64_t sequence = 0;
				unsigned q;

				frame_batch = queue_depth;
				area_total += cached_area * queue_depth;
				for (q = 0; q < queue_depth; q++) {
					if (submit_draw(0, 0, &sequence)) {
						fprintf(stderr, "DRAW failed: %s\n",
							strerror(errno));
						return 1;
					}
				}
				if (wait_draw(sequence)) {
					fprintf(stderr, "DRAW wait failed: %s\n",
						strerror(errno));
					return 1;
				}
			} else {
				mat_rotate_y(rot, (float)frames * 0.05f);
				mat_mul(vr, view, rot);
				mat_mul(mvp, proj, vr);
				/* hwtl ships the real matrix; pre ships identity
				 * because the CPU already applied it.  Both rasterise
				 * the same pixels. */
				if (hwtl) memcpy(m_hw, mvp, sizeof(m_hw));
				else mat_identity(m_hw);
				while (done < tris) {
					unsigned batch = tris - done;
					unsigned k;

					if (batch > tris_per_sub)
						batch = tris_per_sub;
					b0 = now_s();
					ncmd = nent = 0;
					emit_state(m_hw);
					for (k = 0; k < batch;
					     k += VERTS_PER_PRIM / 3) {
						unsigned c = batch - k;

						if (c > VERTS_PER_PRIM / 3)
							c = VERTS_PER_PRIM / 3;
						area_total += emit_prim(done + k, c,
									hwtl, mvp);
					}
					emit_trailer();
					build_ns += (now_s() - b0) * 1e9;
					if (submit_draw(1, 1, NULL)) {
						fprintf(stderr, "DRAW failed: %s\n",
							strerror(errno));
						return 1;
					}
					done += batch;
				}
			}
			if (finish_drain()) {
				fprintf(stderr, "FINISH failed\n"); return 1;
			}
			frames += frame_batch;
			dt = now_s() - t0;
		} while (dt < min_s);

		per_frame[rep] = dt / frames * 1000.0;
		tri_rate[rep] = (double)tris * frames / dt / 1e6;
		px_rate[rep] = (area_total - area0) / dt / 1e6;
		printf("  rep %d: %6u frames in %6.2f s  %7.3f ms/frame  "
		       "%7.3f Mtri/s  %9.1f MPixel/s  "
		       "(CPU build %.1f%%, swap-copy %.1f%%)\n",
		       rep, frames, dt, per_frame[rep], tri_rate[rep],
		       px_rate[rep], 100.0 * (build_ns - cpu0) / 1e9 / dt,
		       100.0 * (swap_ns - swap0) / 1e9 / dt);
	}
	{
		double a, b, c;
		int j, k;

		for (j = 0; j < reps; j++)		/* insertion sort */
			for (k = j + 1; k < reps; k++)
				if (per_frame[k] < per_frame[j]) {
					a = per_frame[j]; per_frame[j] = per_frame[k]; per_frame[k] = a;
					b = tri_rate[j]; tri_rate[j] = tri_rate[k]; tri_rate[k] = b;
					c = px_rate[j]; px_rate[j] = px_rate[k]; px_rate[k] = c;
				}
		printf("\n  MEDIAN %7.3f ms/frame  %7.3f Mtri/s  %9.1f MPixel/s"
		       "   spread %.1f%%\n", per_frame[reps / 2],
		       tri_rate[reps / 2], px_rate[reps / 2],
		       100.0 * (per_frame[reps - 1] - per_frame[0]) /
		       per_frame[reps / 2]);
		if (behind_total)
			printf("  WARNING: %lu vertices at w<1e-3 -- area figure "
			       "is not trustworthy\n", behind_total);
	}
	free(cmd);
	free(scene);
	close(fd);
	return 0;
}
