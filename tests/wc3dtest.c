// SPDX-License-Identifier: MIT
/*
 * wc3dtest — privileged diagnostic/negative-validation harness for the native
 * 3D submit ABI (DRM_IOCTL_WILDCAT_SUBMIT / WAIT, ABI 1.2). It exercises
 * validate -> kernel ring queue -> IRQ/poll DMA-consumed fence before the Mesa
 * Gallium driver exists. WAIT proves only that the source slot is reusable;
 * the opt-in kernel readback_probe provides separate pbuffer-pixel evidence.
 * It builds the Tomcat command stream by hand from
 * findings/phase7_dri/gl_post_2d_packet_vectors.tsv.
 *
 * Requires the geometry firmware resident: load the module with ucode=2.
 * Build on the target:
 *   gcc -O2 -I/usr/include/libdrm -o wc3dtest wc3dtest.c -ldrm
 * Run as root on a free CRTC:
 *   ./wc3dtest [/dev/dri/card0] [0003:00:02.0]
 *
 * The command stream is stored LITTLE-ENDIAN (the DMA/device word order),
 * built with htole32() so it is correct on the big-endian Blade too — this is
 * the userspace side of the one documented endian boundary.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <endian.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

/* --- UAPI (mirror of drm-wildcat/wildcat_drm.h) ---
 * GET_INFO requires size == sizeof(*info) exactly, so this mirror has to track
 * the header: max_texture_bytes replaced pad0 at ABI 1.13 (same size) and
 * tex_pool_bytes was appended at 1.15 (72 -> 80 bytes). */
struct drm_wildcat_get_info {
	uint32_t size, flags, abi_major, abi_minor;
	uint32_t pci_device_id, pci_subsystem_vendor, pci_subsystem_device, num_cougars;
	uint32_t firmware_mode, firmware_version, resident_group_a, resident_group_b;
	uint32_t max_command_bytes, max_texture_bytes;
	uint64_t features, vram_bytes, tex_pool_bytes;
};
#define DRM_WILDCAT_FEATURE_SUBMIT (1ULL << 2)
#define DRM_WILDCAT_GET_INFO 0x00
#define DRM_IOCTL_WILDCAT_GET_INFO DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_GET_INFO, struct drm_wildcat_get_info)

#define DRM_WILDCAT_SUBMIT_DRAW  1
#define DRM_WILDCAT_SUBMIT_CLEAR 2
#define DRM_WILDCAT_SUBMIT_SWAP  3
#define DRM_WILDCAT_SUBMIT_FINISH 4		/* ABI 1.3 fragment-pipeline drain */
#define DRM_WILDCAT_WAIT_RENDER  (1u << 0)	/* ABI 1.3 render-finished fence */
#define DRM_WILDCAT_CMD_STATE_TRANSFORM 1
#define DRM_WILDCAT_CMD_STATE_VIEWPORT  2
#define DRM_WILDCAT_CMD_STATE_CLIPCULL  3
#define DRM_WILDCAT_CMD_STATE_RASTER    4	/* 0x1c40/0x1c41/0x1c81 family */
#define DRM_WILDCAT_CMD_PRIM_TRIANGLES  5
#define DRM_WILDCAT_CMD_FLUSH_TRAILER   6
#define DRM_WILDCAT_CMD_STATE_VMODES    8	/* 0x1080xxxx family (vertex modes/state frame) */
struct drm_wildcat_cmd_entry { uint32_t type, offset_words, words, flags; };
struct drm_wildcat_submit {
	uint32_t size, flags, op, command_handle, command_offset, command_words,
		 num_entries, clear_color;
	uint64_t entries, out_sequence;
};
struct drm_wildcat_wait { uint32_t size, flags; uint64_t sequence, timeout_ns; };
#define DRM_WILDCAT_SUBMIT 0x02
#define DRM_WILDCAT_WAIT   0x03
#define DRM_IOCTL_WILDCAT_SUBMIT DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_SUBMIT, struct drm_wildcat_submit)
#define DRM_IOCTL_WILDCAT_WAIT   DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_WAIT, struct drm_wildcat_wait)

static int fd;
static volatile uint8_t *bar0;
static volatile uint8_t *bar2;		/* resource2 (32 MB) — possible 3D target aperture */
static size_t map2;
static uint32_t fb_handle;
static unsigned W, H, STRIDE_PX;
static int pass_count, fail_count;

