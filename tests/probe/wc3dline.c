// SPDX-License-Identifier: MIT
/*
 * wc3dline -- ABI 1.109 bring-up, and the hardware questions behind handoff
 * 02 task 4: GL_LINE_STRIP and GL_LINE_LOOP under their own begin headers,
 * and points and lines handed to the geometry engine in object space.
 *
 * __TCBeginHeaders@00233a1c entries 3 and 2 are 0x62813321 (strip) and
 * 0x62812321 (loop); __TC3FillVertexExecAddressTable@001399ba stores the
 * lines' execution word into all three line slots.  The reference stack never
 * sent either header, so this probe is their first execution.  It drives the
 * DRAW ioctl directly (X down) and compares read-back rectangles pixel for
 * pixel.
 *
 * Native classes against GL's segment list (identical vertices, so any
 * difference is the engine's assembly of the class):
 *   strip       13-vertex polyline, header 0x62813321, routine 0x10
 *   loop        9-vertex closed outline, header 0x62812321 (the engine
 *               must draw the closing segment)
 *   splitstrip  30 vertices as [0,16) + [15,30), against one strip
 *   splitloop   a 20-vertex loop as strips [0,11) + [10,20)+{0} -- the
 *               client's split of a loop longer than one packet -- against
 *               the native loop
 *   long        a 511-vertex strip and a 511-vertex loop against the list
 *   loop2       a two-vertex loop (informational: GL draws the segment twice)
 *   wide        width 3 strip (informational: the joints of wide lines)
 *   smooth      antialiased strip, blended (informational: the joints)
 *   stipple     an L-shaped stippled strip, pattern 0x00ff (informational:
 *               whether the Cougar carries the phase across a joint)
 *
 * Object space through a transform against the same primitive clipped and
 * projected on the host, sent with the identity (the draw module's form):
 *   nearclip    a line from in front of the eye to behind it, perspective
 *   lateral     a line ending far outside the viewport (informational: the
 *               host's clip moves the last pixel's endpoint)
 *   points      points in front of, behind and inside the near plane: only
 *               those in front may draw
 *   edgepoint   a 9-pixel point whose centre is just inside the viewport
 *   outpoint    the same just outside (informational: does the engine
 *               discard a point by its centre, as GL 1.x says?)
 *
 * Run with the production insmod (display_target=1 double_buffer=N
 * pbuffer_clear=0), X down, `sync` first.  If the engine wedges: sync and
 * REBOOT, and do not reload onto it.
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
#include <sys/ioctl.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../../wildcat_drm.h"
#include "../../wildcat_3d_client.h"

#define W 1280
#define H 1024
#define COMMAND_WORDS 32768

static int fd;
static uint32_t fb_id;
static uint32_t fb_handle;
static int failures;

static uint32_t command[COMMAND_WORDS];
static uint32_t command_le[COMMAND_WORDS];
static struct wc3c_entry entries[WC3C_MAX_ENTRIES];
static struct wc3c_stream stream = {
	.words = command,
	.capacity = COMMAND_WORDS,
	.entries = entries,
	.entry_capacity = WC3C_MAX_ENTRIES,
};

static void check(int condition, const char *what)
{
	printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		failures++;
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

		if (candidate && candidate->connection == DRM_MODE_CONNECTED &&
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
		struct drm_mode_destroy_dumb dreq = { .handle = fb_handle };

		drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
	}
}

static const void *pack_command_le(void)
{
	unsigned i;

	for (i = 0; i < stream.count; i++)
		command_le[i] = htole32(command[i]);
	return command_le;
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

static int clear_color(void)
{
	struct drm_wildcat_clear clear = {
		.size = sizeof(clear),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
		.color = 0x000000ff,	/* blue sentinel */
	};

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &clear))
		return -1;
	return wait_sequence(clear.out_sequence, 0);
}

static int submit_draw(uint64_t *sequence)
{
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_DRAW,
		.commands = (uintptr_t)pack_command_le(),
		.command_words = stream.count,
		.num_entries = stream.entry_count,
		.entries = (uintptr_t)entries,
	};

	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit))
		return -1;
	*sequence = submit.out_sequence;
	return wait_sequence(submit.out_sequence, 0);
}

