// SPDX-License-Identifier: MIT
/*
 * Texture gate 2: SAMPLING.  Bind an uploaded texture to unit 0 and draw a
 * textured quad, then read the rendered pixels back out of the scanned-out
 * image and check that each screen quadrant carries the texel it should.
 *
 * Gate 1 (wc3dtex) proved the texture memory path: addressing, the 0x62
 * register group, the 0x36/0x42 packets and the verbatim R,G,B,A byte order.
 * It never bound a texture to a draw.  This gate adds exactly the state a
 * textured draw needs, all of it enumerated word-by-word in
 * docs/11-textures.md section 11.6:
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

#include "../../wildcat_bar_guard.h"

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
static uint32_t texture_address;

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
	wc_bar_check();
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

/*
 * The kernel copies the stream out of our own memory (ABI 1.28), so it only has
 * to be contiguous and little-endian -- no GEM object and no mapping.  This used
 * to create a dumb BO, map it, write the words, unmap it and pass the handle,
 * which on a big-endian host was thirty lines to say htole32().
 */
static uint32_t command_le[COMMAND_WORDS];

static const void *pack_command_le(void)
{
	unsigned i;

	for (i = 0; i < stream.count; i++)
		command_le[i] = htole32(command[i]);
	return command_le;
}

static int submit_draw(void)
{
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_DRAW,
		.command_words = stream.count,
		.num_entries = stream.entry_count,
		.entries = (uintptr_t)entries,
		.commands = (uintptr_t)pack_command_le(),
	};
	int ret;

	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit);
	if (ret) {
		fprintf(stderr, "SUBMIT/DRAW: %s\n", strerror(errno));
		return -1;
	}
	ret = wait_sequence(submit.out_sequence, 0);
	if (!ret)
		ret = finish_render(submit.out_sequence);
	return ret;
}

/*
 * One quad as two triangles, s,t spanning the full texture across it, vertex
 * colour white so GL_MODULATE passes each texel through unchanged.
 */
static float quad_cr = 1.0f, quad_cg = 1.0f, quad_cb = 1.0f;
static float quad_st_lo = 0.0f, quad_st_hi = 1.0f;

static void put_st_vertex(float *v, float s, float t, float x, float y)
{
	v[0] = quad_st_lo + s * (quad_st_hi - quad_st_lo);
	v[1] = quad_st_lo + t * (quad_st_hi - quad_st_lo);
	v[2] = quad_cr;
	v[3] = quad_cg;
	v[4] = quad_cb;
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
/* Reading BAR0 between the CLEAR and the DRAW perturbs the draw, so the
 * stale-clear diagnostic is opt-in.  See the findings. */
static int probe_clear_check;
/*
 * Whether a textured draw has actually been issued in this process.  The
 * restore gate needs this to declare a HONEST prev_enabled: hardcoding 1 when
 * nothing was ever enabled asks the emitter for a teardown of a state that was
 * never entered, which is a different case from a real transition and behaves
 * differently on hardware.
 */
static int texturing_was_enabled;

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
			.address = texture_address,
			.enabled = 1,
		};

		if (wc3c_emit_state_block(&stream, W, H)) {
			check(0, "textured state block builds");
			return 1;
		}
		wc3c_emit_texture_state(&stream, &tex, NULL);
		texturing_was_enabled = 1;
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
 * Sampler-state gate.  Draws the quad with an explicit wc3c_texture_state and
 * reports the four quarter samples plus the exact centre.  The centre matters
 * for filtering: s=t=0.5 lands on the texel boundary, so NEAREST returns one
 * saturated quadrant texel and LINEAR returns the blend of all four.
 *
 * Word-level evidence for each selector is in
 * the documentation set in docs/ and
 * the sampler-state section of the same directory's texture spec.
 */
static int run_sampler_gate(const char *title,
			    const struct wc3c_texture_state *tex,
			    float st_lo, float st_hi,
			    float cr, float cg, float cb,
			    struct rgb *out /* [5]: tl,tr,bl,br,centre */)
{
	unsigned left = quad_coord(W, 0), right = quad_coord(W, 1);
	unsigned top = quad_coord(H, 0), bottom = quad_coord(H, 1);

