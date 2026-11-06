// SPDX-License-Identifier: MIT
/*
 * wc3dedge -- ABI 1.110 bring-up: edge flags on the non-FILL GL_POLYGON
 * (handoff 02 task 3).
 *
 * The vendor carries an edge flag as the current-attribute command
 * {0x30003001, flag}: per vertex in its per-attribute producer
 * __TCDrawArraysGeneric@0016e992, inside Begin in __TCEdgeFlag@0021a3b2, and
 * between primitives in __TCSetCurrentInVertex@001b8fbc.  It splits a long
 * non-FILL polygon with them (__glim_DrawArrays@000a1422).  The reference
 * stack never sent the command, so this probe is its first execution.  It
 * drives the DRAW ioctl directly (X down) and reads back through the ordered
 * engine readback.
 *
 *   allones   an octagon under LINE/LINE as DRM_WILDCAT_CMD_PRIM_POLYGON_EDGE
 *             with every flag 1, against the packed PRIM_POLYGON: exact
 *   hideone   the same octagon with ONE flag cleared, for each vertex k: what
 *             disappears must be the edge GL's rule names (k -> k+1), and
 *             nothing may appear
 *   restore   an edge polygon with every flag 0 draws nothing, and a packed
 *             polygon later in the same submission is untouched by it: the
 *             trailing {0x30003001, 1} handed the flag back
 *   split     a 40-vertex polygon split by the vendor's rule into packets of
 *             at most 12 and of at most 5, against the one packed packet:
 *             exact.  A 1200-vertex polygon split at 511, 200 and 97 must
 *             agree between all three (no single-packet reference exists)
 *   point     the octagon under POINT/POINT: every flag 1 against packed;
 *             one flag cleared removes exactly that vertex's point; the
 *             40-vertex split against the packed packet
 *   twosided  front LINE / back FILL: the front-facing octagon with one flag
 *             cleared equals the LINE/LINE result, and the back-facing one
 *             fills exactly as the packed polygon does
 *   refuse    the validator: a flag of 2, a restore of 0 or by another
 *             command, a vertex without its edge-flag command, a position on
 *             routine 0x10, and FILL/FILL faces are each refused with EINVAL
 *             and draw nothing; a well-formed packet still draws after them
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
#define COMMAND_WORDS 65536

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
#define RY 64
#define RW 1088
#define RH 896

static uint32_t ref_px[RW * RH];
static uint32_t got_px[RW * RH];
static uint32_t all_px[RW * RH];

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

/* r g b x y z, the colour affine in NDC x and y, so the colour of a pixel on
 * an edge does not depend on which primitive drew it. */
static void put_vertex(float *v, unsigned i, float x, float y)
{
	v[i * 6 + 0] = 0.55f + 0.4f * x;
	v[i * 6 + 1] = 0.55f + 0.4f * y;
	v[i * 6 + 2] = 0.5f - 0.2f * x - 0.2f * y;
	v[i * 6 + 3] = x;
	v[i * 6 + 4] = y;
	v[i * 6 + 5] = 0.0f;
}

/* NDC to window: x right, y down, the readback's orientation (wc3dngon). */
static float win_x(float x)
{
	return (x + 1.0f) * 0.5f * (float)W;
}

static float win_y(float y)
{
	return (1.0f - y) * 0.5f * (float)H;
}

struct packet {
	unsigned prim;		/* WC3C_CMD_PRIM_POLYGON or _POLYGON_EDGE */
	const float *verts;
	const uint8_t *flags;	/* the edge class only */
	unsigned nverts;
};

struct faces {
	uint32_t front, back;	/* WC3C_POLYGON_* */
};

static const struct faces LINE_LINE = { WC3C_POLYGON_LINE, WC3C_POLYGON_LINE };
static const struct faces POINT_POINT = { WC3C_POLYGON_POINT, WC3C_POLYGON_POINT };
static const struct faces LINE_FILL = { WC3C_POLYGON_LINE, WC3C_POLYGON_FILL };

/* One submission: the polygon-mode state block, then every packet on
 * routine 0x25.  front_ccw: GL's glFrontFace(GL_CCW) (wc3dngon: with the
 * zeroed cull state the hardware's front is CW). */