static int finish_draw(uint64_t draw_sequence)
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


/* The compared rectangle: every shape below stays inside it. */
#define RX 96
#define RY 96
#define RW 1088
#define RH 832

static uint32_t list_px[RW * RH];
static uint32_t native_px[RW * RH];

static int read_region(uint32_t *out)
{
	struct drm_wildcat_readback rb = {
		.size = sizeof(rb),
		.x = RX,
		.y = RY,
		.width = RW,
		.height = RH,
		.data = (uintptr_t)out,
		.data_size = (uint64_t)RW * RH * sizeof(*out),
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &rb);
}

static void fragment_init(struct wc3c_fragment_state *frag)
{
	memset(frag, 0, sizeof(*frag));
	frag->depth_func = 7;
	frag->alpha_func = 7;
	frag->blend_func = WC3C_BLEND_ADD;
	frag->src_rgb = frag->src_alpha = WC3C_BLEND_ONE;
	frag->dst_rgb = frag->dst_alpha = WC3C_BLEND_ZERO;
}

/* r g b x y z.  The colour is affine in x and y, so a segment interpolates
 * the same values whichever packet carries it. */
static void put_vertex(float *v, unsigned i, float x, float y)
{
	v[i * 6 + 0] = 0.55f + 0.4f * x;
	v[i * 6 + 1] = 0.55f + 0.4f * y;
	v[i * 6 + 2] = 0.5f - 0.2f * x - 0.2f * y;
	v[i * 6 + 3] = x;
	v[i * 6 + 4] = y;
	v[i * 6 + 5] = 0.0f;
}

/* A constant-colour vertex at (x, y, z): the clip arms compare a vertex the
 * engine makes against one the host makes, so the colour must not depend on
 * where the cut lands. */
static void put_flat(float *v, unsigned i, float x, float y, float z)
{
	v[i * 6 + 0] = 0.9f;
	v[i * 6 + 1] = 0.75f;
	v[i * 6 + 2] = 0.2f;
	v[i * 6 + 3] = x;
	v[i * 6 + 4] = y;
	v[i * 6 + 5] = z;
}

struct packet {
	unsigned prim;		/* WC3C_CMD_PRIM_* */
	const float *verts;
	unsigned nverts;
};

struct style {
	unsigned primitive;	/* WC3C_PRIMITIVE_LINES or _POINTS */
	float width;		/* line width or point size */
	int smooth;
	int stipple;		/* pattern 0x00ff, factor 1 */
	const float *mvp;	/* NULL: the identity */
};

