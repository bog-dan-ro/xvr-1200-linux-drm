// SPDX-License-Identifier: MIT
/*
 * glwcmsaa -- native-window 4x MSAA pixel, state and lifetime gate.
 *
 * This is intentionally a GLX FBConfig client rather than a legacy-visual
 * probe.  Multisampling exposes exactly one new kind of drawable: a 1024x768,
 * double-buffered, XRGB window with four samples and no stencil.  The backing
 * store and resolver are device-global kernel state, so correct antialiased
 * pixels alone are insufficient evidence.  This gate also checks the exact
 * MSCTRL words, the RHEL3-derived store layout, exclusion of a second owner,
 * repeated presentation, and release of both MSAA and double-buffer ownership
 * when the GL context is destroyed.
 *
 * ABI 1.82 (DRM_WILDCAT_FEATURE2_TEXGEN_MSAA): a texgen phase -- object-linear
 * S,T over the frame (each quadrant one texel of a red/green/blue/white 2x2
 * texture), a normal map (n = (0.9, 0.3, 0.3): s = 0.9, t = 0.3, green), and
 * a triangle whose texgen samples white, whose edges must still resolve to
 * intermediate values -- all under 4x multisampling, on the complex routine
 * the vendor's table gives the pair (0x21).
 *
 * ABI 1.87 (DRM_WILDCAT_FEATURE2_MSAA_NGON): a quad phase -- an
 * affine-coloured grid drawn as GL_QUADS (three rows) and as GL_QUAD_STRIPs
 * (two rows), then the same cells as GL_TRIANGLES, under 4x.  The quad rows
 * must match the triangles exactly (a quad's internal diagonal is no edge
 * either way); the native strip rows interpolate 1 LSB apart in places
 * (measured, stable across runs, whatever split the triangles use), which GL's
 * invariance rules allow between primitive types, so they are held to 1 LSB.
 *
 * Run as root with X up:
 *   cd /root/mesa && meson devenv -C b-wildcat \
 *      env WILDCAT_NATIVE=1 DISPLAY=:1 /root/wildcat/probe/glwcmsaa
 */
#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <xf86drm.h>

#include "../../wildcat_drm.h"

#ifndef GL_MULTISAMPLE
#define GL_MULTISAMPLE                  0x809d
#define GL_SAMPLE_ALPHA_TO_COVERAGE     0x809e
#define GL_SAMPLE_ALPHA_TO_ONE          0x809f
#define GL_SAMPLE_COVERAGE              0x80a0
#define GL_SAMPLE_BUFFERS               0x80a8
#define GL_SAMPLES                      0x80a9
#endif
#ifndef GLX_SAMPLE_BUFFERS
#define GLX_SAMPLE_BUFFERS              100000
#define GLX_SAMPLES                     100001
#endif

#define WIDTH                           1024
#define HEIGHT                          768
#define MSCTRL_DISABLED                 0x800021edU
#define MSCTRL_4X                       0x800021efU
#define MSCTRL_COVERAGE_HALF            0x818021efU
#define MSCTRL_ALPHA_TO_COVERAGE        0x840021efU

struct pixel_stats {
       size_t intermediate;
       size_t black;
       size_t full;
       double average_red;
       uint8_t centre[4];
       GLenum error;
};

static int failures;
static char state_path[256];

static void check(int condition, const char *what)
{
       printf("  [%s] %s\n", condition ? "PASS" : "FAIL", what);
       if (!condition)
               failures++;
}

static int fbconfig_attr(Display *display, GLXFBConfig config, int attr)
{
       int value = -1;

       if (glXGetFBConfigAttrib(display, config, attr, &value) != Success)
               return -1;
       return value;
}