static int build_draw(const struct faces *f, const struct packet *p,
		      unsigned npackets)
{
	struct wc3c_fragment_state frag;
	struct wc3c_cull_state cull;
	struct wc3c_primitive_raster_state raster;
	uint32_t floats, iva;
	unsigned i;

	stream.count = 0;
	stream.entry_count = 0;
	stream.failed = 0;
	fragment_init(&frag);
	memset(&cull, 0, sizeof(cull));
	memset(&raster, 0, sizeof(raster));
	raster.primitive = WC3C_PRIMITIVE_TRIANGLES;
	raster.line_width = 1.0f;
	raster.point_size = 1.0f;
	raster.line_stipple_factor = 1;
	raster.line_stipple_pattern = 0xffff;
	cull.front_ccw = 1;
	cull.polygon_front = frag.polygon_front = f->front;
	cull.polygon_back = frag.polygon_back = f->back;
	if (wc3c_append_state_block_hw_primitive_live_mv(
		    &stream, W, H, NULL, NULL, &cull, &raster, 0))
		return 1;
	wc3c_emit_fragment_state(&stream, &frag);
	if (!wc3c_vertex_layout(0, 0, &floats, &iva))
		return 1;
	for (i = 0; i < npackets; i++) {
		if (p[i].prim == WC3C_CMD_PRIM_POLYGON_EDGE)
			wc3c_emit_polygon_edge(&stream, p[i].verts, p[i].flags,
					       p[i].nverts, 0);
		else
			wc3c_emit_polygon_iva(&stream, p[i].verts, p[i].nverts,
					      floats, iva, WC_TC_EXEC_POLYGON);
	}
	wc3c_emit_flush_trailer(&stream);
	return stream.failed;
}

static int draw_read(const struct faces *f, const struct packet *p,
		     unsigned npackets, uint32_t *out)
{
	uint64_t sequence = 0;

	if (clear_color() || build_draw(f, p, npackets) ||
	    submit_draw(&sequence) || finish_draw(sequence) ||
	    read_region(out))
		return -1;
	return 0;
}

static int lit(uint32_t px)
{
	/* The clear is the blue sentinel 0x000000ff; anything else drew. */
	return (px & 0x00ffffffu) != 0x000000ffu;
}

static unsigned count_lit(const uint32_t *px)
{
	unsigned i, n = 0;

	for (i = 0; i < RW * RH; i++)
		n += lit(px[i]);
	return n;
}

static unsigned compare_px(const char *what, const uint32_t *a,
			   const uint32_t *b)
{
	unsigned i, diff = 0, first = 0;
	unsigned lit_a = count_lit(a), lit_b = count_lit(b);
	char label[240];

	for (i = 0; i < RW * RH; i++)
		if ((a[i] & 0x00ffffffu) != (b[i] & 0x00ffffffu)) {
			if (!diff)
				first = i;
			diff++;
		}
	snprintf(label, sizeof(label), "%s (%u / %u lit pixels; %u differ)",
		 what, lit_a, lit_b, diff);
	check(!diff && lit_a && lit_a == lit_b, label);
	if (diff)
		printf("    first difference at (%u,%u): %08x vs %08x\n",
		       RX + first % RW, RY + first / RW, a[first], b[first]);
	return diff;
}

/* Distance from the centre of readback pixel i to the window-space segment
 * between NDC vertices a and b. */
static float seg_dist(unsigned i, const float *a, const float *b)
{
	float px = (float)(RX + i % RW) + 0.5f, py = (float)(RY + i / RW) + 0.5f;
	float ax = win_x(a[3]), ay = win_y(a[4]);
	float bx = win_x(b[3]), by = win_y(b[4]);
	float dx = bx - ax, dy = by - ay;
	float len2 = dx * dx + dy * dy;
	float t = len2 > 0.0f ? ((px - ax) * dx + (py - ay) * dy) / len2 : 0.0f;

	t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
	dx = ax + t * dx - px;
	dy = ay + t * dy - py;
	return sqrtf(dx * dx + dy * dy);
}

/* A convex polygon of n vertices on an ellipse, counter-clockwise in NDC
 * (GL's front face under glFrontFace(GL_CCW)) or clockwise. */
static void make_polygon(float *v, unsigned n, int ccw, float phase)
{
	unsigned i;

	for (i = 0; i < n; i++) {
		float a = phase + 6.2831853f * (float)i / (float)n;

		if (!ccw)
			a = -a;
		put_vertex(v, i, 0.62f * cosf(a), 0.775f * sinf(a));
	}
}

/* Split an n-vertex polygon by the vendor's rule into edge packets of at
 * most `max` vertices; the packets' vertices land in `store`. */
static float split_store[2048 * 6];
static uint8_t split_flags[2048];
static struct packet split_packets[64];