	printf("\n== %s ==\n", title);
	if (clear_color(0x00000000)) {
		fprintf(stderr, "CLEAR failed: %s\n", strerror(errno));
		return 1;
	}
	quad_st_lo = st_lo; quad_st_hi = st_hi;
	quad_cr = cr; quad_cg = cg; quad_cb = cb;

	if (wc3c_emit_state_block(&stream, W, H)) {
		check(0, "sampler state block builds");
		goto reset;
	}
	wc3c_emit_texture_state(&stream, tex, NULL);
	if (tex->enabled)
		texturing_was_enabled = 1;
	emit_textured_quad(0, 0.0f, 0.0f);
	wc3c_emit_flush_trailer(&stream);
	if (stream.failed) {
		check(0, "sampler draw stream builds");
		goto reset;
	}
	if (submit_draw()) {
		check(0, "sampler DRAW completes");
		goto reset;
	}
	check(1, "sampler DRAW completes");

	out[0] = read_rgb(left, top);
	out[1] = read_rgb(right, top);
	out[2] = read_rgb(left, bottom);
	out[3] = read_rgb(right, bottom);
	out[4] = read_rgb(W / 2, H / 2);
	printf("  corners %s %s %s %s   centre %02x/%02x/%02x\n",
	       classify(out[0]), classify(out[1]), classify(out[2]),
	       classify(out[3]), out[4].r, out[4].g, out[4].b);
	quad_st_lo = 0.0f; quad_st_hi = 1.0f;
	quad_cr = quad_cg = quad_cb = 1.0f;
	return 0;
reset:
	quad_st_lo = 0.0f; quad_st_hi = 1.0f;
	quad_cr = quad_cg = quad_cb = 1.0f;
	return 1;
}

/* A channel that is neither fully off nor fully on is a filtered blend. */
static int is_blend(struct rgb c)
{
	return (c.r && c.r != 0xff) || (c.g && c.g != 0xff) ||
	       (c.b && c.b != 0xff);
}

static int run_filter_gate(void)
{
	struct wc3c_texture_state tex = {
		.width = TEX_W, .height = TEX_H,
		.address = texture_address, .enabled = 1,
	};
	struct rgb n[5], l[5];

	if (run_sampler_gate("filter: GL_NEAREST", &tex, 0.0f, 1.0f,
			     1.0f, 1.0f, 1.0f, n))
		return 1;
	check(!is_blend(n[4]),
	      "NEAREST centre is one saturated texel, not a blend");

	tex.min_filter = WC3C_TEXFILTER_LINEAR;
	tex.mag_filter = WC3C_TEXFILTER_LINEAR;
	if (run_sampler_gate("filter: GL_LINEAR", &tex, 0.0f, 1.0f,
			     1.0f, 1.0f, 1.0f, l))
		return 1;
	check(is_blend(l[4]),
	      "LINEAR centre blends the four quadrant texels");
	return 0;
}

static int run_wrap_gate(void)
{
	struct wc3c_texture_state tex = {
		.width = TEX_W, .height = TEX_H,
		.address = texture_address, .enabled = 1,
	};
	struct rgb r[5], c[5];
	int repeat_varies, clamp_uniform;

	/* s,t run 1..2, i.e. entirely outside the base tile. */
	if (run_sampler_gate("wrap: GL_REPEAT, s,t in 1..2", &tex, 1.0f, 2.0f,
			     1.0f, 1.0f, 1.0f, r))
		return 1;
	repeat_varies = !(rgb_equal(r[0], r[1]) && rgb_equal(r[0], r[2]) &&
			  rgb_equal(r[0], r[3]));
	check(repeat_varies, "REPEAT tiles the pattern outside 0..1");

	tex.wrap_s = WC3C_TEXWRAP_CLAMP_TO_EDGE;
	tex.wrap_t = WC3C_TEXWRAP_CLAMP_TO_EDGE;
	if (run_sampler_gate("wrap: GL_CLAMP_TO_EDGE, s,t in 1..2", &tex,
			     1.0f, 2.0f, 1.0f, 1.0f, 1.0f, c))
		return 1;
	clamp_uniform = rgb_equal(c[0], c[1]) && rgb_equal(c[0], c[2]) &&
			rgb_equal(c[0], c[3]);
	check(clamp_uniform, "CLAMP_TO_EDGE holds one edge texel everywhere");
	return 0;
}

