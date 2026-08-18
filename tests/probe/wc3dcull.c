// SPDX-License-Identifier: MIT
/*
 * wc3dcull -- does the geometry engine cull, and does it clip the near plane?
 *
 * Both questions are the remaining gate items for hardware T&L
 * (findings/phase7_dri/hw_transform_chain_2026-08-09.md "What is still open").
 * wc3dmvp already proved that execution function 0x10 applies the 0x1d000010
 * matrix and that the hardware performs the perspective divide.  What it did
 * not settle is:
 *
 *   1. Culling.  __TC3ValidateGeometry@001375b6 is the only producer of the
 *      three cull packets, and __TC3ValidateFunctions@00139acc sets vertex
 *      state mask bit 8 for GL_CULL_FACE, which selects execution function
 *      __TC3VertexFunctionTable[8] = 0x1a instead of 0x10.  That the 0x1a
 *      microcode actually discards a face is an INFERENCE from which state
 *      selects it; the microcode body was never read.
 *
 *   2. Near-plane clipping.  The vendor's array emitters copy raw client
 *      vertices into the stream with no transform and no clip
 *      (__TCDrawArraysV3fC4fT2f@0017f9ec), and the CPU clippers in this driver
 *      are reachable only from GL_FEEDBACK/GL_SELECT
 *      (__CGClipDeviceXformTriangles callers).  So the geometry engine must
 *      clip -- again an inference.
 *
 * This settles both on hardware.  Nothing about the stream shape changes except
 * the three cull words, the execution function and the matrix.
 *
 * Cull cases draw TWO triangles in one packet: a counter-clockwise one in the
 * left half of the screen and a clockwise one in the right half, both in NDC
 * with the identity matrix.  Winding is measured in the hardware's device
 * space, whose y axis is bottom-origin, which is also the space glFrontFace is
 * defined in.  Counting lit pixels per half then says exactly which face was
 * discarded.
 *
 * The clip case draws an object-space triangle with one vertex BEHIND the eye
 * through a real perspective matrix, and compares the frame against the same
 * triangle clipped against z >= -w on the CPU, projected, divided and submitted
 * as ordinary NDC with the identity matrix.  If the two frames agree the
 * hardware clips exactly where GL says it should.
 *
 * Needs DRM master, so stop X first.  Run under benchlock.sh.
 *
 * Build on the blade:
 *   gcc -O2 -Wall -I/usr/include/libdrm -I/root/wildcat -o wc3dcull wc3dcull.c -ldrm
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
#include <unistd.h>

#include <sys/mman.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../wildcat_drm.h"

#define MAX_VERTS	24

static int fd;
static unsigned W, H;
static int failures;

static uint32_t cmd[4096];
static uint32_t ncmd;
static struct drm_wildcat_cmd_entry ent[64];
static uint32_t nent;

static void emit(uint32_t w) { cmd[ncmd++] = w; }
static void emit_f(float f) { union { float f; uint32_t u; } u; u.f = f; emit(u.u); }
static void begin_entry(uint32_t t)
{
	ent[nent].type = t; ent[nent].offset_words = ncmd; ent[nent].flags = 0;
}
static void end_entry(void)
{
	ent[nent].words = ncmd - ent[nent].offset_words; nent++;
}

/* The three cull knobs, exactly as the vendor derives them. */
struct cull {
	int enabled;
	int cull_front;		/* glCullFace(GL_FRONT); otherwise GL_BACK */
	int front_ccw;		/* glFrontFace(GL_CCW) */
};

/*
 * __TC3ValidateGeometry@001375b6, dwCullControl branch.  The disabled form is
 * its dwCullControl = 0 case, which needs no two-sided lighting and equal
 * front/back polygon modes -- both true for this stream.
 */
static uint32_t cull_control(const struct cull *c)
{
	uint32_t base;

	if (!c->enabled)
		return 0;
	base = c->front_ccw ? 0x408000f8u : 0xc00000f8u;
	return base | (c->cull_front ? 0x4000u : 0x15000u);
}

