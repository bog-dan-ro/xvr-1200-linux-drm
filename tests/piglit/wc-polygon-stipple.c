// SPDX-License-Identifier: MIT
/*
 * wc-polygon-stipple -- is a real 32x32 polygon stipple drawn where GL says?
 *
 * The curated GL 1.0-1.3 profile has exactly one polygon-stipple test,
 * `spec@!opengl 1.0@gl-1.0-no-op-paths`, and it only ever sets all-ones or
 * all-zeros: two masks that are the same under EVERY row order, bit order and
 * anchor.  It cannot see a pattern drawn upside down, mirrored, or one pixel
 * off, so ABI 1.33 (hardware polygon stipple) shipped with no test in the
 * profile that could fail if the mask were mapped wrongly.  This is that test.
 *
 * It checks the GL rule directly:
 *
 *     fragment (x, y) is drawn iff bit (x mod 32, y mod 32) of the mask is set
 *
 * with x, y window coordinates from the LOWER-left corner, over a region wider
 * and taller than one tile so a pattern anchored to the wrong corner disagrees.
 * The mask has no symmetry to hide behind -- it is not row-symmetric, not
 * column-symmetric and not periodic in 2, 4, 8 or 16 -- so a transposed, mirrored
 * or rotated map fails rather than passing by accident.
 *
 * Two controls that cannot legitimately pass if the instrument is broken: the
 * all-ones mask must draw the whole quad and the all-zeros mask must draw none
 * of it, measured with the same code path as the pattern.
 *
 * ⚠ WHERE THIS RUNS.  Under `-fbo`, or in piglit's default small window, the
 * wildcat native draw path is not installed and this measures SOFTPIPE -- which
 * is still worth having, because softpipe is where every stipple that diverts
 * ends up and the divert is what a broken draw-module gate would break.  The
 * HARDWARE instrument is `drm-wildcat/tests/probe/glwcstipple`, which refuses to
 * report unless GL_RENDERER says the native path is installed.  This test prints
 * GL_RENDERER so a result is never ambiguous about which one it measured.
 *
 * Deliberately NOT added to `wildcat_gl13.py`: adding a test to the profile
 * changes its totals and makes every earlier pass/fail count incomparable.  Same
 * reasoning as wc-line-smooth-profile.c and wc-flat-color-quad.c.
 *
 * Build on the blade:
 *   cp wc-polygon-stipple.c /root/work/piglit/tests/general/
 *   # in tests/general/CMakeLists.gl.txt:
 *   piglit_add_executable (wc-polygon-stipple wc-polygon-stipple.c)
 *   cd /root/work/piglit && cmake . && make wc-polygon-stipple
 *
 *   cd /root/mesa && meson devenv -C b-wildcat env WILDCAT_NATIVE=1 DISPLAY=:1 \
 *       /root/work/piglit/bin/wc-polygon-stipple -auto -fbo
 */
#include "piglit-util-gl.h"

#define TILE	32
/* Two tiles across and down, plus a few pixels, so the tiling itself is
 * checked and not only one tile's contents. */
#define REGION	72

PIGLIT_GL_TEST_CONFIG_BEGIN

	config.supports_gl_compat_version = 10;
	config.window_visual = PIGLIT_GL_VISUAL_RGBA | PIGLIT_GL_VISUAL_DOUBLE;
	config.window_width = REGION + 8;
	config.window_height = REGION + 8;
	config.khr_no_error_support = PIGLIT_NO_ERRORS;

PIGLIT_GL_TEST_CONFIG_END

/* rows[y] holds pattern row y counted from the BOTTOM, bit x set for pixel x --
 * the GL rule written the way it reads.  GL wants 128 bytes MSB-first with the
 * first byte the leftmost eight pixels of the bottom row. */
static void
set_stipple(const GLuint rows[TILE])
{
	GLubyte mask[TILE * 4];
	int y, x;

	memset(mask, 0, sizeof(mask));
	for (y = 0; y < TILE; y++)
		for (x = 0; x < TILE; x++)
			if (rows[y] & (1u << x))
				mask[y * 4 + (x >> 3)] |=
					(GLubyte)(0x80u >> (x & 7));
	glPolygonStipple(mask);
}

static void
build_pattern(GLuint rows[TILE])
{
	GLuint s = 0x2545f491u;
	int y;

	for (y = 0; y < TILE; y++) {
		s ^= s << 13;
		s ^= s >> 17;
		s ^= s << 5;
		rows[y] = s;
	}
}

static void
draw_quad(void)
{
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor3f(1.0f, 1.0f, 1.0f);
	piglit_draw_rect(-1.0f, -1.0f, 2.0f, 2.0f);
}

