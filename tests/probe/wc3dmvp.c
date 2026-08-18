// SPDX-License-Identifier: MIT
/*
 * wc3dmvp -- does execution function 0x10 apply the MVP matrix?
 *
 * Our driver emits the combined-transform packet (0x1d000010 + 16 floats) on
 * every frame and always fills it with identity, because the client hands the
 * hardware pre-transformed NDC positions.  The RHEL3 decompilation
 * (findings/phase7_dri/hw_transform_chain_2026-08-09.md) shows the vendor
 * computes MV*P on the CPU once per matrix change and ships it through this
 * exact packet, and that its vertex-function table maps the plainest vertex
 * state to the same execution function 0x10 we hardcode.  That makes it very
 * likely 0x10 transforms -- but the microcode body was never read, so it is an
 * inference.
 *
 * This settles it on hardware at minimal risk: the packet framing, the vertex
 * stream shape, the execution function and every other piece of state are
 * byte-identical to the proven wc3dtest triangle.  ONLY the 16 matrix floats
 * change.  A malformed vertex stream is what wedges the geometry engine; this
 * is not one.
 *
 * Each case clears to black, draws the standard triangle, reads the frame back
 * and reports the bounding box of non-background pixels:
 *
 *   identity   control -- must match wc3dtest's triangle
 *   scale 0.5  diagonal, so transpose-invariant.  If the box halves about the
 *              centre, 0x10 applies the matrix.  This is the headline result.
 *   tx @ m[3]  translation in the slot the vendor's transpose puts it in
 *              (stateframe.flM03 <- mvp.flM30 <- GL element[12] = tx)
 *   tx @ m[12] the other convention, to disambiguate if m[3] does nothing
 *
 * Needs DRM master, so stop X first.
 *
 * Build on the blade:
 *   gcc -O2 -Wall -I/usr/include/libdrm -I/root/wildcat -o wc3dmvp wc3dmvp.c -ldrm
 */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/mman.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../wildcat_drm.h"

static int fd;
static unsigned W, H;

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

/*
 * Byte-identical to wc3dtest's build_triangle(0x10, order 0) except that the
 * 16 transform floats come from `mvp`, in the order the vendor emits them:
 * mvp[0..15] = M00,M01,M02,M03,M10,...,M33 of the ALREADY-TRANSPOSED matrix,
 * i.e. exactly the 16 words that follow 0x1d000010 on the wire.
 */
static void build_triangle(const float mvp[16])
{
	uint32_t exec_word = (0x10u << 22) | 0x70000401;
	uint32_t iva = 0x70003400;			/* RGB3+XYZ3 */
	uint32_t begin1 = (exec_word & 0x8ffffbfe) | iva | 3;
	float xscale = (float)W * 0.5f;
	float yscale = (float)H * 0.5f;
	float zscale = (float)(0.5 * 4294967040.0);	/* RHEL3 dwDepthMaxValue */
	static const float V[3][6] = {
		{ 1,0,0,  0.0f,  0.8f, 0 },	/* red   top          */
		{ 0,1,0, -0.8f, -0.8f, 0 },	/* green bottom-left  */
		{ 0,0,1,  0.8f, -0.8f, 0 },	/* blue  bottom-right */
	};
	int i, v;

	ncmd = nent = 0;

	begin_entry(DRM_WILDCAT_CMD_STATE_TRANSFORM);
	emit(0x1d000010);
	for (i = 0; i < 16; i++) emit_f(mvp[i]);	/* <-- the only variable */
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
	emit(0x1c012801); emit(0x00000000);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c811003); emit(0x000000d0); emit(0x000000d1); emit(0x000000d1);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c014001); emit(0x00000048);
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
	for (v = 0; v < 3; v++)
		for (i = 0; i < 6; i++) emit_f(V[v][i]);
	emit(0x61c00000);
	end_entry();

	begin_entry(DRM_WILDCAT_CMD_FLUSH_TRAILER);
	emit(0x00400006); emit(0x5b000002); emit(0x5a000000); emit(0x63800000);
	emit(0x00000000); emit(0x5a000001); emit(0x5b000001);
	end_entry();
}