/* Same function's dwTriangleVertex{0,1,2}Function branch. */
static void cull_triangle_functions(const struct cull *c, uint32_t fn[3])
{
	const int cull_front = c->enabled && c->cull_front;
	const int cull_back = c->enabled && !c->cull_front;

	if (c->front_ccw) {
		fn[0] = cull_front ? 0xd2u : 0xd0u;
		fn[1] = fn[2] = cull_back ? 0xd3u : 0xd1u;
	} else {
		fn[0] = fn[2] = cull_back ? 0xd3u : 0xd1u;
		fn[1] = cull_front ? 0xd2u : 0xd0u;
	}
}

static uint32_t cull_packed(const uint32_t fn[3])
{
	return (fn[0] & 3u) | ((fn[2] & 3u) << 3) | ((fn[1] & 3u) << 6);
}

/*
 * wc3dtest's proven state block with three variables: the 16 matrix floats, the
 * three cull words, and the execution function in the begin word.
 * `verts` is nv * 6 floats as r,g,b,x,y,z.
 */
static void build_stream(const float mvp[16], const struct cull *c,
			 const float *verts, unsigned nv)
{
	uint32_t exec_fn = c->enabled ? 0x1au : 0x10u;
	uint32_t exec_word = (exec_fn << 22) | 0x70000401;
	uint32_t iva = 0x70003400;			/* RGB3+XYZ3 */
	uint32_t begin1 = (exec_word & 0x8ffffbfe) | iva | nv;
	float xscale = (float)W * 0.5f;
	float yscale = (float)H * 0.5f;
	float zscale = (float)(0.5 * 4294967040.0);	/* RHEL3 dwDepthMaxValue */
	uint32_t trifn[3];
	unsigned i;

	cull_triangle_functions(c, trifn);
	ncmd = nent = 0;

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
	emit(0x1c010001); emit(0x000000da);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c012801); emit(cull_control(c));
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c811003); emit(trifn[0]); emit(trifn[1]); emit(trifn[2]);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c014001); emit(cull_packed(trifn));
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c01d801); emit(0x00000000);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c41c002); emit(0x00000000); emit(0x00000000);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c421002); emit(0x3f000000); emit(0x0000000c);
	end_entry();

	begin_entry(DRM_WILDCAT_CMD_STATE_VMODES);
	emit(0x1080b005);
	emit(0x20004302); emit(0x20004302); emit(0x20004302);
	emit(0x20004302); emit(0x20004300);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c016801); emit(0x000000bc);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c40e002); emit(0x000000b4); emit(0x000000b4);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c40f002); emit(0x0000008f); emit(0x0000008f);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c01d001); emit(0x0000001a);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c413002); emit(0x000000c4); emit(0x000000c4);
	end_entry();

	begin_entry(DRM_WILDCAT_CMD_PRIM_TRIANGLES);
	emit(0x6201433a); emit(begin1);
	for (i = 0; i < nv * 6; i++) emit_f(verts[i]);
	emit(0x61c00000);
	end_entry();

	begin_entry(DRM_WILDCAT_CMD_FLUSH_TRAILER);
	emit(0x00400006); emit(0x5b000002); emit(0x5a000000); emit(0x63800000);
	emit(0x00000000); emit(0x5a000001); emit(0x5b000001);
	end_entry();
}

static uint32_t upload_cmd(void)
{
	struct drm_mode_create_dumb creq = { .width = 4096, .height = 1, .bpp = 32 };
	struct drm_mode_map_dumb mreq = { 0 };
	uint32_t *p; unsigned i;

	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq)) return 0;
	mreq.handle = creq.handle;
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq)) return 0;
	p = mmap(NULL, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mreq.offset);
	if (p == MAP_FAILED) return 0;
	for (i = 0; i < ncmd; i++) p[i] = htole32(cmd[i]);
	munmap(p, creq.size);
	return creq.handle;
}

static void destroy_bo(uint32_t handle)
{
	struct drm_mode_destroy_dumb d = { .handle = handle };

	drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
}