#define THRASH_BYTES (4u << 20)
static volatile long *thrash;
static void cache_init(void) { thrash = malloc(THRASH_BYTES); if (thrash) memset((void *)thrash, 1, THRASH_BYTES); }
static void cache_flush(void) { volatile long s = 0; unsigned i; if (!thrash) return;
	for (i = 0; i < THRASH_BYTES / sizeof(long); i++)
		s += thrash[i];
	(void)s;
}
static uint32_t next_pow2(uint32_t v) { uint32_t p = 1; while (p < v) p <<= 1; return p; }
static void bar_rgb(unsigned x, unsigned y, uint8_t *r, uint8_t *g, uint8_t *b)
{ size_t off = ((size_t)y * STRIDE_PX + x) * 4; *r = bar0[off]; *g = bar0[off+1]; *b = bar0[off+2]; }
static void check(int cond, const char *what)
{ printf("  [%s] %s\n", cond ? "PASS" : "FAIL", what); if (cond) pass_count++; else fail_count++; }

/* Sample every `step` bytes of [base, base+nbytes) into snap (3 bytes/sample). */
static void bar_snapshot(const volatile uint8_t *base, size_t nbytes, size_t step, uint8_t *snap)
{
	size_t n = nbytes / step, i;
	for (i = 0; i < n; i++) {
		const volatile uint8_t *q = base + i * step;
		snap[i*3] = q[0]; snap[i*3+1] = q[1]; snap[i*3+2] = q[2];
	}
}
/* Diff current sampled bytes vs snap; print a summary; return changed count. */
static size_t bar_diff(const volatile uint8_t *base, size_t nbytes, size_t step,
		       const uint8_t *snap, const char *label)
{
	size_t n = nbytes / step, i, changed = 0, lo = (size_t)-1, hi = 0;
	int shown = 0;
	for (i = 0; i < n; i++) {
		size_t b = i * step;
		const volatile uint8_t *q = base + b;
		if (q[0]==snap[i*3] && q[1]==snap[i*3+1] && q[2]==snap[i*3+2]) continue;
		changed++;
		if (b < lo) lo = b;
		if (b > hi) hi = b;
		if (shown < 6) { printf("    [%s] changed @0x%zx: %02x%02x%02x -> %02x%02x%02x\n",
			label, b, snap[i*3],snap[i*3+1],snap[i*3+2], q[0],q[1],q[2]); shown++; }
	}
	printf("  DIFF[%s] (step %zu, %zu samples): %zu changed, byte range 0x%zx..0x%zx\n",
	       label, step, n, changed, lo==(size_t)-1?0:lo, hi);
	return changed;
}

/* --- command-stream builder (words stored LE) --- */
static uint32_t cmd[4096];		/* host-order scratch */
static uint32_t ncmd;
static struct drm_wildcat_cmd_entry ent[64];
static uint32_t nent;
static void emit(uint32_t w) { cmd[ncmd++] = w; }
static void emit_f(float f) { union { float f; uint32_t u; } u; u.f = f; emit(u.u); }
static void begin_entry(uint32_t type) { ent[nent].type = type; ent[nent].offset_words = ncmd; ent[nent].flags = 0; }
static void end_entry(void) { ent[nent].words = ncmd - ent[nent].offset_words; nent++; }

/* __TCDefaultBDUState @ DRI 0x233420 (203 words) — the render-context default
 * fragment/material image the vendor DMAs once per context. ABI 1.2 moved this
 * image into the kernel. It remains here only as the independent source parsed
 * by tests/check_wc3d_bootstrap.py; build_triangle() never emits it. */
static const uint32_t bdu_state[203] = {
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000,
	0x00000000, 0x00000000, 0x3f800000, 0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x3f800000, 0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x3f800000, 0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x3f800000, 0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x3e4ccccd, 0x3e4ccccd, 0x3e4ccccd, 0x00000000, 0x3f4ccccd, 0x3f4ccccd, 0x3f4ccccd, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x3f800000,
	0x00001030, 0xffffffff, 0x01ffff81, 0xffffffff, 0x01ffff81, 0xffffffff, 0x01ffff81, 0xffffffff,
	0x01ffff81, 0x0fffffff, 0x03f00000,
};

