// SPDX-License-Identifier: MIT
/*
 * wc3dstrip -- ABI 1.108 bring-up: GL_TRIANGLE_STRIP and GL_TRIANGLE_FAN
 * under their own begin headers.
 *
 * __TCBeginHeaders@00233a1c entries 5 and 6 are 0x61815342 (strip) and
 * 0x61816252 (fan); __TC3FillVertexExecAddressTable@001399ba gives both the
 * triangles' execution word in every state.  The reference stack never sent
 * either header, so this probe is their first execution.  It drives the DRAW
 * ioctl directly (X down), draws every shape twice -- as the native strip or
 * fan, and as the triangle list GL defines for it -- and compares the two
 * read-back rectangles pixel for pixel.  Vertex colours are affine in x and
 * y, so the order in which the engine walks a triangle's corners cannot move
 * the interpolated value.
 *
 *   strip      12-vertex strip, no culling
 *   fan        11-vertex fan, no culling
 *   cullstrip  back-face culling, front CCW: a CCW strip draws whole (every
 *              odd triangle reversed by GL's rule), its CW twin draws nothing
 *   cullfan    the same for a fan
 *   splitstrip 24 vertices as TWO packets, restarting on vertex 12 (even,
 *              so the second packet keeps the strip's parity), against one
 *   splitfan   16 vertices as two packets, the second repeating the hub and
 *              the first packet's last vertex, against one
 *   long       a 511-vertex strip and a 511-vertex fan: the count field's
 *              maximum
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

/* r g b x y z, the colour affine in NDC x and y. */
static void put_vertex(float *v, unsigned i, float x, float y)
{
	v[i * 6 + 0] = 0.55f + 0.4f * x;
	v[i * 6 + 1] = 0.55f + 0.4f * y;
	v[i * 6 + 2] = 0.5f - 0.2f * x - 0.2f * y;
	v[i * 6 + 3] = x;
	v[i * 6 + 4] = y;
	v[i * 6 + 5] = 0.0f;
}

struct packet {
	unsigned prim;		/* WC3C_CMD_PRIM_* */
	const float *verts;
	unsigned nverts;
};

/* One submission: the state block, then every packet under `exec`. */
static int build_draw(int cull, const struct packet *p, unsigned npackets)
{
	struct wc3c_fragment_state frag;
	struct wc3c_cull_state cs;
	struct wc3c_primitive_raster_state raster;
	uint32_t floats, iva, exec;
	unsigned i;

	stream.count = 0;
	stream.entry_count = 0;
	stream.failed = 0;
	fragment_init(&frag);
	memset(&cs, 0, sizeof(cs));
	memset(&raster, 0, sizeof(raster));
	raster.primitive = WC3C_PRIMITIVE_TRIANGLES;
	raster.line_width = 1.0f;
	raster.point_size = 1.0f;
	raster.line_stipple_factor = 1;
	raster.line_stipple_pattern = 0xffff;
	/* GL_CULL_FACE, GL_BACK, glFrontFace(GL_CCW) (wc3dngon: with the
	 * zeroed state the hardware's front is CW). */
	cs.enabled = cull;
	cs.front_ccw = 1;
	exec = cull ? WC3C_EXEC_FUNCTION_CULL : WC3C_EXEC_FUNCTION;
	if (wc3c_append_state_block_hw_primitive_live_mv(
		    &stream, W, H, NULL, NULL, &cs, &raster, 0))
		return 1;
	wc3c_emit_fragment_state(&stream, &frag);
	if (!wc3c_vertex_layout(0, 0, &floats, &iva))
		return 1;
	for (i = 0; i < npackets; i++) {
		switch (p[i].prim) {
		case WC3C_CMD_PRIM_TRIANGLE_STRIP:
			wc3c_emit_triangle_strip_iva(&stream, p[i].verts,
						     p[i].nverts, floats, iva,
						     exec);
			break;
		case WC3C_CMD_PRIM_TRIANGLE_FAN:
			wc3c_emit_triangle_fan_iva(&stream, p[i].verts,
						   p[i].nverts, floats, iva,
						   exec);
			break;
		default:
			wc3c_emit_triangles_iva(&stream, p[i].verts,
						p[i].nverts, floats, iva,
						exec);
			break;
		}
	}
	wc3c_emit_flush_trailer(&stream);
	return stream.failed;
}