static int submit_wait(struct drm_wildcat_submit *s)
{
	int r = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, s);

	if (!r && s->out_sequence) {
		struct drm_wildcat_wait w = { .size = sizeof(w),
			.sequence = s->out_sequence, .timeout_ns = 1000000000ULL };
		r = drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &w);
	}
	return r;
}

static int clear_black(void)
{
	struct drm_wildcat_submit s = { .size = sizeof(s),
		.op = DRM_WILDCAT_SUBMIT_CLEAR, .clear_color = 0 };
	return submit_wait(&s);
}

static int finish_drain(void)
{
	struct drm_wildcat_submit s = { .size = sizeof(s),
		.op = DRM_WILDCAT_SUBMIT_FINISH };
	int r = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s);

	if (!r && s.out_sequence) {
		struct drm_wildcat_wait w = { .size = sizeof(w),
			.flags = DRM_WILDCAT_WAIT_RENDER, .sequence = s.out_sequence,
			.timeout_ns = 2000000000ULL };
		r = drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &w);
	}
	return r;
}

static int readback(uint32_t *buf)
{
	struct drm_wildcat_readback rb = { .size = sizeof(rb),
		.x = 0, .y = 0, .width = W, .height = H, .stride = W * 4,
		.data = (uintptr_t)buf, .data_size = (uint64_t)W * H * 4 };

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &rb);
}

/* Clear, draw, drain, read back. */
static int draw_and_read(const float mvp[16], const struct cull *c,
			 const float *verts, unsigned nv, uint32_t *buf,
			 const char *label)
{
	struct drm_wildcat_submit s = { .size = sizeof(s),
		.op = DRM_WILDCAT_SUBMIT_DRAW };
	uint32_t h;

	if (clear_black()) { printf("  %-34s CLEAR failed\n", label); return -1; }
	build_stream(mvp, c, verts, nv);
	h = upload_cmd();
	if (!h) { printf("  %-34s command BO failed\n", label); return -1; }
	s.command_handle = h;
	s.command_words = ncmd;
	s.num_entries = nent;
	s.entries = (uint64_t)(uintptr_t)ent;
	if (submit_wait(&s)) {
		printf("  %-34s DRAW failed: %s\n", label, strerror(errno));
		destroy_bo(h);
		return -1;
	}
	destroy_bo(h);
	if (finish_drain()) { printf("  %-34s FINISH failed\n", label); return -1; }
	if (readback(buf)) {
		printf("  %-34s READBACK failed: %s\n", label, strerror(errno));
		return -1;
	}
	return 0;
}

static void count_halves(const uint32_t *buf, unsigned *left, unsigned *right)
{
	unsigned x, y;

	*left = *right = 0;
	for (y = 0; y < H; y++)
		for (x = 0; x < W; x++)
			if ((buf[(size_t)y * W + x] & 0x00ffffff) != 0) {
				if (x < W / 2) (*left)++; else (*right)++;
			}
}

static void identity(float m[16])
{
	unsigned i;

	for (i = 0; i < 16; i++) m[i] = (i % 5) == 0 ? 1.0f : 0.0f;
}

/* ---------------------------------------------------------------- cull ---- */

/*
 * Left triangle, counter-clockwise with +y up; right triangle, clockwise.
 * Colours differ so a screenshot is readable, but the test only counts pixels.
 */
static const float two_triangles[6 * 6] = {
	/* r,g,b,      x,     y,   z   -- LEFT, CCW */
	1, 0, 0,   -0.70f, -0.50f, 0,
	1, 0, 0,   -0.10f, -0.50f, 0,
	1, 0, 0,   -0.40f,  0.50f, 0,
	/* RIGHT, CW (same shape, two vertices swapped) */
	0, 0, 1,    0.10f, -0.50f, 0,
	0, 0, 1,    0.40f,  0.50f, 0,
	0, 0, 1,    0.70f, -0.50f, 0,
};

