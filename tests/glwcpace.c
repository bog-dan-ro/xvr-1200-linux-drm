/*
 * glwcpace -- the frame-clock pacing probe.
 *
 * Every real benchmark (matrix, planet, Quake II/III) mixes its own workload
 * with the driver's swap pacing, so none of them can say WHY a frame took the
 * time it took.  This client has two dials and nothing else:
 *
 *   -c CPU_US   microseconds of pure CPU work per frame (a spin, no GL)
 *   -t TRIS     triangles per frame (small, unlit, flat -- the simplest native
 *               shape; pack cost + engine cost scale with it)
 *   -b BATCHES  draw calls the triangles are split into (ring-depth probe)
 *   -f QUADS    full-screen quads per frame (FILL probe: the frame time is
 *               then pixels; -x adds a 256x256 texture, -z depth test+write,
 *               -B additive blending).  Prints Mpixel/s from the min frame.
 *   -T SECONDS  run length (default 10), -q quiet (no per-second lines)
 *
 * and it reports the distribution of its frame PERIODS in units of the vblank
 * period (from XRandR).  On a quantized frame clock the histogram has peaks at
 * 1.0, 2.0, 3.0 ...; an un-quantized one puts the mass where the work is.
 * Sweeping -c across the vblank period maps the pacing law directly:
 *   for c in 4000 8000 12000 16000 20000; do glwcpace -c $c -t 200; done
 *
 * Plain GLX + Xlib + Xrandr, fullscreen double-buffered, swap interval 0 via
 * vblank_mode=0 in the environment (as the gate runs matrix/planet).
 */
#define _POSIX_C_SOURCE 199309L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>
#include <GL/gl.h>
#include <GL/glx.h>

#define MAX_FRAMES 200000
#define HIST_BINS 40		/* 0.25 vblank per bin, 0 .. 10 */

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static volatile double spin_sink;