/* One submission: the state block, then every packet. */
static int build_draw(const struct style *st, const struct packet *p,
		      unsigned npackets)
{
	struct wc3c_fragment_state frag;
	struct wc3c_cull_state cs;
	struct wc3c_primitive_raster_state raster;
	uint32_t floats, iva;
	unsigned i;

	stream.count = 0;
	stream.entry_count = 0;
	stream.failed = 0;
	fragment_init(&frag);
	if (st->smooth) {
		frag.blend = 1;
		frag.src_rgb = frag.src_alpha = WC3C_BLEND_SRC_ALPHA;
		frag.dst_rgb = frag.dst_alpha = WC3C_BLEND_INV_SRC_ALPHA;
	}
	memset(&cs, 0, sizeof(cs));
	cs.front_ccw = 1;
	memset(&raster, 0, sizeof(raster));
	raster.primitive = st->primitive;
	raster.line_width = st->primitive == WC3C_PRIMITIVE_LINES ? st->width :
								      1.0f;
	raster.point_size = st->primitive == WC3C_PRIMITIVE_POINTS ? st->width :
								       1.0f;
	raster.line_smooth = st->primitive == WC3C_PRIMITIVE_LINES &&
			     st->smooth;
	raster.line_stipple = st->stipple;
	raster.line_stipple_factor = 1;
	raster.line_stipple_pattern = st->stipple ? 0x00ffu : 0xffffu;
	if (wc3c_append_state_block_hw_primitive_live_mv(
		    &stream, W, H, st->mvp, NULL, &cs, &raster, 0))
		return 1;
	wc3c_emit_fragment_state(&stream, &frag);
	/* Blending reads source alpha, so the vertex mode outputs it and the
	 * kernel then wants the RGBA layout: r g b a x y z. */
	if (!wc3c_vertex_layout(0, st->smooth, &floats, &iva))
		return 1;
	for (i = 0; i < npackets; i++) {
		static float rgba[1024 * 7];
		const float *src = p[i].verts;
		unsigned k;

		if (st->smooth) {
			if (p[i].nverts > 1024)
				return 1;
			for (k = 0; k < p[i].nverts; k++) {
				memcpy(&rgba[k * 7], &p[i].verts[k * 6],
				       3 * sizeof(float));
				rgba[k * 7 + 3] = 1.0f;
				memcpy(&rgba[k * 7 + 4], &p[i].verts[k * 6 + 3],
				       3 * sizeof(float));
			}
			src = rgba;
		}
		switch (p[i].prim) {
		case WC3C_CMD_PRIM_LINE_STRIP:
		case WC3C_CMD_PRIM_LINE_LOOP:
			wc3c_emit_line_strip_layout_exec(&stream, src,
				p[i].nverts, 0, st->smooth,
				p[i].prim == WC3C_CMD_PRIM_LINE_LOOP,
				WC3C_EXEC_FUNCTION);
			break;
		case WC3C_CMD_PRIM_POINTS:
			wc3c_emit_points_layout_exec(&stream, src,
						     p[i].nverts, 0,
						     st->smooth,
						     WC3C_EXEC_FUNCTION);
			break;
		default:
			wc3c_emit_lines_layout_exec(&stream, src,
						    p[i].nverts, 0, st->smooth,
						    WC3C_EXEC_FUNCTION);
			break;
		}
	}
	wc3c_emit_flush_trailer(&stream);
	return stream.failed;
}

static int read_rect(int x, int y, int w, int h, uint32_t *out)
{
	struct drm_wildcat_readback rb = {
		.size = sizeof(rb),
		.x = (uint32_t)x,
		.y = (uint32_t)y,
		.width = (uint32_t)w,
		.height = (uint32_t)h,
		.data = (uintptr_t)out,
		.data_size = (uint64_t)w * h * sizeof(*out),
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &rb);
}

static int draw_read(const struct style *st, const struct packet *p,
		     unsigned npackets, uint32_t *out)
{
	uint64_t sequence = 0;

	if (clear_color() || build_draw(st, p, npackets) ||
	    submit_draw(&sequence) || finish_draw(sequence) ||
	    read_region(out))
		return -1;
	return 0;
}

static unsigned count_lit_n(const uint32_t *px, unsigned n)
{
	unsigned i, lit = 0;

	/* The clear is the blue sentinel 0x000000ff; anything else drew. */
	for (i = 0; i < n; i++)
		if ((px[i] & 0x00ffffffu) != 0x000000ffu)
			lit++;
	return lit;
}

static unsigned count_lit(const uint32_t *px)
{
	return count_lit_n(px, RW * RH);
}

/* Compare the two read-backs; `strict` makes a difference a failure,
 * otherwise the count is reported as a measurement. */
static unsigned compare(const char *what, int strict)
{
	unsigned i, diff = 0, first = 0;
	unsigned lit_l = count_lit(list_px), lit_n = count_lit(native_px);
	char label[240];

	for (i = 0; i < RW * RH; i++)
		if ((list_px[i] & 0x00ffffffu) != (native_px[i] & 0x00ffffffu)) {
			if (!diff)
				first = i;
			diff++;
		}
	if (strict) {
		snprintf(label, sizeof(label),
			 "%s: native == reference (%u / %u lit pixels; %u differ)",
			 what, lit_n, lit_l, diff);
		check(!diff && lit_l == lit_n && lit_n > 0, label);
	} else {
		printf("  [MEASURED] %s: %u / %u lit pixels, %u differ\n", what,
		       lit_n, lit_l, diff);
	}
	if (diff)
		printf("    first difference at (%u,%u): reference %08x native %08x\n",
		       RX + first % RW, RY + first / RW, list_px[first],
		       native_px[first]);
	return diff;
}