static void cull_case(const char *label, int enabled, int cull_front,
		      int front_ccw, int expect_left, int expect_right,
		      uint32_t *buf)
{
	struct cull c = { enabled, cull_front, front_ccw };
	unsigned left, right;
	float m[16];
	int ok;

	identity(m);
	if (draw_and_read(m, &c, two_triangles, 6, buf, label)) {
		failures++;
		return;
	}
	count_halves(buf, &left, &right);
	ok = ((left > 1000) == !!expect_left) && ((right > 1000) == !!expect_right);
	printf("  %-34s left %7u  right %7u   %s\n", label, left, right,
	       ok ? "PASS" : "FAIL");
	if (!ok) {
		printf("      expected left %s, right %s\n",
		       expect_left ? "drawn" : "culled",
		       expect_right ? "drawn" : "culled");
		failures++;
	}
}

/* ---------------------------------------------------------------- clip ---- */

/* Row-major (column-vector) perspective, i.e. the transpose of glFrustum's
 * column-major order -- the convention wc3dmvp proved. */
static void perspective(float m[16], float fovy_deg, float aspect,
			float znear, float zfar)
{
	float f = 1.0f / tanf(fovy_deg * (float)M_PI / 360.0f);

	memset(m, 0, 16 * sizeof(float));
	m[0]  = f / aspect;
	m[5]  = f;
	m[10] = (zfar + znear) / (znear - zfar);
	m[11] = 2.0f * zfar * znear / (znear - zfar);
	m[14] = -1.0f;
}

static void xform(const float m[16], const float v[3], float out[4])
{
	int i;

	for (i = 0; i < 4; i++)
		out[i] = m[i * 4 + 0] * v[0] + m[i * 4 + 1] * v[1] +
			 m[i * 4 + 2] * v[2] + m[i * 4 + 3];
}

/*
 * Clip one triangle against the near plane z >= -w in clip space, then divide.
 * Writes up to two NDC triangles (6 floats per vertex) and returns the vertex
 * count.  This is the reference the hardware is compared against.
 */
static unsigned cpu_near_clip(const float m[16], const float obj[3][3],
			      const float rgb[3], float *out)
{
	float in[3][4], poly[4][4];
	unsigned n = 0, i, k, nv = 0;

	for (i = 0; i < 3; i++)
		xform(m, obj[i], in[i]);

	for (i = 0; i < 3; i++) {
		const float *a = in[i], *b = in[(i + 1) % 3];
		float da = a[2] + a[3], db = b[2] + b[3];

		if (da >= 0.0f)
			memcpy(poly[n++], a, 4 * sizeof(float));
		if ((da >= 0.0f) != (db >= 0.0f)) {
			float t = da / (da - db);

			for (k = 0; k < 4; k++)
				poly[n][k] = a[k] + t * (b[k] - a[k]);
			n++;
		}
	}
	if (n < 3)
		return 0;

	/* Fan-triangulate, preserving the original winding. */
	for (i = 1; i + 1 < n; i++) {
		const unsigned idx[3] = { 0, i, i + 1 };

		for (k = 0; k < 3; k++) {
			const float *p = poly[idx[k]];

			out[nv * 6 + 0] = rgb[0];
			out[nv * 6 + 1] = rgb[1];
			out[nv * 6 + 2] = rgb[2];
			out[nv * 6 + 3] = p[0] / p[3];
			out[nv * 6 + 4] = p[1] / p[3];
			out[nv * 6 + 5] = p[2] / p[3];
			nv++;
		}
	}
	return nv;
}

/* Object-space triangles for the projected cases, in eye space (the view
 * matrix is folded in already: the eye is at the origin looking down -z). */
static const float tri_inside[3][3] = {
	{  0.00f,  0.50f, -2.0f },
	{ -0.50f, -0.50f, -2.0f },
	{  0.50f, -0.30f, -3.0f },
};
static const float tri_crossing[3][3] = {
	{  0.00f,  0.50f, -2.0f },
	{ -0.50f, -0.50f, -2.0f },
	{  0.40f, -0.40f,  0.5f },	/* BEHIND the eye: w = -0.5 */
};

