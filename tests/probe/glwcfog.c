// SPDX-License-Identifier: MIT
/*
 * glwcfog -- does hardware fog put the right pixels on the screen?
 *
 * This probe exists because the piglit fog tests CANNOT answer it -- though not
 * for the reason first assumed.  `fog-modes` DOES reach the hardware under the
 * profile's own environment, and it is a real guard: it is what caught fog being
 * silently dropped on the draw module.  What it cannot do is see a WRONG FOG
 * COORDINATE, because it is orthographic AND sets its fog range equal to its
 * depth range -- clip z, NDC z and eye distance are then all affine in each
 * other, so every wrong mapping looks partly right.  Three different scale
 * constants were fitted against it and each got some of its five probes.
 *
 * (`gl-1.0-fog-linear-floor` is a separate matter: it fails on bare system
 * softpipe with no wildcat driver loaded, so it is not this driver's test to
 * pass at all.)
 *
 * So this probe is built to tell EYE-SPACE fog apart from fog computed on a
 * transformed z, which is the bug ABI 1.32 fixed:
 *
 *   - the projection is PERSPECTIVE, so eye z is not affine in clip z or NDC z;
 *   - the fog range (FOG_START..FOG_END) is deliberately NOT the depth range
 *     (Z_NEAR..Z_FAR), so a coordinate normalised to the depth range cannot
 *     accidentally agree.
 *
 * Method: one full-screen quad per frame at a known eye distance, first white
 * and then modulated by a solid non-grey 2D texture, on a black fog colour.
 * GL_LINEAR fog makes every read-back channel equal to base_channel *
 * f = (end - d)/(end - start), clamped to [0,1].  The textured arm is the
 * selector gate: it must run natively with vertex output 0xbf, not merely
 * reproduce the old untextured 0xbd pixels.
 *
 * Run it BOTH ways -- WILDCAT_FOG=1 is the hardware, WILDCAT_FOG=0 diverts to
 * softpipe and is the reference arm.  GLWCFOG_ARM=untextured, textured,
 * textured-varying, tex3d, texcube, twounit, lit, littex, litpos, litcull,
 * litrot, littwo, texturedrgb, littexrgb, twounitcull, tex3dcull,
 * littwotexcull, exp, exp2, texexp2, litexp or twounitexp2 selects one
 * diagnostic arm; the gate leaves it unset and always covers all
 * twenty-two.
 *
 * The LIT arms (ABI 1.74) fog a lit quad on the geometry engine.  The vendor
 * fogs every lighting class on the engine; this driver used to divert any lit
 * fogged draw to softpipe.  One directional light (eye (0,0,1,0), diffuse
 * 0.5, no ambient) over a global ambient of 0.1 with GL_COLOR_MATERIAL
 * tracking AMBIENT_AND_DIFFUSE lights a facing quad to 0.6 x colour, so:
 *   lit      colour (1, 0.5, 0.25) untextured          -> base 153/77/38
 *            (red-dominant on purpose: the clear is blue and the
 *            did-not-cover check reads a blue-dominant centre as the clear)
 *            (routine 0x13 and selector 0x1d -- the vendor's "texture OR
 *            fog" row -- with the lit light function 0x81 and the real
 *            modelview in the fog slot)
 *   littex   colour white under the 224/128/64 texel  -> base 134/77/38
 *   litpos   a POSITIONAL light at eye (0,0,1,1): the complex routine 0x20
 *            with function 0x83, through the eye-space-position form (the
 *            packer hands the engine eye-space vertices and the fog
 *            modelview is the identity).  N.L depends on the distance --
 *            the corners see (d+1)/sqrt(2e^2 + (d+1)^2), the same at all
 *            four, so the centre reads it too -- and the probe computes it.
 *   litcull  `lit` with GL_CULL_FACE on and the quad front-facing: the
 *            culled lit row 0x1d.
 *   litrot   `lit` under a modelview ROTATED 90 degrees about z, with the
 *            object normal (0.6,0,0.8) -- eye (0,0.6,0.8) -- and the light
 *            along eye (0,0.6,0.8): N.L = 1, base 153/77/38 as `lit`.  The
 *            lights travel in OBJECT space while the engine's modelview
 *            register holds the real, rotated matrix for the fog distance;
 *            an engine that applied that register to the normal would read
 *            N.L = 0.64 (107/54/27).
 *   littwo   TWO directional lights (the complex routine 0x20, function
 *            0x81) under the same rotation and normal: light 0 diffuse
 *            (0.5,0,0) along eye +z (N.L 0.8), light 1 diffuse (0,0.5,0)
 *            along eye +y (N.L 0.6), colour white -> (0.5,0.4,0.1),
 *            128/102/26; the same register misuse would read 128/26/26.
 *   texturedrgb / littexrgb  `textured` and `littex` over a GL_RGB texture of
 *            the same colour.  st/mesa compiles the RGB ARM of the fogged
 *            GL_MODULATE for it -- the product masked to .xyz, the alpha
 *            from the primary colour (constant for texturedrgb, the lit
 *            varying for littexrgb) -- which is planet_asteroid_belt_bench's
 *            fogged sphere.  Same expected pixels as the RGBA arms.
 *   twounitcull / tex3dcull / littwotexcull  `twounit`, `tex3d` and a
 *            textured `littwo` with GL_CULL_FACE.  The two-unit and the
 *            complex lit draws run routine 0x22, which culls only through
 *            the per-face cull pair (registers 38/39, docs 9.6.4-9.6.5); the
 *            single 3D unit was measured to cull with or without it.  The
 *            front face must fog exactly as unculled; at the first distance
 *            the same quad is drawn again back-facing (glFrontFace(GL_CW))
 *            and must leave the clear colour.  The pair's BASE is what these
 *            arms A/B: WILDCAT_CULL_BASE_LEGACY=1 sends the old
 *            texture-keyed 0xc5, the default the vendor's 0xc4 for any lit
 *            or fogged face -- measured identical.
 *   exp / exp2 / texexp2 / litexp / twounitexp2  GL_EXP (density 0.04) and
 *            GL_EXP2 (density 0.03) over the untextured, textured, lit and
 *            two-unit programs.  st/mesa lowers both to an EX2 of the
 *            density-scaled |fogc| (st_nir_lower_fog.c); the engine has
 *            the vendor's two exponential ramps, __CGFogTableExp and
 *            __CGFogTableExp2, behind scales 65536/6 and 65536/2.5 times
 *            the density.  Expected: f = e^-(density d) and
 *            e^-(density d)^2.
 * All four must run natively: gaterun.sh forbids the fog divert counters.
 *
 * The tex3d and texcube arms widen that: fog with one
 * 3D or one cube-map texture.  __TC3ValidateFunctions@00139acc selects vertex
 * output 0xbf for every textured fogged pre-lit state -- the target only
 * changes the vertex-mode target field (0x70000 / 0x30000), exactly as it does
 * unfogged -- and the Solaris device libraries agree
 * (docs/09-geometry-engine.md section 9.10).
 * Both arms use a solid single-level texture so the expected pixel is the same
 * fogged colour as the 2D arm; what they test is that the draw runs NATIVELY
 * with fog (the gate forbids the fog divert counters) and lands the right
 * pixels.
 * It refuses to report anything unless
 * GL_RENDERER says the native path is installed, because a probe that silently
 * measured softpipe is exactly how this project has fooled itself before -- and
 * a MISSING statistics line (wildcat_report_drops used to bail out
 * when nothing had been submitted natively) was itself misread as proof that
 * piglit never reached the hardware.
 *
 * Build and run on the blade (X must be UP):
 *   gcc -O2 -Wall -Wextra -std=c99 -o glwcfog glwcfog.c -lGL -lX11 -lm
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 WILDCAT_FOG=1 /root/wildcat/probe/glwcfog
 */
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * The depth range and the fog range are different intervals ON PURPOSE; see the
 * header comment.  FOG_START/END are eye-space distances.
 */
