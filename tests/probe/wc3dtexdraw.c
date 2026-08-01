// SPDX-License-Identifier: MIT
/*
 * P3 texture gate 2: SAMPLING.  Bind an uploaded texture to unit 0 and draw a
 * textured quad, then read the rendered pixels back out of the scanned-out
 * image and check that each screen quadrant carries the texel it should.
 *
 * Gate 1 (wc3dtex) proved the texture memory path: addressing, the 0x62
 * register group, the 0x36/0x42 packets and the verbatim R,G,B,A byte order.
 * It never bound a texture to a draw.  This gate adds exactly the state a
 * textured draw needs, all of it enumerated word-by-word in
 * findings/phase7_dri/p3_texture_state_frame_registers_2026-07-31.md:
 *
 *   - the sampler/target bind block (0x62380007 + 0x62000008 + address),
 *   - the eight geometry-side registers a textured draw changes (wrap control,
 *     texcoord function, vertex modes with the 0x60000 GL_TEXTURE_2D field,
 *     vertex/clip output functions, packed-vertex selector, geometry lighting
 *     control, cull functions),
 *   - the ST2+RGB3+XYZ3 vertex layout and its 0x74013403 begin word.
 *
 * The texture is four solid quadrants, so a correct sample is unambiguous and
 * every plausible failure is distinguishable rather than just "wrong":
 *
 *      s<0.5        s>0.5
 *   +------------+------------+
 *   |    RED     |   GREEN    |  t<0.5
 *   +------------+------------+
 *   |    BLUE    |   WHITE    |  t>0.5
 *   +------------+------------+
 *
 * A channel swizzle turns red into blue; a transpose exchanges the green and
 * blue quadrants; a wrap or address error repeats or shifts a quadrant; a dead
 * sampler leaves the black clear; and GL_MODULATE against the white vertex
 * colour must pass each texel through unchanged, so any modulation error shows
 * up as a darkened quadrant.
 *
 * The vertical mapping is deliberately NOT asserted: the clip-space-to-window y
 * sign is a viewport property that this driver settles elsewhere (Mesa takes it
 * from draw->viewports[0].scale[1]).  The gate requires the two left samples to
 * be the two s<0.5 colours and the two right samples the two s>0.5 colours,
 * each exactly once, and reports which vertical orientation it observed.
 *
 * Run only with:
 *   display_target=1 double_buffer=0 pbuffer_clear=0
 * Requires DRM master, so no X server or other master may hold the device.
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

#include <sys/ioctl.h>
#include <sys/mman.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../../wildcat_drm.h"
#include "../../wildcat_3d_client.h"

#define W 1280
#define H 1024
#define COMMAND_WORDS 4096
#define TEX_W 64
#define TEX_H 64

/* The textured quad's clip-space extent; s,t run 0..1 across it. */
#define QUAD 0.9f

static int fd;
static uint32_t fb_id;
static uint32_t fb_handle;
static unsigned stride_px;
static volatile const uint8_t *bar0;
static size_t bar0_size;
static int failures;

static uint32_t command[COMMAND_WORDS];
static struct wc3c_entry entries[WC3C_MAX_ENTRIES];
static struct wc3c_stream stream = {
	.words = command,
	.capacity = COMMAND_WORDS,
	.entries = entries,
	.entry_capacity = WC3C_MAX_ENTRIES,
};

struct rgb {
	uint8_t r, g, b;
};

static const struct rgb tex_red    = { 0xff, 0x00, 0x00 };
static const struct rgb tex_green  = { 0x00, 0xff, 0x00 };
static const struct rgb tex_blue   = { 0x00, 0x00, 0xff };
static const struct rgb tex_white  = { 0xff, 0xff, 0xff };

static void check(int condition, const char *what)
{
	printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		failures++;
}

static unsigned next_pow2(unsigned value)
{
	unsigned result = 1;

	while (result < value)
		result <<= 1;
	return result;
}

static int require_parameter(const char *name, const char *expected)
{
	char path[160];
	char value[32] = { 0 };
	FILE *file;

	snprintf(path, sizeof(path), "/sys/module/wildcat_kms/parameters/%s",
		 name);
	file = fopen(path, "r");
	if (!file) {
		perror(path);
		return 0;
	}
	if (!fgets(value, sizeof(value), file)) {
		perror(path);
		fclose(file);
		return 0;
	}
	fclose(file);
	value[strcspn(value, "\n")] = '\0';
	if (strcmp(value, expected)) {
		fprintf(stderr, "%s=%s, required %s\n", name, value, expected);
		return 0;
	}
	return 1;
}