static unsigned split(const float *v, const uint8_t *flags, unsigned n,
		      unsigned max)
{
	uint32_t index[WC3C_MAX_PRIM_VERTICES];
	unsigned k, m, used = 0, j;

	for (k = 0; k < 64; k++) {
		m = wc3c_polygon_edge_split(n, max, k, flags, index,
					    &split_flags[used]);
		if (!m)
			return k;
		if (used + m > 2048)
			return 0;
		for (j = 0; j < m; j++)
			memcpy(&split_store[(used + j) * 6], &v[index[j] * 6],
			       6 * sizeof(float));
		split_packets[k].prim = WC3C_CMD_PRIM_POLYGON_EDGE;
		split_packets[k].verts = &split_store[used * 6];
		split_packets[k].flags = &split_flags[used];
		split_packets[k].nverts = m;
		used += m;
	}
	return 0;
}

static int run_allones(const struct faces *f, const float *v, unsigned n,
		       const char *what)
{
	static uint8_t ones[512];
	struct packet packed = { WC3C_CMD_PRIM_POLYGON, v, NULL, n };
	struct packet edge = { WC3C_CMD_PRIM_POLYGON_EDGE, v, ones, n };
	char label[160];

	memset(ones, 1, sizeof(ones));
	if (draw_read(f, &packed, 1, all_px) ||
	    draw_read(f, &edge, 1, got_px))
		return -1;
	snprintf(label, sizeof(label),
		 "%s: every flag 1 == the packed polygon", what);
	compare_px(label, all_px, got_px);
	return 0;
}

/*
 * One flag cleared at a time.  What vanishes must all lie on the edge GL's
 * rule names -- under LINE the edge k -> k+1, under POINT the point at k --
 * and nothing may appear.  The two other readings are reported by name so a
 * failure says which rule the engine follows.
 */
static int run_hideone(const struct faces *f, const float *v, unsigned n,
		       int point)
{
	unsigned k;

	for (k = 0; k < n; k++) {
		uint8_t flags[16];
		struct packet edge = { WC3C_CMD_PRIM_POLYGON_EDGE, v, flags, n };
		const float *vk = &v[k * 6];
		const float *vn = &v[((k + 1) % n) * 6];
		const float *vp = &v[((k + n - 1) % n) * 6];
		unsigned i, gone = 0, appeared = 0, on_next = 0, on_prev = 0,
			 at_vertex = 0;
		char label[200];

		memset(flags, 1, sizeof(flags));
		flags[k] = 0;
		if (draw_read(f, &edge, 1, got_px))
			return -1;
		for (i = 0; i < RW * RH; i++) {
			if (lit(got_px[i]) && !lit(all_px[i]))
				appeared++;
			if (!lit(all_px[i]) || lit(got_px[i]))
				continue;
			gone++;
			on_next += seg_dist(i, vk, vn) <= 2.0f;
			on_prev += seg_dist(i, vp, vk) <= 2.0f;
			at_vertex += seg_dist(i, vk, vk) <= 3.0f;
		}
		if (point) {
			snprintf(label, sizeof(label),
				 "POINT, flag %u cleared: %u pixels gone, all at vertex %u (%u), none appeared (%u)",
				 k, gone, k, at_vertex, appeared);
			check(gone && at_vertex == gone && !appeared, label);
		} else {
			float len = hypotf(win_x(vn[3]) - win_x(vk[3]),
					   win_y(vn[4]) - win_y(vk[4]));

			snprintf(label, sizeof(label),
				 "LINE, flag %u cleared: %u pixels gone, %u on edge %u->%u, %u on edge %u->%u, none appeared (%u)",
				 k, gone, on_next, k, (k + 1) % n, on_prev,
				 (k + n - 1) % n, k, appeared);
			check(gone >= (unsigned)(0.5f * len) &&
			      on_next == gone && !appeared, label);
		}
	}
	return 0;
}

static int run_split(const struct faces *f, const float *v, unsigned n,
		     unsigned max, const uint32_t *reference, const char *what)
{
	unsigned k = split(v, NULL, n, max);
	char label[160];

	if (!k) {
		check(0, "split bookkeeping");
		return 0;
	}
	if (draw_read(f, split_packets, k, got_px))
		return -1;
	snprintf(label, sizeof(label), "%s: %u packets of at most %u", what,
		 k, max);
	compare_px(label, reference, got_px);
	return 0;
}

static float poly[1200 * 6];

/*
 * The validator's side of the class: one edge packet under LINE/LINE with
 * one word changed must be refused with EINVAL before anything reaches the
 * engine -- a flag that is not 0 or 1, a restore that does not hand back 1,
 * a command word that is not the edge flag, a position on another routine --
 * and so must a well-formed packet under FILL faces.  A refused submission
 * draws nothing, so the read-back stays the clear colour.
 */