#define Z_NEAR		1.0f
#define Z_FAR		200.0f
#define FOG_START	10.0f
#define FOG_END		50.0f

/*
 * Tolerance, in 0..255 levels.  The hardware ramp is 32 piecewise-linear
 * segments with 10-bit levels; a LINEAR fog curve is exactly representable in
 * that form, so what is left is colour rounding and the ramp's level
 * quantisation.  Wide enough not to be flaky, far tighter than the errors the
 * wrong-coordinate bug produced (which reflected the curve entirely).
 */
#define TOL		8

static const float probe_distance[] = {
	5.0f,		/* nearer than FOG_START: f clamps to 1, no fog */
	10.0f,		/* exactly FOG_START */
	17.5f,		/* deliberately off a 32-segment boundary */
	20.0f,
	30.0f,		/* the midpoint: f = 0.5 */
	40.0f,
	50.0f,		/* exactly FOG_END */
	80.0f,		/* beyond FOG_END: f clamps to 0, fully fogged */
};
#define NPROBE (sizeof(probe_distance) / sizeof(probe_distance[0]))

static int failures;

static void check(int ok, const char *what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		failures++;
}

/* GL_LINEAR fog, straight out of the GL specification. */
static float expected_factor(float d)
{
	float f = (FOG_END - d) / (FOG_END - FOG_START);

	return f < 0.0f ? 0.0f : (f > 1.0f ? 1.0f : f);
}