static int do_modeset(void)
{
	struct drm_mode_create_dumb creq = { 0 };
	drmModeRes *res = drmModeGetResources(fd);
	drmModeConnector *conn = NULL;
	drmModeModeInfo mode;
	int i;
	int index = -1;
	int ret = 1;

	if (!res) {
		perror("GetResources");
		return 1;
	}
	for (i = 0; i < res->count_connectors && !conn; i++) {
		drmModeConnector *candidate =
			drmModeGetConnector(fd, res->connectors[i]);

		if (candidate &&
		    candidate->connection == DRM_MODE_CONNECTED &&
		    candidate->count_modes)
			conn = candidate;
		else if (candidate)
			drmModeFreeConnector(candidate);
	}
	if (!conn || !res->count_crtcs) {
		fprintf(stderr, "no connected connector with a mode\n");
		goto out;
	}
	for (i = 0; i < conn->count_modes; i++)
		if (conn->modes[i].hdisplay == W &&
		    conn->modes[i].vdisplay == H) {
			index = i;
			break;
		}
	if (index < 0) {
		fprintf(stderr, "required mode %ux%u is unavailable\n", W, H);
		goto out;
	}

	mode = conn->modes[index];
	creq.width = W;
	creq.height = H;
	creq.bpp = 32;
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq)) {
		perror("CREATE_DUMB");
		goto out;
	}
	fb_handle = creq.handle;
	if (drmModeAddFB(fd, W, H, 24, 32, creq.pitch, fb_handle, &fb_id)) {
		perror("AddFB");
		goto out;
	}
	if (drmModeSetCrtc(fd, res->crtcs[0], fb_id, 0, 0,
			   &conn->connector_id, 1, &mode)) {
		perror("SetCrtc");
		goto out;
	}
	printf("modeset=%ux%u@%u crtc=%u connector=%u\n",
	       W, H, mode.vrefresh, res->crtcs[0], conn->connector_id);
	ret = 0;
out:
	if (conn)
		drmModeFreeConnector(conn);
	drmModeFreeResources(res);
	return ret;
}

static void undo_modeset(void)
{
	if (fb_id)
		drmModeRmFB(fd, fb_id);
	if (fb_handle) {
		struct drm_mode_destroy_dumb dreq = {
			.handle = fb_handle,
		};

		drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
	}
}

static int map_bar0(void)
{
	const char *path = "/sys/class/drm/card0/device/resource0";
	int bar_fd = open(path, O_RDONLY);

	if (bar_fd < 0) {
		perror(path);
		return 1;
	}
	stride_px = next_pow2(W);
	bar0_size = (size_t)stride_px * H * 4;
	bar0 = mmap(NULL, bar0_size, PROT_READ, MAP_SHARED, bar_fd, 0);
	close(bar_fd);
	if (bar0 == MAP_FAILED) {
		bar0 = NULL;
		perror("mmap resource0");
		return 1;
	}
	return 0;
}

static struct rgb read_rgb(unsigned x, unsigned y)
{
	size_t offset = ((size_t)y * stride_px + x) * 4;
	struct rgb value;

	value.r = bar0[offset];
	value.g = bar0[offset + 1];
	value.b = bar0[offset + 2];
	return value;
}

static int rgb_equal(struct rgb a, struct rgb b)
{
	return a.r == b.r && a.g == b.g && a.b == b.b;
}

static const char *classify(struct rgb value)
{
	if (rgb_equal(value, tex_red))
		return "RED";
	if (rgb_equal(value, tex_green))
		return "GREEN";
	if (rgb_equal(value, tex_blue))
		return "BLUE";
	if (rgb_equal(value, tex_white))
		return "WHITE";
	if (!value.r && !value.g && !value.b)
		return "black";
	return "other";
}

/* Four solid quadrants: TL red, TR green, BL blue, BR white. */
static void fill_quadrants(uint8_t *texels)
{
	unsigned x, y;

	for (y = 0; y < TEX_H; y++) {
		for (x = 0; x < TEX_W; x++) {
			uint8_t *t = texels + ((size_t)y * TEX_W + x) * 4;
			const struct rgb *c;

			if (y < TEX_H / 2)
				c = x < TEX_W / 2 ? &tex_red : &tex_green;
			else
				c = x < TEX_W / 2 ? &tex_blue : &tex_white;
			t[0] = c->r;
			t[1] = c->g;
			t[2] = c->b;
			t[3] = 0xff;
		}
	}
}