/* GL's segment list for a strip or loop of `n` vertices. */
static unsigned decompose(int loop, const float *in, unsigned n, float *out)
{
	unsigned s, k = 0, segs = loop ? n : n - 1;

	for (s = 0; s < segs; s++) {
		memcpy(&out[k++ * 6], &in[s * 6], 6 * sizeof(float));
		memcpy(&out[k++ * 6], &in[((s + 1) % n) * 6],
		       6 * sizeof(float));
	}
	return k;
}

/* A polyline over the region: vertex i at a generic (non-grid) position, so
 * no segment passes a pixel diamond's edge exactly. */
static void make_polyline(float *v, unsigned n, float x0, float x1,
			  float y0, float y1)
{
	unsigned i;

	for (i = 0; i < n; i++) {
		float t = (float)i / (float)(n - 1);
		float wob = (i & 1) ? 0.37f : -0.29f;

		wob *= 1.0f + 0.11f * (float)(i % 5);
		put_vertex(v, i, x0 + (x1 - x0) * t + 0.0137f * (float)(i % 3),
			   0.5f * (y0 + y1) + 0.5f * (y1 - y0) * wob);
	}
}

/* A closed outline: n vertices round an ellipse, radius varying. */
static void make_outline(float *v, unsigned n, float cx, float cy, float r)
{
	unsigned i;

	for (i = 0; i < n; i++) {
		float a = 6.2831853f * ((float)i + 0.173f) / (float)n;
		float rr = r * ((i & 1) ? 1.0f : 0.61f);

		put_vertex(v, i, cx + rr * cosf(a), cy + 0.83f * rr * sinf(a));
	}
}

static float list_v[2 * 512 * 6];

/* `prim` drawn natively (or as `split`) against GL's segment list. */
static int pair(const char *what, int strict, const struct style *st,
		unsigned prim, const float *v, unsigned n,
		const struct packet *split, unsigned nsplit)
{
	struct packet one = { prim, v, n };
	struct packet list[4];
	unsigned total = decompose(prim == WC3C_CMD_PRIM_LINE_LOOP, v, n,
				   list_v), done = 0, k = 0;

	/* The reference list in packets of at most 510 (even). */
	while (done < total) {
		if (k == 4)
			return -1;
		list[k].prim = WC3C_CMD_PRIM_LINES;
		list[k].verts = list_v + done * 6;
		list[k].nverts = total - done > 510 ? 510 : total - done;
		done += list[k++].nverts;
	}
	if (draw_read(st, list, k, list_px))
		return -1;
	if (draw_read(st, split ? split : &one, split ? nsplit : 1, native_px))
		return -1;
	compare(what, strict);
	return 0;
}

/* Row-major for a column vector, as the 0x1d000010 transform takes it. */
static void perspective(float *m, float focal, float n, float f)
{
	memset(m, 0, 16 * sizeof(float));
	m[0] = focal;
	m[5] = focal;
	m[10] = (f + n) / (n - f);
	m[11] = 2.0f * f * n / (n - f);
	m[14] = -1.0f;
}

static void transform(const float *m, const float *in, float *out)
{
	unsigned r;

	for (r = 0; r < 4; r++)
		out[r] = m[r * 4 + 0] * in[0] + m[r * 4 + 1] * in[1] +
			 m[r * 4 + 2] * in[2] + m[r * 4 + 3];
}

/* The stipple arm: an L of two axis-aligned segments, the first 12 pixels
 * long (x 400..411), the second 40 pixels long in x = 412.  Pattern 0x00ff,
 * factor 1, so the first segment is lit at x 400..407.  GL carries the phase
 * across a strip's joint: the second segment's first four pixels are then
 * stipple positions 12..15, "off", and the next four "on".  A counter
 * restarted at the joint lights all eight.  The row of the first segment is
 * found by reading column 400, so the read-back's row order does not
 * matter. */