static GLXFBConfig choose_exact_config(Display *display, int screen)
{
       static const int attrs[] = {
               GLX_X_RENDERABLE, True,
               GLX_DRAWABLE_TYPE, GLX_WINDOW_BIT,
               GLX_RENDER_TYPE, GLX_RGBA_BIT,
               GLX_DOUBLEBUFFER, True,
               GLX_RED_SIZE, 8,
               GLX_GREEN_SIZE, 8,
               GLX_BLUE_SIZE, 8,
               GLX_ALPHA_SIZE, 0,
               GLX_DEPTH_SIZE, 0,
               GLX_STENCIL_SIZE, 0,
               GLX_SAMPLE_BUFFERS, 1,
               GLX_SAMPLES, 4,
               None,
       };
       GLXFBConfig *configs;
       GLXFBConfig selected = NULL;
       int count = 0;
       int i;

       configs = glXChooseFBConfig(display, screen, attrs, &count);
       for (i = 0; configs && i < count; i++) {
               if (fbconfig_attr(display, configs[i], GLX_X_RENDERABLE) != True ||
                   !(fbconfig_attr(display, configs[i], GLX_DRAWABLE_TYPE) &
                     GLX_WINDOW_BIT) ||
                   !(fbconfig_attr(display, configs[i], GLX_RENDER_TYPE) &
                     GLX_RGBA_BIT) ||
                   fbconfig_attr(display, configs[i], GLX_DOUBLEBUFFER) != True ||
                   fbconfig_attr(display, configs[i], GLX_RED_SIZE) != 8 ||
                   fbconfig_attr(display, configs[i], GLX_GREEN_SIZE) != 8 ||
                   fbconfig_attr(display, configs[i], GLX_BLUE_SIZE) != 8 ||
                   fbconfig_attr(display, configs[i], GLX_ALPHA_SIZE) != 0 ||
                   fbconfig_attr(display, configs[i], GLX_DEPTH_SIZE) != 0 ||
                   fbconfig_attr(display, configs[i], GLX_STENCIL_SIZE) != 0 ||
                   fbconfig_attr(display, configs[i], GLX_SAMPLE_BUFFERS) != 1 ||
                   fbconfig_attr(display, configs[i], GLX_SAMPLES) != 4)
                       continue;
               selected = configs[i];
               break;
       }
       if (configs)
               XFree(configs);
       return selected;
}

static int read_text_file(const char *path, char *text, size_t size)
{
       FILE *file;
       size_t used;

       file = fopen(path, "r");
       if (!file)
               return -1;
       used = fread(text, 1, size - 1, file);
       if (ferror(file)) {
               fclose(file);
               return -1;
       }
       text[used] = '\0';
       fclose(file);
       return 0;
}

static int find_state_file(char *text, size_t size)
{
       glob_t paths;
       size_t i;
       int ret;

       if (state_path[0])
               return read_text_file(state_path, text, size);
       memset(&paths, 0, sizeof(paths));
       ret = glob("/sys/kernel/debug/dri/*/wildcat_state", 0, NULL, &paths);
       if (ret != 0)
               return -1;
       for (i = 0; i < paths.gl_pathc; i++) {
               if (read_text_file(paths.gl_pathv[i], text, size) != 0 ||
                   !strstr(text, "msaa_active"))
                       continue;
               snprintf(state_path, sizeof(state_path), "%s",
                        paths.gl_pathv[i]);
               globfree(&paths);
               return 0;
       }
       globfree(&paths);
       return -1;
}

static int state_has(const char *state, const char *field)
{
       return strstr(state, field) != NULL;
}

static void check_live_state(uint32_t msctrl, int check_layout,
                            const char *phase)
{
       char state[8192];
       char expected[96];

       snprintf(expected, sizeof(expected),
                "read debugfs state after %s", phase);
       if (find_state_file(state, sizeof(state)) != 0) {
               check(0, expected);
               return;
       }
       check(1, expected);

       snprintf(expected, sizeof(expected), "%s keeps MSAA ownership", phase);
       check(state_has(state, "msaa_active       1\n") &&
             state_has(state, "msaa_owner        held\n"), expected);
       snprintf(expected, sizeof(expected),
                "%s keeps double-buffer ownership", phase);
       check(state_has(state, "double_buffered   1\n") &&
             state_has(state, "double_buf_owner  held\n"), expected);
       snprintf(expected, sizeof(expected), "msaa_msctrl       0x%08x\n",
                msctrl);
       {
               char label[112];

               snprintf(label, sizeof(label), "%s emits exact MSCTRL %#010x",
                        phase, msctrl);
               check(state_has(state, expected), label);
       }
       if (check_layout) {
               check(state_has(state, "base_tile 0x000007f0") &&
                     state_has(state, "base_word 0x802b07f0") &&
                     state_has(state, "global +0x03f80000") &&
                     state_has(state, "pitch 43") &&
                     state_has(state, "2064 blocks/cougar"),
                     "the live store is the exact bounded RHEL3 layout");
               printf("wildcat_state: %s\n", state_path);
       }
}