static int tex_ioctl(struct drm_wildcat_texture *a)
{
	int ret;

	do {
		ret = ioctl(fd, DRM_IOCTL_WILDCAT_TEXTURE, a);
	} while (ret == -1 && (errno == EINTR || errno == EAGAIN));
	return ret;
}

static int wait_sequence(uint64_t sequence, uint32_t flags)
{
	struct drm_wildcat_wait wait = {
		.size = sizeof(wait),
		.flags = flags,
		.sequence = sequence,
		.timeout_ns = 1000000000ULL,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &wait);
}

/*
 * A DRAW's own sequence is the SOURCE-CONSUMED fence: it says the command
 * stream was read out of the BO, NOT that fragments have landed in the image.
 * Only SUBMIT_FINISH advances the render-finished fence.  Reading BAR0 after
 * the draw fence alone samples a framebuffer that is still being written --
 * which is exactly how this probe first reported "the DRAW completes but paints
 * nothing", and it cost a day of chasing the texture emitter.  wc3ddepth, the
 * one test that proves a triangle paints readable pixels, does this pairing.
 */
static int finish_render(uint64_t draw_sequence)
{
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_FINISH,
	};

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit))
		return -1;
	if (submit.out_sequence < draw_sequence) {
		errno = EIO;
		return -1;
	}
	return wait_sequence(submit.out_sequence, DRM_WILDCAT_WAIT_RENDER);
}

static int clear_color(uint32_t color)
{
	struct drm_wildcat_clear clear = {
		.size = sizeof(clear),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
		.color = color,
	};

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &clear))
		return -1;
	return wait_sequence(clear.out_sequence, 0);
}

struct command_bo {
	uint32_t handle;
	uint64_t size;
};

static struct command_bo upload_command(void)
{
	struct drm_mode_create_dumb creq = {
		.width = COMMAND_WORDS,
		.height = 1,
		.bpp = 32,
	};
	struct drm_mode_map_dumb mreq = { 0 };
	struct command_bo bo = { 0 };
	uint32_t *map;
	unsigned i;

	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq)) {
		perror("command CREATE_DUMB");
		return bo;
	}
	mreq.handle = creq.handle;
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq)) {
		perror("command MAP_DUMB");
		goto destroy;
	}
	map = mmap(NULL, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED,
		   fd, mreq.offset);
	if (map == MAP_FAILED) {
		perror("command mmap");
		goto destroy;
	}
	for (i = 0; i < stream.count; i++)
		map[i] = htole32(command[i]);
	munmap(map, creq.size);
	bo.handle = creq.handle;
	bo.size = creq.size;
	return bo;
destroy:
	drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB,
		 &(struct drm_mode_destroy_dumb){ .handle = creq.handle });
	return bo;
}

static void destroy_command(struct command_bo bo)
{
	if (bo.handle)
		drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB,
			 &(struct drm_mode_destroy_dumb){ .handle = bo.handle });
}

static int submit_draw(void)
{
	struct command_bo bo = upload_command();
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_DRAW,
		.command_words = stream.count,
		.num_entries = stream.entry_count,
		.entries = (uintptr_t)entries,
	};
	int ret;

	if (!bo.handle)
		return -1;
	submit.command_handle = bo.handle;
	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit);
	if (ret) {
		fprintf(stderr, "SUBMIT/DRAW: %s\n", strerror(errno));
		destroy_command(bo);
		return -1;
	}
	ret = wait_sequence(submit.out_sequence, 0);
	if (!ret)
		ret = finish_render(submit.out_sequence);
	destroy_command(bo);
	return ret;
}

/*
 * One quad as two triangles, s,t spanning the full texture across it, vertex
 * colour white so GL_MODULATE passes each texel through unchanged.
 */
static void put_st_vertex(float *v, float s, float t, float x, float y)
{
	v[0] = s;
	v[1] = t;
	v[2] = 1.0f;
	v[3] = 1.0f;
	v[4] = 1.0f;
	v[5] = x;
	v[6] = y;
	v[7] = 0.0f;
}

/*
 * When `constant_st` is set, every vertex carries the SAME texcoord instead of
 * the 0..1 ramp.  That distinguishes the two ways a textured draw can come out
 * as one flat texel: if the constant run samples the texel that constant names,
 * the hardware IS reading the per-vertex texcoord and the ramp is failing to
 * interpolate; if it still samples (0,0), the vertex texcoord is being ignored
 * altogether and the unit is using its current/default coordinate.
 */
