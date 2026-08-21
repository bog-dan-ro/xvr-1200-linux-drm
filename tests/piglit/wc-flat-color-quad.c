// SPDX-License-Identifier: MIT
/*
 * Why does gl-1.0-polygon-line-aa draw BLACK where it asks for blue?
 *
 * That test draws one blue quad over the whole viewport and reads 0,0,0,255.
 * The command stream carries the right colour (verified: IVA 0x70004400, vertex
 * floats 0,0,1,1) and the right geometry (the quad lands exactly on the
 * framebuffer's sub-rectangle of the scanout), and the pixel is still black.
 * Blend, destination alpha and the RGBA-vs-RGB packed layout were each ruled out
 * by forcing them off one at a time -- the quad stayed black in every arm.
 *
 * So this bisects the remaining GL state instead of guessing.  Each arm draws
 * the same full-viewport quad and reports the centre pixel; the arms differ in
 * exactly one piece of state, and the FIRST arm is a control that CANNOT
 * legitimately read zero (see findings/probe-boundary-measurement rules: an
 * instrument with no impossible-to-fake control measures nothing).
 *
 * Run:
 *   cd /root/mesa && meson devenv -C b-wildcat env WILDCAT_NATIVE=1 DISPLAY=:1 \
 *       /root/work/piglit/bin/wc-flat-color-quad -auto -fbo
 */
#include "piglit-util-gl.h"

PIGLIT_GL_TEST_CONFIG_BEGIN

	config.supports_gl_compat_version = 10;
	/* The failing test's visual exactly: RGBA, single-buffered. */
	/* The two failing tests are SINGLE-buffered; every comparable passing
	 * test is double-buffered.  WC_DB=1 switches this arm of the comparison. */
	config.window_visual = PIGLIT_GL_VISUAL_RGBA |
		(getenv("WC_DB") && atoi(getenv("WC_DB")) ?
		 PIGLIT_GL_VISUAL_DOUBLE : 0);
	/* Sweepable: the failing tests use piglit's 160x160 default, the passing
	 * line tests use 300x100, and a fullscreen framebuffer takes a different
	 * path again (fb == scanout).  WC_W/WC_H select which is measured. */
	config.window_width = getenv("WC_W") ? atoi(getenv("WC_W")) : 160;
	config.window_height = getenv("WC_H") ? atoi(getenv("WC_H")) : 160;
	config.khr_no_error_support = PIGLIT_NO_ERRORS;

PIGLIT_GL_TEST_CONFIG_END

void
piglit_init(int argc, char **argv)
{
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0.0, 1.0, 0.0, 1.0, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glClearColor(1, 1, 1, 1);	/* white, like the failing test */
}

/* One full-viewport quad.  per_vertex chooses whether the colour arrives as a
 * per-vertex attribute (so the vertex shader has a COLOR output) or as a single
 * constant before glBegin (which is what makes the driver's "colour absent"
 * flat-colour path run). */
static void
quad(int per_vertex, float r, float g, float b, float a)
{
	if (!per_vertex)
		glColor4f(r, g, b, a);
	glBegin(GL_QUADS);
	if (per_vertex) glColor4f(r, g, b, a);
	glVertex2f(-1.0f, -1.0f);
	if (per_vertex) glColor4f(r, g, b, a);
	glVertex2f( 1.0f, -1.0f);
	if (per_vertex) glColor4f(r, g, b, a);
	glVertex2f( 1.0f,  1.0f);
	if (per_vertex) glColor4f(r, g, b, a);
	glVertex2f(-1.0f,  1.0f);
	glEnd();
}

struct arm {
	const char *name;
	int no_quad;		/* clear only: isolates readback from drawing */
	int per_vertex;
	int blend;
	int line_smooth;
	int polygon_mode_back_line;
	int shade_smooth;
};