/* Build only the ABI 1.2 client-owned half: ordinary function-dispatch and
 * geometry state, a centred untextured/flat RGB triangle, and the exact finish
 * trailer. The kernel prepends context, BDU, SYSTEM, clip, colour and pbuffer
 * target state; the validator now rejects those historical client classes. */
static void build_triangle(uint32_t exec_fn, int order)
{
	uint32_t exec_word = (exec_fn << 22) | 0x70000401;	/* §4: fn=0x10 -> 0x74000401 */
	uint32_t iva = 0x70003400;				/* RGB3+XYZ3 format bits */
	uint32_t begin1 = (exec_word & 0x8ffffbfe) | iva | 3;	/* count=3 in bits[8:0] */
	float xscale = (float)W * 0.5f;
	float yscale = (float)H * 0.5f;
	float zscale = (float)(0.5 * 4294967040.0);	/* RHEL3 dwDepthMaxValue */
	/* 3 verts: RGB colour + NDC position. order 0 = colour-first [r,g,b,x,y,z]
	 * (§16); order 1 = position-first [x,y,z,r,g,b] (tests the IVA layout). */
	static const float V[3][6] = {
		{ 1,0,0,  0.0f,  0.8f, 0 },	/* red   top    */
		{ 0,1,0, -0.8f, -0.8f, 0 },	/* green bottom-left  */
		{ 0,0,1,  0.8f, -0.8f, 0 },	/* blue  bottom-right */
	};
	int i, v;

	ncmd = nent = 0;

	/* --- ordinary geometry, raster and function-dispatch packets --- */
	/* combined MVP transform = identity (transpose of identity = identity) */
	begin_entry(DRM_WILDCAT_CMD_STATE_TRANSFORM);
	emit(0x1d000010);
	for (i = 0; i < 16; i++) emit_f((i % 5) == 0 ? 1.0f : 0.0f);
	end_entry();

	/* Exact Solaris ogl_ifb_eval_vp_xform hardware viewport at (0,0), depth
	 * range [0,1]: positive Y, 4096.005 XY center bias, and a 0x7fffffff
	 * fixed-depth scale.  The vendor performs the center add in double. */
	begin_entry(DRM_WILDCAT_CMD_STATE_VIEWPORT);
	emit(0x10808006);
	emit_f(xscale); emit_f((float)((double)xscale + 4096.005));
	emit_f(yscale); emit_f((float)((double)yscale + 4096.005));
	emit_f(zscale); emit_f(zscale);
	/* The same Solaris validator appends this exact PassThrough block:
	 * fixed viewport origin, drawable extent, and live geometry mode. */
	emit(0x0040000b); emit(0x5b000002); emit(0x5a000000);
	emit(0x61000006); emit(0xfffffc00); emit(0xfffffc00);
	emit(0x64000001); emit((H - 1) << 16);
	emit(0x61000001); emit(0x80201000);
	emit(0x5a000001); emit(0x5b000001);
	end_entry();

	/* clip mode disabled */
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c010001); emit(0x000000da);
	end_entry();

	/* cull: none */
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c012801); emit(0x00000000);
	end_entry();

	/* triangle vertex functions (CCW, no cull) + packed (0x48, NOT 0x69) */
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c811003); emit(0x000000d0); emit(0x000000d1); emit(0x000000d1);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c014001); emit(0x00000048);
	end_entry();

	/* fresh-context raster state: polygon offset, mode and point defaults */
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c01d801); emit(0x00000000);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c41c002); emit(0x00000000); emit(0x00000000);
	end_entry();
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c421002); emit(0x3f000000); emit(0x0000000c);
	end_entry();

	/* vertex modes (front/back/frontNoLine/backNoLine/frontFill) */
	begin_entry(DRM_WILDCAT_CMD_STATE_VMODES);
	emit(0x1080b005);
	emit(0x20004302); emit(0x20004302); emit(0x20004302);
	emit(0x20004302); emit(0x20004300);
	end_entry();
	/* vertex output fn = 0xbc */
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c016801); emit(0x000000bc);
	end_entry();
	/* raster output fn = 0xb4 */
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c40e002); emit(0x000000b4); emit(0x000000b4);
	end_entry();
	/* clip output fn = 0x8f (SMOOTH default) */
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c40f002); emit(0x0000008f); emit(0x0000008f);
	end_entry();
	/* packed-vertex selector = __TC3VertexFunctionTable[0x40] */
	begin_entry(DRM_WILDCAT_CMD_STATE_CLIPCULL);
	emit(0x1c01d001); emit(0x0000001a);
	end_entry();

	/* cull functions (front/back), default 0xc4 (no cull) */
	begin_entry(DRM_WILDCAT_CMD_STATE_RASTER);
	emit(0x1c413002); emit(0x000000c4); emit(0x000000c4);
	end_entry();

	/* --- C. GL_TRIANGLES primitive: begin framing, 3 verts, end --- */
	begin_entry(DRM_WILDCAT_CMD_PRIM_TRIANGLES);
	emit(0x6201433a); emit(begin1);
	for (v = 0; v < 3; v++) {
		if (order == 2) {		/* DEGENERATE: all 3 verts coincident -> zero
						 * coverage; occlusion-probe control */
			emit_f(1); emit_f(0); emit_f(0);	/* colour */
			emit_f(0.0f); emit_f(0.0f); emit_f(0.0f);	/* same point */
		} else if (order == 0) {	/* colour-first [r,g,b,x,y,z] */
			for (i = 0; i < 6; i++) emit_f(V[v][i]);
		} else {			/* position-first [x,y,z,r,g,b] */
			emit_f(V[v][3]); emit_f(V[v][4]); emit_f(V[v][5]);
			emit_f(V[v][0]); emit_f(V[v][1]); emit_f(V[v][2]);
		}
	}
	emit(0x61c00000);
	end_entry();

	/* --- D. 7-word PassThrough flush trailer --- */
	begin_entry(DRM_WILDCAT_CMD_FLUSH_TRAILER);
	emit(0x00400006); emit(0x5b000002); emit(0x5a000000); emit(0x63800000);
	emit(0x00000000); emit(0x5a000001); emit(0x5b000001);
	end_entry();
}