static int draw_read(int cull, const struct packet *p, unsigned npackets,
		     uint32_t *out)
{
	uint64_t sequence = 0;

	if (clear_color() || build_draw(cull, p, npackets) ||
	    submit_draw(&sequence) || finish_draw(sequence) ||
	    read_region(out))
		return -1;
	return 0;
}

/* GL's triangle list for a strip or fan: the strip's odd triangles take
 * (i + 1, i, i + 2), so every triangle keeps the first one's winding. */
static unsigned decompose(unsigned prim, const float *in, unsigned n,
			  float *out)
{
	unsigned t, k = 0;

	for (t = 0; t + 2 < n; t++) {
		unsigned c[3];
		unsigned j;

		if (prim == WC3C_CMD_PRIM_TRIANGLE_FAN) {
			c[0] = 0; c[1] = t + 1; c[2] = t + 2;
		} else if (t & 1) {
			c[0] = t + 1; c[1] = t; c[2] = t + 2;
		} else {
			c[0] = t; c[1] = t + 1; c[2] = t + 2;
		}
		for (j = 0; j < 3; j++, k++)
			memcpy(&out[k * 6], &in[c[j] * 6], 6 * sizeof(float));
	}
	return k;
}

static unsigned count_lit(const uint32_t *px)
{
	unsigned i, n = 0;

	/* The clear is the blue sentinel 0x000000ff; anything else drew. */
	for (i = 0; i < RW * RH; i++)
		if ((px[i] & 0x00ffffffu) != 0x000000ffu)
			n++;
	return n;
}

static int compare(const char *what)
{
	unsigned i, diff = 0, first = 0;
	unsigned lit_l = count_lit(list_px), lit_n = count_lit(native_px);
	char label[200];

	for (i = 0; i < RW * RH; i++)
		if ((list_px[i] & 0x00ffffffu) != (native_px[i] & 0x00ffffffu)) {
			if (!diff)
				first = i;
			diff++;
		}
	snprintf(label, sizeof(label),
		 "%s: native == list (%u lit pixels; %u differ)", what, lit_n,
		 diff);
	check(!diff && lit_l == lit_n, label);
	if (diff)
		printf("    first difference at (%u,%u): list %08x native %08x\n",
		       RX + first % RW, RY + first / RW, list_px[first],
		       native_px[first]);
	return 0;
}

/* A horizontal zigzag strip, `n` vertices, CCW (top first) or CW. */
static void make_strip(float *v, unsigned n, int ccw, float x0, float x1,
		       float y0, float y1)
{
	unsigned i;

	for (i = 0; i < n; i++) {
		float x = x0 + (x1 - x0) * (float)(i / 2) / (float)((n - 1) / 2);
		int top = (i & 1) ? !ccw : ccw;

		put_vertex(v, i, x, top ? y1 : y0);
	}
}

/* A fan: the hub at (cx, cy), `n - 1` rim vertices over `arc` radians,
 * counter-clockwise or clockwise. */
static void make_fan(float *v, unsigned n, int ccw, float cx, float cy,
		     float r, float arc)
{
	unsigned i;

	put_vertex(v, 0, cx, cy);
	for (i = 1; i < n; i++) {
		float a = arc * (float)(i - 1) / (float)(n - 2);

		if (!ccw)
			a = -a;
		put_vertex(v, i, cx + r * cosf(a), cy + 0.8f * r * sinf(a));
	}
}

static float list_v[3 * 512 * 6];

/* Draw `prim` natively and as GL's list, in one or two packets. */
static int pair(const char *what, int cull, unsigned prim, const float *v,
		unsigned n, const struct packet *split, unsigned nsplit)
{
	struct packet one = { prim, v, n };
	struct packet list[4];
	unsigned total = decompose(prim, v, n, list_v), done = 0, k = 0;

	/* The reference list in packets of at most 510 (a multiple of 3). */
	while (done < total) {
		if (k == 4)
			return -1;
		list[k].prim = WC3C_CMD_PRIM_TRIANGLES;
		list[k].verts = list_v + done * 6;
		list[k].nverts = total - done > 510 ? 510 : total - done;
		done += list[k++].nverts;
	}
	if (draw_read(cull, list, k, list_px))
		return -1;
	if (draw_read(cull, split ? split : &one, split ? nsplit : 1,
		      native_px))
		return -1;
	return compare(what);
}

