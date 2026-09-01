// SPDX-License-Identifier: MIT
/*
 * ABI 1.51 bring-up: the native n-gon begin headers and routine 0x25.
 *
 * __TCBeginHeaders@00233a1c (read from the RHEL3 binary) frames QUADS,
 * QUAD_STRIP and GL_POLYGON exactly like a triangle list with a different
 * header word, and __TC3FillVertexExecAddressTable@001399ba assigns quads and
 * quad strips THE SAME execution word as triangles in every state -- the
 * polygon slot too while both faces are FILL; a non-FILL polygon runs routine
 * 0x25 (0x79400401).  This probe drives the DRAW ioctl directly (X down) and
 * reads back through the ordered engine readback:
 *
 *   mode "safe" (default): a control triangle pair, then the three new
 *   headers under FILL on routine 0x10, then a LINE/LINE quad on 0x10 --
 *   whose centre probe is the diagonal midpoint, so "centre clear" is the
 *   witness that the engine assembled a QUAD (a triangle decomposition would
 *   draw the diagonal through it).
 *
 *   mode "x25": the genuinely new routine, one variant -- a LINE/LINE
 *   pentagon on routine 0x25 as the whole-submission table image.  Run it
 *   after "safe" passes; if the engine wedges: sync and REBOOT.
 *
 * Run only with display_target=1 double_buffer=N pbuffer_clear=0 (the
 * production insmod).
 */
#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../wildcat_drm.h"
#include "../wildcat_3d_client.h"

#define W 1280
#define H 1024
#define PROBE 8
#define COMMAND_WORDS 4096
#define TOL 12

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

static int read_rect(uint32_t x, uint32_t y, uint32_t out[PROBE * PROBE])
{
	struct drm_wildcat_readback rb = {
		.size = sizeof(rb),
		.x = x,
		.y = y,
		.width = PROBE,
		.height = PROBE,
		.data = (uintptr_t)out,
		.data_size = (uint64_t)PROBE * PROBE * sizeof(*out),
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &rb);
}

static int color_close(uint32_t got, unsigned r, unsigned g, unsigned b)
{
	return abs((int)((got >> 16) & 0xff) - (int)r) <= TOL &&
	       abs((int)((got >> 8) & 0xff) - (int)g) <= TOL &&
	       abs((int)(got & 0xff) - (int)b) <= TOL;
}

static int rect_all(uint32_t x, uint32_t y, unsigned r, unsigned g, unsigned b,
		    const char *what)
{
	uint32_t px[PROBE * PROBE];
	unsigned i;
	int ok = 1;

	if (read_rect(x, y, px)) {
		check(0, what);
		return -1;
	}
	for (i = 0; i < PROBE * PROBE; i++)
		if (!color_close(px[i], r, g, b))
			ok = 0;
	check(ok, what);
	if (!ok)
		printf("    at (%u,%u): first pixel %08x\n", x, y, px[0]);
	return 0;
}