/* Create a dumb BO, write the LE command stream into it, return its handle. */
static uint32_t upload_cmd(void)
{
	struct drm_mode_create_dumb creq = { .width = 1024, .height = 1, .bpp = 32 };
	struct drm_mode_map_dumb mreq = { 0 };
	uint32_t *p; unsigned i;

	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq)) { perror("cmd CREATE_DUMB"); return 0; }
	mreq.handle = creq.handle;
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq)) { perror("cmd MAP_DUMB"); return 0; }
	p = mmap(NULL, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mreq.offset);
	if (p == MAP_FAILED) { perror("cmd mmap"); return 0; }
	for (i = 0; i < ncmd; i++) p[i] = htole32(cmd[i]);	/* store LE */
	munmap(p, creq.size);
	return creq.handle;
}

static void dump_stream(void)
{
	unsigned i;
	printf("  command stream (%u words, %u entries, host-order):\n   ", ncmd, nent);
	for (i = 0; i < ncmd; i++) { printf(" %08x", cmd[i]); if ((i % 8) == 7) printf("\n   "); }
	printf("\n");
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

static int clear(uint32_t color)
{
	struct drm_wildcat_submit s = { .size = sizeof(s),
		.op = DRM_WILDCAT_SUBMIT_CLEAR, .clear_color = color };
	return submit_wait(&s);
}

/* Wait on the separate render-finished fence (never advanced by the DMA IRQ). */
static int wait_render(uint64_t seq, uint64_t timeout_ns)
{
	struct drm_wildcat_wait w = { .size = sizeof(w),
		.flags = DRM_WILDCAT_WAIT_RENDER, .sequence = seq,
		.timeout_ns = timeout_ns };
	return drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &w);
}

/* ABI 1.3 FINISH: drain the fragment pipeline, return the render-finished
 * sequence.  Zero on success means nothing had been submitted yet. */
static int finish(uint64_t *seq)
{
	struct drm_wildcat_submit s = { .size = sizeof(s),
		.op = DRM_WILDCAT_SUBMIT_FINISH };
	int r = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s);

	*seq = r ? 0 : s.out_sequence;
	return r;
}