static int stipple_arm(void)
{
	static float v[3 * 6];
	static uint32_t col400[H], col412[H];
	const struct style st = { WC3C_PRIMITIVE_LINES, 1.0f, 0, 1, NULL };
	const struct packet one = { WC3C_CMD_PRIM_LINE_STRIP, v, 3 };
	const float x0 = (400.5f / W) * 2.0f - 1.0f;
	const float x1 = (412.5f / W) * 2.0f - 1.0f;
	const float y0 = (300.5f / H) * 2.0f - 1.0f;
	const float y1 = (340.5f / H) * 2.0f - 1.0f;
	uint64_t sequence = 0;
	int yh = -1, dir = 0, y;
	unsigned i, on = 0;

	put_vertex(v, 0, x0, y0);
	put_vertex(v, 1, x1, y0);
	put_vertex(v, 2, x1, y1);
	if (clear_color() || build_draw(&st, &one, 1) ||
	    submit_draw(&sequence) || finish_draw(sequence) ||
	    read_rect(400, 0, 1, H, col400) || read_rect(412, 0, 1, H, col412))
		return -1;
	for (y = 0; y < (int)H; y++)
		if ((col400[y] & 0x00ffffffu) != 0x000000ffu) {
			yh = y;
			break;
		}
	if (yh < 0) {
		printf("  [MEASURED] stipple: the first segment drew nothing in "
		       "column 400\n");
		return 0;
	}
	for (y = 1; y <= 40 && !dir; y++) {
		if (yh + y < (int)H &&
		    (col412[yh + y] & 0x00ffffffu) != 0x000000ffu)
			dir = 1;
		else if (yh - y >= 0 &&
			 (col412[yh - y] & 0x00ffffffu) != 0x000000ffu)
			dir = -1;
	}
	if (!dir) {
		printf("  [MEASURED] stipple: the second segment drew nothing\n");
		return 0;
	}
	for (i = 0; i < 8; i++) {
		y = yh + dir * (int)i;
		if (y >= 0 && y < (int)H &&
		    (col412[y] & 0x00ffffffu) != 0x000000ffu)
			on |= 1u << i;
	}
	printf("  [MEASURED] stipple: first segment in row %d; the second "
	       "segment's first 8 pixels %#04x (bit i = pixel i lit)%s\n",
	       yh, on,
	       on == 0xf0u ? " -- the phase crosses the joint, as GL wants" :
	       on == 0xffu ? " -- the counter restarted at the joint" : "");
	return 0;
}