static void projected_case(const char *label, const float obj[3][3],
			   uint32_t *hw, uint32_t *ref)
{
	static const float rgb[3] = { 0.0f, 1.0f, 0.0f };
	struct cull nocull = { 0, 0, 1 };
	float m[16], id[16], verts[3 * 6], refv[MAX_VERTS * 6];
	unsigned i, nref, diff = 0, hwn = 0, refn = 0;

	perspective(m, 90.0f, 1.0f, 1.0f, 100.0f);
	identity(id);

	for (i = 0; i < 3; i++) {
		verts[i * 6 + 0] = rgb[0];
		verts[i * 6 + 1] = rgb[1];
		verts[i * 6 + 2] = rgb[2];
		verts[i * 6 + 3] = obj[i][0];
		verts[i * 6 + 4] = obj[i][1];
		verts[i * 6 + 5] = obj[i][2];
	}
	if (draw_and_read(m, &nocull, verts, 3, hw, label)) { failures++; return; }

	nref = cpu_near_clip(m, obj, rgb, refv);
	if (!nref) {
		printf("  %-34s reference is empty\n", label);
		failures++;
		return;
	}
	if (draw_and_read(id, &nocull, refv, nref, ref, "  (cpu reference)")) {
		failures++;
		return;
	}

	for (i = 0; i < W * H; i++) {
		unsigned a = hw[i] & 0x00ffffff, b = ref[i] & 0x00ffffff;

		if (a) hwn++;
		if (b) refn++;
		if ((a != 0) != (b != 0)) diff++;
	}
	/* Edge pixels legitimately differ: the two paths reach the rasteriser
	 * through different arithmetic.  Anything beyond a thin outline is a
	 * real disagreement. */
	{
		unsigned bound = refn / 100 + 4 * (W + H);
		int ok = refn && diff <= bound;

		printf("  %-34s hw %7u px, cpu-clipped ref %7u px, differ %6u "
		       "(<= %u)  %s\n", label, hwn, refn, diff, bound,
		       ok ? "PASS" : "FAIL");
		if (!ok)
			failures++;
	}
}

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/dri/card0";
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	uint32_t *buf, *ref;
	drmModeRes *res;
	unsigned i;

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) { perror(node); return 1; }
	if (drmSetMaster(fd) && errno != EINVAL && errno != EACCES) perror("drmSetMaster");
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) { perror("GET_INFO"); return 1; }
	if (!(info.features & DRM_WILDCAT_FEATURE_READBACK)) {
		fprintf(stderr, "no READBACK feature\n"); return 1;
	}
	if (!(info.features & DRM_WILDCAT_FEATURE_HW_TNL))
		fprintf(stderr, "warning: kernel does not advertise HW_TNL; the "
			"cull cases will be rejected by the validator\n");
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
	buf = malloc((size_t)W * H * 4);
	ref = malloc((size_t)W * H * 4);
	if (!buf || !ref) return 1;

	printf("wc3dcull: hardware backface culling and near-plane clipping\n");
	printf("scanout %ux%u\n\n", W, H);

	printf("A. culling -- left triangle is CCW, right triangle is CW\n");
	cull_case("no cull (control)",         0, 0, 1, 1, 1, buf);
	cull_case("cull BACK,  front CCW",     1, 0, 1, 1, 0, buf);
	cull_case("cull FRONT, front CCW",     1, 1, 1, 0, 1, buf);
	cull_case("cull BACK,  front CW",      1, 0, 0, 0, 1, buf);
	cull_case("cull FRONT, front CW",      1, 1, 0, 1, 0, buf);
	cull_case("no cull (repeat)",          0, 0, 1, 1, 1, buf);

	printf("\nB. perspective transform and near-plane clipping\n");
	projected_case("all inside the frustum", tri_inside, buf, ref);
	projected_case("one vertex behind the eye", tri_crossing, buf, ref);

	printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
	free(buf);
	free(ref);
	close(fd);
	return failures ? 1 : 0;
}