static void emit_textured_quad(int constant_st, float cs, float ct)
{
	float v[6 * WC3C_ST_FLOATS_PER_VERTEX];
	float *p = v;
	unsigned i;

	put_st_vertex(p, 0.0f, 0.0f, -QUAD, -QUAD); p += 8;
	put_st_vertex(p, 1.0f, 0.0f,  QUAD, -QUAD); p += 8;
	put_st_vertex(p, 1.0f, 1.0f,  QUAD,  QUAD); p += 8;

	put_st_vertex(p, 0.0f, 0.0f, -QUAD, -QUAD); p += 8;
	put_st_vertex(p, 1.0f, 1.0f,  QUAD,  QUAD); p += 8;
	put_st_vertex(p, 0.0f, 1.0f, -QUAD,  QUAD);

	if (constant_st)
		for (i = 0; i < 6; i++) {
			v[i * WC3C_ST_FLOATS_PER_VERTEX + 0] = cs;
			v[i * WC3C_ST_FLOATS_PER_VERTEX + 1] = ct;
		}

	wc3c_emit_triangles_st(&stream, v, 6);
}

static void emit_plain_triangle(void)
{
	float v[3 * WC3C_FLOATS_PER_VERTEX] = {
		1.0f, 1.0f, 0.0f,  0.0f,  0.5f, 0.0f,
		1.0f, 1.0f, 0.0f, -0.5f, -0.5f, 0.0f,
		1.0f, 1.0f, 0.0f,  0.5f, -0.5f, 0.0f,
	};

	wc3c_emit_triangles(&stream, v, 3);
}

/*
 * The quad covers clip -QUAD..QUAD, so its window extent is
 * [(1-QUAD)/2*W, (1+QUAD)/2*W] and likewise in y.  Sample the centre of each
 * quarter of that region.
 */
static unsigned quad_coord(unsigned span, int upper)
{
	float lo = (1.0f - QUAD) * 0.5f * (float)span;
	float hi = (1.0f + QUAD) * 0.5f * (float)span;

	return (unsigned)(lo + (hi - lo) * (upper ? 0.75f : 0.25f));
}

static uint32_t texcoord_fn_override;

static int run_sampling_gate(int constant_st, float cs, float ct)
{
	unsigned left = quad_coord(W, 0), right = quad_coord(W, 1);
	unsigned top = quad_coord(H, 0), bottom = quad_coord(H, 1);
	struct rgb tl, tr, bl, br;
	int left_ok, right_ok, flipped;

	if (clear_color(0x00000000)) {
		fprintf(stderr, "CLEAR failed: %s\n", strerror(errno));
		return 1;
	}
	{
		const struct wc3c_texture_state tex = {
			.width = TEX_W,
			.height = TEX_H,
			.address = 0,
			.enabled = 1,
		};

		if (wc3c_emit_state_block(&stream, W, H)) {
			check(0, "textured state block builds");
			return 1;
		}
		wc3c_emit_texture_state(&stream, &tex, NULL);
		emit_textured_quad(constant_st, cs, ct);
		wc3c_emit_flush_trailer(&stream);
		if (stream.failed) {
			check(0, "textured draw stream builds");
			return 1;
		}
	}
	/*
	 * PROBE-ONLY override, never a driver default: retarget the texcoord
	 * function (register 51) to test which code routes the PER-VERTEX
	 * coordinate.  0xa0 is the vendor's no-texgen, identity-matrix value and
	 * is what the emitter ships; if the vertex texcoord only reaches the
	 * unit under a different code, this is how we find out without guessing
	 * in the emitter.
	 */
	if (texcoord_fn_override) {
		unsigned k;

		for (k = 0; k + 1 < stream.count; k++)
			if (command[k] == 0x1c019801) {
				printf("  override: texcoord function %#x -> %#x\n",
				       command[k + 1], texcoord_fn_override);
				command[k + 1] = texcoord_fn_override;
			}
	}
	printf("  stream: %u words, %u entries\n", stream.count,
	       stream.entry_count);
	if (submit_draw()) {
		check(0, "textured DRAW completes");
		return 1;
	}
	check(1, "textured DRAW completes");

	tl = read_rgb(left, top);
	tr = read_rgb(right, top);
	bl = read_rgb(left, bottom);
	br = read_rgb(right, bottom);
	printf("  (%4u,%4u)=%-5s  (%4u,%4u)=%-5s\n", left, top, classify(tl),
	       right, top, classify(tr));
	printf("  (%4u,%4u)=%-5s  (%4u,%4u)=%-5s\n", left, bottom,
	       classify(bl), right, bottom, classify(br));

	/* s<0.5 is red over blue; s>0.5 is green over white. */
	left_ok = (rgb_equal(tl, tex_red) && rgb_equal(bl, tex_blue)) ||
		  (rgb_equal(tl, tex_blue) && rgb_equal(bl, tex_red));
	right_ok = (rgb_equal(tr, tex_green) && rgb_equal(br, tex_white)) ||
		   (rgb_equal(tr, tex_white) && rgb_equal(br, tex_green));
	flipped = rgb_equal(tl, tex_blue);

	check(left_ok, "the two s<0.5 samples are the red and blue texels");
	check(right_ok, "the two s>0.5 samples are the green and white texels");
	if (left_ok && right_ok)
		printf("  vertical orientation: t %s window y\n",
		       flipped ? "increases upward (flipped)" : "follows");
	return left_ok && right_ok ? 0 : 1;
}

