// SPDX-License-Identifier: MIT
/*
 * Matrix Data Monoliths - OpenGL 1.3 GPU Benchmark (fixed)
 *
 * NUM_PILLARS square pillars x 4 faces x 5 streams x 16 glyphs textured
 * character quads per frame -- 320 glyphs per pillar, so 12 pillars is 3,840
 * quads. The glyph atlas is generated in memory, so there are no external
 * font/texture dependencies.
 *
 * The animation advances by a FIXED timestep per frame, not by wall-clock dt.
 * That is deliberate and it matters for A/B runs: with a wall-clock dt the old
 * code clamped to 0.1 s, so a driver running at 1.4 fps advanced the camera
 * seven times less per frame than one at 11 fps and the two runs rendered
 * DIFFERENT scenes. Frame N is now identical in every run, whatever the frame
 * rate, which is the only way an fps comparison between two drivers means
 * anything.
 *
 * Build:
 *   cc -g -O2 -Wall -Wextra -std=c99 -o matrix_square_rotating matrix_square_rotating.c -lGL -lX11 -lm
 * Run:
 *   ./matrix_square_rotating
 */

#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#define NUM_PILLARS 12
#define DROPS_PER_FACE 5
#define FACES_PER_PILLAR 4
#define NUM_DROPS (NUM_PILLARS * FACES_PER_PILLAR * DROPS_PER_FACE)
#define CHARS_PER_DROP 16
#define BENCHMARK_DURATION 10.0

#define GLYPH_COUNT 16
#define GLYPH_CELL_W 8
#define GLYPH_CELL_H 8
#define ATLAS_W (GLYPH_COUNT * GLYPH_CELL_W)  /* 128: power-of-two, GL 1.3 safe */
#define ATLAS_H GLYPH_CELL_H                  /* 8: power-of-two */

static Display *dpy;
static Window win;
static unsigned W, H;
static int running = 1;

static float cam_z = 0.0f;
static float cam_x = 0.0f;
static float anim_time = 0.0f;
static GLuint glyph_tex = 0;

struct Pillar {
    float x, z;
} pillars[NUM_PILLARS];

/*
 * The per-glyph flicker sine, table-driven.  perf (2026-08-31) put 15.3% of
 * this benchmark's cycles in glibc sinf32 and another 10.8% in the kernel's
 * FPU-emulation trap path under it -- 26% of a benchmark that exists to
 * measure the DRIVER's textured-quad throughput, spent on a cosmetic
 * brightness wobble.  A 256-entry table with linear interpolation keeps the
 * look and is deterministic across runs.  The camera's three sinf calls per
 * frame stay libm.  NOTE: this changes the flicker's exact values, so fps
 * history from before 2026-08-31 is not frame-comparable.
 */
#ifndef M_PI			/* -std=c99 hides it */
#define M_PI 3.14159265358979323846
#endif

static float sin_lut[257];

static void sin_lut_init(void)
{
    int i;

    for (i = 0; i <= 256; i++)
        sin_lut[i] = sinf((float)i * (float)(2.0 * M_PI / 256.0));
}

static float fast_sin(float phase)
{
    /* 65536 keeps the fixed-point argument positive for every phase this
     * benchmark produces; the table index wraps at 256 entries. */
    float t = phase * (256.0f / (2.0f * (float)M_PI)) + 65536.0f;
    int i = (int)t;
    float f = t - (float)i;

    return sin_lut[i & 255] +
           (sin_lut[(i & 255) + 1] - sin_lut[i & 255]) * f;
}

/* Drops strictly constrained to the flat face of a pillar */
struct Drop {
    int pillar_idx;
    float dx, dz;   /* Absolute world X/Z surface coordinate */
    float tx, tz;   /* Half-width tangent for a face-aligned character quad */
    float y;
    float speed;
    float seed;
} drops[NUM_DROPS];