static int run_env_gate(void)
{
	struct wc3c_texture_state tex = {
		.width = TEX_W, .height = TEX_H,
		.address = texture_address, .enabled = 1,
	};
	struct rgb m[5], r[5];
	int i, mod_dim = 0, rep_full = 0;

	/* Half-intensity vertex colour: MODULATE halves each texel, REPLACE
	 * ignores the vertex colour entirely. */
	if (run_sampler_gate("env: GL_MODULATE, vertex colour 0.5", &tex,
			     0.0f, 1.0f, 0.5f, 0.5f, 0.5f, m))
		return 1;
	for (i = 0; i < 4; i++)
		if (is_blend(m[i]))
			mod_dim = 1;
	check(mod_dim, "MODULATE scales the texel by the vertex colour");

	tex.env_mode = WC3C_TEXENV_REPLACE;
	if (run_sampler_gate("env: GL_REPLACE, vertex colour 0.5", &tex,
			     0.0f, 1.0f, 0.5f, 0.5f, 0.5f, r))
		return 1;
	for (i = 0; i < 4; i++)
		if (!is_blend(r[i]))
			rep_full = 1;
	check(rep_full, "REPLACE ignores the vertex colour");
	return 0;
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
	/*
	 * Declare the transition honestly: 1 only if a textured draw really
	 * happened in this process.  Run alone, nothing was ever enabled and this
	 * is a never-textured context, not a disable.
	 */
	const struct wc3c_texture_state off = {
		.enabled = 0, .prev_enabled = texturing_was_enabled,
	};
	struct rgb centre;

	if (clear_color(0x00000000)) {
		fprintf(stderr, "CLEAR failed: %s\n", strerror(errno));
		return 1;
	}
	/*
	 * DRM_WILDCAT_CLEAR on a single-buffer display target is the whitelisted
	 * 2D solid fill, and the 2D engine is known to stop responding after
	 * enough 3D work (docs/05-2d-engine.md section 5.14,
	 * same root cause as the wc2dtest failures).  When that happens this gate
	 * would read the PREVIOUS frame and blame the texture-disable path for it,
	 * which is exactly the mistake that cost a day earlier.  So verify the
	 * clear actually took, and if it did not, say so instead of failing.
	 */
	if (probe_clear_check) {
		struct rgb after_clear = read_rgb(W / 2, H / 2);

		if (after_clear.r || after_clear.g || after_clear.b) {
			printf("  SKIP: CLEAR did not take (centre still %02x/%02x/%02x)"
			       " -- 2D engine dead after prior 3D work, not a texture\n",
			       after_clear.r, after_clear.g, after_clear.b);
			printf("        run `%s restore` on a fresh module load to"
			       " exercise this gate\n", "wc3dtexdraw <node>");
			return 0;
		}
	}
	if (wc3c_emit_state_block(&stream, W, H)) {
		check(0, "restore state block builds");
		return 1;
	}
	wc3c_emit_texture_state(&stream, &off, NULL);
	printf("  disable block: %u words, %u entries\n",
	       stream.count, stream.entry_count);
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
	/*
	 * Read AFTER the draw so it cannot perturb it (a PRE-draw read does --
	 * findings section 4a).  The plain triangle spans window x 320..960,
	 * y 256..768; the textured quad spanned 64..1216 / 51..973.  So (352,281)
	 * is inside the old quad but OUTSIDE the triangle and must be the clear
	 * colour, while (928,742) is inside the triangle and must be its vertex
	 * colour.  That separates "the frame is stale" from "the triangle is
	 * being textured when nothing bound a texcoord".
	 */
	{
		struct rgb out = read_rgb(quad_coord(W, 0), quad_coord(H, 0));
		struct rgb in = read_rgb(quad_coord(W, 1), quad_coord(H, 1));
		const struct rgb yellow = { 0xff, 0xff, 0x00 };

		printf("  outside %02x/%02x/%02x  inside %02x/%02x/%02x  => %s\n",
		       out.r, out.g, out.b, in.r, in.g, in.b,
		       (out.r || out.g || out.b) ? "STALE FRAME, clear did not take" :
		       rgb_equal(in, yellow) ? "clear and triangle both correct" :
		       "clear took; the TRIANGLE IS BEING TEXTURED");
	}
	/*
	 * Re-read the centre.  The first read above is the FIRST BAR0 access
	 * after the draw, and this host has already shown BAR0 read-coherency
	 * problems (findings section 4a).  If the value changes on a second
	 * read, the first one was a stale cache line, not a rendering fault.
	 */
	{
		struct rgb again = read_rgb(W / 2, H / 2);

		if (!rgb_equal(again, centre))
			printf("  centre RE-READ = %02x/%02x/%02x  <-- FIRST READ "
			       "WAS STALE\n", again.r, again.g, again.b);
		centre = again;
	}
	check(rgb_equal(centre, (struct rgb){ 0xff, 0xff, 0x00 }),
	      "the disabled path paints the plain vertex colour");
	return rgb_equal(centre, (struct rgb){ 0xff, 0xff, 0x00 }) ? 0 : 1;
}