static const struct arm arms[] = {
	/* CONTROL 1: clear only.  A white clear read back as anything but white
	 * means the READBACK is wrong and no arm below can be interpreted. */
	{ "CONTROL clear only, no quad at all",     1, 0, 0, 0, 0, 1 },
	/* CONTROL 2: plainest possible coloured quad. */
	{ "CONTROL per-vertex colour, no other state", 0, 1, 0, 0, 0, 1 },
	{ "constant colour (flat-colour path)",        0, 0, 0, 0, 0, 1 },
	{ "constant + blend",                          0, 0, 1, 0, 0, 1 },
	{ "constant + LINE_SMOOTH",                    0, 0, 0, 1, 0, 1 },
	{ "constant + polygonMode(BACK,LINE)",         0, 0, 0, 0, 1, 1 },
	{ "per-vertex + polygonMode(BACK,LINE)",       0, 1, 0, 0, 1, 1 },
	{ "per-vertex + LINE_SMOOTH",                  0, 1, 0, 1, 0, 1 },
	{ "per-vertex + blend",                        0, 1, 1, 0, 0, 1 },
	/* the failing test's full state, both colour sources */
	{ "FULL failing state, constant colour",       0, 0, 1, 1, 1, 1 },
	{ "FULL failing state, per-vertex colour",     0, 1, 1, 1, 1, 1 },
};

enum piglit_result
piglit_display(void)
{
	enum piglit_result result = PIGLIT_PASS;
	unsigned i;

	printf("framebuffer %dx%d; each arm draws a BLUE (0,0,1,1) quad over the\n"
	       "whole viewport on a WHITE clear, then reads the centre pixel.\n"
	       "expected 0 0 255; white 255 255 255 means the quad never landed,\n"
	       "black 0 0 0 means it landed with the colour lost.\n\n",
	       piglit_width, piglit_height);

	for (i = 0; i < ARRAY_SIZE(arms); i++) {
		const struct arm *a = &arms[i];
		GLubyte px[4] = { 0, 0, 0, 0 };
		const char *verdict;

		/* State for this arm only. */
		glDisable(GL_BLEND);
		glDisable(GL_LINE_SMOOTH);
		glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
		glShadeModel(a->shade_smooth ? GL_SMOOTH : GL_FLAT);
		if (a->blend) {
			glEnable(GL_BLEND);
			glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
		}
		if (a->line_smooth) {
			glEnable(GL_LINE_SMOOTH);
			glHint(GL_LINE_SMOOTH_HINT, GL_NICEST);
			glLineWidth(1.5);
		}
		if (a->polygon_mode_back_line)
			glPolygonMode(GL_BACK, GL_LINE);

		glClear(GL_COLOR_BUFFER_BIT);
		if (!a->no_quad)
			quad(a->per_vertex, 0.0f, 0.0f, 1.0f, 1.0f);
		glFlush();

		glReadPixels(piglit_width / 2, piglit_height / 2, 1, 1,
			     GL_RGBA, GL_UNSIGNED_BYTE, px);

		if (a->no_quad)
			verdict = (px[0] > 200 && px[1] > 200 && px[2] > 200) ?
				"WHITE (correct: the clear is readable)" :
				"WRONG: a white clear did not read back white";
		else if (px[2] > 200 && px[0] < 60 && px[1] < 60)
			verdict = "BLUE  (correct)";
		else if (px[0] > 200 && px[1] > 200 && px[2] > 200)
			verdict = "WHITE (quad never landed)";
		else if (px[0] < 60 && px[1] < 60 && px[2] < 60)
			verdict = "BLACK (landed, colour lost)";
		else
			verdict = "other";

		printf("  %-42s -> %3u %3u %3u %3u  %s\n",
		       a->name, px[0], px[1], px[2], px[3], verdict);

		/* Only the control is allowed to fail the run: everything else
		 * is diagnostic output, not a pass criterion. */
		if (i == 0 && !(px[0] > 200 && px[1] > 200 && px[2] > 200)) {
			printf("  !! a white CLEAR did not read back white -- the "
			       "readback path is wrong, so every arm below is "
			       "meaningless\n");
			result = PIGLIT_FAIL;
		}
		if (i == 1 && !(px[2] > 200 && px[0] < 60 && px[1] < 60)) {
			printf("  !! the CONTROL did not draw -- this instrument "
			       "is measuring nothing; fix it before reading the "
			       "arms above\n");
			result = PIGLIT_FAIL;
		}
	}
	return result;
}