/*
 * The exponential arms' densities, chosen so the eight probe distances
 * spread across each curve and stay inside the engine's ramp domains
 * (density * z in [0, 6] for GL_EXP and [0, 2.5] for GL_EXP2,
 * docs/09-geometry-engine.md section 9.15.2): EXP at 0.04 runs
 * f = 0.82 .. 0.04, EXP2 at 0.03 runs f = 0.98 .. 0.003.
 */
#define FOG_DENSITY_EXP		0.04f
#define FOG_DENSITY_EXP2	0.03f

/* GL_EXP and GL_EXP2, straight out of the GL specification. */
static float expected_factor_mode(GLenum mode, float d)
{
	float k;

	if (mode == GL_EXP)
		return expf(-FOG_DENSITY_EXP * d);
	if (mode == GL_EXP2) {
		k = FOG_DENSITY_EXP2 * d;
		return expf(-k * k);
	}
	return expected_factor(d);
}

int main(void)
{
	static int attribs[] = {
		GLX_RGBA,
		GLX_DOUBLEBUFFER,
		GLX_DEPTH_SIZE, 16,
		GLX_RED_SIZE, 8,
		GLX_GREEN_SIZE, 8,
		GLX_BLUE_SIZE, 8,
		None
	};
	const GLfloat fog_color[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	static const GLubyte texels[2 * 2 * 4] = {
		224, 128, 64, 255,  224, 128, 64, 255,
		224, 128, 64, 255,  224, 128, 64, 255,
	};
	Display *dpy;
	XVisualInfo *vi;
	GLXContext ctx;
	XSetWindowAttributes swa;
	Window win;
	const char *renderer;
	GLuint texture, texture1, texture_rgb;
	const char *arm;
	GLuint texture3d, texturecube;
	unsigned W, H, i, arm_index, arm_first = 0, arm_end = 22;
	int native, nofog;
	void (*tex_image_3d)(GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei,
			     GLint, GLenum, GLenum, const void *);

	arm = getenv("GLWCFOG_ARM");
	if (arm && *arm) {
		if (!strcmp(arm, "untextured"))
			arm_end = 1;
		else if (!strcmp(arm, "textured")) {
			arm_first = 1;
			arm_end = 2;
		} else if (!strcmp(arm, "textured-varying")) {
			arm_first = 2;
			arm_end = 3;
		} else if (!strcmp(arm, "tex3d")) {
			arm_first = 3;
			arm_end = 4;
		} else if (!strcmp(arm, "texcube")) {
			arm_first = 4;
			arm_end = 5;
		} else if (!strcmp(arm, "twounit")) {
			arm_first = 5;
			arm_end = 6;
		} else if (!strcmp(arm, "lit")) {
			arm_first = 6;
			arm_end = 7;
		} else if (!strcmp(arm, "littex")) {
			arm_first = 7;
			arm_end = 8;
		} else if (!strcmp(arm, "litpos")) {
			arm_first = 8;
			arm_end = 9;
		} else if (!strcmp(arm, "litcull")) {
			arm_first = 9;
			arm_end = 10;
		} else if (!strcmp(arm, "litrot")) {
			arm_first = 10;
			arm_end = 11;
		} else if (!strcmp(arm, "littwo")) {
			arm_first = 11;
			arm_end = 12;
		} else if (!strcmp(arm, "texturedrgb")) {
			arm_first = 12;
			arm_end = 13;
		} else if (!strcmp(arm, "littexrgb")) {
			arm_first = 13;
			arm_end = 14;
		} else if (!strcmp(arm, "twounitcull")) {
			arm_first = 14;
			arm_end = 15;
		} else if (!strcmp(arm, "tex3dcull")) {
			arm_first = 15;
			arm_end = 16;
		} else if (!strcmp(arm, "littwotexcull")) {
			arm_first = 16;
			arm_end = 17;
		} else if (!strcmp(arm, "exp")) {
			arm_first = 17;
			arm_end = 18;
		} else if (!strcmp(arm, "exp2")) {
			arm_first = 18;
			arm_end = 19;
		} else if (!strcmp(arm, "texexp2")) {
			arm_first = 19;
			arm_end = 20;
		} else if (!strcmp(arm, "litexp")) {
			arm_first = 20;
			arm_end = 21;
		} else if (!strcmp(arm, "twounitexp2")) {
			arm_first = 21;
			arm_end = 22;
		/*
		 * Opt-in, outside the default run: fog with culling on the SIMPLE
		 * routines.  A raw stream of that shape hung the engine when it
		 * never loaded register 50 (tests/probe/wc3dfogcull.c, 2026-11-20);
		 * Mesa always loads it, and these arms are the native proof.
		 */
		} else if (!strcmp(arm, "cull")) {
			arm_first = 22;
			arm_end = 23;
		} else if (!strcmp(arm, "texcull")) {
			arm_first = 23;
			arm_end = 24;
		} else {
			fprintf(stderr,
				"GLWCFOG_ARM must be untextured, textured, "
				"textured-varying, tex3d, texcube, twounit, "
				"lit, littex, litpos, litcull, litrot, "
				"littwo, texturedrgb, littexrgb, twounitcull, "
				"tex3dcull, littwotexcull, exp, exp2, texexp2, "
				"litexp, twounitexp2, cull or texcull\n");
			return 2;
		}
	}

	dpy = XOpenDisplay(NULL);
	if (!dpy) {
		fprintf(stderr, "glwcfog: cannot open DISPLAY (X must be up)\n");
		return 1;
	}
	W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
	H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));

	vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
	if (!vi) {
		fprintf(stderr, "glwcfog: no double-buffered RGBA visual\n");
		return 1;
	}
	{
		int sample_buffers = -1, samples = -1, alpha_bits = -1;

		glXGetConfig(dpy, vi, GLX_SAMPLE_BUFFERS, &sample_buffers);
		glXGetConfig(dpy, vi, GLX_SAMPLES, &samples);
		glXGetConfig(dpy, vi, GLX_ALPHA_SIZE, &alpha_bits);
		printf("glwcfog visual: sample_buffers=%d samples=%d alpha_bits=%d\n",
		       sample_buffers, samples, alpha_bits);
	}
	ctx = glXCreateContext(dpy, vi, NULL, True);
	if (!ctx) {
		fprintf(stderr, "glwcfog: glXCreateContext failed\n");
		return 1;
	}
	memset(&swa, 0, sizeof(swa));
	swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
				       vi->visual, AllocNone);
	swa.event_mask = ExposureMask | StructureNotifyMask;
	win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0,
			    vi->depth, InputOutput, vi->visual,
			    CWColormap | CWEventMask, &swa);
	XStoreName(dpy, win, "glwcfog");
	XMapWindow(dpy, win);
	XSync(dpy, False);
	if (!glXMakeCurrent(dpy, win, ctx)) {
		fprintf(stderr, "glwcfog: glXMakeCurrent failed\n");
		return 1;
	}

	renderer = (const char *)glGetString(GL_RENDERER);
	printf("GL_RENDERER: %s\n", renderer ? renderer : "(null)");
	printf("window     : %ux%u\n", W, H);
	printf("fog        : GL_LINEAR %.1f..%.1f, depth range %.1f..%.1f, "
	       "PERSPECTIVE\n", FOG_START, FOG_END, Z_NEAR, Z_FAR);
	/*
	 * The whole point of the probe.  Without the native path this measures
	 * softpipe and would "pass" while proving nothing about the hardware.
	 */
	native = renderer && strstr(renderer, "native draw submission") != NULL;
	/*
	 * GLWCFOG_ANY_RENDERER=1 runs the arms on whatever renderer is
	 * installed -- the softpipe bootstrap (WILDCAT_NATIVE=0) as GL's own
	 * reference, or to dump the fragment programs with SOFTPIPE_DEBUG=fs
	 * without touching the engine.  The verdict then says nothing about
	 * the hardware.
	 */
	if (!native && getenv("GLWCFOG_ANY_RENDERER") &&
	    *getenv("GLWCFOG_ANY_RENDERER") == '1') {
		printf("GLWCFOG_ANY_RENDERER: measuring %s, NOT the hardware\n",
		       renderer ? renderer : "(null)");
		native = 1;
	}
	check(native, "the native draw path is installed");
	if (!native) {
		printf("== FAIL: not measuring the hardware; "
		       "run under meson devenv with WILDCAT_NATIVE=1 ==\n");
		return 1;
	}

	glViewport(0, 0, (GLsizei)W, (GLsizei)H);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glFrustum(-1.0, 1.0, -1.0, 1.0, Z_NEAR, Z_FAR);
	glMatrixMode(GL_MODELVIEW);

	glDisable(GL_DEPTH_TEST);
	glShadeModel(GL_FLAT);
	glFogi(GL_FOG_MODE, GL_LINEAR);
	glFogf(GL_FOG_START, FOG_START);
	glFogf(GL_FOG_END, FOG_END);
	glFogfv(GL_FOG_COLOR, fog_color);
	/*
	 * GLWCFOG_NOFOG=1 is a diagnostic: the same arms with fog OFF, so a
	 * failing textured arm can be told apart from a failing texture target.
	 */
	nofog = getenv("GLWCFOG_NOFOG") && *getenv("GLWCFOG_NOFOG") == '1';
	if (nofog)
		printf("GLWCFOG_NOFOG: fog disabled, expecting f = 1 everywhere\n");
	else
		glEnable(GL_FOG);
	glGenTextures(1, &texture);
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, texels);
	/* The same colour as a GL_RGB texture, for the RGB-arm programs. */
	{
		static const GLubyte texels_rgb[2 * 2 * 3] = {
			224, 128, 64,  224, 128, 64,
			224, 128, 64,  224, 128, 64,
		};

		glGenTextures(1, &texture_rgb);
		glBindTexture(GL_TEXTURE_2D, texture_rgb);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 2, 2, 0, GL_RGB,
			     GL_UNSIGNED_BYTE, texels_rgb);
		glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
		glBindTexture(GL_TEXTURE_2D, texture);
	}

	/*
	 * One solid 2x2x2 3D texture and one solid 2x2 cube map, both a single
	 * level, both the same colour as the 2D texture.  glTexImage3D is GL 1.2
	 * core but fetched through GLX so the probe builds against any header.
	 */
	tex_image_3d = (void (*)(GLenum, GLint, GLint, GLsizei, GLsizei,
				 GLsizei, GLint, GLenum, GLenum, const void *))
		glXGetProcAddressARB((const GLubyte *)"glTexImage3D");
	check(tex_image_3d != NULL, "glTexImage3D is available");
	glGenTextures(1, &texture3d);
	glBindTexture(GL_TEXTURE_3D, texture3d);
	glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_S, GL_CLAMP);
	glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_T, GL_CLAMP);
	glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_WRAP_R, GL_CLAMP);
	if (tex_image_3d) {
		static GLubyte texels3d[2 * 2 * 2 * 4];

		for (i = 0; i < sizeof(texels3d); i++)
			texels3d[i] = texels[i % 4];
		tex_image_3d(GL_TEXTURE_3D, 0, GL_RGBA, 2, 2, 2, 0, GL_RGBA,
			     GL_UNSIGNED_BYTE, texels3d);
	}
	glGenTextures(1, &texturecube);
	glBindTexture(GL_TEXTURE_CUBE_MAP, texturecube);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	for (i = 0; i < 6; i++)
		glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + i, 0, GL_RGBA, 2, 2,
			     0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
	glBindTexture(GL_TEXTURE_2D, texture);
	check(glGetError() == GL_NO_ERROR, "3D and cube textures created");
	/*
	 * ABI 1.53: unit 1's texture for the two-unit arm -- solid WHITE, so
	 * MODULATE x MODULATE reduces to the one-unit arithmetic and the
	 * expected pixel stays the textured arm's fogged 224/128/64.  What the
	 * arm tests is that a two-unit fogged draw runs NATIVELY (the gate
	 * forbids the fog divert counters) and fogs.
	 */
	{
		static const GLubyte white_texels[2 * 2 * 4] = {
			255, 255, 255, 255, 255, 255, 255, 255,
			255, 255, 255, 255, 255, 255, 255, 255,
		};

		glActiveTexture(GL_TEXTURE1);
		glGenTextures(1, &texture1);
		glBindTexture(GL_TEXTURE_2D, texture1);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 2, 2, 0, GL_RGBA,
			     GL_UNSIGNED_BYTE, white_texels);
		glDisable(GL_TEXTURE_2D);
		glActiveTexture(GL_TEXTURE0);
		check(glGetError() == GL_NO_ERROR, "unit 1 texture created");
	}

	for (arm_index = arm_first; arm_index < arm_end; arm_index++) {
		const int twounitcull = arm_index == 14;
		const int tex3dcull = arm_index == 15;
		const int littwotexcull = arm_index == 16;
		const int simplecull = arm_index == 22;
		const int texcull = arm_index == 23;
		const int cullarm = twounitcull || tex3dcull || littwotexcull ||
				    simplecull || texcull;
		const int texexp2 = arm_index == 19;
		const int litexp = arm_index == 20;
		const int twounitexp2 = arm_index == 21;
		/* The fog mode this arm runs: LINEAR unless an exponential arm. */
		const GLenum fog_mode = (arm_index == 17 || litexp) ? GL_EXP :
					(arm_index == 18 || texexp2 ||
					 twounitexp2) ? GL_EXP2 : GL_LINEAR;
		const int texturedrgb = arm_index == 12;
		const int littexrgb = arm_index == 13;
		const int lit = (arm_index >= 6 && arm_index <= 11) || littexrgb ||
				littwotexcull || litexp;
		const int littex = arm_index == 7 || littexrgb || littwotexcull;
		const int litpos = arm_index == 8;
		const int litcull = arm_index == 9;
		const int litrot = arm_index == 10;
		const int littwo = arm_index == 11 || littwotexcull;
		const int rgbtex = texturedrgb || littexrgb;
		const int textured = (arm_index >= 1 && arm_index <= 5) || littex ||
				     texturedrgb || twounitcull || tex3dcull ||
				     texexp2 || twounitexp2 || texcull;
		const int varying_color = arm_index == 2;
		const int tex3d = arm_index == 3 || tex3dcull;
		const int texcube = arm_index == 4;
		const int twounit = arm_index == 5 || twounitcull || twounitexp2;
		/* The unlit base; the lit arms compute theirs per probe below. */
		const unsigned base[3] = {
			textured ? 224u : 255u,
			textured ? 128u : 255u,
			textured ?  64u : 255u,
		};
		/* The lit arms' vertex colour: GL_COLOR_MATERIAL makes it the
		 * ambient and diffuse material. */
		const float lit_color[3] = {
			1.0f, (littex || littwo) ? 1.0f : 0.5f,
			(littex || littwo) ? 1.0f : 0.25f
		};

		printf("\n-- %s fog arm --\n",
		       texcull ?
			"single 2D textured, CULLED (simple routine 0x1b) -- opt-in" :
		       simplecull ?
			"untextured, CULLED (simple routine 0x1b) -- opt-in" :
		       twounitexp2 ?
			"GL_EXP2, TWO 2D units" :
		       litexp ?
			"GL_EXP, LIT, one directional light, untextured" :
		       texexp2 ?
			"GL_EXP2, single 2D textured, constant colour" :
		       fog_mode == GL_EXP2 ?
			"GL_EXP2, untextured, constant colour" :
		       fog_mode == GL_EXP ?
			"GL_EXP, untextured, constant colour" :
		       littwotexcull ?
			"LIT, two lights, RGBA textured, CULLED (routine 0x22 + the discard pair)" :
		       tex3dcull ?
			"single 3D textured, CULLED" :
		       twounitcull ?
			"TWO 2D units, CULLED (routine 0x22 + the discard pair)" :
		       littexrgb ?
			"LIT, single 2D GL_RGB textured (the RGB arm, routine 0x13, ABI 1.74)" :
		       texturedrgb ?
			"single 2D GL_RGB textured, constant colour (the RGB arm)" :
		       littwo ?
			"LIT, two directional lights, rotated modelview (complex routine 0x20, ABI 1.74)" :
		       litrot ?
			"LIT, one directional light, rotated modelview (routine 0x13, ABI 1.74)" :
		       litcull ?
			"LIT, culled front-facing quad (routine 0x1d, ABI 1.74)" :
		       litpos ?
			"LIT, positional light (complex routine, eye-space form, ABI 1.74)" :
		       littex ?
			"LIT, single 2D textured (routine 0x13, ABI 1.74)" :
		       lit ?
			"LIT, one directional light, untextured (routine 0x13, ABI 1.74)" :
		       twounit ?
			"TWO 2D units (MODULATE x MODULATE), vertex colour (ABI 1.53)" :
		       texcube ?
			"single CUBE textured, constant colour (expect output 0xbf)" :
		       tex3d ?
			"single 3D textured, constant colour (expect output 0xbf)" :
		       varying_color ?
			"single 2D textured, vertex colour (expect output 0xbf)" :
		       textured ?
			"single 2D textured, constant colour (expect output 0xbf)" :
			"untextured (output 0xbd control)");
		/* Exactly one target enabled at a time; GL samples the highest
		 * enabled one, so the others must be OFF, not merely unbound. */
		glBindTexture(GL_TEXTURE_2D, rgbtex ? texture_rgb : texture);
		if (textured && !tex3d && !texcube)
			glEnable(GL_TEXTURE_2D);
		else
			glDisable(GL_TEXTURE_2D);
		glActiveTexture(GL_TEXTURE1);
		if (twounit)
			glEnable(GL_TEXTURE_2D);
		else
			glDisable(GL_TEXTURE_2D);
		glActiveTexture(GL_TEXTURE0);
		if (tex3d)
			glEnable(GL_TEXTURE_3D);
		else
			glDisable(GL_TEXTURE_3D);
		if (texcube)
			glEnable(GL_TEXTURE_CUBE_MAP);
		else
			glDisable(GL_TEXTURE_CUBE_MAP);
		if (tex3d && !tex_image_3d) {
			check(0, "3D arm skipped: no glTexImage3D");
			continue;
		}
		glFogi(GL_FOG_MODE, (GLint)fog_mode);
		glFogf(GL_FOG_DENSITY, fog_mode == GL_EXP ? FOG_DENSITY_EXP :
				       FOG_DENSITY_EXP2);
		/*
		 * ABI 1.74: the lighting state of the lit arms.  The light
		 * position is set under the identity modelview so GL stores it
		 * in eye space; each probe's glTranslatef then moves only the
		 * quad.  Smooth shading, because GL_FLAT beside a positional
		 * light is a refusal this driver keeps (the lit colour would
		 * vary inside the primitive).
		 */
		if (lit) {
			static const GLfloat global_ambient[4] = { 0.1f, 0.1f, 0.1f, 1.0f };
			static const GLfloat half[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
			static const GLfloat black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
			static const GLfloat dir_light[4] = { 0.0f, 0.0f, 1.0f, 0.0f };
			static const GLfloat pos_light[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
			static const GLfloat rot_light[4] = { 0.0f, 0.6f, 0.8f, 0.0f };
			static const GLfloat up_light[4] = { 0.0f, 1.0f, 0.0f, 0.0f };
			static const GLfloat red_half[4] = { 0.5f, 0.0f, 0.0f, 1.0f };
			static const GLfloat green_half[4] = { 0.0f, 0.5f, 0.0f, 1.0f };

			glShadeModel(GL_SMOOTH);
			glLoadIdentity();
			glEnable(GL_LIGHTING);
			glEnable(GL_LIGHT0);
			glLightfv(GL_LIGHT0, GL_POSITION, litpos ? pos_light :
				  litrot ? rot_light : dir_light);
			glLightfv(GL_LIGHT0, GL_DIFFUSE, littwo ? red_half : half);
			glLightfv(GL_LIGHT0, GL_AMBIENT, black);
			glLightfv(GL_LIGHT0, GL_SPECULAR, black);
			if (littwo) {
				glLightfv(GL_LIGHT1, GL_POSITION, up_light);
				glLightfv(GL_LIGHT1, GL_DIFFUSE, green_half);
				glLightfv(GL_LIGHT1, GL_AMBIENT, black);
				glLightfv(GL_LIGHT1, GL_SPECULAR, black);
				glEnable(GL_LIGHT1);
			} else {
				glDisable(GL_LIGHT1);
			}
			glLightModelfv(GL_LIGHT_MODEL_AMBIENT, global_ambient);
			glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
			glEnable(GL_COLOR_MATERIAL);
			if (litcull || cullarm)
				glEnable(GL_CULL_FACE);
			else
				glDisable(GL_CULL_FACE);
		} else {
			glShadeModel(GL_FLAT);
			glDisable(GL_LIGHTING);
			glDisable(GL_LIGHT1);
			glDisable(GL_COLOR_MATERIAL);
			if (cullarm)
				glEnable(GL_CULL_FACE);
			else
				glDisable(GL_CULL_FACE);
		}

		for (i = 0; i < NPROBE; i++) {
			const float d = probe_distance[i];
			/*
			 * A quad that covers the window at this distance.  With
			 * glFrustum(-1,1,-1,1,n,f) the visible half-extent at eye
			 * distance d is d/n; 1.2x guarantees the centre pixel is
			 * inside it whatever the aspect ratio does.
			 */
			const float e = 1.2f * d / Z_NEAR;
			unsigned char px[4] = { 0, 0, 0, 0 };
			unsigned want[3], c, pass;
			float factor;
			char label[160];

			unsigned lit_base[3];
			const unsigned *want_base = base;

			if (lit) {
				/* 0.1 global ambient + 0.5 x N.L on the colour,
				 * then the texel for littex.  N.L is 1 for the
				 * directional light; the positional light at eye
				 * (0,0,1) sees the corners (+-e, +-e, -d).  The
				 * two-light arm's channels differ: red is light 0
				 * at N.L 0.8, green light 1 at N.L 0.6. */
				float nl = 1.0f, k[3];

				if (litpos)
					nl = (d + 1.0f) /
					     sqrtf(2.0f * e * e + (d + 1.0f) * (d + 1.0f));
				k[0] = k[1] = k[2] = 0.1f + 0.5f * nl;
				if (littwo) {
					k[0] = 0.1f + 0.5f * 0.8f;
					k[1] = 0.1f + 0.5f * 0.6f;
					k[2] = 0.1f;
				}
				for (c = 0; c < 3; c++) {
					float v = k[c] * lit_color[c];

					if (littex)
						v *= (float)base[c] / 255.0f;
					lit_base[c] = (unsigned)(v * 255.0f + 0.5f);
				}
				want_base = lit_base;
			}
			/*
			 * Pass 1 of a culled arm (the first distance only): the
			 * same quad with glFrontFace(GL_CW), so it is BACK-facing
			 * and must vanish -- routine 0x22 culls only through the
			 * per-face discard pair (docs 9.6.5).
			 */
			for (pass = 0; pass < ((cullarm && i == 0) ? 2u : 1u); pass++) {
				if (pass == 1)
					glFrontFace(GL_CW);
				glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
				glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
				glLoadIdentity();
				glTranslatef(0.0f, 0.0f, -d);
				if (litrot || littwo)
					glRotatef(90.0f, 0.0f, 0.0f, 1.0f);
				if (lit)
					glColor3f(lit_color[0], lit_color[1], lit_color[2]);
				else
					glColor3f(1.0f, 1.0f, 1.0f);
				glBegin(GL_QUADS);
				if (litrot || littwo)
					glNormal3f(0.6f, 0.0f, 0.8f);
				else if (lit)
					glNormal3f(0.0f, 0.0f, 1.0f);
				if (texcube)
					glTexCoord3f(0.0f, 0.0f, 1.0f);
				else
					glTexCoord3f(0.0f, 0.0f, 0.5f);
				if (twounit)
					glMultiTexCoord2f(GL_TEXTURE1, 0.0f, 0.0f);
				if (varying_color || twounit)
					glColor3f(1.0f, 1.0f, 1.0f);
				glVertex3f(-e, -e, 0.0f);
				if (texcube)
					glTexCoord3f(0.0f, 0.0f, 1.0f);
				else
					glTexCoord3f(1.0f, 0.0f, 0.5f);
				if (twounit)
					glMultiTexCoord2f(GL_TEXTURE1, 1.0f, 0.0f);
				if (varying_color || twounit)
					glColor3f(1.0f, 1.0f, 1.0f);
				glVertex3f( e, -e, 0.0f);
				if (texcube)
					glTexCoord3f(0.0f, 0.0f, 1.0f);
				else
					glTexCoord3f(1.0f, 1.0f, 0.5f);
				if (twounit)
					glMultiTexCoord2f(GL_TEXTURE1, 1.0f, 1.0f);
				if (varying_color || twounit)
					glColor3f(1.0f, 1.0f, 1.0f);
				glVertex3f( e,  e, 0.0f);
				if (texcube)
					glTexCoord3f(0.0f, 0.0f, 1.0f);
				else
					glTexCoord3f(0.0f, 1.0f, 0.5f);
				if (twounit)
					glMultiTexCoord2f(GL_TEXTURE1, 0.0f, 1.0f);
				if (varying_color || twounit)
					glColor3f(1.0f, 1.0f, 1.0f);
				glVertex3f(-e,  e, 0.0f);
				glEnd();

				glFinish();
				glReadPixels((GLint)(W / 2), (GLint)(H / 2), 1, 1,
					     GL_RGBA, GL_UNSIGNED_BYTE, px);
				glXSwapBuffers(dpy, win);
				if (pass == 1) {
					glFrontFace(GL_CCW);
					snprintf(label, sizeof(label),
						 "d=%5.1f back face: RGB got %3u/%3u/%3u, "
						 "want the clear 0/0/255 (culled)", d,
						 px[0], px[1], px[2]);
					check(px[0] <= TOL && px[1] <= TOL &&
					      px[2] >= 255 - TOL, label);
					continue;
				}

				factor = nofog ? 1.0f : expected_factor_mode(fog_mode, d);
				for (c = 0; c < 3; c++)
					want[c] =
						(unsigned)(factor * (float)want_base[c] + 0.5f);
				snprintf(label, sizeof(label),
					 "d=%5.1f f=%.3f RGB got %3u/%3u/%3u, want "
					 "%3u/%3u/%3u", d, factor, px[0], px[1], px[2],
					 want[0], want[1], want[2]);
				check(abs((int)px[0] - (int)want[0]) <= TOL &&
				      abs((int)px[1] - (int)want[1]) <= TOL &&
				      abs((int)px[2] - (int)want[2]) <= TOL, label);
				/* The clear is blue and no expected sample is. */
				if (px[2] > px[0] + TOL)
					check(0, "  ...and the quad did not cover the "
					         "centre (read back the clear colour)");
			}
		}
	}

	printf(failures ? "== FAIL: %d failure(s) ==\n"
			: "== PASS: %d failure(s) ==\n", failures);
	glDeleteTextures(1, &texture);
	glDeleteTextures(1, &texture1);
	glDeleteTextures(1, &texture_rgb);
	glDeleteTextures(1, &texture3d);
	glDeleteTextures(1, &texturecube);
	glXMakeCurrent(dpy, None, NULL);
	glXDestroyContext(dpy, ctx);
	XDestroyWindow(dpy, win);
	XFree(vi);
	XCloseDisplay(dpy);
	return failures ? 1 : 0;
}