/*
 * CONTROL.  Exactly wc3c_build_draw(): state block, plain triangle, trailer,
 * with no texture state whatsoever.  This is the stream wc3dtest already proves
 * on hardware, run through THIS file's modeset, CLEAR, submit and BAR0 read, so
 * that a failure in the restore gate can be attributed to the texture emitter
 * rather than to the scaffolding around it.  Never skip this control: the whole
 * texture investigation hangs on the restore gate's result meaning what it says.
 */
static int run_plain_gate(int with_fragment_state)
{
	struct rgb centre;

	if (clear_color(0x00000000)) {
		fprintf(stderr, "CLEAR failed: %s\n", strerror(errno));
		return 1;
	}
	if (wc3c_emit_state_block(&stream, W, H)) {
		check(0, "plain state block builds");
		return 1;
	}
	/*
	 * wc3ddepth -- the one test that proves a triangle paints readable
	 * pixels -- emits a fragment/depth transition before its triangle, and
	 * the canonical state block does not.  This bisects whether that block
	 * is what actually enables fragments.
	 */
	if (with_fragment_state) {
		struct wc3c_fragment_state frag = {
			.depth_func = 7,	/* GL_ALWAYS */
			.alpha_func = 7,
			.depth_test = 1,
			.depth_write = 1,
		};

		wc3c_emit_fragment_state(&stream, &frag);
	}
	emit_plain_triangle();
	wc3c_emit_flush_trailer(&stream);
	if (stream.failed) {
		check(0, "plain stream builds");
		return 1;
	}
	if (submit_draw()) {
		check(0, "plain DRAW completes");
		return 1;
	}
	check(1, "plain DRAW completes");
	centre = read_rgb(W / 2, H / 2);
	printf("  centre (%4u,%4u)=%02x/%02x/%02x\n", W / 2, H / 2,
	       centre.r, centre.g, centre.b);
	check(rgb_equal(centre, (struct rgb){ 0xff, 0xff, 0x00 }),
	      "the control triangle paints the plain vertex colour");
	return rgb_equal(centre, (struct rgb){ 0xff, 0xff, 0x00 }) ? 0 : 1;
}

/*
 * Texturing must be restorable: the vendor clears the geometry-mode bit and
 * puts every output-function selector back, so an untextured draw right after a
 * textured one has to produce the plain vertex colour again.
 */