static void check_contender_excluded(void)
{
       struct drm_wildcat_msaa request = {
               .size = sizeof(request),
               .samples = DRM_WILDCAT_MSAA_SAMPLES_4,
       };
       int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
       int ret = -1;
       int saved_errno = 0;

       if (fd >= 0) {
               errno = 0;
               ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_MSAA, &request);
               saved_errno = errno;
       }
       printf("contender MSAA/4 ret=%d errno=%d (%s)\n", ret,
              saved_errno, saved_errno ? strerror(saved_errno) : "-");
       check(fd >= 0 && ret != 0 && saved_errno == EBUSY,
             "a second DRM file cannot steal the native MSAA store");
       if (fd >= 0)
               close(fd);
}

static void clear_errors(void)
{
       while (glGetError() != GL_NO_ERROR)
               ;
}

static void draw_triangle(void)
{
       glBegin(GL_TRIANGLES);
       glColor4ub(255, 0, 0, 255);
       glVertex2f(-0.82f, -0.78f);
       glVertex2f(0.82f, -0.78f);
       glVertex2f(-0.82f, 0.78f);
       glEnd();
}

static void draw_fullscreen(float alpha)
{
       glColor4f(1.0f, 1.0f, 1.0f, alpha);
       glBegin(GL_QUADS);
       glVertex2f(-1.0f, -1.0f);
       glVertex2f(1.0f, -1.0f);
       glVertex2f(1.0f, 1.0f);
       glVertex2f(-1.0f, 1.0f);
       glEnd();
}

static struct pixel_stats read_pixels(uint8_t *pixels)
{
       struct pixel_stats result = {0};
       uint64_t red_sum = 0;
       size_t count = (size_t)WIDTH * HEIGHT;
       size_t i;

       glFinish();
       glReadBuffer(GL_BACK);
       glPixelStorei(GL_PACK_ALIGNMENT, 1);
       glReadPixels(0, 0, WIDTH, HEIGHT, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
       result.error = glGetError();
       for (i = 0; i < count; i++) {
               unsigned r = pixels[i * 4 + 0];
               unsigned g = pixels[i * 4 + 1];
               unsigned b = pixels[i * 4 + 2];

               red_sum += r;
               if (r > 8 && r < 247)
                       result.intermediate++;
               if (r <= 8 && g <= 8 && b <= 8)
                       result.black++;
               if (r >= 247 && g >= 247 && b >= 247)
                       result.full++;
       }
       memcpy(result.centre,
              pixels + (((size_t)HEIGHT / 2 * WIDTH + WIDTH / 2) * 4), 4);
       result.average_red = (double)red_sum / count;
       return result;
}

static struct pixel_stats triangle_phase(uint8_t *pixels, int enabled)
{
       struct pixel_stats result;

       clear_errors();
       if (enabled)
               glEnable(GL_MULTISAMPLE);
       else
               glDisable(GL_MULTISAMPLE);
       glDisable(GL_SAMPLE_COVERAGE);
       glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
       glDisable(GL_SAMPLE_ALPHA_TO_ONE);
       glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
       glClear(GL_COLOR_BUFFER_BIT);
       draw_triangle();
       result = read_pixels(pixels);
       printf("triangle %s: intermediate=%zu black=%zu avg-red=%.2f "
              "centre=%02x%02x%02x%02x error=%#x\n",
              enabled ? "4x" : "1x", result.intermediate, result.black,
              result.average_red, result.centre[0], result.centre[1],
              result.centre[2], result.centre[3], result.error);
       return result;
}

static struct pixel_stats coverage_phase(uint8_t *pixels)
{
       struct pixel_stats result;