enum mutation { M_NONE, M_FLAG2, M_RESTORE0, M_RESTORE_CMD, M_EDGE_CMD,
		M_ROUTINE, M_FILL };

static int submit_refused(const float *v, enum mutation mu, const char *what)
{
	static const uint8_t ones[8] = { 1, 1, 1, 1, 1, 1, 1, 1 };
	static const struct faces FILL_FILL = { WC3C_POLYGON_FILL,
						WC3C_POLYGON_FILL };
	struct packet edge = { WC3C_CMD_PRIM_POLYGON_EDGE, v, ones, 8 };
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_DRAW,
	};
	unsigned e, off = 0, n = 0, found = 0;
	int ret, err;
	char label[200];

	if (clear_color() ||
	    build_draw(mu == M_FILL ? &FILL_FILL : &LINE_LINE, &edge, 1))
		return -1;
	for (e = 0; e < stream.entry_count; e++)
		if (entries[e].type == WC3C_CMD_PRIM_POLYGON_EDGE) {
			off = entries[e].offset_words;
			n = entries[e].words;
			found = 1;
		}
	if (!found)
		return -1;
	/* vertex v's words start at off + 1 + v * 10 (RGB layout) */
	switch (mu) {
	case M_FLAG2:
		command[off + 1 + 10 + 1] = 2u;
		break;
	case M_RESTORE0:
		command[off + n - 1] = 0u;
		break;
	case M_RESTORE_CMD:
		command[off + n - 2] = WC_TC_ATTRIBUTE_RGB;
		break;
	case M_EDGE_CMD:
		command[off + 1 + 10] = WC_TC_ATTRIBUTE_NORMAL;
		break;
	case M_ROUTINE:
		command[off + 1 + 10 + 6] = WC_TC_VERTEX_EXEC_WORD(WC_TC_EXEC_TRI);
		break;
	default:
		break;
	}
	submit.commands = (uintptr_t)pack_command_le();
	submit.command_words = stream.count;
	submit.num_entries = stream.entry_count;
	submit.entries = (uintptr_t)entries;
	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit);
	err = errno;
	if (!ret) {
		/* accepted: let it finish before the next arm */
		wait_sequence(submit.out_sequence, 0);
		finish_draw(submit.out_sequence);
	}
	if (read_region(got_px))
		return -1;
	snprintf(label, sizeof(label), "%s: refused with EINVAL, nothing drawn (%s, %u lit)",
		 what, ret ? strerror(err) : "accepted", count_lit(got_px));
	check(ret && err == EINVAL && !count_lit(got_px), label);
	return 0;
}