static int run(void)
{
	static float v[1024 * 6], joined[1024 * 6], ref[1024 * 6];
	const struct style thin = { WC3C_PRIMITIVE_LINES, 1.0f, 0, 0, NULL };
	const struct style wide = { WC3C_PRIMITIVE_LINES, 3.0f, 0, 0, NULL };
	const struct style aa = { WC3C_PRIMITIVE_LINES, 1.0f, 1, 0, NULL };
	float mvp[16], c[4], d[4];
	unsigned i;

	printf("\n-- strip: 13 vertices, header 0x62813321, routine 0x10 --\n");
	make_polyline(v, 13, -0.8f, 0.8f, -0.5f, 0.5f);
	if (pair("strip", 1, &thin, WC3C_CMD_PRIM_LINE_STRIP, v, 13, NULL, 0))
		goto engine_failed;

	printf("\n-- loop: 9 vertices, header 0x62812321, routine 0x10 --\n");
	make_outline(v, 9, 0.013f, -0.021f, 0.7f);
	if (pair("loop", 1, &thin, WC3C_CMD_PRIM_LINE_LOOP, v, 9, NULL, 0))
		goto engine_failed;

	printf("\n-- splitstrip: 30 vertices as [0,16) + [15,30) --\n");
	make_polyline(v, 30, -0.8f, 0.8f, -0.6f, 0.6f);
	{
		const struct packet two[2] = {
			{ WC3C_CMD_PRIM_LINE_STRIP, v, 16 },
			{ WC3C_CMD_PRIM_LINE_STRIP, v + 15 * 6, 15 },
		};

		if (pair("splitstrip", 1, &thin, WC3C_CMD_PRIM_LINE_STRIP, v,
			 30, two, 2))
			goto engine_failed;
	}

	printf("\n-- splitloop: 20 vertices as strips [0,11) + [10,20)+{0} --\n");
	make_outline(v, 20, -0.017f, 0.009f, 0.75f);
	memcpy(joined, v + 10 * 6, 10 * 6 * sizeof(float));
	memcpy(joined + 10 * 6, v, 6 * sizeof(float));
	{
		const struct packet two[2] = {
			{ WC3C_CMD_PRIM_LINE_STRIP, v, 11 },
			{ WC3C_CMD_PRIM_LINE_STRIP, joined, 11 },
		};

		if (pair("splitloop", 1, &thin, WC3C_CMD_PRIM_LINE_LOOP, v, 20,
			 two, 2))
			goto engine_failed;
	}

	printf("\n-- long: 511 vertices, the count field's maximum --\n");
	make_polyline(v, 511, -0.85f, 0.85f, -0.7f, 0.7f);
	if (pair("long strip", 1, &thin, WC3C_CMD_PRIM_LINE_STRIP, v, 511,
		 NULL, 0))
		goto engine_failed;
	make_outline(v, 511, 0.0f, 0.0f, 0.8f);
	if (pair("long loop", 1, &thin, WC3C_CMD_PRIM_LINE_LOOP, v, 511, NULL,
		 0))
		goto engine_failed;

	printf("\n-- loop2: a two-vertex loop (informational) --\n");
	put_vertex(v, 0, -0.61f, -0.23f);
	put_vertex(v, 1, 0.57f, 0.31f);
	if (pair("loop2", 0, &thin, WC3C_CMD_PRIM_LINE_LOOP, v, 2, NULL, 0))
		goto engine_failed;

	printf("\n-- wide: width 3 (informational) --\n");
	make_polyline(v, 13, -0.8f, 0.8f, -0.5f, 0.5f);
	if (pair("wide strip", 0, &wide, WC3C_CMD_PRIM_LINE_STRIP, v, 13,
		 NULL, 0))
		goto engine_failed;
	make_outline(v, 9, 0.013f, -0.021f, 0.7f);
	if (pair("wide loop", 0, &wide, WC3C_CMD_PRIM_LINE_LOOP, v, 9, NULL,
		 0))
		goto engine_failed;

	printf("\n-- smooth: antialiased, blended (informational) --\n");
	make_polyline(v, 13, -0.8f, 0.8f, -0.5f, 0.5f);
	if (pair("smooth strip", 0, &aa, WC3C_CMD_PRIM_LINE_STRIP, v, 13,
		 NULL, 0))
		goto engine_failed;
	make_outline(v, 9, 0.013f, -0.021f, 0.7f);
	if (pair("smooth loop", 0, &aa, WC3C_CMD_PRIM_LINE_LOOP, v, 9, NULL,
		 0))
		goto engine_failed;

	printf("\n-- stipple: the phase across a strip's joint (informational) --\n");
	if (stipple_arm())
		goto engine_failed;

	/*
	 * Object space.  A line from (0.21, 0.13, -2) in front of the eye to
	 * (-6.3, -4.1, 1.5) behind it, through a perspective with focal 1,
	 * near 0.5, far 20; against the host's cut at z = -w, divided, sent
	 * with the identity.  The cut point lands far outside the viewport, so
	 * the visible pixels are the near end's.
	 */
	printf("\n-- nearclip: a line through the near plane, perspective --\n");
	perspective(mvp, 1.0f, 0.5f, 20.0f);
	{
		const float a[3] = { 0.21f, 0.13f, -2.0f };
		const float b[3] = { -6.3f, -4.1f, 1.5f };
		const struct style eng = { WC3C_PRIMITIVE_LINES, 1.0f, 0, 0, mvp };
		const struct packet obj = { WC3C_CMD_PRIM_LINES, v, 2 };
		const struct packet host = { WC3C_CMD_PRIM_LINES, ref, 2 };
		float da, db, t, p[4];

		put_flat(v, 0, a[0], a[1], a[2]);
		put_flat(v, 1, b[0], b[1], b[2]);
		transform(mvp, a, c);
		transform(mvp, b, d);
		da = c[2] + c[3];
		db = d[2] + d[3];
		t = da / (da - db);
		for (i = 0; i < 4; i++)
			p[i] = c[i] + t * (d[i] - c[i]);
		put_flat(ref, 0, c[0] / c[3], c[1] / c[3], c[2] / c[3]);
		put_flat(ref, 1, p[0] / p[3], p[1] / p[3], p[2] / p[3]);
		printf("    host cut at t %.4f, NDC (%.3f, %.3f)\n", t,
		       p[0] / p[3], p[1] / p[3]);
		if (draw_read(&thin, &host, 1, list_px) ||
		    draw_read(&eng, &obj, 1, native_px))
			goto engine_failed;
		compare("nearclip", 1);
	}

	/* A line from (0.31, -0.27) to x = 37 through a uniform scale, against
	 * the host's cut at x = 1. */
	printf("\n-- lateral: a line ending far outside the viewport (informational) --\n");
	{
		static const float scale[16] = {
			0.5f, 0, 0, 0,  0, 0.5f, 0, 0,  0, 0, 0.5f, 0,  0, 0, 0, 1
		};
		const struct style eng = { WC3C_PRIMITIVE_LINES, 1.0f, 0, 0, scale };
		const struct packet obj = { WC3C_CMD_PRIM_LINES, v, 2 };
		const struct packet host = { WC3C_CMD_PRIM_LINES, ref, 2 };
		const float ax = 0.31f, ay = -0.27f, bx = 37.0f, by = 5.9f;
		float t = (1.0f - ax) / (bx - ax);

		put_flat(v, 0, ax * 2.0f, ay * 2.0f, 0.0f);
		put_flat(v, 1, bx * 2.0f, by * 2.0f, 0.0f);
		put_flat(ref, 0, ax, ay, 0.0f);
		put_flat(ref, 1, 1.0f, ay + t * (by - ay), 0.0f);
		if (draw_read(&thin, &host, 1, list_px) ||
		    draw_read(&eng, &obj, 1, native_px))
			goto engine_failed;
		compare("lateral", 0);
	}

	/*
	 * Points through the perspective: four in front (drawn), one behind
	 * the eye whose x/w and y/w land on the screen, one between the eye and
	 * the near plane.  Against the four front points divided on the host.
	 */
	printf("\n-- points: in front, behind the eye, inside the near plane --\n");
	{
		static const float eye[6][3] = {
			{ 0.11f, 0.07f, -1.5f }, { -0.43f, 0.29f, -3.0f },
			{ 0.62f, -0.51f, -2.2f }, { -0.18f, -0.33f, -7.0f },
			{ 0.3f, 0.2f, 2.0f },		/* behind the eye */
			{ 0.05f, -0.04f, -0.3f },	/* inside near (0.5) */
		};
		const struct style eng = { WC3C_PRIMITIVE_POINTS, 5.0f, 0, 0, mvp };
		const struct style host_st = { WC3C_PRIMITIVE_POINTS, 5.0f, 0, 0, NULL };
		const struct packet obj = { WC3C_CMD_PRIM_POINTS, v, 6 };
		const struct packet host = { WC3C_CMD_PRIM_POINTS, ref, 4 };

		for (i = 0; i < 6; i++) {
			put_flat(v, i, eye[i][0], eye[i][1], eye[i][2]);
			transform(mvp, eye[i], c);
			if (i < 4)
				put_flat(ref, i, c[0] / c[3], c[1] / c[3],
					 c[2] / c[3]);
			else
				printf("    point %u: clip w %.3f, x/w %.3f y/w %.3f "
				       "(must not draw)\n", i, c[3], c[0] / c[3],
				       c[1] / c[3]);
		}
		if (draw_read(&host_st, &host, 1, list_px) ||
		    draw_read(&eng, &obj, 1, native_px))
			goto engine_failed;
		compare("points", 1);
	}

	/*
	 * A 9-pixel point with its centre two pixels inside the right edge,
	 * through the scale and with the identity; then one two pixels
	 * outside, whose drawn pixels are only reported.  Read back at the
	 * edge, outside the compared rectangle.
	 */
	printf("\n-- edgepoint / outpoint: a wide point at the right edge --\n");
	{
		static const float scale[16] = {
			0.5f, 0, 0, 0,  0, 0.5f, 0, 0,  0, 0, 0.5f, 0,  0, 0, 0, 1
		};
		static uint32_t a_px[16 * 16], b_px[16 * 16];
		const struct style eng = { WC3C_PRIMITIVE_POINTS, 9.0f, 0, 0, scale };
		const struct style host_st = { WC3C_PRIMITIVE_POINTS, 9.0f, 0, 0, NULL };
		const struct packet obj = { WC3C_CMD_PRIM_POINTS, v, 1 };
		const struct packet host = { WC3C_CMD_PRIM_POINTS, ref, 1 };
		uint64_t sequence = 0;
		unsigned k, diff = 0;
		float xin = ((float)W - 2.0f) / (float)W * 2.0f - 1.0f;
		float xout = ((float)W + 2.0f) / (float)W * 2.0f - 1.0f;
		float y = 512.5f / (float)H * 2.0f - 1.0f;

		for (k = 0; k < 2; k++) {
			float x = k ? xout : xin;

			put_flat(v, 0, x * 2.0f, y * 2.0f, 0.0f);
			put_flat(ref, 0, x, y, 0.0f);
			if (clear_color() || build_draw(&host_st, &host, 1) ||
			    submit_draw(&sequence) || finish_draw(sequence) ||
			    read_rect(W - 16, 504, 16, 16, a_px) ||
			    clear_color() || build_draw(&eng, &obj, 1) ||
			    submit_draw(&sequence) || finish_draw(sequence) ||
			    read_rect(W - 16, 504, 16, 16, b_px))
				goto engine_failed;
			for (i = 0, diff = 0; i < 16 * 16; i++)
				if ((a_px[i] & 0x00ffffffu) !=
				    (b_px[i] & 0x00ffffffu))
					diff++;
			if (!k) {
				char label[160];

				snprintf(label, sizeof(label),
					 "edgepoint: native == identity (%u / %u lit; %u differ)",
					 count_lit_n(b_px, 256),
					 count_lit_n(a_px, 256), diff);
				check(!diff && count_lit_n(b_px, 256) > 0,
				      label);
			} else {
				printf("  [MEASURED] outpoint: centre 2 px outside, "
				       "%u lit through the scale, %u with the "
				       "identity (GL 1.x discards it)\n",
				       count_lit_n(b_px, 256),
				       count_lit_n(a_px, 256));
			}
		}
	}
	return failures ? 2 : 0;

engine_failed:
	fprintf(stderr,
		"CLEAR/DRAW/FINISH/READBACK failed (%s): sync and REBOOT before another engine operation\n",
		strerror(errno));
	return errno == EINVAL || errno == EOPNOTSUPP ? 3 : 2;
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/dev/dri/card0";
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	int ret;

	if (!require_parameter("display_target", "1") ||
	    !require_parameter("double_buffer", "N") ||
	    !require_parameter("pbuffer_clear", "0"))
		return 1;
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(path);
		return 1;
	}
	if (drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info)) {
		perror("GET_INFO");
		return 1;
	}
	printf("abi %u.%u features2 %#llx\n", info.abi_major, info.abi_minor,
	       (unsigned long long)info.features2);
	check(!!(info.features2 & DRM_WILDCAT_FEATURE2_LINE_STRIP_LOOP),
	      "FEATURE2_LINE_STRIP_LOOP advertised");
	if (!(info.features2 & DRM_WILDCAT_FEATURE2_LINE_STRIP_LOOP))
		return 1;
	if (do_modeset()) {
		close(fd);
		return 1;
	}
	ret = run();
	undo_modeset();
	close(fd);
	if (ret)
		return ret;
	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	return failures ? 1 : 0;
}