       clear_errors();
       glEnable(GL_MULTISAMPLE);
       glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
       glDisable(GL_SAMPLE_ALPHA_TO_ONE);
       glEnable(GL_SAMPLE_COVERAGE);
       glSampleCoverage(0.5f, GL_FALSE);
       glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
       glClear(GL_COLOR_BUFFER_BIT);
       draw_fullscreen(1.0f);
       result = read_pixels(pixels);
       printf("sample coverage 0.5: intermediate=%zu full=%zu avg-red=%.2f "
              "centre=%02x%02x%02x%02x error=%#x\n",
              result.intermediate, result.full, result.average_red,
              result.centre[0], result.centre[1], result.centre[2],
              result.centre[3], result.error);
       return result;
}

static struct pixel_stats alpha_coverage_phase(uint8_t *pixels)
{
       struct pixel_stats result;

       clear_errors();
       glEnable(GL_MULTISAMPLE);
       glDisable(GL_SAMPLE_COVERAGE);
       glDisable(GL_SAMPLE_ALPHA_TO_ONE);
       glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
       glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
       glClear(GL_COLOR_BUFFER_BIT);
       draw_fullscreen(0.5f);
       result = read_pixels(pixels);
       printf("alpha-to-coverage 0.5: intermediate=%zu full=%zu avg-red=%.2f "
              "centre=%02x%02x%02x%02x error=%#x\n",
              result.intermediate, result.full, result.average_red,
              result.centre[0], result.centre[1], result.centre[2],
              result.centre[3], result.error);
       return result;
}

static int expect_rgb(int x, int y, unsigned r, unsigned g, unsigned b,
		      const char *what)
{
       uint8_t px[4];
       char label[160];
       int ok;

       glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
       ok = abs((int)px[0] - (int)r) <= 8 && abs((int)px[1] - (int)g) <= 8 &&
            abs((int)px[2] - (int)b) <= 8;
       snprintf(label, sizeof(label), "%s at (%d,%d): %u/%u/%u, want %u/%u/%u",
                what, x, y, px[0], px[1], px[2], r, g, b);
       check(ok, label);
       return ok;
}

/* ABI 1.82: texgen beside 4x multisampling. */
static void texgen_phase(uint8_t *pixels)
{
       static const GLubyte texels[16] = {
               255, 0, 0, 255,   0, 255, 0, 255,
               0, 0, 255, 255,   255, 255, 255, 255
       };
       static const GLfloat s_plane[4] = { 0.5f, 0.0f, 0.0f, 0.5f };
       static const GLfloat t_plane[4] = { 0.0f, 0.5f, 0.0f, 0.5f };
       static const GLfloat white_plane[4] = { 0.0f, 0.0f, 0.0f, 0.75f };
       struct pixel_stats edges;
       GLuint tex;

       clear_errors();
       glGenTextures(1, &tex);
       glBindTexture(GL_TEXTURE_2D, tex);
       glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
       glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
       glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
       glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
       glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA,
                    GL_UNSIGNED_BYTE, texels);
       glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
       glEnable(GL_TEXTURE_2D);
       glEnable(GL_MULTISAMPLE);
       glDisable(GL_SAMPLE_COVERAGE);
       glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
       glDisable(GL_SAMPLE_ALPHA_TO_ONE);