static int rect_any(uint32_t x, uint32_t y, unsigned r, unsigned g, unsigned b,
		    const char *what)
{
	uint32_t px[PROBE * PROBE];
	unsigned i;
	int ok = 0;

	if (read_rect(x, y, px)) {
		check(0, what);
		return -1;
	}
	for (i = 0; i < PROBE * PROBE; i++)
		if (color_close(px[i], r, g, b))
			ok = 1;
	check(ok, what);
	if (!ok)
		printf("    at (%u,%u): first pixel %08x\n", x, y, px[0]);
	return 0;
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

/* White vertices in NDC (identity MVP): r g b x y z per vertex. */
static void put_vertex(float *v, unsigned i, float x, float y)
{
	v[i * 6 + 0] = 1.0f;
	v[i * 6 + 1] = 1.0f;
	v[i * 6 + 2] = 1.0f;
	v[i * 6 + 3] = x;
	v[i * 6 + 4] = y;
	v[i * 6 + 5] = 0.0f;
}

/*
 * Build one draw.  `line` selects the LINE/LINE polygon mode (the ABI 1.43
 * state family: VMODES terms + the line raster block); `prim` picks the
 * begin header; `exec` the begin word's routine.
 */
static int build_draw(int line, unsigned prim, uint32_t exec,
		      const float *verts, unsigned nverts)
{
	struct wc3c_fragment_state frag;
	struct wc3c_cull_state cull;
	struct wc3c_primitive_raster_state raster;
	uint32_t floats, iva;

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
	if (line == 1) {
		cull.polygon_front = WC3C_POLYGON_LINE;
		cull.polygon_back = WC3C_POLYGON_LINE;
		frag.polygon_front = WC3C_POLYGON_LINE;
		frag.polygon_back = WC3C_POLYGON_LINE;
	} else if (line == 2) {
		cull.polygon_front = WC3C_POLYGON_POINT;
		cull.polygon_back = WC3C_POLYGON_POINT;
		frag.polygon_front = WC3C_POLYGON_POINT;
		frag.polygon_back = WC3C_POLYGON_POINT;
	} else if (line == 3) {
		/* Two-sided: front LINE, back FILL.  A13 section 1.2: differing
		 * faces select the CULL-class routine, which is what computes
		 * the facing; the n-gon classes take it the same way.
		 *
		 * front_ccw MATTERS here and nowhere else in this probe: the
		 * quad below is wound counter-clockwise, and with the zeroed
		 * cull state the hardware's front is CW -- so it would be
		 * BACK-facing and take the FILL mode.  Measured that way first
		 * (interior filled), which is the model working, not the
		 * hardware surprising us. */
		cull.front_ccw = 1;
		cull.polygon_front = WC3C_POLYGON_LINE;
		cull.polygon_back = WC3C_POLYGON_FILL;
		frag.polygon_front = WC3C_POLYGON_LINE;
		frag.polygon_back = WC3C_POLYGON_FILL;
	}
	if (wc3c_append_state_block_hw_primitive_live_mv(
		    &stream, W, H, NULL, NULL, &cull, &raster, 0))
		return 1;
	wc3c_emit_fragment_state(&stream, &frag);
	if (!wc3c_vertex_layout(0, 0, &floats, &iva))
		return 1;
	switch (prim) {
	case WC3C_CMD_PRIM_QUADS:
		wc3c_emit_quads_iva(&stream, verts, nverts, floats, iva, exec);
		break;
	case WC3C_CMD_PRIM_QUAD_STRIP:
		wc3c_emit_quad_strip_iva(&stream, verts, nverts, floats, iva,
					 exec);
		break;
	case WC3C_CMD_PRIM_POLYGON:
		wc3c_emit_polygon_iva(&stream, verts, nverts, floats, iva,
				      exec);
		break;
	default:
		wc3c_emit_triangles_iva(&stream, verts, nverts, floats, iva,
					exec);
		break;
	}
	wc3c_emit_flush_trailer(&stream);
	return stream.failed;
}

static int draw_it(int line, unsigned prim, uint32_t exec,
		   const float *verts, unsigned nverts)
{
	uint64_t sequence = 0;

	if (clear_color() || build_draw(line, prim, exec, verts, nverts) ||
	    submit_draw(&sequence) || finish_draw(sequence))
		return -1;
	return 0;
}

/* NDC x to the leftmost pixel of a PROBE-wide strip centred on it. */
static uint32_t ndc_x_px(float x)
{
	return (uint32_t)(((x + 1.0f) / 2.0f) * (float)W) - PROBE / 2;
}

static int run_safe(void)
{
	float v[24 * 6];

	/* 0: control -- two FILL triangles through the same scaffolding. */
	printf("\n-- control: triangle pair, FILL, routine 0x10 --\n");
	put_vertex(v, 0, -1, -1);
	put_vertex(v, 1, 1, -1);
	put_vertex(v, 2, 1, 1);
	put_vertex(v, 3, -1, -1);
	put_vertex(v, 4, 1, 1);
	put_vertex(v, 5, -1, 1);
	if (draw_it(0, WC3C_CMD_PRIM_TRIANGLES, WC3C_EXEC_FUNCTION, v, 6))
		goto engine_failed;
	if (rect_all(W / 2, H / 2, 255, 255, 255, "control interior is white"))
		return 2;

	/* 1: QUADS header under FILL. */
	printf("\n-- quads: header 0x6201736f, FILL, routine 0x10 --\n");
	put_vertex(v, 0, -0.6f, -0.8f);
	put_vertex(v, 1, 0.6f, -0.8f);
	put_vertex(v, 2, 0.6f, 0.8f);
	put_vertex(v, 3, -0.6f, 0.8f);
	if (draw_it(0, WC3C_CMD_PRIM_QUADS, WC3C_EXEC_FUNCTION, v, 4))
		goto engine_failed;
	if (rect_all(W / 2, H / 2, 255, 255, 255, "quad interior is white") ||
	    rect_all(8, 8, 0, 0, 255, "outside the quad stays the sentinel"))
		return 2;

	/* 2: QUAD_STRIP header under FILL -- two quads. */
	printf("\n-- quad strip: header 0x61818377, FILL, routine 0x10 --\n");
	put_vertex(v, 0, -0.9f, -0.8f);
	put_vertex(v, 1, -0.9f, 0.8f);
	put_vertex(v, 2, 0.0f, -0.8f);
	put_vertex(v, 3, 0.0f, 0.8f);
	put_vertex(v, 4, 0.9f, -0.8f);
	put_vertex(v, 5, 0.9f, 0.8f);
	if (draw_it(0, WC3C_CMD_PRIM_QUAD_STRIP, WC3C_EXEC_FUNCTION, v, 6))
		goto engine_failed;
	if (rect_all(W / 4, H / 2, 255, 255, 255,
		     "quad strip: first quad's interior is white") ||
	    rect_all(3 * W / 4, H / 2, 255, 255, 255,
		     "quad strip: second quad's interior is white"))
		return 2;

	/* 3: POLYGON header under FILL (the ordinary routine: both faces
	 * FILL keep the triangle-class word). */
	printf("\n-- polygon: header 0x62019252, FILL, routine 0x10 --\n");
	put_vertex(v, 0, 0.0f, 0.8f);
	put_vertex(v, 1, -0.76f, 0.25f);
	put_vertex(v, 2, -0.47f, -0.65f);
	put_vertex(v, 3, 0.47f, -0.65f);
	put_vertex(v, 4, 0.76f, 0.25f);
	if (draw_it(0, WC3C_CMD_PRIM_POLYGON, WC3C_EXEC_FUNCTION, v, 5))
		goto engine_failed;
	if (rect_all(W / 2, H / 2, 255, 255, 255,
		     "pentagon interior is white"))
		return 2;

	/*
	 * 4: the LINE/LINE quad -- ordinary routine (front == back keeps the
	 * table's 0x10).  The centre is the diagonal midpoint: CLEAR is the
	 * witness that the engine assembled a QUAD, not two triangles.
	 */
	printf("\n-- quads under LINE/LINE: 4 edges, NO diagonal --\n");
	put_vertex(v, 0, -0.6f, -0.8f);
	put_vertex(v, 1, 0.6f, -0.8f);
	put_vertex(v, 2, 0.6f, 0.8f);
	put_vertex(v, 3, -0.6f, 0.8f);
	if (draw_it(1, WC3C_CMD_PRIM_QUADS, WC3C_EXEC_FUNCTION, v, 4))
		goto engine_failed;
	if (rect_all(W / 2, H / 2, 0, 0, 255,
		     "quad LINE interior (the would-be diagonal) is clear") ||
	    rect_any(ndc_x_px(0.6f), H / 2, 255, 255, 255,
		     "quad LINE right edge is lit"))
		return 2;

	/* 5b: a TWO-SIDED quad -- front LINE, back FILL.  The vendor's
	 * cull-class routine computes the facing for every n-gon class, so
	 * this asks whether the per-face modes apply to a native quad the way
	 * A13 measured them for triangles.  The quad is wound CCW, so the
	 * FRONT (LINE) mode applies: edges only, interior clear. */
	printf("\n-- quads under LINE/FILL (two-sided) --\n");
	/* Differing faces select the CULL-class routine even with culling off
	 * (A13 section 1.2), and the kernel refuses 0x10 there. */
	if (draw_it(3, WC3C_CMD_PRIM_QUADS, WC3C_EXEC_FUNCTION_CULL, v, 4))
		goto engine_failed;
	if (rect_all(W / 2, H / 2, 0, 0, 255,
		     "two-sided quad, front-facing: interior clear (LINE)") ||
	    rect_any(ndc_x_px(0.6f), H / 2, 255, 255, 255,
		     "two-sided quad, front-facing: right edge lit"))
		return 2;

	/* 5: the POINT/POINT quad -- four corner points, nothing else.  The
	 * corner rows sit at NDC y = +-0.8; probe both without assuming the
	 * readback's y orientation by checking one corner in each row. */
	printf("\n-- quads under POINT/POINT: 4 corners only --\n");
	if (draw_it(2, WC3C_CMD_PRIM_QUADS, WC3C_EXEC_FUNCTION, v, 4))
		goto engine_failed;
	if (rect_all(W / 2, H / 2, 0, 0, 255,
		     "quad POINT interior is clear") ||
	    rect_any(ndc_x_px(0.6f), H / 2 - (uint32_t)(0.8f * H / 2) - PROBE / 2,
		     255, 255, 255, "a quad POINT corner is lit") ||
	    rect_any(ndc_x_px(0.6f), H / 2 + (uint32_t)(0.8f * H / 2) - PROBE / 2,
		     255, 255, 255, "the opposite-row corner is lit too"))
		return 2;
	return 0;

engine_failed:
	fprintf(stderr,
		"CLEAR/DRAW/FINISH/READBACK failed (%s): sync and REBOOT before another engine operation\n",
		strerror(errno));
	return errno == EINVAL || errno == EOPNOTSUPP ? 3 : 2;
}

static int run_x25(void)
{
	float v[5 * 6];

	printf("\n-- polygon under LINE/LINE: routine 0x25, perimeter only --\n");
	put_vertex(v, 0, 0.0f, 0.8f);
	put_vertex(v, 1, -0.76f, 0.25f);
	put_vertex(v, 2, -0.47f, -0.65f);
	put_vertex(v, 3, 0.47f, -0.65f);
	put_vertex(v, 4, 0.76f, 0.25f);
	if (draw_it(1, WC3C_CMD_PRIM_POLYGON, 0x25u, v, 5))
		goto engine_failed;
	if (rect_all(W / 2, H / 2, 0, 0, 255,
		     "pentagon LINE interior is clear") ||
	    rect_any(ndc_x_px(0.681f), H / 2, 255, 255, 255,
		     "pentagon LINE right edge is lit"))
		return 2;

	/* The POINT face on the same routine: vertices only.  The apex at
	 * NDC (0, 0.8) is probed in both possible rows. */
	printf("\n-- polygon under POINT/POINT: routine 0x25, vertices only --\n");
	if (draw_it(2, WC3C_CMD_PRIM_POLYGON, 0x25u, v, 5))
		goto engine_failed;
	if (rect_all(W / 2, H / 2, 0, 0, 255,
		     "pentagon POINT interior is clear"))
		return 2;
	{
		uint32_t hi = H / 2 - (uint32_t)(0.8f * H / 2) - PROBE / 2;
		uint32_t lo = H / 2 + (uint32_t)(0.8f * H / 2) - PROBE / 2;
		uint32_t px[PROBE * PROBE];
		unsigned i;
		int lit = 0;

		if (!read_rect(ndc_x_px(0.0f), hi, px))
			for (i = 0; i < PROBE * PROBE; i++)
				if (color_close(px[i], 255, 255, 255))
					lit = 1;
		if (!read_rect(ndc_x_px(0.0f), lo, px))
			for (i = 0; i < PROBE * PROBE; i++)
				if (color_close(px[i], 255, 255, 255))
					lit = 1;
		check(lit, "the pentagon's apex point is lit");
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
	const char *mode = argc > 2 ? argv[2] : "safe";
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	int ret = 0;

	if (strcmp(mode, "safe") && strcmp(mode, "x25") &&
	    strcmp(mode, "all")) {
		fprintf(stderr, "usage: %s [/dev/dri/card0] [safe|x25|all]\n",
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
	printf("abi %u.%u features %#llx\n", info.abi_major, info.abi_minor,
	       (unsigned long long)info.features);
	check(!!(info.features & DRM_WILDCAT_FEATURE_NGON),
	      "FEATURE_NGON advertised");
	if (!(info.features & DRM_WILDCAT_FEATURE_NGON))
		return 1;
	if (do_modeset()) {
		close(fd);
		return 1;
	}
	if (!strcmp(mode, "safe") || !strcmp(mode, "all"))
		ret = run_safe();
	if (!ret && (!strcmp(mode, "x25") || !strcmp(mode, "all")))
		ret = run_x25();
	undo_modeset();
	close(fd);
	if (ret)
		return ret;
	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	return failures ? 1 : 0;
}