int main(int argc, char **argv)
{
	const char *card = argc > 1 ? argv[1] : "/dev/dri/card0";
	const char *pci = argc > 2 ? argv[2] : "0003:00:02.0";
	char path[256];
	drmModeRes *res;
	drmModeConnector *conn = NULL;
	drmModeModeInfo mode;
	struct drm_mode_create_dumb creq = { 0 };
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	uint32_t crtc_id, cmd_handle;
	int i, bar_fd;
	size_t map;
	uint8_t r, g, b;

	fd = open(card, O_RDWR | O_CLOEXEC);
	if (fd < 0) { perror("open card"); return 1; }
	drmSetMaster(fd);

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) { perror("GET_INFO"); return 1; }
	printf("pre-modeset ABI %u.%u  features %#llx  max_command_bytes %u  firmware_mode %u\n",
	       info.abi_major, info.abi_minor, (unsigned long long)info.features,
	       info.max_command_bytes, info.firmware_mode);

	res = drmModeGetResources(fd);
	if (!res) { perror("GetResources"); return 1; }
	for (i = 0; i < res->count_connectors; i++) {
		conn = drmModeGetConnector(fd, res->connectors[i]);
		if (conn && conn->connection == DRM_MODE_CONNECTED && conn->count_modes) break;
		drmModeFreeConnector(conn); conn = NULL;
	}
	if (!conn) { fprintf(stderr, "no connected connector\n"); return 1; }
	/* First hardware proof uses the exact geometry covered by the independent
	 * kernel-bootstrap oracle. Do not silently test a different target. */
	for (i = 0; i < conn->count_modes; i++)
		if (conn->modes[i].hdisplay == 1280 &&
		    conn->modes[i].vdisplay == 1024)
			break;
	if (i == conn->count_modes) {
		fprintf(stderr, "oracle mode 1280x1024 is unavailable\n");
		return 1;
	}
	mode = conn->modes[i];
	W = mode.hdisplay; H = mode.vdisplay; STRIDE_PX = next_pow2(W);
	crtc_id = res->crtcs[0];
	printf("mode %ux%u, hw stride %u px\n", W, H, STRIDE_PX);

	creq.width = W; creq.height = H; creq.bpp = 32;
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq)) { perror("CREATE_DUMB"); return 1; }
	fb_handle = creq.handle;
	{ uint32_t fb_id;
	  if (drmModeAddFB(fd, W, H, 24, 32, creq.pitch, fb_handle, &fb_id)) { perror("AddFB"); return 1; }
	  if (drmModeSetCrtc(fd, crtc_id, fb_id, 0, 0, &conn->connector_id, 1, &mode)) { perror("SetCrtc"); return 1; } }

	info = (struct drm_wildcat_get_info){ .size = sizeof(info) };
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) { perror("GET_INFO after modeset"); return 1; }
	printf("post-modeset ABI %u.%u  features %#llx  max_command_bytes %u  firmware_mode %u\n",
	       info.abi_major, info.abi_minor, (unsigned long long)info.features,
	       info.max_command_bytes, info.firmware_mode);
	check(info.features & DRM_WILDCAT_FEATURE_SUBMIT,
	      "FEATURE_SUBMIT advertised after kernel target planning");
	if (!(info.features & DRM_WILDCAT_FEATURE_SUBMIT))
		printf("  (kernel target/geometry/DMA gate remains closed)\n");

	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/resource0", pci);
	bar_fd = open(path, O_RDONLY);
	if (bar_fd < 0) { perror(path); return 1; }
	{ off_t bsz = lseek(bar_fd, 0, SEEK_END); lseek(bar_fd, 0, SEEK_SET);
	  map = (bsz > 0) ? (size_t)bsz : (size_t)STRIDE_PX * H * 4; }
	if (map > 0x08000000) map = 0x08000000;	/* cap 128 MB (full BAR0) */
	bar0 = mmap(NULL, map, PROT_READ, MAP_SHARED, bar_fd, 0);
	if (bar0 == MAP_FAILED) { perror("mmap resource0"); return 1; }
	/* Also map BAR2 (resource2, 32 MB) — a candidate 3D render aperture the
	 * driver does not use; scanned in the triangle diff to catch a 3D target
	 * that isn't the BAR0 IMAGE0 scanout. Best-effort (skip if absent). */
	{ char p2[256]; int f2;
	  snprintf(p2, sizeof(p2), "/sys/bus/pci/devices/%s/resource2", pci);
	  f2 = open(p2, O_RDONLY);
	  if (f2 >= 0) { off_t s2 = lseek(f2, 0, SEEK_END); lseek(f2, 0, SEEK_SET);
	    map2 = (s2 > 0) ? (size_t)s2 : 0;
	    if (map2) { bar2 = mmap(NULL, map2, PROT_READ, MAP_SHARED, f2, 0);
	      if (bar2 == MAP_FAILED) { bar2 = NULL; map2 = 0; } }
	    close(f2); }
	  printf("mapped BAR0 %zu MB, BAR2 %zu MB\n", map>>20, map2>>20); }
	cache_init();

	/* 1. native CLEAR through SUBMIT: fill red, read back centre */
	printf("\n== native clear (SUBMIT/CLEAR) ==\n");
	{
		int ret = clear(0x00ff0000);
		cache_flush(); bar_rgb(W/2, H/2, &r, &g, &b);
		printf("  clear red ret %d, centre %02x%02x%02x\n", ret, r, g, b);
		check(ret == 0 && r == 0xff && g == 0 && b == 0, "clear fills red");
	}
	{
		int ret = clear(0x00003f7f);
		cache_flush(); bar_rgb(W/4, H/4, &r, &g, &b);
		printf("  clear teal ret %d, sample %02x%02x%02x\n", ret, r, g, b);
		check(ret == 0 && r == 0x00 && g == 0x3f && b == 0x7f, "clear fills teal");
	}

	/* 1b. ABI 1.3 render-finished boundary with NO 3D target ever bound.
	 * OPT-IN ("./wc3dtest card pci finish"): the fragment flush/read chain is
	 * only hardware-proved after a DRAW has bound the pbuffer target, so a
	 * cold FINISH is a separate experiment and is kept out of the safe gate. */
	printf("\n== cold render finish (SUBMIT/FINISH + WAIT|RENDER) %s ==\n",
	       (argc > 3 && !strcmp(argv[3], "finish")) ? "" :
	       "[skipped — pass 'finish' to opt in]");
	if (argc > 3 && !strcmp(argv[3], "finish")) {
		uint64_t fin_seq = 0;
		int ret = finish(&fin_seq);
		int wret = ret ? -1 : wait_render(fin_seq, 1000000000ULL);

		printf("  FINISH ret %d seq %llu, WAIT|RENDER ret %d\n",
		       ret, (unsigned long long)fin_seq, wret);
		check(ret == 0 && fin_seq != 0 && wret == 0,
		      "cold FINISH drains fragments and publishes the render fence");
		if (ret) {
			fprintf(stderr, "  *** cold FINISH failed (%s): possible engine fault — sync and REBOOT before further engine ops ***\n",
				strerror(errno));
			exit(2);
		}
	}

	/* 2. native triangle through SUBMIT/DRAW.
	 * OPT-IN only ("./wc3dtest card pci triangle"). Userspace emits ordinary
	 * state/primitive/trailer words only; ABI 1.2 prepends the oracle-verified
	 * privileged bootstrap and private pbuffer target in the kernel. Run only
	 * with nofbdev=1 so a wedge reboots instead of cascading through fbdev. */
	int try_tri = (argc > 3 &&
		       (!strcmp(argv[3], "triangle") ||
			!strcmp(argv[3], "triangle2")));
	int repeat_tri = (argc > 3 && !strcmp(argv[3], "triangle2"));
	printf("\n== native triangle (SUBMIT/DRAW) %s ==\n",
	       try_tri ? "" : "[skipped — pass 'triangle' to opt in; CAN PANIC]");
	if (try_tri && (info.features & DRM_WILDCAT_FEATURE_SUBMIT)) {
		uint32_t sweep_fn = (argc > 4) ? (uint32_t)strtoul(argv[4], NULL, 0) : 0x10;
		int sweep_order = (argc > 5) ? atoi(argv[5]) : 0;
		clear(0x00202020);			/* dark background */
		printf("  config: exec_fn=0x%x vertex_order=%d\n", sweep_fn, sweep_order);
		build_triangle(sweep_fn, sweep_order);
		dump_stream();
		cmd_handle = upload_cmd();
		if (cmd_handle) {
			struct drm_wildcat_submit s = { .size = sizeof(s),
				.op = DRM_WILDCAT_SUBMIT_DRAW, .command_handle = cmd_handle,
				.command_offset = 0, .command_words = ncmd,
				.num_entries = nent, .entries = (uintptr_t)ent };
			/* The ABI 1.2 DRAW target is a private tiled pbuffer and may not
			 * decode through either CPU aperture. These scans are observations,
			 * not the rendering verdict; use kernel readback_probe=1 for an
			 * actual pbuffer pixel. */
			const size_t STEP = 8 * 4;		/* sample every 8 px */
			uint8_t *snap0 = malloc(map / STEP * 3);
			uint8_t *snap2 = (bar2 && map2) ? malloc(map2 / STEP * 3) : NULL;
			size_t ch0 = 0, ch2 = 0;
			int ret, draw_errno;
			cache_flush();
			if (snap0) bar_snapshot(bar0, map, STEP, snap0);
			if (snap2) bar_snapshot(bar2, map2, STEP, snap2);
			ret = submit_wait(&s);
			draw_errno = ret ? errno : 0;
			printf("  DRAW ret %d (errno %d %s) seq %llu\n", ret, draw_errno,
			       draw_errno ? strerror(draw_errno) : "-",
			       (unsigned long long)s.out_sequence);
			cache_flush();
			if (snap0) ch0 = bar_diff(bar0, map, STEP, snap0, "BAR0");
			if (snap2) ch2 = bar_diff(bar2, map2, STEP, snap2, "BAR2");
			free(snap0); free(snap2);
			printf("  CPU-visible aperture changes: %zu%s\n", ch0 + ch2,
			       ch0 + ch2 ? "" :
			       " (expected to be inconclusive for the private pbuffer)");
			check(ret == 0, "DRAW accepted + source DMA consumed");
			/* WEDGE GUARD: a non-zero DRAW means the engine timed out /
			 * wedged. Do NOT issue any further engine op (a CLEAR/modeset
			 * into a wedged engine is the fatal Cheetah-bus-error cascade).
			 * Bail immediately with a distinct code so the caller reboots. */
			/* A validator/argument rejection (EINVAL/EPERM/ENOENT) never
			 * reaches the engine — safe to retry in the same boot. Only a
			 * timeout means the engine actually wedged. */
			if (ret && (draw_errno == EINVAL || draw_errno == EPERM ||
				    draw_errno == ENOENT || draw_errno == EOPNOTSUPP)) {
				fprintf(stderr, "  *** REJECTED by the kernel validator (%s) — engine untouched, safe to retry ***\n",
					strerror(draw_errno));
				exit(3);
			}
			if (ret) {
				fprintf(stderr, "  *** WEDGE (DRAW ret %d, %s): engine dead — REBOOT before any further engine op ***\n",
					ret, strerror(draw_errno));
				exit(2);
			}
			/* The two fences must be distinct: source-DMA consumption
			 * (already proved by submit_wait above) must NOT advance the
			 * render-finished point; only FINISH may. */
			{
				uint64_t draw_seq = s.out_sequence, fin_seq = 0;
				int early = wait_render(draw_seq, 0);
				int fret, wret;

				printf("  WAIT|RENDER before FINISH: ret %d (errno %d %s)\n",
				       early, early ? errno : 0,
				       early ? strerror(errno) : "-");
				check(early != 0,
				      "DMA consumption does not advance the render fence");
				fret = finish(&fin_seq);
				wret = fret ? -1 :
				       wait_render(fin_seq, 1000000000ULL);
				printf("  FINISH ret %d seq %llu (draw seq %llu), WAIT|RENDER ret %d\n",
				       fret, (unsigned long long)fin_seq,
				       (unsigned long long)draw_seq, wret);
				check(fret == 0 && fin_seq >= draw_seq && wret == 0,
				      "FINISH drains the triangle and publishes its render fence");
				if (fret) {
					fprintf(stderr, "  *** post-DRAW FINISH failed (%s): sync and REBOOT before further engine ops ***\n",
						strerror(errno));
					exit(2);
				}
				/* Present the frame.  On a display target this is
				 * the drain; nothing is copied or flipped. */
				{
					struct drm_wildcat_submit sw = {
						.size = sizeof(sw),
						.op = DRM_WILDCAT_SUBMIT_SWAP };
					int sret = drmIoctl(fd,
						DRM_IOCTL_WILDCAT_SUBMIT, &sw);
					int swret = sret ? -1 :
						wait_render(sw.out_sequence,
							    1000000000ULL);

					printf("  SWAP ret %d seq %llu, WAIT|RENDER ret %d\n",
					       sret,
					       (unsigned long long)sw.out_sequence,
					       swret);
					check(sret == 0 &&
					      sw.out_sequence >= draw_seq,
					      "SWAP presents and orders the frame");
				}
			}
			if (repeat_tri) {
				/*
				 * Same userspace object and context, no intervening
				 * modeset: this must take the kernel's 46-word
				 * later-submit prefix rather than the 1871-word virgin
				 * bootstrap.
				 */
				s.out_sequence = 0;
				ret = submit_wait(&s);
				draw_errno = ret ? errno : 0;
				printf("  DRAW2 ret %d (errno %d %s) seq %llu\n",
				       ret, draw_errno,
				       draw_errno ? strerror(draw_errno) : "-",
				       (unsigned long long)s.out_sequence);
				check(ret == 0,
				      "DRAW2 accepted + later-prefix DMA consumed");
				if (ret && (draw_errno == EINVAL ||
					    draw_errno == EPERM ||
					    draw_errno == ENOENT ||
					    draw_errno == EOPNOTSUPP)) {
					fprintf(stderr, "  *** DRAW2 REJECTED by the kernel validator (%s) — engine untouched, safe to retry ***\n",
						strerror(draw_errno));
					exit(3);
				}
				if (ret) {
					fprintf(stderr, "  *** DRAW2 WEDGE (ret %d, %s): engine dead — REBOOT before any further engine op ***\n",
						ret, strerror(draw_errno));
					exit(2);
				}
			}
			drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB,
				 &(struct drm_mode_destroy_dumb){ .handle = cmd_handle });
		}
	} else {
		printf("  skipped (FEATURE_SUBMIT not set)\n");
	}

	/* 3. negative validation */
	printf("\n== negative validation (all must be rejected) ==\n");
	{
		struct drm_wildcat_submit s;
		s = (struct drm_wildcat_submit){ .size = 4, .op = DRM_WILDCAT_SUBMIT_CLEAR };
		check(drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s) != 0, "reject bad size");
		s = (struct drm_wildcat_submit){ .size = sizeof(s), .op = DRM_WILDCAT_SUBMIT_CLEAR, .flags = 1 };
		check(drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s) != 0, "reject nonzero flags");
		s = (struct drm_wildcat_submit){ .size = sizeof(s), .op = 99 };
		check(drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s) != 0, "reject bad op");
		s = (struct drm_wildcat_submit){ .size = sizeof(s), .op = DRM_WILDCAT_SUBMIT_CLEAR,
			.command_handle = fb_handle };
		check(drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s) != 0, "reject handle set on CLEAR");
		s = (struct drm_wildcat_submit){ .size = sizeof(s), .op = DRM_WILDCAT_SUBMIT_DRAW,
			.command_handle = fb_handle, .command_words = 0xffffff, .num_entries = 1,
			.entries = (uintptr_t)ent };
		check(drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s) != 0, "reject oversized command_words");
		s = (struct drm_wildcat_submit){ .size = sizeof(s), .op = DRM_WILDCAT_SUBMIT_DRAW,
			.command_handle = 0x0badf00d, .command_words = 8, .num_entries = 1,
			.entries = (uintptr_t)ent };
		check(drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s) != 0, "reject invalid command handle");
		/* ABI 1.3 surface */
		s = (struct drm_wildcat_submit){ .size = sizeof(s),
			.op = DRM_WILDCAT_SUBMIT_FINISH, .clear_color = 1 };
		check(drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s) != 0,
		      "reject clear_color set on FINISH");
		s = (struct drm_wildcat_submit){ .size = sizeof(s),
			.op = DRM_WILDCAT_SUBMIT_FINISH, .command_handle = fb_handle };
		check(drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &s) != 0,
		      "reject handle set on FINISH");
		{
			struct drm_wildcat_wait w = { .size = sizeof(w),
				.flags = ~DRM_WILDCAT_WAIT_RENDER, .sequence = 0 };
			check(drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &w) != 0,
			      "reject unknown WAIT flags");
		}
	}

	printf("\n== summary: %d passed, %d failed ==\n", pass_count, fail_count);
	munmap((void *)bar0, map);
	drmModeFreeConnector(conn);
	drmModeFreeResources(res);
	close(fd);
	return fail_count ? 1 : 0;
}