/* Read the REGION x REGION block at the window's lower-left corner as one bit
 * per pixel, row 0 the BOTTOM row -- glReadPixels' origin, which is GL's. */
static void
read_region(unsigned char *out)
{
	static GLubyte px[REGION * REGION * 4];
	int r, c;

	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(0, 0, REGION, REGION, GL_RGBA, GL_UNSIGNED_BYTE, px);
	for (r = 0; r < REGION; r++)
		for (c = 0; c < REGION; c++)
			out[r * REGION + c] =
				px[(r * REGION + c) * 4] > 127 ? 1 : 0;
}

void
piglit_init(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	printf("GL_RENDERER: %s\n", (const char *)glGetString(GL_RENDERER));
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glShadeModel(GL_FLAT);
}

enum piglit_result
piglit_display(void)
{
	static unsigned char blk[REGION * REGION];
	static const int probe_index[] = { 0, 1, 5, 17, 31 };
	GLuint rows[TILE], pattern[TILE];
	bool pass = true;
	int i, r, c, shown;

	/* Control 1: all ones draws everything. */
	for (i = 0; i < TILE; i++)
		rows[i] = 0xffffffffu;
	set_stipple(rows);
	glEnable(GL_POLYGON_STIPPLE);
	draw_quad();
	read_region(blk);
	for (i = 0; i < REGION * REGION; i++) {
		if (!blk[i]) {
			printf("all-ones mask left pixel %d unpainted\n", i);
			pass = false;
			break;
		}
	}

	/* Control 2: all zeros draws nothing. */
	for (i = 0; i < TILE; i++)
		rows[i] = 0;
	set_stipple(rows);
	draw_quad();
	read_region(blk);
	for (i = 0; i < REGION * REGION; i++) {
		if (blk[i]) {
			printf("all-zeros mask painted pixel %d\n", i);
			pass = false;
			break;
		}
	}

	/*
	 * The row and column MAPS, before the pattern check, so a wrong map is
	 * named rather than merely detected.  Light one GL row (then one GL
	 * column) at a time and say which one came back.  This is what caught
	 * ABI 1.33's first FBO bug: the pattern check alone said "wrong", the
	 * map says "shifted by 16 rows", which is a derivation.
	 */
	printf("drawing to %dx%d\n", piglit_width, piglit_height);
	for (i = 0; i < (int)(sizeof(probe_index) / sizeof(probe_index[0])); i++) {
		const int y = probe_index[i];
		uint32_t got = 0;

		memset(rows, 0, sizeof(rows));
		rows[y] = 0xffffffffu;
		set_stipple(rows);
		draw_quad();
		read_region(blk);
		for (r = 0; r < TILE; r++)
			if (blk[r * REGION + TILE / 2])
				got |= 1u << r;
		if (got != (1u << y)) {
			printf("GL row %2d lights rows 0x%08x (want 0x%08x)\n",
			       y, got, 1u << y);
			pass = false;
		}
	}
	for (i = 0; i < (int)(sizeof(probe_index) / sizeof(probe_index[0])); i++) {
		const int x = probe_index[i];
		uint32_t got = 0;

		for (r = 0; r < TILE; r++)
			rows[r] = 1u << x;
		set_stipple(rows);
		draw_quad();
		read_region(blk);
		for (c = 0; c < TILE; c++)
			if (blk[(TILE / 2) * REGION + c])
				got |= 1u << c;
		if (got != (1u << x)) {
			printf("GL col %2d lights cols 0x%08x (want 0x%08x)\n",
			       x, got, 1u << x);
			pass = false;
		}
	}

	/* The pattern, against GL's window-coordinate rule. */
	build_pattern(pattern);
	set_stipple(pattern);
	draw_quad();
	read_region(blk);
	shown = 0;
	for (r = 0; r < REGION; r++) {
		for (c = 0; c < REGION; c++) {
			int want = (pattern[r % TILE] >> (c % TILE)) & 1;

			if (blk[r * REGION + c] == want)
				continue;
			pass = false;
			if (shown++ < 8)
				printf("(%2d,%2d): drew %d, GL wants %d "
				       "[mask bit (%d,%d)]\n", c, r,
				       blk[r * REGION + c], want,
				       c % TILE, r % TILE);
		}
	}

	/* And disabling it paints everything again. */
	glDisable(GL_POLYGON_STIPPLE);
	draw_quad();
	read_region(blk);
	for (i = 0; i < REGION * REGION; i++) {
		if (!blk[i]) {
			printf("disabled stipple left pixel %d unpainted\n", i);
			pass = false;
			break;
		}
	}

	piglit_present_results();
	return pass ? PIGLIT_PASS : PIGLIT_FAIL;
}