/*
 * ABI 1.66 cross-file sampling ("cross").  A render-node file owns and uploads
 * the quadrant texture and attaches it to a GEM object as that buffer's
 * snapshot; the object crosses to this (master) file by PRIME.  A DRAW here that
 * samples the texture must be refused until the snapshot is BOUND, must sample
 * every quadrant correctly once it is, and must be refused again once the owner
 * has closed and its texture is gone.
 */
static int try_textured_draw(void)
{
	const struct wc3c_texture_state tex = {
		.width = TEX_W,
		.height = TEX_H,
		.address = texture_address,
		.enabled = 1,
	};
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_DRAW,
	};

	if (clear_color(0x00000000) || wc3c_emit_state_block(&stream, W, H))
		return -EIO;
	wc3c_emit_texture_state(&stream, &tex, NULL);
	texturing_was_enabled = 1;
	emit_textured_quad(0, 0.0f, 0.0f);
	wc3c_emit_flush_trailer(&stream);
	if (stream.failed)
		return -EIO;
	submit.command_words = stream.count;
	submit.num_entries = stream.entry_count;
	submit.entries = (uintptr_t)entries;
	submit.commands = (uintptr_t)pack_command_le();
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit))
		return -errno;
	if (wait_sequence(submit.out_sequence, 0) ||
	    finish_render(submit.out_sequence))
		return -EIO;
	return 0;
}

/* Texture pool bytes in use: the sysfs view every monitor reads. */
static long long vram_used(void)
{
	FILE *f = fopen("/sys/class/drm/card0/device/mem_info_vram_used", "r");
	long long bytes = -1;

	if (f) {
		if (fscanf(f, "%lld", &bytes) != 1)
			bytes = -1;
		fclose(f);
	}
	return bytes;
}

static uint32_t last_grants;

static int snapshot_op(int f, uint32_t op, uint32_t handle, uint32_t address)
{
	struct drm_wildcat_snapshot snap = {
		.size = sizeof(snap),
		.op = op,
		.gem_handle = handle,
		.tex_address = address,
	};

	if (drmIoctl(f, DRM_IOCTL_WILDCAT_SNAPSHOT, &snap))
		return -errno;
	last_grants = snap.grants;
	return 0;
}

static int producer_clear(int pfd, uint32_t argb)
{
	struct drm_wildcat_clear clear = {
		.size = sizeof(clear),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
		.color = argb,
	};

	return drmIoctl(pfd, DRM_IOCTL_WILDCAT_CLEAR, &clear) ? -errno : 0;
}

