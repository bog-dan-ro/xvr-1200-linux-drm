/*
 * Copyright © 2026 KDAB
 * SPDX-License-Identifier: MIT
 *
 * NOT a conformance test.  This is the instrument for line-smooth-coverage's
 * failure, built inside piglit only because piglit already owns the FBO, the
 * ortho projection and the visual that the failing test uses -- an ad-hoc GLX
 * probe drawing into a window measured something else entirely (nothing our
 * draws touched reached the buffer it read).
 *
 * line-smooth-coverage accumulates short GL_LINE_SMOOTH segments with
 * glBlendFunc(GL_SRC_ALPHA, GL_ONE) and asserts a pixel's total coverage is
 * exactly 1.0.  It fails at 80 where it wants 127, and it stops at the first
 * band because its own `pass = pass && probe(...)` short-circuits, so the only
 * datum in the profile results is "segments of 0.25 give 80".
 *
 * Two things could produce that, and they are separable:
 *
 *   A  the coverage PROFILE of one long line is wrong;
 *   B  the profile is right and SPLITTING loses coverage.
 *
 * So: print the row profile of one unsplit line at several widths, then the same
 * geometry split at several segment lengths, then an aliased control whose
 * answer cannot be a matter of opinion.
 */
#include "piglit-util-gl.h"

PIGLIT_GL_TEST_CONFIG_BEGIN
	config.supports_gl_compat_version = 10;
	config.window_width = 300;
	config.window_height = 100;
	config.window_visual = PIGLIT_GL_VISUAL_RGB | PIGLIT_GL_VISUAL_DOUBLE;
PIGLIT_GL_TEST_CONFIG_END

#define BASE	20
#define LOW	(BASE - 3)
#define ROWS	9

static void
profile(const char *what)
{
	GLubyte px[ROWS][4];
	int i, sum = 0;

	glFinish();
	glReadPixels(150, LOW, 1, ROWS, GL_RGBA, GL_UNSIGNED_BYTE, px);
	printf("  %-30s", what);
	for (i = 0; i < ROWS; i++) {
		printf(" %3u", px[i][0]);
		sum += px[i][0];
	}
	printf("   sum %4d = %.3f of one 0.5 grey\n", sum, sum / 127.5);
}

static void
draw(float width, float seg, bool smooth, bool blend)
{
	float x;

	glClearColor(0.0, 0.0, 0.0, 0.0);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor4f(0.5, 0.5, 0.5, 1.0);
	if (smooth)
		glEnable(GL_LINE_SMOOTH);
	else
		glDisable(GL_LINE_SMOOTH);
	if (blend) {
		glEnable(GL_BLEND);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE);
	} else {
		glDisable(GL_BLEND);
	}
	glLineWidth(width);
	if (seg <= 0.0f) {
		glBegin(GL_LINES);
		glVertex2f(0, BASE + 0.5);
		glVertex2f(piglit_width, BASE + 0.5);
		glEnd();
	} else {
		for (x = 0; x < piglit_width; x += seg) {
			glBegin(GL_LINES);
			glVertex2f(x, BASE + 0.5);
			glVertex2f(x + seg, BASE + 0.5);
			glEnd();
		}
	}
}

enum piglit_result
piglit_display(void)
{
	static const float widths[] = { 1.0, 2.0, 3.0 };
	static const float segs[] = { 0.25, 0.5, 1.0, 2.0, 4.0 };
	char label[64];
	unsigned i;

	printf("GL_RENDERER: %s\n", (const char *)glGetString(GL_RENDERER));
	printf("rows %d..%d of column 150, red channel; "
	       "a fully covered row of 0.5 grey is 127 or 128\n\n",
	       LOW, LOW + ROWS - 1);

	/* Sanity: an aliased width-3 line with no blending must be solid. */
	draw(3.0, 0.0, false, false);
	profile("SANITY aliased width 3");
	putchar('\n');

	puts("PHASE A -- one unsplit line, smooth, SRC_ALPHA/ONE");
	for (i = 0; i < ARRAY_SIZE(widths); i++) {
		draw(widths[i], 0.0, true, true);
		snprintf(label, sizeof(label), "width %.0f unsplit", widths[i]);
		profile(label);
	}

	puts("\nPHASE B -- the same geometry split into segments, width 3");
	for (i = 0; i < ARRAY_SIZE(segs); i++) {
		draw(3.0, segs[i], true, true);
		snprintf(label, sizeof(label), "segments of %.2f", segs[i]);
		profile(label);
	}

	puts("\nPHASE C -- unsplit, smooth, NO blending (raw fragment colour)");
	draw(3.0, 0.0, true, false);
	profile("width 3 smooth, no blend");

	piglit_present_results();
	return PIGLIT_PASS;
}

void
piglit_init(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	piglit_ortho_projection(piglit_width, piglit_height, GL_FALSE);
}