static void spin_us(double us)
{
    double end = now_s() + us * 1e-6;
    double acc = 0.0;
    unsigned i = 0;

    if (us <= 0.0)
        return;
    while (now_s() < end) {
        for (i = 0; i < 64; i++)
            acc += (double)i * 1e-3;
    }
    spin_sink = acc;
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

int main(int argc, char **argv)
{
    static int attribs[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_DEPTH_SIZE, 16,
                             GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None };
    double cpu_us = 0.0, seconds = 10.0;
    int tris = 1000, batches = 1, quiet = 0, a;
    int fill_quads = 0, fill_tex = 0, fill_depth = 0, fill_blend = 0;
    int fill_mip = 2;		/* 2 trilinear, 1 bilinear+nearest mip, 0 no mipmaps */
    float fill_repeats = 4.0f;
    GLuint fill_texture = 0;
    Display *dpy;
    XVisualInfo *vi;
    GLXContext ctx;
    XSetWindowAttributes swa;
    Window win;
    unsigned W, H;
    float *verts;
    int i;
    double *period, t_prev, t_start, t_report;
    unsigned long frames = 0, sec_frames = 0;
    double vblank_ms = 0.0;
    unsigned hist[HIST_BINS + 1];

    for (a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "-c") && a + 1 < argc) cpu_us = atof(argv[++a]);
        else if (!strcmp(argv[a], "-t") && a + 1 < argc) tris = atoi(argv[++a]);
        else if (!strcmp(argv[a], "-b") && a + 1 < argc) batches = atoi(argv[++a]);
        else if (!strcmp(argv[a], "-T") && a + 1 < argc) seconds = atof(argv[++a]);
        else if (!strcmp(argv[a], "-q")) quiet = 1;
        else if (!strcmp(argv[a], "-f") && a + 1 < argc) fill_quads = atoi(argv[++a]);
        else if (!strcmp(argv[a], "-x")) fill_tex = 1;
        else if (!strcmp(argv[a], "-z")) fill_depth = 1;
        else if (!strcmp(argv[a], "-B")) fill_blend = 1;
        else if (!strcmp(argv[a], "-N")) fill_mip = 1;
        else if (!strcmp(argv[a], "-L")) fill_mip = 0;
        else if (!strcmp(argv[a], "-r") && a + 1 < argc) fill_repeats = (float)atof(argv[++a]);
        else {
            fprintf(stderr, "usage: %s [-c cpu_us] [-t tris] [-b batches] [-T seconds] [-q] [-f quads [-x] [-z] [-B]]\n", argv[0]);
            return 2;
        }
    }
    if (tris < 1) tris = 1;
    if (batches < 1) batches = 1;
    if (batches > tris) batches = tris;

    dpy = XOpenDisplay(NULL);
    if (!dpy) { fprintf(stderr, "Cannot open X display\n"); return 1; }
    W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
    H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));
    {
        XRRScreenConfiguration *cfg = XRRGetScreenInfo(dpy, RootWindow(dpy, DefaultScreen(dpy)));
        if (cfg) {
            short rate = XRRConfigCurrentRate(cfg);
            if (rate > 0)
                vblank_ms = 1000.0 / (double)rate;
            XRRFreeScreenConfigInfo(cfg);
        }
    }
    vi = glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
    if (!vi) { fprintf(stderr, "No double-buffered GLX visual\n"); return 1; }
    ctx = glXCreateContext(dpy, vi, NULL, True);
    if (!ctx) { fprintf(stderr, "glXCreateContext failed\n"); return 1; }
    memset(&swa, 0, sizeof(swa));
    swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen), vi->visual, AllocNone);
    swa.event_mask = StructureNotifyMask;
    win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, W, H, 0, vi->depth,
                        InputOutput, vi->visual, CWColormap | CWEventMask, &swa);
    XStoreName(dpy, win, "glwcpace");
    XMapWindow(dpy, win);
    XSync(dpy, False);
    if (!glXMakeCurrent(dpy, win, ctx)) { fprintf(stderr, "glXMakeCurrent failed\n"); return 1; }

    printf("GL_RENDERER: %s\n", (const char *)glGetString(GL_RENDERER));
    printf("Resolution : %ux%u, vblank period %.2f ms\n", W, H, vblank_ms);
    printf("Dials      : cpu %.0f us/frame, %d tris/frame in %d batch(es), %.0f s",
           cpu_us, tris, batches, seconds);
    if (fill_quads)
        printf(", fill %d full-screen quad(s)%s%s%s", fill_quads,
               fill_tex ? " textured" : "", fill_depth ? " depth" : "",
               fill_blend ? " blended" : "");
    printf("\n");
    if (fill_quads && fill_tex) {
        /* A 256x256 RGBA checker, mipmapped, trilinear: the common game shape. */
        static unsigned char tex[256 * 256 * 4];
        int x, y;
        for (y = 0; y < 256; y++)
            for (x = 0; x < 256; x++) {
                unsigned char *p = tex + (y * 256 + x) * 4;
                int c = ((x >> 4) ^ (y >> 4)) & 1;
                p[0] = c ? 200 : 60; p[1] = (unsigned char)x; p[2] = (unsigned char)y; p[3] = 255;
            }
        glGenTextures(1, &fill_texture);
        glBindTexture(GL_TEXTURE_2D, fill_texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                        fill_mip == 2 ? GL_LINEAR_MIPMAP_LINEAR :
                        fill_mip == 1 ? GL_LINEAR_MIPMAP_NEAREST : GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        if (fill_mip)
            glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, GL_TRUE);
        printf("Texture    : 256x256 RGBA, %s, %.1f repeats across the screen\n",
               fill_mip == 2 ? "trilinear" : fill_mip == 1 ? "bilinear + nearest mip" : "bilinear, no mipmaps",
               fill_repeats);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    }

    /* A field of small triangles across the screen, one static vertex array. */
    verts = malloc((size_t)tris * 3 * 2 * sizeof(float));
    if (!verts) return 1;
    {
        int cols = (int)ceil(sqrt((double)tris)), rows = (tris + cols - 1) / cols;
        float cw = 2.0f / (float)cols, rh = 2.0f / (float)rows;
        for (i = 0; i < tris; i++) {
            float x0 = -1.0f + (float)(i % cols) * cw, y0 = -1.0f + (float)(i / cols) * rh;
            float *v = verts + (size_t)i * 6;
            v[0] = x0;            v[1] = y0;
            v[2] = x0 + cw * 0.9f; v[3] = y0;
            v[4] = x0;            v[5] = y0 + rh * 0.9f;
        }
    }
    glViewport(0, 0, (GLsizei)W, (GLsizei)H);
    glMatrixMode(GL_PROJECTION); glLoadIdentity();
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glDisable(GL_DEPTH_TEST);
    glShadeModel(GL_FLAT);
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(2, GL_FLOAT, 0, verts);
    glClearColor(0.05f, 0.05f, 0.1f, 1.0f);

    period = malloc(MAX_FRAMES * sizeof(double));
    if (!period) return 1;
    memset(hist, 0, sizeof(hist));

    /* warm: a few frames so the first-frame costs are not in the numbers */
    for (i = 0; i < 5; i++) {
        glClear(GL_COLOR_BUFFER_BIT);
        glColor3f(0.2f, 0.6f, 0.3f);
        glDrawArrays(GL_TRIANGLES, 0, tris * 3);
        glXSwapBuffers(dpy, win);
    }
    glFinish();

    t_start = t_prev = t_report = now_s();
    while (now_s() - t_start < seconds && frames < MAX_FRAMES) {
        double t;
        int b;

        glClear(GL_COLOR_BUFFER_BIT);
        glColor3f(0.2f + 0.3f * (float)(frames & 1), 0.6f, 0.3f);
        for (b = 0; b < batches; b++) {
            int first = (int)((long)tris * b / batches), last = (int)((long)tris * (b + 1) / batches);
            glDrawArrays(GL_TRIANGLES, first * 3, (last - first) * 3);
        }
        if (fill_quads) {
            int q;
            glDisableClientState(GL_VERTEX_ARRAY);
            if (fill_tex) { glEnable(GL_TEXTURE_2D); glEnableClientState(GL_TEXTURE_COORD_ARRAY); }
            if (fill_depth) { glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL); glDepthMask(GL_TRUE); }
            if (fill_blend) { glEnable(GL_BLEND); glBlendFunc(GL_ONE, GL_ONE); }
            for (q = 0; q < fill_quads; q++) {
                /* Each quad a little nearer than the last, so a depth test passes. */
                float z = 0.5f - 0.001f * (float)q;
                static float qv[4][3], qt[4][2];
                qt[0][0] = 0; qt[0][1] = 0; qt[1][0] = fill_repeats; qt[1][1] = 0;
                qt[2][0] = fill_repeats; qt[2][1] = fill_repeats; qt[3][0] = 0; qt[3][1] = fill_repeats;
                qv[0][0] = -1; qv[0][1] = -1; qv[0][2] = z;
                qv[1][0] =  1; qv[1][1] = -1; qv[1][2] = z;
                qv[2][0] =  1; qv[2][1] =  1; qv[2][2] = z;
                qv[3][0] = -1; qv[3][1] =  1; qv[3][2] = z;
                glColor3f(0.9f, 0.8f, 0.7f);
                glEnableClientState(GL_VERTEX_ARRAY);
                glVertexPointer(3, GL_FLOAT, 0, qv);
                if (fill_tex) glTexCoordPointer(2, GL_FLOAT, 0, qt);
                glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
            }
            if (fill_blend) glDisable(GL_BLEND);
            if (fill_depth) glDisable(GL_DEPTH_TEST);
            if (fill_tex) { glDisable(GL_TEXTURE_2D); glDisableClientState(GL_TEXTURE_COORD_ARRAY); }
            glVertexPointer(2, GL_FLOAT, 0, verts);
        }
        spin_us(cpu_us);
        glXSwapBuffers(dpy, win);
        t = now_s();
        period[frames++] = (t - t_prev) * 1000.0;
        t_prev = t;
        sec_frames++;
        if (t - t_report >= 1.0) {
            if (!quiet)
                printf("FPS: %lu\n", sec_frames);
            sec_frames = 0;
            t_report = t;
        }
    }
    glFinish();

    {
        double total = now_s() - t_start, sum = 0.0;
        double *sorted = malloc(frames * sizeof(double));
        unsigned long f;

        for (f = 0; f < frames; f++) {
            sum += period[f];
            if (vblank_ms > 0.0) {
                int bin = (int)(period[f] / vblank_ms * 4.0);
                if (bin < 0) bin = 0;
                if (bin > HIST_BINS) bin = HIST_BINS;
                hist[bin]++;
            }
        }
        memcpy(sorted, period, frames * sizeof(double));
        qsort(sorted, frames, sizeof(double), cmp_double);
        printf("Total frames: %lu in %.2f s\n", frames, total);
        printf("Average FPS : %.2f  (%.2f ms/frame; p50 %.2f p90 %.2f p99 %.2f min %.2f max %.2f)\n",
               (double)frames / total, sum / (double)frames,
               sorted[frames / 2], sorted[frames * 9 / 10], sorted[frames * 99 / 100],
               sorted[0], sorted[frames - 1]);
        if (fill_quads)
            printf("Fill        : %d x %ux%u = %.1f Mpixel/frame; %.0f Mpixel/s at the min frame, %.0f at the median\n",
                   fill_quads, W, H, (double)fill_quads * W * H / 1e6,
                   (double)fill_quads * W * H / 1e6 / (sorted[0] / 1000.0),
                   (double)fill_quads * W * H / 1e6 / (sorted[frames / 2] / 1000.0));
        if (vblank_ms > 0.0) {
            int bin;
            printf("Frame period in vblank periods (%.2f ms each):\n", vblank_ms);
            for (bin = 0; bin <= HIST_BINS; bin++) {
                double share = 100.0 * (double)hist[bin] / (double)frames;
                int bar = (int)(share / 2.0), k;
                if (!hist[bin]) continue;
                printf("  %5.2f-%5.2f %5.1f%% |", bin * 0.25, (bin + 1) * 0.25, share);
                for (k = 0; k < bar; k++) putchar('#');
                putchar('\n');
            }
        }
        free(sorted);
    }
    free(period);
    free(verts);
    glXMakeCurrent(dpy, None, NULL);
    glXDestroyContext(dpy, ctx);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 0;
}