static int run(const char *arm)
{
	const int all = !strcmp(arm, "all");
	float oct[8 * 6], cw[8 * 6];

	make_polygon(oct, 8, 1, 0.3927f);

	printf("\n-- allones: LINE/LINE octagon, every edge flag 1, routine 0x25 --\n");
	if (run_allones(&LINE_LINE, oct, 8, "LINE octagon"))
		goto engine_failed;

	if (all || !strcmp(arm, "hideone")) {
		printf("\n-- hideone: one edge flag cleared at a time --\n");
		if (run_hideone(&LINE_LINE, oct, 8, 0))
			goto engine_failed;
	}

	if (all || !strcmp(arm, "restore")) {
		static const uint8_t zeros[8];
		const struct packet two[2] = {
			{ WC3C_CMD_PRIM_POLYGON_EDGE, oct, zeros, 8 },
			{ WC3C_CMD_PRIM_POLYGON, oct, NULL, 8 },
		};

		printf("\n-- restore: every flag 0, then a packed polygon --\n");
		if (draw_read(&LINE_LINE, two, 1, got_px))
			goto engine_failed;
		check(count_lit(got_px) == 0,
		      "every flag 0: the polygon draws nothing");
		if (draw_read(&LINE_LINE, two, 2, got_px))
			goto engine_failed;
		compare_px("a packed polygon after it == the packed polygon alone",
			   all_px, got_px);
	}

	if (all || !strcmp(arm, "split")) {
		printf("\n-- split: 40 vertices against one packed packet --\n");
		make_polygon(poly, 40, 1, 0.1f);
		{
			struct packet one = { WC3C_CMD_PRIM_POLYGON, poly, NULL, 40 };

			if (draw_read(&LINE_LINE, &one, 1, ref_px))
				goto engine_failed;
		}
		if (run_split(&LINE_LINE, poly, 40, 12, ref_px,
			      "40-vertex split == packed") ||
		    run_split(&LINE_LINE, poly, 40, 5, ref_px,
			      "40-vertex split == packed"))
			goto engine_failed;

		printf("\n-- split: 1200 vertices, three split points --\n");
		make_polygon(poly, 1200, 1, 0.0f);
		{
			unsigned k = split(poly, NULL, 1200, 511);

			if (!k || draw_read(&LINE_LINE, split_packets, k,
					    ref_px))
				goto engine_failed;
			check(count_lit(ref_px) > 2000,
			      "1200-vertex polygon at 511 draws its outline");
		}
		if (run_split(&LINE_LINE, poly, 1200, 200, ref_px,
			      "1200-vertex split at 200 == split at 511") ||
		    run_split(&LINE_LINE, poly, 1200, 97, ref_px,
			      "1200-vertex split at 97 == split at 511"))
			goto engine_failed;
	}

	if (all || !strcmp(arm, "point")) {
		printf("\n-- point: POINT/POINT octagon --\n");
		if (run_allones(&POINT_POINT, oct, 8, "POINT octagon") ||
		    run_hideone(&POINT_POINT, oct, 8, 1))
			goto engine_failed;
		make_polygon(poly, 40, 1, 0.1f);
		{
			struct packet one = { WC3C_CMD_PRIM_POLYGON, poly, NULL, 40 };

			if (draw_read(&POINT_POINT, &one, 1, ref_px))
				goto engine_failed;
		}
		if (run_split(&POINT_POINT, poly, 40, 12, ref_px,
			      "POINT 40-vertex split == packed"))
			goto engine_failed;
	}

	if (all || !strcmp(arm, "refuse")) {
		printf("\n-- refuse: malformed edge packets and FILL faces --\n");
		if (submit_refused(oct, M_FLAG2, "flag 2") ||
		    submit_refused(oct, M_RESTORE0, "restore to 0") ||
		    submit_refused(oct, M_RESTORE_CMD, "restore command not the edge flag") ||
		    submit_refused(oct, M_EDGE_CMD, "a vertex's edge-flag command replaced") ||
		    submit_refused(oct, M_ROUTINE, "one position on routine 0x10") ||
		    submit_refused(oct, M_FILL, "FILL/FILL faces"))
			goto engine_failed;
		/* and the well-formed packet still draws afterwards */
		if (run_allones(&LINE_LINE, oct, 8, "after the refusals"))
			goto engine_failed;
	}

	if (all || !strcmp(arm, "twosided")) {
		uint8_t flags[8];
		struct packet edge = { WC3C_CMD_PRIM_POLYGON_EDGE, oct, flags, 8 };
		struct packet packed_cw = { WC3C_CMD_PRIM_POLYGON, cw, NULL, 8 };
		struct packet edge_cw = { WC3C_CMD_PRIM_POLYGON_EDGE, cw, flags, 8 };

		printf("\n-- twosided: front LINE, back FILL --\n");
		memset(flags, 1, sizeof(flags));
		flags[2] = 0;
		if (draw_read(&LINE_LINE, &edge, 1, ref_px) ||
		    draw_read(&LINE_FILL, &edge, 1, got_px))
			goto engine_failed;
		compare_px("front-facing, flag 2 cleared == the LINE/LINE result",
			   ref_px, got_px);
		make_polygon(cw, 8, 0, -0.3927f);
		if (draw_read(&LINE_FILL, &packed_cw, 1, ref_px) ||
		    draw_read(&LINE_FILL, &edge_cw, 1, got_px))
			goto engine_failed;
		compare_px("back-facing fills == the packed polygon's fill",
			   ref_px, got_px);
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
	const char *arm = argc > 2 ? argv[2] : "all";
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	int ret;

	if (strcmp(arm, "all") && strcmp(arm, "allones") &&
	    strcmp(arm, "hideone") && strcmp(arm, "restore") &&
	    strcmp(arm, "split") && strcmp(arm, "point") &&
	    strcmp(arm, "twosided") && strcmp(arm, "refuse")) {
		fprintf(stderr,
			"usage: %s [/dev/dri/card0] [all|allones|hideone|restore|split|point|twosided|refuse]\n",
			argv[0]);
		return 1;
	}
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
	check(!!(info.features2 & DRM_WILDCAT_FEATURE2_POLYGON_EDGE),
	      "FEATURE2_POLYGON_EDGE advertised");
	if (!(info.features2 & DRM_WILDCAT_FEATURE2_POLYGON_EDGE))
		return 1;
	if (do_modeset()) {
		close(fd);
		return 1;
	}
	ret = run(arm);
	undo_modeset();
	close(fd);
	if (ret)
		return ret;
	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	return failures ? 1 : 0;
}