/* A snapshot of a cleared target is one colour: all four quadrant samples. */
static int draw_is_uniform(struct rgb want)
{
	const unsigned xs[2] = { quad_coord(W, 0), quad_coord(W, 1) };
	const unsigned ys[2] = { quad_coord(H, 0), quad_coord(H, 1) };
	unsigned i, j, same = 0;
	int ret = try_textured_draw();

	if (ret) {
		printf("  DRAW: %s\n", strerror(-ret));
		return 0;
	}
	printf(" ");
	for (j = 0; j < 2; j++)
		for (i = 0; i < 2; i++) {
			struct rgb c = read_rgb(xs[i], ys[j]);

			printf(" (%u,%u)=%s", xs[i], ys[j], classify(c));
			same += rgb_equal(c, want);
		}
	printf("\n");
	return same == 4;
}

/* The owner reads the whole texture back: RGBA bytes. */
static int readback_is_uniform(int pfd, uint32_t address, struct rgb want)
{
	struct drm_wildcat_texture tex;
	uint8_t *texels = malloc((size_t)TEX_W * TEX_H * 4);
	size_t i, wrong = 0;

	if (!texels)
		return 0;
	memset(&tex, 0, sizeof(tex));
	tex.size = sizeof(tex);
	tex.op = DRM_WILDCAT_TEX_READBACK;
	tex.format = DRM_WILDCAT_TEX_FORMAT_RGBA8;
	tex.target = DRM_WILDCAT_TEX_TARGET_2D;
	tex.width = TEX_W;
	tex.height = TEX_H;
	tex.depth = 1;
	tex.address = address;
	tex.data = (uintptr_t)texels;
	tex.data_size = (uint64_t)TEX_W * TEX_H * 4;
	if (drmIoctl(pfd, DRM_IOCTL_WILDCAT_TEXTURE, &tex)) {
		perror("TEX_READBACK");
		free(texels);
		return 0;
	}
	for (i = 0; i < (size_t)TEX_W * TEX_H; i++)
		if (texels[i * 4] != want.r || texels[i * 4 + 1] != want.g ||
		    texels[i * 4 + 2] != want.b)
			wrong++;
	printf("  readback: %zu of %d texels differ (first %02x%02x%02x)\n",
	       wrong, TEX_W * TEX_H, texels[0], texels[1], texels[2]);
	free(texels);
	return !wrong;
}

/*
 * ABI 1.66 COPY.  The producer clears its own bound target green and COPYs it
 * into its buffer's snapshot: the owner's readback and the consumer's draw must
 * both be green.  It then clears blue WITHOUT a COPY -- the snapshot is a copy,
 * not a view, so the consumer must still see green -- and after the next COPY,
 * blue.  Both clears are queued, so the COPY itself must wait for them.
 */