       /* Object-linear S,T: s = 0.5 x + 0.5, t = 0.5 y + 0.5. */
       glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
       glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
       glTexGenfv(GL_S, GL_OBJECT_PLANE, s_plane);
       glTexGenfv(GL_T, GL_OBJECT_PLANE, t_plane);
       glEnable(GL_TEXTURE_GEN_S);
       glEnable(GL_TEXTURE_GEN_T);
       glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
       glClear(GL_COLOR_BUFFER_BIT);
       draw_fullscreen(1.0f);
       expect_rgb(WIDTH / 4, HEIGHT / 4, 255, 0, 0,
                  "4x object-linear texgen, lower left");
       expect_rgb(3 * WIDTH / 4, HEIGHT / 4, 0, 255, 0,
                  "4x object-linear texgen, lower right");
       expect_rgb(WIDTH / 4, 3 * HEIGHT / 4, 0, 0, 255,
                  "4x object-linear texgen, upper left");
       expect_rgb(3 * WIDTH / 4, 3 * HEIGHT / 4, 255, 255, 255,
                  "4x object-linear texgen, upper right");

       /* A normal map: the identity normal matrix hands s = 0.9, t = 0.3. */
       glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_NORMAL_MAP);
       glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_NORMAL_MAP);
       glClear(GL_COLOR_BUFFER_BIT);
       glNormal3f(0.9f, 0.3f, 0.3f);
       draw_fullscreen(1.0f);
       expect_rgb(WIDTH / 2, HEIGHT / 2, 0, 255, 0,
                  "4x normal-map texgen (s 0.9, t 0.3)");

       /* Edges: a white-sampling texgen triangle still resolves 4x. */
       glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
       glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_OBJECT_LINEAR);
       glTexGenfv(GL_S, GL_OBJECT_PLANE, white_plane);
       glTexGenfv(GL_T, GL_OBJECT_PLANE, white_plane);
       glClear(GL_COLOR_BUFFER_BIT);
       draw_triangle();
       edges = read_pixels(pixels);
       printf("texgen triangle 4x: intermediate=%zu black=%zu centre=%02x%02x%02x\n",
              edges.intermediate, edges.black, edges.centre[0],
              edges.centre[1], edges.centre[2]);
       check(edges.intermediate >= 100,
             "a 4x texgen triangle resolves intermediate edge pixels");
       check(glGetError() == GL_NO_ERROR, "the texgen phase has no GL error");

       glDisable(GL_TEXTURE_GEN_S);
       glDisable(GL_TEXTURE_GEN_T);
       glDisable(GL_TEXTURE_2D);
       glDeleteTextures(1, &tex);
}

/* ABI 1.87: native quads beside 4x multisampling. */
static uint64_t frame_hash(const uint8_t *pixels)
{
       uint64_t h = 1469598103934665603ull;
       size_t i;

       for (i = 0; i < (size_t)WIDTH * HEIGHT * 4; i++) {
              h ^= pixels[i];
              h *= 1099511628211ull;
       }
       return h;
}

static void quad_cell(int i, int j, int nx, int ny, float v[4][2],
                      float c[4][3])
{
       const float x0 = -0.9f + 1.8f * (float)i / nx;
       const float x1 = -0.9f + 1.8f * (float)(i + 1) / nx;
       const float y0 = -0.9f + 1.8f * (float)j / ny;
       const float y1 = -0.9f + 1.8f * (float)(j + 1) / ny;
       const float xs[4] = { x0, x1, x1, x0 }, ys[4] = { y0, y0, y1, y1 };
       int k;

       for (k = 0; k < 4; k++) {
              v[k][0] = xs[k];
              v[k][1] = ys[k];
              c[k][0] = 0.2f + 0.35f * (xs[k] + 1.0f);
              c[k][1] = 0.2f + 0.35f * (ys[k] + 1.0f);
              c[k][2] = 0.8f - 0.2f * (xs[k] + ys[k] + 2.0f);
       }
}