static int run(void)
{
	static float v[512 * 6], cw[512 * 6], joined[512 * 6];
	unsigned lit;

	printf("\n-- strip: 12 vertices, header 0x61815342, routine 0x10 --\n");
	make_strip(v, 12, 1, -0.8f, 0.8f, -0.5f, 0.5f);
	if (pair("strip", 0, WC3C_CMD_PRIM_TRIANGLE_STRIP, v, 12, NULL, 0))
		goto engine_failed;

	printf("\n-- fan: 11 vertices, header 0x61816252, routine 0x10 --\n");
	make_fan(v, 11, 1, 0.0f, 0.0f, 0.8f, 4.5f);
	if (pair("fan", 0, WC3C_CMD_PRIM_TRIANGLE_FAN, v, 11, NULL, 0))
		goto engine_failed;

	printf("\n-- cullstrip: back-face culling, routine 0x1a --\n");
	make_strip(v, 12, 1, -0.8f, 0.8f, -0.5f, 0.5f);
	if (pair("cullstrip CCW (front)", 1, WC3C_CMD_PRIM_TRIANGLE_STRIP, v,
		 12, NULL, 0))
		goto engine_failed;
	lit = count_lit(native_px);
	make_strip(cw, 12, 0, -0.8f, 0.8f, -0.5f, 0.5f);
	if (pair("cullstrip CW (back)", 1, WC3C_CMD_PRIM_TRIANGLE_STRIP, cw,
		 12, NULL, 0))
		goto engine_failed;
	check(lit > 0 && count_lit(native_px) == 0,
	      "cullstrip: the CCW strip drew and its CW twin was culled");

	printf("\n-- cullfan: back-face culling, routine 0x1a --\n");
	make_fan(v, 11, 1, 0.0f, 0.0f, 0.8f, 4.5f);
	if (pair("cullfan CCW (front)", 1, WC3C_CMD_PRIM_TRIANGLE_FAN, v, 11,
		 NULL, 0))
		goto engine_failed;
	lit = count_lit(native_px);
	make_fan(cw, 11, 0, 0.0f, 0.0f, 0.8f, 4.5f);
	if (pair("cullfan CW (back)", 1, WC3C_CMD_PRIM_TRIANGLE_FAN, cw, 11,
		 NULL, 0))
		goto engine_failed;
	check(lit > 0 && count_lit(native_px) == 0,
	      "cullfan: the CCW fan drew and its CW twin was culled");

	printf("\n-- splitstrip: 24 vertices as [0,14) + [12,24) --\n");
	make_strip(v, 24, 1, -0.8f, 0.8f, -0.5f, 0.5f);
	{
		const struct packet two[2] = {
			{ WC3C_CMD_PRIM_TRIANGLE_STRIP, v, 14 },
			{ WC3C_CMD_PRIM_TRIANGLE_STRIP, v + 12 * 6, 12 },
		};

		if (pair("splitstrip", 1, WC3C_CMD_PRIM_TRIANGLE_STRIP, v, 24,
			 two, 2))
			goto engine_failed;
	}

	printf("\n-- splitfan: 16 vertices as [0,10) + {0} [9,16) --\n");
	make_fan(v, 16, 1, 0.0f, 0.0f, 0.8f, 5.5f);
	memcpy(joined, v, 6 * sizeof(float));
	memcpy(joined + 6, v + 9 * 6, 7 * 6 * sizeof(float));
	{
		const struct packet two[2] = {
			{ WC3C_CMD_PRIM_TRIANGLE_FAN, v, 10 },
			{ WC3C_CMD_PRIM_TRIANGLE_FAN, joined, 8 },
		};

		if (pair("splitfan", 1, WC3C_CMD_PRIM_TRIANGLE_FAN, v, 16, two,
			 2))
			goto engine_failed;
	}

	printf("\n-- long: 511 vertices, the count field's maximum --\n");
	make_strip(v, 511, 1, -0.8f, 0.8f, -0.5f, 0.5f);
	if (pair("long strip", 0, WC3C_CMD_PRIM_TRIANGLE_STRIP, v, 511, NULL,
		 0))
		goto engine_failed;
	make_fan(v, 511, 1, 0.0f, 0.0f, 0.8f, 6.0f);
	if (pair("long fan", 0, WC3C_CMD_PRIM_TRIANGLE_FAN, v, 511, NULL, 0))
		goto engine_failed;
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
	check(!!(info.features2 & DRM_WILDCAT_FEATURE2_TRI_STRIP_FAN),
	      "FEATURE2_TRI_STRIP_FAN advertised");
	if (!(info.features2 & DRM_WILDCAT_FEATURE2_TRI_STRIP_FAN))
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