static int run_snapshot_copy_gate(int rfd, uint32_t handle, uint32_t foreign,
				  uint32_t imported, uint32_t own_address)
{
	struct drm_wildcat_render_target rt;
	uint32_t cookie;
	int r, bad = 0;

	r = snapshot_op(rfd, DRM_WILDCAT_SNAPSHOT_COPY, handle, 0);
	printf("  producer COPY with no target bound: %s\n",
	       r ? strerror(-r) : "accepted");
	check(r == -EBUSY, "COPY is refused unless the caller's target is bound");
	r = snapshot_op(fd, DRM_WILDCAT_SNAPSHOT_BIND, imported, 0);
	printf("  BIND after the failed COPY: %s\n", r ? strerror(-r) : "accepted");
	check(r == -ENODATA, "a failed COPY leaves the snapshot holding no frame");
	r = snapshot_op(fd, DRM_WILDCAT_SNAPSHOT_COPY, imported, 0);
	printf("  consumer COPY: %s\n", r ? strerror(-r) : "accepted");
	check(r == -EACCES, "a consumer's COPY is refused: the snapshot is not its own");

	memset(&rt, 0, sizeof(rt));
	rt.size = sizeof(rt);
	rt.op = DRM_WILDCAT_RENDER_TARGET_CREATE;
	rt.width = TEX_W;
	rt.height = TEX_H;
	if (drmIoctl(rfd, DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt)) {
		perror("render node RENDER_TARGET CREATE");
		check(0, "the producer creates a render target");
		return 1;
	}
	cookie = rt.cookie;
	memset(&rt, 0, sizeof(rt));
	rt.size = sizeof(rt);
	rt.op = DRM_WILDCAT_RENDER_TARGET_BIND;
	rt.cookie = cookie;
	if (drmIoctl(rfd, DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt)) {
		perror("render node RENDER_TARGET BIND");
		check(0, "the producer binds its render target");
		return 1;
	}

	r = producer_clear(rfd, 0x0000ff00);
	if (!r)
		r = snapshot_op(rfd, DRM_WILDCAT_SNAPSHOT_COPY, handle, 0);
	printf("  producer CLEAR green, COPY: %s, %u grant(s)\n",
	       r ? strerror(-r) : "ok", last_grants);
	check(!r, "the producer's COPY into its buffer's snapshot is accepted");
	check(!r && last_grants == 1,
	      "COPY reports the consumer's grant (the producer may stop staging)");
	bad |= r;
	check(!snapshot_op(fd, DRM_WILDCAT_SNAPSHOT_BIND, imported, 0),
	      "the refilled snapshot BINDs again");
	r = readback_is_uniform(rfd, foreign, tex_green);
	check(r, "every snapshot texel is the producer's green");
	bad |= !r;
	r = draw_is_uniform(tex_green);
	check(r, "the consumer samples the green frame");
	bad |= !r;

	r = producer_clear(rfd, 0x000000ff);
	printf("  producer CLEAR blue, no COPY: %s\n", r ? strerror(-r) : "ok");
	check(!r, "the producer clears its target blue");
	r = draw_is_uniform(tex_green);
	check(r, "without a COPY the snapshot still holds green");
	bad |= !r;

	r = snapshot_op(rfd, DRM_WILDCAT_SNAPSHOT_COPY, handle, 0);
	printf("  producer COPY: %s\n", r ? strerror(-r) : "ok");
	check(!r, "the second COPY is accepted");
	bad |= r;
	r = draw_is_uniform(tex_blue);
	check(r, "after the COPY the consumer samples blue");
	bad |= !r;

	r = snapshot_op(fd, DRM_WILDCAT_SNAPSHOT_INVALIDATE, imported, 0);
	check(r == -EACCES, "only the owner may INVALIDATE");
	check(!snapshot_op(rfd, DRM_WILDCAT_SNAPSHOT_INVALIDATE, handle, 0),
	      "the producer INVALIDATEs its snapshot");
	r = snapshot_op(fd, DRM_WILDCAT_SNAPSHOT_BIND, imported, 0);
	printf("  BIND after INVALIDATE: %s\n", r ? strerror(-r) : "accepted");
	check(r == -ENODATA, "an invalidated snapshot is not handed out");
	check(!snapshot_op(rfd, DRM_WILDCAT_SNAPSHOT_COPY, handle, 0) &&
	      !snapshot_op(fd, DRM_WILDCAT_SNAPSHOT_BIND, imported, 0),
	      "the next COPY makes it a frame again");

	/*
	 * Any holder of the buffer may attach a texture of its own (the dma-buf
	 * trust model).  The producer's COPY must then refuse, never write a
	 * texture it does not own.  Put the producer's snapshot back and re-grant
	 * it, so the owner-closed check below is about the texture going away,
	 * not about a missing grant.
	 */
	r = snapshot_op(fd, DRM_WILDCAT_SNAPSHOT_ATTACH, imported, own_address);
	check(!r, "the consumer attaches a texture of its own to the buffer");
	r = snapshot_op(rfd, DRM_WILDCAT_SNAPSHOT_COPY, handle, 0);
	printf("  producer COPY into the consumer's texture: %s\n",
	       r ? strerror(-r) : "accepted");
	check(r == -EACCES,
	      "the producer's COPY refuses a snapshot it does not own");
	check(!snapshot_op(rfd, DRM_WILDCAT_SNAPSHOT_ATTACH, handle, foreign),
	      "the producer re-attaches its snapshot");
	r = snapshot_op(fd, DRM_WILDCAT_SNAPSHOT_BIND, imported, 0);
	check(r == -ENODATA,
	      "a snapshot re-attached to the buffer holds no frame until filled");
	check(!snapshot_op(rfd, DRM_WILDCAT_SNAPSHOT_COPY, handle, 0) &&
	      !snapshot_op(fd, DRM_WILDCAT_SNAPSHOT_BIND, imported, 0),
	      "after a COPY the consumer re-binds it");
	r = draw_is_uniform(tex_blue);
	check(r, "the re-granted snapshot still holds blue");
	bad |= !r;
	return bad ? 1 : 0;
}