static void quad_phase(uint8_t *pixels)
{
       const int nx = 7, ny = 5;
       uint64_t hq = 0, ht = 0;
       uint8_t *saved = malloc((size_t)WIDTH * HEIGHT * 4);
       size_t p, quad_diff = 0, strip_diff = 0;
       int i, j, k, pass, strip_max = 0;
       /* rows 3 and 4 start at window y HEIGHT/2 (1 + y_ndc(row 3)) */
       const int strip_y0 = (int)((float)HEIGHT * 0.5f *
                                  (1.0f - 0.9f + 1.8f * 3.0f / 5.0f));

       clear_errors();
       glEnable(GL_MULTISAMPLE);
       glDisable(GL_SAMPLE_COVERAGE);
       glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
       glDisable(GL_SAMPLE_ALPHA_TO_ONE);
       glShadeModel(GL_SMOOTH);
       for (pass = 0; pass < 2; pass++) {
              glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
              glClear(GL_COLOR_BUFFER_BIT);
              /* rows 0..2 as GL_QUADS, rows 3..4 as one strip each */
              for (j = 0; j < ny; j++) {
                     if (pass == 0 && j < 3) {
                            glBegin(GL_QUADS);
                            for (i = 0; i < nx; i++) {
                                   float v[4][2], c[4][3];

                                   quad_cell(i, j, nx, ny, v, c);
                                   for (k = 0; k < 4; k++) {
                                          glColor3fv(c[k]);
                                          glVertex2fv(v[k]);
                                   }
                            }
                            glEnd();
                     } else if (pass == 0) {
                            glBegin(GL_QUAD_STRIP);
                            for (i = 0; i < nx; i++) {
                                   float v[4][2], c[4][3];

                                   quad_cell(i, j, nx, ny, v, c);
                                   if (i == 0) {
                                          glColor3fv(c[0]);
                                          glVertex2fv(v[0]);
                                          glColor3fv(c[3]);
                                          glVertex2fv(v[3]);
                                   }
                                   glColor3fv(c[1]);
                                   glVertex2fv(v[1]);
                                   glColor3fv(c[2]);
                                   glVertex2fv(v[2]);
                            }
                            glEnd();
                     } else {
                            /* The split each class uses: a quad as
                             * (0,1,2)(0,2,3), a strip cell -- strip vertices
                             * v0 v3 v1 v2 -- as (v0,v3,v2)(v0,v2,v1), so the
                             * rasterizer interpolates from the same corners
                             * (a different split rounds 1 LSB apart). */
                            static const int quad_tri[6] = { 0, 1, 2, 0, 2, 3 };
                            static const int strip_tri[6] = { 0, 3, 2, 0, 2, 1 };
                            const int *tri = j < 3 ? quad_tri : strip_tri;

                            glBegin(GL_TRIANGLES);
                            for (i = 0; i < nx; i++) {
                                   float v[4][2], c[4][3];

                                   quad_cell(i, j, nx, ny, v, c);
                                   for (k = 0; k < 6; k++) {
                                          glColor3fv(c[tri[k]]);
                                          glVertex2fv(v[tri[k]]);
                                   }
                            }
                            glEnd();
                     }
              }
              read_pixels(pixels);
              if (pass == 0) {
                     hq = frame_hash(pixels);
                     if (saved)
                            memcpy(saved, pixels, (size_t)WIDTH * HEIGHT * 4);
              } else
                     ht = frame_hash(pixels);
       }
       for (p = 0; saved && p < (size_t)WIDTH * HEIGHT; p++) {
              int ch, d = 0;

              for (ch = 0; ch < 3; ch++) {
                     const int dd = abs((int)saved[p * 4 + ch] -
                                        (int)pixels[p * 4 + ch]);

                     d = dd > d ? dd : d;
              }
              if (!d)
                     continue;
              if ((int)(p / WIDTH) < strip_y0 - 1) {
                     quad_diff++;
              } else {
                     strip_diff++;
                     strip_max = d > strip_max ? d : strip_max;
              }
       }
       free(saved);
       printf("quad phase 4x: quads/strips %016llx, triangles %016llx; "
              "%zu quad-row and %zu strip-row pixels differ (strip max %d)\n",
              (unsigned long long)hq, (unsigned long long)ht, quad_diff,
              strip_diff, strip_max);
       check(quad_diff == 0,
             "4x native quads draw the triangle lists' pixels exactly");
       check(strip_max <= 1,
             "4x native quad strips draw within 1 LSB of the triangle lists");
       check(glGetError() == GL_NO_ERROR, "the quad phase has no GL error");
       glShadeModel(GL_FLAT);
}