/* 5x7 hexadecimal glyphs packed into the low 5 bits of each row. */
static const unsigned char glyph_rows[GLYPH_COUNT][7] = {
    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, /* 0 */
    {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, /* 1 */
    {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, /* 2 */
    {0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}, /* 3 */
    {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, /* 4 */
    {0x1F,0x10,0x10,0x1E,0x01,0x01,0x1E}, /* 5 */
    {0x0E,0x10,0x10,0x1E,0x11,0x11,0x0E}, /* 6 */
    {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, /* 7 */
    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, /* 8 */
    {0x0E,0x11,0x11,0x0F,0x01,0x01,0x0E}, /* 9 */
    {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, /* A */
    {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}, /* B */
    {0x0F,0x10,0x10,0x10,0x10,0x10,0x0F}, /* C */
    {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E}, /* D */
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, /* E */
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}  /* F */
};

static double get_time(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec / 1000000.0;
}

static void setup_projection(void)
{
    const GLfloat zNear = 0.5f;
    const GLfloat zFar = 190.0f;
    const GLfloat fov = 60.0f;
    GLfloat aspect, fH, fW;

    if (H == 0) H = 1;
    glViewport(0, 0, (GLsizei)W, (GLsizei)H);

    aspect = (GLfloat)W / (GLfloat)H;
    fH = tanf((fov / 360.0f) * 3.14159265358979323846f) * zNear;
    fW = fH * aspect;

    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glFrustum(-fW, fW, -fH, fH, zNear, zFar);

    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
}

static void create_glyph_texture(void)
{
    unsigned char atlas[ATLAS_W * ATLAS_H];
    int g, row, col;

    memset(atlas, 0, sizeof(atlas));

    for (g = 0; g < GLYPH_COUNT; g++) {
        for (row = 0; row < 7; row++) {
            unsigned char bits = glyph_rows[g][row];
            int dst_y = 7 - row; /* OpenGL texture origin is bottom-left. */

            for (col = 0; col < 5; col++) {
                if (bits & (1u << (4 - col))) {
                    int dst_x = g * GLYPH_CELL_W + 1 + col;
                    atlas[dst_y * ATLAS_W + dst_x] = 255;
                }
            }
        }
    }

    glGenTextures(1, &glyph_tex);
    glBindTexture(GL_TEXTURE_2D, glyph_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, ATLAS_W, ATLAS_H,
                 0, GL_ALPHA, GL_UNSIGNED_BYTE, atlas);
    glBindTexture(GL_TEXTURE_2D, 0);
}

static void init_matrix(void)
{
    int d_idx = 0;
    int i, f, s;

    srand(1); /* Repeatable geometry => comparable benchmark runs. */

    for (i = 0; i < NUM_PILLARS; i++) {
        const float r = 1.0f;
        const float epsilon = 0.035f;
        const float faces[4][4] = {
            { 0,  1,  1,  0}, /* front: normal +Z, tangent +X */
            { 0, -1, -1,  0}, /* back:  normal -Z, tangent -X */
            { 1,  0,  0, -1}, /* right: normal +X, tangent -Z */
            {-1,  0,  0,  1}  /* left:  normal -X, tangent +Z */
        };

        pillars[i].x = ((float)rand() / (float)RAND_MAX) * 70.0f - 35.0f;
        /* Keep the initial camera out of geometry and keep everything in front. */
        pillars[i].z = -8.0f - ((float)rand() / (float)RAND_MAX) * 152.0f;

        for (f = 0; f < FACES_PER_PILLAR; f++) {
            float nx = faces[f][0];
            float nz = faces[f][1];
            float tx = faces[f][2];
            float tz = faces[f][3];

            for (s = 0; s < DROPS_PER_FACE; s++) {
                /* Five evenly spaced streams across the 2-unit-wide face. */
                float offset = -0.72f + (1.44f * (float)s /
                               (float)(DROPS_PER_FACE - 1));

                drops[d_idx].pillar_idx = i;
                drops[d_idx].dx = pillars[i].x + nx * (r + epsilon) + tx * offset;
                drops[d_idx].dz = pillars[i].z + nz * (r + epsilon) + tz * offset;
                /* Narrower glyphs let the denser streams remain distinct. */
                drops[d_idx].tx = tx * 0.135f;
                drops[d_idx].tz = tz * 0.135f;
                drops[d_idx].y = ((float)rand() / (float)RAND_MAX) * 76.0f - 38.0f;
                drops[d_idx].speed = ((float)rand() / (float)RAND_MAX) * 13.0f + 9.0f;
                drops[d_idx].seed = ((float)rand() / (float)RAND_MAX) * 1000.0f;
                d_idx++;
            }
        }
    }
}

/*
 * One frame's worth of animation, fixed. Wall clock is used to MEASURE, never
 * to drive: see the file comment.
 */
#define ANIM_TIMESTEP (1.0f / 60.0f)

static void update_matrix(void)
{
    int i, j;
    const float dt = ANIM_TIMESTEP;

    /*
     * Keep animation time close to zero. Using Unix epoch time cast to float
     * loses enough precision that sinf() can appear frozen for many seconds.
     */
    anim_time += dt;

    cam_z -= 16.0f * dt;
    cam_x = sinf(anim_time * 0.32f) * 6.0f;

    for (i = 0; i < NUM_DROPS; i++) {
        drops[i].y -= drops[i].speed * dt;
        if (drops[i].y < -40.0f)
            drops[i].y += 80.0f;
    }

    /* Recycle pillars that are behind the camera. */
    for (i = 0; i < NUM_PILLARS; i++) {
        if (pillars[i].z > cam_z + 8.0f) {
            pillars[i].z -= 160.0f;

            for (j = 0; j < NUM_DROPS; j++) {
                if (drops[j].pillar_idx == i)
                    drops[j].dz -= 160.0f;
            }
        }
    }
}

static void draw_matrix(void)
{
    int i, j;
    const float half_char_h = 0.255f;
    const float char_step = 0.64f;
    const float r = 1.0f;
    const float top = 40.0f;
    const float bot = -40.0f;
    /* A clearly visible camera look-around while forward flight continues. */
    float yaw = sinf(anim_time * 0.55f) * 28.0f;
    float pitch = sinf(anim_time * 0.27f) * 3.5f;

    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glRotatef(pitch, 1.0f, 0.0f, 0.0f);
    glRotatef(yaw, 0.0f, 1.0f, 0.0f);
    glTranslatef(-cam_x, 0.0f, -cam_z);

    /* PASS 1: solid monoliths */
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
    glDisable(GL_TEXTURE_2D);
    glEnable(GL_FOG);

    /* Brighter than the original 0.05 green, which is nearly black on many displays. */
    glColor3f(0.0f, 0.11f, 0.025f);

    glBegin(GL_QUADS);
    for (i = 0; i < NUM_PILLARS; i++) {
        float cx = pillars[i].x;
        float cz = pillars[i].z;

        /* Front */
        glVertex3f(cx - r, bot, cz + r); glVertex3f(cx + r, bot, cz + r);
        glVertex3f(cx + r, top, cz + r); glVertex3f(cx - r, top, cz + r);
        /* Back */
        glVertex3f(cx + r, bot, cz - r); glVertex3f(cx - r, bot, cz - r);
        glVertex3f(cx - r, top, cz - r); glVertex3f(cx + r, top, cz - r);
        /* Right */
        glVertex3f(cx + r, bot, cz + r); glVertex3f(cx + r, bot, cz - r);
        glVertex3f(cx + r, top, cz - r); glVertex3f(cx + r, top, cz + r);
        /* Left */
        glVertex3f(cx - r, bot, cz - r); glVertex3f(cx - r, bot, cz + r);
        glVertex3f(cx - r, top, cz + r); glVertex3f(cx - r, top, cz - r);
    }
    glEnd();

    /* PASS 2: actual textured glyphs. Keep depth testing, but do not write depth. */
    glDisable(GL_FOG);               /* Fog was swallowing most of the glow. */
    glDepthMask(GL_FALSE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, glyph_tex);

    glBegin(GL_QUADS);
    for (i = 0; i < NUM_DROPS; i++) {
        float cx = drops[i].dx;
        float cz = drops[i].dz;
        float tx = drops[i].tx;
        float tz = drops[i].tz;

        for (j = 0; j < CHARS_PER_DROP; j++) {
            float py = drops[i].y + (float)j * char_step;
            float flicker = fast_sin(anim_time * 14.0f + py * 2.1f +
                                     drops[i].seed);
            float alpha;
            int glyph;
            float u0, u1;
            const float v0 = 0.0f;
            const float v1 = 1.0f;

            flicker = flicker * 0.5f + 0.5f;
            glyph = (((int)(drops[i].seed * 17.0f) + i * 5 + j * 11 +
                     (int)(anim_time * 8.0f)) & (GLYPH_COUNT - 1));

            u0 = (float)(glyph * GLYPH_CELL_W) / (float)ATLAS_W;
            u1 = (float)((glyph + 1) * GLYPH_CELL_W) / (float)ATLAS_W;

            if (j == 0) {
                glColor4f(0.82f, 1.0f, 0.86f, 1.0f);
            } else {
                alpha = 1.0f - (float)j / (float)CHARS_PER_DROP;
                glColor4f(0.03f, 0.88f * (0.55f + 0.45f * flicker), 0.08f, alpha);
            }

            glTexCoord2f(u0, v0); glVertex3f(cx - tx, py - half_char_h, cz - tz);
            glTexCoord2f(u1, v0); glVertex3f(cx + tx, py - half_char_h, cz + tz);
            glTexCoord2f(u1, v1); glVertex3f(cx + tx, py + half_char_h, cz + tz);
            glTexCoord2f(u0, v1); glVertex3f(cx - tx, py + half_char_h, cz - tz);
        }
    }
    glEnd();

    glBindTexture(GL_TEXTURE_2D, 0);
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_BLEND);
    glDepthMask(GL_TRUE);
    glEnable(GL_FOG);
}

static void print_gl_error(const char *where)
{
    GLenum e = glGetError();
    if (e != GL_NO_ERROR)
        fprintf(stderr, "OpenGL error 0x%04x at %s\n", (unsigned)e, where);
}

/*
 * Usage: matrix_square_rotating [-f FRAMES] [-t SECONDS]
 *
 * -f renders exactly FRAMES frames and reports how long they took.  That is the
 * mode to use for an A/B between two drivers or two driver settings: combined
 * with the fixed animation timestep it makes both runs render the IDENTICAL
 * sequence of images, so the only thing that differs is the time taken.  A
 * duration-limited run cannot do that -- the faster driver gets further through
 * the animation, so the two runs are not drawing the same thing.
 *
 * -t (the default, 10 s) is the wall-clock mode: convenient, and fine for a
 * single number, but do not compare two -t runs frame for frame.
 */
int main(int argc, char **argv)
{
    unsigned long target_frames = 0;
    double duration = BENCHMARK_DURATION;
    int a;

    sin_lut_init();

    for (a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "-f") && a + 1 < argc)
            target_frames = strtoul(argv[++a], NULL, 10);
        else if (!strcmp(argv[a], "-t") && a + 1 < argc)
            duration = atof(argv[++a]);
        else {
            fprintf(stderr, "usage: %s [-f FRAMES] [-t SECONDS]\n", argv[0]);
            return 2;
        }
    }

    static int attribs[] = {
        GLX_RGBA,
        GLX_DOUBLEBUFFER,
        GLX_DEPTH_SIZE, 16,
        GLX_RED_SIZE, 8,
        GLX_GREEN_SIZE, 8,
        GLX_BLUE_SIZE, 8,
        None
    };

    XVisualInfo *vi;
    GLXContext ctx;
    XSetWindowAttributes swa;
    XEvent xev;
    const char *renderer;
    const char *version;
    double bench_start, start_time, current_time;
    int frames = 0;
    unsigned long total_frames = 0;

    dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "Cannot open X display\n");
        return 1;
    }

    W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
    H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));

    vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
    if (!vi) {
        fprintf(stderr, "No matching double-buffered GLX visual with depth buffer\n");
        XCloseDisplay(dpy);
        return 1;
    }

    ctx = glXCreateContext(dpy, vi, NULL, True);
    if (!ctx) {
        fprintf(stderr, "glXCreateContext failed\n");
        XFree(vi);
        XCloseDisplay(dpy);
        return 1;
    }

    memset(&swa, 0, sizeof(swa));
    swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen),
                                  vi->visual, AllocNone);
    swa.event_mask = ExposureMask | KeyPressMask | StructureNotifyMask;

    win = XCreateWindow(dpy, RootWindow(dpy, vi->screen),
                        0, 0, W, H, 0,
                        vi->depth, InputOutput, vi->visual,
                        CWColormap | CWEventMask, &swa);

    XStoreName(dpy, win, "Matrix Data Monoliths - OpenGL 1.3");
    XMapWindow(dpy, win);
    XSync(dpy, False);

    if (!glXMakeCurrent(dpy, win, ctx)) {
        fprintf(stderr, "glXMakeCurrent failed\n");
        glXDestroyContext(dpy, ctx);
        XDestroyWindow(dpy, win);
        XFree(vi);
        XCloseDisplay(dpy);
        return 1;
    }

    renderer = (const char *)glGetString(GL_RENDERER);
    version = (const char *)glGetString(GL_VERSION);
    printf("GL_RENDERER: %s\n", renderer ? renderer : "(null)");
    printf("GL_VERSION : %s\n", version ? version : "(null)");
    printf("Resolution : %ux%u\n", W, H);
    printf("Geometry   : %d pillars | %d logical glyph quads/frame\n",
           NUM_PILLARS, NUM_DROPS * CHARS_PER_DROP);
    if (target_frames)
        printf("Running benchmark for %lu frames (fixed timestep: both runs "
               "draw the same images)...\n\n", target_frames);
    else
        printf("Running benchmark for %.0f seconds...\n\n", duration);

    /* Establish all important fixed-function state explicitly. */
    glDisable(GL_LIGHTING);
    glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glShadeModel(GL_FLAT);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);

    setup_projection();

    glEnable(GL_FOG);
    glFogi(GL_FOG_MODE, GL_LINEAR);
    {
        GLfloat fogColor[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        glFogfv(GL_FOG_COLOR, fogColor);
    }
    glFogf(GL_FOG_START, 75.0f);
    glFogf(GL_FOG_END, 165.0f);

    create_glyph_texture();
    init_matrix();
    print_gl_error("initialization");

    /* Disable VSync when GLX_EXT_swap_control is available. */
    {
        typedef void (*PFNGLXSWAPINTERVALEXTPROC)(Display *, GLXDrawable, int);
        PFNGLXSWAPINTERVALEXTPROC swap_interval =
            (PFNGLXSWAPINTERVALEXTPROC)
            glXGetProcAddress((const GLubyte *)"glXSwapIntervalEXT");

        if (swap_interval) {
            swap_interval(dpy, win, 0);
            printf("[+] Disabled VSync via GLX_EXT_swap_control\n");
        }
    }

    bench_start = get_time();
    start_time = bench_start;

    while (running) {
        while (XPending(dpy)) {
            XNextEvent(dpy, &xev);

            if (xev.type == KeyPress) {
                KeySym ks = XLookupKeysym(&xev.xkey, 0);
                if (ks == XK_Escape || ks == XK_q || ks == XK_Q)
                    running = 0;
            } else if (xev.type == ConfigureNotify) {
                unsigned new_w = (unsigned)xev.xconfigure.width;
                unsigned new_h = (unsigned)xev.xconfigure.height;
                if (new_w != W || new_h != H) {
                    W = new_w;
                    H = new_h ? new_h : 1;
                    setup_projection();
                }
            }
        }

        current_time = get_time();
        if (target_frames) {
            if (total_frames >= target_frames)
                break;
        } else if (current_time - bench_start >= duration) {
            break;
        }

        update_matrix();

        draw_matrix();
        glXSwapBuffers(dpy, win);

        frames++;
        total_frames++;

        if (current_time - start_time >= 1.0) {
            printf("FPS: %d\n", frames);
            frames = 0;
            start_time = current_time;
        }

    }

    {
        double total_elapsed;

        /*
         * glXSwapBuffers is asynchronous, so without this the average counts
         * frames the GPU has not finished and reports a rate the hardware never
         * achieved. Drain first, then stop the clock.
         */
        glFinish();
        total_elapsed = get_time() - bench_start;
        printf("\n========================================\n");
        printf("Benchmark complete!\n");
        printf("Total Elapsed Time: %.2f seconds\n", total_elapsed);
        printf("Total Frames Rendered: %lu\n", total_frames);
        printf("Average FPS: %.2f\n",
               total_elapsed > 0.0 ? (double)total_frames / total_elapsed : 0.0);
        printf("========================================\n");
    }

    if (glyph_tex)
        glDeleteTextures(1, &glyph_tex);

    glXMakeCurrent(dpy, None, NULL);
    glXDestroyContext(dpy, ctx);
    XDestroyWindow(dpy, win);
    XFree(vi);
    XCloseDisplay(dpy);

    return 0;
}