static uint32_t upload_cmd(void)
{
	struct drm_mode_create_dumb creq = { .width = 1024, .height = 1, .bpp = 32 };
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

/* Bounding box and pixel count of everything that is not the black clear. */
static int measure(uint32_t *buf, const char *label)
{
	struct drm_wildcat_readback rb = { .size = sizeof(rb),
		.x = 0, .y = 0, .width = W, .height = H, .stride = W * 4,
		.data = (uintptr_t)buf, .data_size = (uint64_t)W * H * 4 };
	unsigned x, y, minx = W, miny = H, maxx = 0, maxy = 0, n = 0;

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &rb)) {
		printf("  %-22s READBACK failed: %s\n", label, strerror(errno));
		return -1;
	}
	for (y = 0; y < H; y++)
		for (x = 0; x < W; x++)
			if ((buf[(size_t)y * W + x] & 0x00ffffff) != 0) {
				n++;
				if (x < minx) minx = x;
				if (x > maxx) maxx = x;
				if (y < miny) miny = y;
				if (y > maxy) maxy = y;
			}
	if (!n) {
		printf("  %-22s NOTHING DRAWN\n", label);
		return 0;
	}
	printf("  %-22s bbox x[%u..%u] y[%u..%u]  %ux%u  centre(%.1f,%.1f)  %u px\n",
	       label, minx, maxx, miny, maxy, maxx - minx + 1, maxy - miny + 1,
	       (minx + maxx) / 2.0, (miny + maxy) / 2.0, n);
	return 0;
}

static int run_case(const char *label, const float mvp[16], uint32_t *buf)
{
	struct drm_wildcat_submit s = { .size = sizeof(s),
		.op = DRM_WILDCAT_SUBMIT_DRAW };
	uint32_t h;

	if (clear_black()) { printf("  %-22s CLEAR failed\n", label); return -1; }
	build_triangle(mvp);
	h = upload_cmd();
	if (!h) { printf("  %-22s command BO failed\n", label); return -1; }
	s.command_handle = h;
	s.command_words = ncmd;
	s.num_entries = nent;
	s.entries = (uint64_t)(uintptr_t)ent;
	if (submit_wait(&s)) { printf("  %-22s DRAW failed: %s\n", label, strerror(errno)); return -1; }
	if (finish_drain()) { printf("  %-22s FINISH failed\n", label); return -1; }
	return measure(buf, label);
}

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/dri/card0";
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	float m[16];
	uint32_t *buf;
	drmModeRes *res;
	unsigned i;

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) { perror(node); return 1; }
	if (drmSetMaster(fd) && errno != EINVAL && errno != EACCES) perror("drmSetMaster");
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) { perror("GET_INFO"); return 1; }
	if (!(info.features & DRM_WILDCAT_FEATURE_READBACK)) {
		fprintf(stderr, "no READBACK feature\n"); return 1;
	}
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
	if (!buf) return 1;

	printf("wc3dmvp: does exec function 0x10 apply the 0x1d000010 matrix?\n");
	printf("scanout %ux%u; triangle is NDC (0,0.8) (-0.8,-0.8) (0.8,-0.8)\n\n", W, H);

	/* 1. identity -- the control; must reproduce wc3dtest's triangle */
	for (i = 0; i < 16; i++) m[i] = (i % 5) == 0 ? 1.0f : 0.0f;
	run_case("identity (control)", m, buf);

	/* 2. uniform scale 0.5 -- diagonal, so the transpose cannot matter.
	 *    If the box halves about the centre, 0x10 applies the matrix. */
	for (i = 0; i < 16; i++) m[i] = (i % 5) == 0 ? 1.0f : 0.0f;
	m[0] = 0.5f; m[5] = 0.5f;
	run_case("scale 0.5 (x,y)", m, buf);

	/* 3. translate x by +0.5 in the slot the vendor's transpose produces */
	for (i = 0; i < 16; i++) m[i] = (i % 5) == 0 ? 1.0f : 0.0f;
	m[3] = 0.5f;
	run_case("translate x @ m[3]", m, buf);

	/* 4. ... and in the other convention's slot */
	for (i = 0; i < 16; i++) m[i] = (i % 5) == 0 ? 1.0f : 0.0f;
	m[12] = 0.5f;
	run_case("translate x @ m[12]", m, buf);

	/* 5. identity again -- proves nothing latched and state is restored */
	for (i = 0; i < 16; i++) m[i] = (i % 5) == 0 ? 1.0f : 0.0f;
	run_case("identity (repeat)", m, buf);

	free(buf);
	close(fd);
	return 0;
}