static int released_state(void)
{
       char state[8192];

       if (find_state_file(state, sizeof(state)) != 0)
               return 0;
       return state_has(state, "msaa_active       0\n") &&
              state_has(state, "msaa_owner        none\n") &&
              state_has(state, "double_buffered   0\n") &&
              state_has(state, "double_buf_owner  none\n");
}

int main(void)
{
       Display *display = NULL;
       GLXFBConfig config;
       XVisualInfo *visual = NULL;
       GLXContext context = NULL;
       XSetWindowAttributes attrs;
       Window window = None;
       Colormap colormap = None;
       uint8_t *pixels = NULL;
       struct pixel_stats ms, single, coverage, alpha_coverage;
       const char *renderer;
       int screen;
       int sample_buffers = -1, samples = -1;
       int native = 0;
       int i;

       display = XOpenDisplay(NULL);
       if (!display) {
               fprintf(stderr, "glwcmsaa: cannot open DISPLAY (X must be up)\n");
               return 1;
       }
       screen = DefaultScreen(display);
       check(DisplayWidth(display, screen) == WIDTH &&
             DisplayHeight(display, screen) == HEIGHT,
             "the live X mode is the bounded 1024x768 MSAA mode");
       if (DisplayWidth(display, screen) != WIDTH ||
           DisplayHeight(display, screen) != HEIGHT)
               goto cleanup;

       config = choose_exact_config(display, screen);
       check(config != NULL,
             "GLX exposes an exact XRGB/no-ZS/double-buffered 4x FBConfig");
       if (!config)
               goto cleanup;
       visual = glXGetVisualFromFBConfig(display, config);
       check(visual != NULL, "the native 4x FBConfig has an X visual");
       if (!visual)
               goto cleanup;

       context = glXCreateNewContext(display, config, GLX_RGBA_TYPE, NULL, True);
       check(context != NULL, "GLX creates a context for the native 4x FBConfig");
       if (!context)
               goto cleanup;

       memset(&attrs, 0, sizeof(attrs));
       colormap = XCreateColormap(display, RootWindow(display, screen),
                                 visual->visual, AllocNone);
       attrs.colormap = colormap;
       attrs.event_mask = ExposureMask | StructureNotifyMask;
       attrs.override_redirect = True;
       window = XCreateWindow(display, RootWindow(display, screen), 0, 0,
                              WIDTH, HEIGHT, 0, visual->depth, InputOutput,
                              visual->visual,
                              CWColormap | CWEventMask | CWOverrideRedirect,
                              &attrs);
       check(window != None, "X creates the full-screen native 4x window");
       if (!window)
               goto cleanup;
       XStoreName(display, window, "glwcmsaa");
       XMapRaised(display, window);
       XSync(display, False);
       check(glXMakeCurrent(display, window, context),
             "the native 4x context is current on its window");
       if (glXGetCurrentContext() != context)
               goto cleanup;

       renderer = (const char *)glGetString(GL_RENDERER);
       glGetIntegerv(GL_SAMPLE_BUFFERS, &sample_buffers);
       glGetIntegerv(GL_SAMPLES, &samples);
       native = renderer && strstr(renderer, "native draw submission");
       printf("GL_RENDERER: %s\n", renderer ? renderer : "(null)");
       printf("GL samples  : buffers=%d samples=%d direct=%d\n",
              sample_buffers, samples, glXIsDirect(display, context));
       check(native, "the native draw path is installed");
       check(sample_buffers == 1 && samples == 4,
             "GL reports one sample buffer with exactly four samples");
       if (!native || sample_buffers != 1 || samples != 4)
               goto cleanup_current;

       pixels = malloc((size_t)WIDTH * HEIGHT * 4);
       check(pixels != NULL, "allocate the full-frame readback witness");
       if (!pixels)
               goto cleanup_current;

       glViewport(0, 0, WIDTH, HEIGHT);
       glMatrixMode(GL_PROJECTION);
       glLoadIdentity();
       glMatrixMode(GL_MODELVIEW);
       glLoadIdentity();
       glDisable(GL_DEPTH_TEST);
       glDisable(GL_STENCIL_TEST);
       glDisable(GL_ALPHA_TEST);
       glDisable(GL_BLEND);
       glDisable(GL_DITHER);
       glDisable(GL_TEXTURE_2D);
       glDisable(GL_CULL_FACE);
       glDisable(GL_SCISSOR_TEST);
       glDisable(GL_POLYGON_SMOOTH);
       glShadeModel(GL_FLAT);
       glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

       ms = triangle_phase(pixels, 1);
       check(ms.error == GL_NO_ERROR, "the 4x triangle has no GL error");
       check_live_state(MSCTRL_4X, 1, "the 4x triangle");
       check_contender_excluded();

       single = triangle_phase(pixels, 0);
       check(single.error == GL_NO_ERROR, "the 1x control has no GL error");
       check_live_state(MSCTRL_DISABLED, 0, "the 1x control");
       check(ms.intermediate >= 100 &&
             ms.intermediate > single.intermediate + 100,
             "4x rasterization resolves substantially more edge pixels than 1x");

       coverage = coverage_phase(pixels);
       check(coverage.error == GL_NO_ERROR,
             "GL_SAMPLE_COVERAGE has no GL error");
       check_live_state(MSCTRL_COVERAGE_HALF, 0, "sample coverage 0.5");
       check(coverage.intermediate > (size_t)WIDTH * HEIGHT / 2 &&
             coverage.average_red > 60.0 && coverage.average_red < 200.0,
             "coverage 0.5 resolves a mostly intermediate full-screen image");

       alpha_coverage = alpha_coverage_phase(pixels);
       check(alpha_coverage.error == GL_NO_ERROR,
             "GL_SAMPLE_ALPHA_TO_COVERAGE has no GL error");
       check_live_state(MSCTRL_ALPHA_TO_COVERAGE, 0,
                        "alpha-to-coverage 0.5");
       check(alpha_coverage.intermediate > (size_t)WIDTH * HEIGHT / 4 &&
             alpha_coverage.full < (size_t)WIDTH * HEIGHT / 2 &&
             alpha_coverage.average_red > 40.0 &&
             alpha_coverage.average_red < 220.0,
             "alpha 0.5 reaches hardware coverage instead of becoming opaque");

       glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
       texgen_phase(pixels);
       quad_phase(pixels);

       glEnable(GL_MULTISAMPLE);
       clear_errors();
       for (i = 0; i < 8; i++) {
               glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
               glClear(GL_COLOR_BUFFER_BIT);
               draw_triangle();
               glXSwapBuffers(display, window);
       }
       glFinish();
       check(glGetError() == GL_NO_ERROR,
             "eight consecutive native 4x swaps complete without a GL error");
       check_live_state(MSCTRL_4X, 0, "the repeated-swap tail");

cleanup_current:
       glXMakeCurrent(display, None, NULL);
       glXDestroyContext(display, context);
       context = NULL;
       XDestroyWindow(display, window);
       window = None;
       XSync(display, False);
       for (i = 0; i < 40 && !released_state(); i++)
               usleep(50000);
       check(released_state(),
             "context teardown releases both MSAA and double-buffer ownership");

cleanup:
       free(pixels);
       if (context) {
               glXMakeCurrent(display, None, NULL);
               glXDestroyContext(display, context);
       }
       if (window)
               XDestroyWindow(display, window);
       if (colormap)
               XFreeColormap(display, colormap);
       if (visual)
               XFree(visual);
       if (display)
               XCloseDisplay(display);
       printf("== %s: %d failure(s) ==\n",
              failures ? "FAIL" : "PASS", failures);
       return failures ? 1 : 0;
}
