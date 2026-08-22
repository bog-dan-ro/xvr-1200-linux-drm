// SPDX-License-Identifier: MIT
/*
 * glwcstipple -- where does the hardware polygon stipple actually land?
 *
 * The mask FORMAT is not in question.  Both vendor drivers copy their stored
 * 32-word mask into the 0x67 LoadPolygonStipple frame verbatim, and they run on
 * opposite-endian hosts, so between them they pin the wire word rather than a
 * byte order: bit b of word r is the pixel at x = b, and a set bit draws.
 * (RHEL3's __glUnpackImage@0009055c bit-reverses every byte of a GL_BITMAP on
 * unpack and __CGValidateRasterizationRegisters@000fe848 copies the result out
 * little-endian; Solaris 9's ogl_ifb_eval_polygon_stipple@001352f0 keeps the
 * bitmap MSB-first and reverses the whole word through
 * ogl_ifb_reverse_bits@0016e868.  Both land on x = bit index.)
 *
 * What NEITHER of them says is which hardware pixel row 0 lands on, because
 * neither compensates for anything: both leave the register's pattern-phase
 * field ([4:0] X, [9:5] Y -- read off the DDX, which drives the same register
 * for X's 8x8 pattern fill) at zero and send the rows in order.  GL anchors the
 * pattern at the window's LOWER-left corner and this hardware scans out from the
 * TOP, so the row order is exactly the thing a binary cannot settle.
 *
 * So this probe MEASURES it, and prints the measurement whether it passes or
 * fails.  It lights one GL row at a time and one GL column at a time and says
 * which window row and column came back, so a wrong map is named rather than
 * merely detected -- and only then checks a full pattern against the GL rule
 *
 *     fragment (x, y) is drawn iff bit (x mod 32, y mod 32) of the mask is set
 *
 * with x, y window coordinates from the lower-left corner.
 *
 * It refuses to report anything unless GL_RENDERER says the native path is
 * installed: no piglit test can reach it either, because the native draw path
 * installs only for a full-screen client on the scanout.  Run it BOTH ways --
 * WILDCAT_PSTIPPLE=1 is the hardware, WILDCAT_PSTIPPLE=0 diverts to softpipe and
 * is the reference arm that says the probe itself is right.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcstipple glwcstipple.c -lGL -lX11
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 WILDCAT_PSTIPPLE=1 \
 *      /root/wildcat/probe/glwcstipple
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* The read-back block: two 32x32 tiles across and down, so a pattern that is
 * right in one tile and wrong in the next is caught. */
#define TILE		32
#define BLOCK		64

static int failures;
static unsigned win_w, win_h;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

/*
 * `rows[y]` holds the pattern row y counted from the BOTTOM, bit x set for the
 * pixel at x -- i.e. exactly the GL rule, written the way it reads.  GL wants
 * 128 bytes MSB-first with the first byte the leftmost eight pixels of the first
 * (bottom) row, which is the repacking below.
 */
static void set_stipple(const uint32_t rows[TILE])
{
	GLubyte mask[TILE * 4];
	unsigned y, x;

	memset(mask, 0, sizeof(mask));
	for (y = 0; y < TILE; y++)
		for (x = 0; x < TILE; x++)
			if (rows[y] & (1u << x))
				mask[y * 4 + (x >> 3)] |=
					(GLubyte)(0x80u >> (x & 7));
	glPolygonStipple(mask);
}

/* One white quad covering the whole window, on a black clear. */
static void draw_quad(void)
{
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glColor3f(1.0f, 1.0f, 1.0f);
	glBegin(GL_QUADS);
	glVertex2f(0.0f, 0.0f);
	glVertex2f((float)win_w, 0.0f);
	glVertex2f((float)win_w, (float)win_h);
	glVertex2f(0.0f, (float)win_h);
	glEnd();
	glFinish();
}

/*
 * Read a w x h block whose lower-left corner is at window (x0, y0) and return it
 * as one bit per pixel in `out`, indexed [row][col] with row 0 the BOTTOM row --
 * glReadPixels' own origin, which is GL's, which is the stipple's.
 */
static void read_block(int x0, int y0, unsigned w, unsigned h,
		       unsigned char *out)
{
	static unsigned char px[BLOCK * BLOCK * 4];
	unsigned r, c;

	glReadPixels(x0, y0, (GLsizei)w, (GLsizei)h, GL_RGBA,
		     GL_UNSIGNED_BYTE, px);
	for (r = 0; r < h; r++)
		for (c = 0; c < w; c++)
			out[r * w + c] = px[(r * w + c) * 4] > 127 ? 1 : 0;
}