static int run_cross_gate(const uint8_t *texels)
{
	const char *render_node = getenv("WC_RENDER_NODE") ?
				  getenv("WC_RENDER_NODE") : "/dev/dri/renderD128";
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	struct drm_wildcat_texture tex;
	struct drm_wildcat_gem_create create = { 0 };
	struct drm_wildcat_snapshot snap;
	uint32_t own_address = texture_address, imported = 0, foreign;
	long long used_before, used;
	int rfd, dmafd = -1, ret, tries;

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info) ||
	    !(info.features & DRM_WILDCAT_FEATURE_SNAPSHOT)) {
		printf("SKIP: no ABI 1.66 snapshot feature\n");
		return 0;
	}
	used_before = vram_used();
	rfd = open(render_node, O_RDWR | O_CLOEXEC);
	if (rfd < 0) {
		perror(render_node);
		return 1;
	}
	memset(&tex, 0, sizeof(tex));
	tex.size = sizeof(tex);
	tex.op = DRM_WILDCAT_TEX_ALLOC;
	tex.format = DRM_WILDCAT_TEX_FORMAT_RGBA8;
	tex.target = DRM_WILDCAT_TEX_TARGET_2D;
	tex.width = TEX_W;
	tex.height = TEX_H;
	tex.depth = 1;
	if (drmIoctl(rfd, DRM_IOCTL_WILDCAT_TEXTURE, &tex)) {
		perror("render node TEX_ALLOC");
		close(rfd);
		return 1;
	}
	foreign = tex.address;

	create.size = 4096;
	memset(&snap, 0, sizeof(snap));
	snap.size = sizeof(snap);
	snap.op = DRM_WILDCAT_SNAPSHOT_ATTACH;
	check(!drmIoctl(rfd, DRM_IOCTL_WILDCAT_GEM_CREATE, &create) &&
	      (snap.gem_handle = create.handle, snap.tex_address = foreign,
	       !drmIoctl(rfd, DRM_IOCTL_WILDCAT_SNAPSHOT, &snap)),
	      "the texture is attached to a buffer as its snapshot");
	check(!drmPrimeHandleToFD(rfd, create.handle, DRM_CLOEXEC, &dmafd) &&
	      !drmPrimeFDToHandle(fd, dmafd, &imported),
	      "the buffer crosses to the drawing file");
	{
		int r = snapshot_op(fd, DRM_WILDCAT_SNAPSHOT_BIND, imported, 0);

		printf("  BIND before the owner filled it: %s\n",
		       r ? strerror(-r) : "accepted");
		check(r == -ENODATA,
		      "a snapshot that holds no frame yet is not handed out");
	}

	tex.op = DRM_WILDCAT_TEX_UPLOAD;
	tex.data = (uintptr_t)texels;
	tex.data_size = (size_t)TEX_W * TEX_H * 4;
	check(!drmIoctl(rfd, DRM_IOCTL_WILDCAT_TEXTURE, &tex),
	      "the render-node file owns and uploads the quadrant texture");

	texture_address = foreign;
	ret = try_textured_draw();
	printf("  DRAW without a grant: %s\n", ret ? strerror(-ret) : "accepted");
	check(ret == -EINVAL,
	      "a DRAW sampling another file's texture is refused without a grant");

	memset(&snap, 0, sizeof(snap));
	snap.size = sizeof(snap);
	snap.op = DRM_WILDCAT_SNAPSHOT_BIND;
	snap.gem_handle = imported;
	check(!drmIoctl(fd, DRM_IOCTL_WILDCAT_SNAPSHOT, &snap) &&
	      snap.tex_address == foreign && snap.width == TEX_W &&
	      snap.height == TEX_H,
	      "BIND grants the snapshot and reports its address and extent");

	printf("\n== textured quad sampling the granted texture ==\n");
	ret = run_sampling_gate(0, 0.0f, 0.0f);

	printf("\n== ABI 1.66 COPY: the producer's frame into its snapshot ==\n");
	ret |= run_snapshot_copy_gate(rfd, create.handle, foreign, imported,
				      own_address);

	/*
	 * Lifetime.  The producer exits while this file still holds the buffer:
	 * the snapshot must stay, still showing the last frame, and still BIND.
	 * Once this file lets the buffer go too, the texture must be freed --
	 * asynchronously, by the reaper -- and the pool must return to where it
	 * was before the producer allocated.
	 */
	printf("\n== ABI 1.66 lifetime: the snapshot follows the buffer ==\n");
	close(rfd);
	{
		int r = draw_is_uniform(tex_blue);

		check(r, "after the producer exits the consumer still samples its last frame");
		ret |= !r;
	}
	memset(&snap, 0, sizeof(snap));
	snap.size = sizeof(snap);
	snap.op = DRM_WILDCAT_SNAPSHOT_BIND;
	snap.gem_handle = imported;
	check(!drmIoctl(fd, DRM_IOCTL_WILDCAT_SNAPSHOT, &snap) &&
	      snap.tex_address == foreign,
	      "the buffer of an exited producer still BINDs to its snapshot");
	used = vram_used();
	printf("  vram used: %lld before the producer, %lld now\n",
	       used_before, used);
	check(used_before >= 0 && used > used_before,
	      "the orphaned snapshot is still accounted in the pool");

	{
		struct drm_gem_close gclose = { .handle = imported };

		check(!drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &gclose),
		      "the consumer closes its handle to the buffer");
	}
	if (dmafd >= 0)
		close(dmafd);
	for (tries = 0; tries < 100 && (used = vram_used()) != used_before;
	     tries++)
		usleep(10000);
	printf("  vram used after the buffer is gone: %lld (%d polls)\n", used,
	       tries);
	check(used == used_before,
	      "the snapshot is freed with the buffer: the pool is back where it was");
	{
		int again = try_textured_draw();

		printf("  DRAW after the buffer is gone: %s\n",
		       again ? strerror(-again) : "accepted");
		check(again == -EINVAL,
		      "the texture is gone with the buffer: the DRAW is refused");
	}
	texture_address = own_address;
	return ret;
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
	/* ABI 1.21 validates target/depth; zero is invalid, not "default". */
	tex.target = DRM_WILDCAT_TEX_TARGET_2D;
	tex.depth = 1;
	if (tex_ioctl(&tex)) {
		perror("TEX_ALLOC");
		goto free_texels;
	}
	printf("TEX_ALLOC %ux%u RGBA8 -> address %u, %u blocks\n",
	       TEX_W, TEX_H, tex.address, tex.blocks);
	texture_address = tex.address;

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
	if (which && !strcmp(which, "clearcheck"))
		probe_clear_check = 1;
	if (which && !strcmp(which, "stconst")) {
		printf("\n== probe: every vertex carries s,t = 0.99 ==\n");
		ret |= run_sampling_gate(1, 0.99f, 0.99f);
	}
	if (which && !strcmp(which, "plaindepth")) {
		printf("\n== control: plain triangle + fragment/depth block ==\n");
		ret |= run_plain_gate(1);
	}
	if (which && !strcmp(which, "cross")) {
		printf("\n== ABI 1.66: sampling another file's texture ==\n");
		ret |= run_cross_gate(texels);
	}
	if (!which || !strcmp(which, "sample")) {
		printf("\n== textured quad ==\n");
		ret |= run_sampling_gate(0, 0.0f, 0.0f);
	}
	if (!which || !strcmp(which, "filter"))
		ret |= run_filter_gate();
	if (!which || !strcmp(which, "wrap"))
		ret |= run_wrap_gate();
	if (!which || !strcmp(which, "env"))
		ret |= run_env_gate();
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