static int run_restore_gate(void)
{
	const struct wc3c_texture_state off = { .enabled = 0 };
	struct rgb centre;

	if (clear_color(0x00000000)) {
		fprintf(stderr, "CLEAR failed: %s\n", strerror(errno));
		return 1;
	}
	if (wc3c_emit_state_block(&stream, W, H)) {
		check(0, "restore state block builds");
		return 1;
	}
	wc3c_emit_texture_state(&stream, &off, NULL);
	emit_plain_triangle();
	wc3c_emit_flush_trailer(&stream);
	if (stream.failed) {
		check(0, "texture-disable stream builds");
		return 1;
	}
	if (submit_draw()) {
		check(0, "untextured DRAW after texture disable completes");
		return 1;
	}
	check(1, "untextured DRAW after texture disable completes");

	centre = read_rgb(W / 2, H / 2);
	printf("  centre (%4u,%4u)=%02x/%02x/%02x\n", W / 2, H / 2,
	       centre.r, centre.g, centre.b);
	check(rgb_equal(centre, (struct rgb){ 0xff, 0xff, 0x00 }),
	      "the disabled path paints the plain vertex colour");
	return rgb_equal(centre, (struct rgb){ 0xff, 0xff, 0x00 }) ? 0 : 1;
}

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/dri/card0";
	const char *which = argc > 2 ? argv[2] : NULL;
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	struct drm_wildcat_texture tex;
	uint8_t *texels;
	int ret = 1;

	fd = open(node, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(node);
		return 1;
	}
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) {
		perror("GET_INFO");
		goto close_fd;
	}
	printf("ABI %u.%u features %#llx\n", info.abi_major, info.abi_minor,
	       (unsigned long long)info.features);
	check(info.features & DRM_WILDCAT_FEATURE_TEXTURE_SAMPLE,
	      "FEATURE_TEXTURE_SAMPLE advertised");
	if (!(info.features & DRM_WILDCAT_FEATURE_TEXTURE_SAMPLE))
		goto close_fd;

	/* double_buffer is a bool parameter, so the module reports it as N. */
	if (!require_parameter("display_target", "1") ||
	    !require_parameter("double_buffer", "N") ||
	    !require_parameter("pbuffer_clear", "0"))
		goto close_fd;
	if (do_modeset() || map_bar0())
		goto undo;

	texels = malloc((size_t)TEX_W * TEX_H * 4);
	if (!texels)
		goto undo;
	fill_quadrants(texels);

	memset(&tex, 0, sizeof(tex));
	tex.size = sizeof(tex);
	tex.op = DRM_WILDCAT_TEX_ALLOC;
	tex.format = DRM_WILDCAT_TEX_FORMAT_RGBA8;
	tex.width = TEX_W;
	tex.height = TEX_H;
	if (tex_ioctl(&tex)) {
		perror("TEX_ALLOC");
		goto free_texels;
	}
	printf("TEX_ALLOC %ux%u RGBA8 -> address %u, %u blocks\n",
	       TEX_W, TEX_H, tex.address, tex.blocks);

	tex.op = DRM_WILDCAT_TEX_UPLOAD;
	tex.data = (uintptr_t)texels;
	tex.data_size = (size_t)TEX_W * TEX_H * 4;
	if (tex_ioctl(&tex)) {
		perror("TEX_UPLOAD");
		goto free_tex;
	}
	check(1, "TEX_UPLOAD of the quadrant pattern completes");

	/*
	 * argv[2] selects a single gate.  The two are independent probes and a
	 * failure in one must not be blamed on state the other left behind, so
	 * bring-up runs them separately before running them together.
	 */
	ret = 0;
	if (!which || !strcmp(which, "plain")) {
		printf("\n== control: plain untextured triangle ==\n");
		ret |= run_plain_gate(0);
	}
	if (which && !strncmp(which, "fn", 2)) {
		texcoord_fn_override = (uint32_t)strtoul(which + 2, NULL, 16);
		printf("\n== probe: texcoord function override %#x ==\n",
		       texcoord_fn_override);
		ret |= run_sampling_gate(0, 0.0f, 0.0f);
	}
	if (which && !strcmp(which, "stconst")) {
		printf("\n== probe: every vertex carries s,t = 0.99 ==\n");
		ret |= run_sampling_gate(1, 0.99f, 0.99f);
	}
	if (which && !strcmp(which, "plaindepth")) {
		printf("\n== control: plain triangle + fragment/depth block ==\n");
		ret |= run_plain_gate(1);
	}
	if (!which || !strcmp(which, "sample")) {
		printf("\n== textured quad ==\n");
		ret |= run_sampling_gate(0, 0.0f, 0.0f);
	}
	if (!which || !strcmp(which, "restore")) {
		printf("\n== texture disable and restore ==\n");
		ret |= run_restore_gate();
	}

free_tex:
	tex.op = DRM_WILDCAT_TEX_FREE;
	tex.data = 0;
	tex.data_size = 0;
	if (tex_ioctl(&tex))
		perror("TEX_FREE");
free_texels:
	free(texels);
undo:
	if (bar0)
		munmap((void *)bar0, bar0_size);
	undo_modeset();
close_fd:
	close(fd);
	printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
	return failures || ret ? 1 : 0;
}