/* Which of the first 32 rows of a block came back lit at column `col`. */
static uint32_t lit_rows(const unsigned char *blk, unsigned w, unsigned col)
{
	uint32_t m = 0;
	unsigned r;

	for (r = 0; r < TILE; r++)
		if (blk[r * w + col])
			m |= 1u << r;
	return m;
}

/* Which of the first 32 columns came back lit in row `row`. */
static uint32_t lit_cols(const unsigned char *blk, unsigned w, unsigned row)
{
	uint32_t m = 0;
	unsigned c;

	for (c = 0; c < TILE; c++)
		if (blk[row * w + c])
			m |= 1u << c;
	return m;
}

static int only_bit(uint32_t m, unsigned want)
{
	return m == (1u << want);
}

/* A stable pattern with no symmetry a wrong map could hide behind: not
 * row-symmetric, not column-symmetric, not periodic in 2, 4, 8 or 16. */
static void build_pattern(uint32_t rows[TILE])
{
	uint32_t s = 0x2545f491u;
	unsigned y;

	for (y = 0; y < TILE; y++) {
		s ^= s << 13;
		s ^= s >> 17;
		s ^= s << 5;
		rows[y] = s;
	}
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA,
		GLX_DOUBLEBUFFER,
		GLX_RED_SIZE, 8,
		GLX_GREEN_SIZE, 8,
		GLX_BLUE_SIZE, 8,
		None
	};
	static const unsigned probe_index[] = { 0, 1, 5, 17, 31 };
	static unsigned char blk[BLOCK * BLOCK];
	uint32_t rows[TILE], pattern[TILE];
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	unsigned i, r, c;
	int native, ok, shown;

	/* Line-buffered: a probe that dies mid-run must still have printed what
	 * it measured, and a pipe would otherwise swallow all of it. */
	setvbuf(stdout, NULL, _IOLBF, 0);

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcstipple: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	win_w = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	win_h = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));

	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcstipple: no double-buffered RGBA visual\n");
		return 1;
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	if (!ctx) {
		fprintf(stderr, "glwcstipple: glXCreateContext failed\n");
		return 1;
	}
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	swa.event_mask = ExposureMask | StructureNotifyMask;
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, win_w, win_h,
			    0, vi->depth, InputOutput, vi->visual,
			    CWColormap | CWEventMask, &swa);
	XStoreName(dpy, win, "glwcstipple");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcstipple: glXMakeCurrent failed\n");
		return 1;
	}

	renderer = (const char *)glGetString(GL_RENDERER);
	printf("GL_RENDERER: %s\n", renderer ? renderer : "(null)");
	printf("window     : %ux%u\n", win_w, win_h);
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	check(native, "the native draw path is installed");
	if (!native) {
		printf("== FAIL: not measuring the hardware; "
		       "run under meson devenv with WILDCAT_NATIVE=1 ==\n");
		return 1;
	}

	glViewport(0, 0, (GLsizei)win_w, (GLsizei)win_h);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrtho(0.0, (GLdouble)win_w, 0.0, (GLdouble)win_h, -1.0, 1.0);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_TEXTURE_2D);
	glShadeModel(GL_FLAT);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

	/* ---- the two origin-independent cases first: they are gl-1.0-no-op-
	 * paths' own, and if they fail nothing below means anything. ---- */
	for (i = 0; i < TILE; i++)
		rows[i] = 0xffffffffu;
	set_stipple(rows);
	glEnable(GL_POLYGON_STIPPLE);
	draw_quad();
	read_block(0, 0, BLOCK, BLOCK, blk);
	glXSwapBuffers(dpy, win);
	ok = 1;
	for (i = 0; i < BLOCK * BLOCK; i++)
		if (!blk[i])
			ok = 0;
	check(ok, "an all-ones mask draws every fragment");

	for (i = 0; i < TILE; i++)
		rows[i] = 0;
	set_stipple(rows);
	draw_quad();
	read_block(0, 0, BLOCK, BLOCK, blk);
	glXSwapBuffers(dpy, win);
	ok = 1;
	for (i = 0; i < BLOCK * BLOCK; i++)
		if (blk[i])
			ok = 0;
	check(ok, "an all-zeros mask draws nothing");

	/* ---- the row map ---- */
	for (i = 0; i < sizeof(probe_index) / sizeof(probe_index[0]); i++) {
		const unsigned y = probe_index[i];
		uint32_t got;
		char label[128];

		memset(rows, 0, sizeof(rows));
		rows[y] = 0xffffffffu;
		set_stipple(rows);
		draw_quad();
		read_block(0, 0, BLOCK, BLOCK, blk);
		glXSwapBuffers(dpy, win);

		got = lit_rows(blk, BLOCK, TILE / 2);
		snprintf(label, sizeof(label),
			 "GL row %2u lights window rows 0x%08x (want 0x%08x)",
			 y, got, 1u << y);
		check(only_bit(got, y), label);
	}

	/* ---- the column map ---- */
	for (i = 0; i < sizeof(probe_index) / sizeof(probe_index[0]); i++) {
		const unsigned x = probe_index[i];
		uint32_t got;
		char label[128];

		for (r = 0; r < TILE; r++)
			rows[r] = 1u << x;
		set_stipple(rows);
		draw_quad();
		read_block(0, 0, BLOCK, BLOCK, blk);
		glXSwapBuffers(dpy, win);

		got = lit_cols(blk, BLOCK, TILE / 2);
		snprintf(label, sizeof(label),
			 "GL col %2u lights window cols 0x%08x (want 0x%08x)",
			 x, got, 1u << x);
		check(only_bit(got, x), label);
	}

	/* ---- a whole pattern, over four tiles, at two window origins ---- */
	build_pattern(pattern);
	set_stipple(pattern);
	draw_quad();
	ok = 1;
	shown = 0;
	for (i = 0; i < 2; i++) {
		/* (0,0) is the anchor GL names; (192,128) is 6 and 4 tiles
		 * along it, so a pattern anchored anywhere else -- or to the
		 * top of the screen -- disagrees here. */
		const int x0 = i ? 192 : 0;
		const int y0 = i ? 128 : 0;

		read_block(x0, y0, BLOCK, BLOCK, blk);
		for (r = 0; r < BLOCK; r++) {
			for (c = 0; c < BLOCK; c++) {
				unsigned wx = (unsigned)(x0 + (int)c) % TILE;
				unsigned wy = (unsigned)(y0 + (int)r) % TILE;
				int want = (pattern[wy] >> wx) & 1;

				if (blk[r * BLOCK + c] == want)
					continue;
				ok = 0;
				if (shown++ < 8)
					printf("      (%4d,%4d): drew %d, GL "
					       "wants %d  [mask bit (%u,%u)]\n",
					       x0 + (int)c, y0 + (int)r,
					       blk[r * BLOCK + c], want, wx, wy);
			}
		}
	}
	glXSwapBuffers(dpy, win);
	check(ok, "a 32x32 pattern is drawn where GL's window-coordinate rule "
	      "says, in every tile");

	glDisable(GL_POLYGON_STIPPLE);
	draw_quad();
	read_block(0, 0, BLOCK, BLOCK, blk);
	glXSwapBuffers(dpy, win);
	ok = 1;
	for (i = 0; i < BLOCK * BLOCK; i++)
		if (!blk[i])
			ok = 0;
	check(ok, "disabling the stipple draws every fragment again");

	/*
	 * LAST, because it is sticky: a logic operation diverts the draw to
	 * softpipe, and from then on the colour buffer is software-owned and
	 * every later draw follows it onto the CPU.
	 *
	 * That is exactly what makes it the arm worth having.  The driver takes
	 * the draw module's own stipple stage OUT of the pipeline while the
	 * hardware carries the pattern, so a diverted stippled draw is the one
	 * case where the pattern has to be handed BACK -- and if it is not, this
	 * quad comes out solid white with nothing else complaining.
	 */
	glEnable(GL_POLYGON_STIPPLE);
	set_stipple(pattern);
	glLogicOp(GL_COPY);
	glEnable(GL_COLOR_LOGIC_OP);
	draw_quad();
	read_block(0, 0, BLOCK, BLOCK, blk);
	glXSwapBuffers(dpy, win);
	glDisable(GL_COLOR_LOGIC_OP);
	ok = 1;
	shown = 0;
	for (r = 0; r < BLOCK; r++)
		for (c = 0; c < BLOCK; c++) {
			int want = (pattern[r % TILE] >> (c % TILE)) & 1;

			if (blk[r * BLOCK + c] == want)
				continue;
			ok = 0;
			if (shown++ < 4)
				printf("      (%4u,%4u): drew %d, GL wants "
				       "%d\n", c, r, blk[r * BLOCK + c], want);
		}
	check(ok, "a stippled draw that diverts to softpipe keeps its pattern");
	printf("  (the divert above is deliberate: this run's sw-owned-color "
	       "counter is expected to be non-zero)\n");

	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
