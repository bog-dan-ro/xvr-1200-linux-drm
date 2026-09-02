// SPDX-License-Identifier: MIT
/*
 * Planet + Rotating Asteroid Belt - OpenGL 1.3 / GLX Benchmark
 *
 * A self-contained Linux fixed-function OpenGL benchmark. The camera flies
 * through a dense, rotating asteroid belt toward a procedurally textured
 * planet. No shaders, GLU, external textures, models, or font files are used.
 *
 * Workload (default):
 *   - 60 independently spinning asteroids, one draw and one modelview each
 *   - 20 triangles per asteroid (~1,200 asteroid triangles/frame)
 *   - procedural 32 x 16 planet sphere (~1,024 triangles/frame)
 *   - 800 stars
 *
 * The counts are sized so the benchmark runs at an interactive rate on this
 * hardware while still being draw-call heavy: every asteroid is its own draw
 * with its own modelview, which is the case that matters here. Raise them with
 * --quality or --max for a heavier run.
 *   - depth testing, fixed-function lighting, fog, texturing and blending
 *   - thousands of model-view matrix transforms / display-list calls per frame
 *
 * Build:
 *   cc -O2 -Wall -Wextra -std=c99 -o planet_asteroid_gl13_bench \
 *      planet_asteroid_gl13_bench.c -lGL -lX11 -lm
 *
 * Run:
 *   ./planet_asteroid_gl13_bench --quality
 *   ./planet_asteroid_gl13_bench --msaa 8 --mipmap --multitex --dither
 *
 * Use --help for all quality/stress switches.
 *
 * Keys:
 *   Esc / Q  quit early
 */

#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#define NUM_ASTEROIDS       60
#define NUM_STARS           800
#define ASTEROID_VARIANTS   5
#define ASTEROID_TRIS       20
#define PLANET_SLICES       32
#define PLANET_STACKS       16
#define PLANET_TEX_W        256
#define PLANET_TEX_H        128
#define PLANET_DETAIL_W     128
#define PLANET_DETAIL_H      64
#define ASTEROID_CUBE_SIZE    32
#define BENCHMARK_DURATION  10.0

#define PI_F 3.14159265358979323846f
#define DEG_PER_RAD (180.0f / PI_F)

/* GLX_ARB_multisample tokens are not present in some older GLX headers. */
#ifndef GLX_SAMPLE_BUFFERS_ARB
#define GLX_SAMPLE_BUFFERS_ARB 100000
#endif
#ifndef GLX_SAMPLES_ARB
#define GLX_SAMPLES_ARB 100001
#endif

/* OpenGL 1.3 multisample tokens, for older development headers. */
#ifndef GL_MULTISAMPLE
#define GL_MULTISAMPLE 0x809D
#endif
#ifndef GL_SAMPLE_ALPHA_TO_COVERAGE
#define GL_SAMPLE_ALPHA_TO_COVERAGE 0x809E
#endif
#ifndef GL_SAMPLE_COVERAGE
#define GL_SAMPLE_COVERAGE 0x80A0
#endif
#ifndef GL_SAMPLE_BUFFERS
#define GL_SAMPLE_BUFFERS 0x80A8
#endif
#ifndef GL_SAMPLES
#define GL_SAMPLES 0x80A9
#endif
#ifndef GL_TEXTURE0
#define GL_TEXTURE0 0x84C0
#define GL_TEXTURE1 0x84C1
#define GL_MAX_TEXTURE_UNITS 0x84E2
#endif
#ifndef GL_COMBINE
#define GL_COMBINE 0x8570
#define GL_COMBINE_RGB 0x8571
#define GL_SOURCE0_RGB 0x8580
#define GL_SOURCE1_RGB 0x8581
#define GL_OPERAND0_RGB 0x8590
#define GL_OPERAND1_RGB 0x8591
#define GL_PREVIOUS 0x8578
#define GL_ADD_SIGNED 0x8574
#endif

#ifndef GL_TEXTURE_CUBE_MAP
#define GL_TEXTURE_CUBE_MAP 0x8513
#define GL_TEXTURE_BINDING_CUBE_MAP 0x8514
#define GL_TEXTURE_CUBE_MAP_POSITIVE_X 0x8515
#define GL_TEXTURE_CUBE_MAP_NEGATIVE_X 0x8516
#define GL_TEXTURE_CUBE_MAP_POSITIVE_Y 0x8517
#define GL_TEXTURE_CUBE_MAP_NEGATIVE_Y 0x8518
#define GL_TEXTURE_CUBE_MAP_POSITIVE_Z 0x8519
#define GL_TEXTURE_CUBE_MAP_NEGATIVE_Z 0x851A
#define GL_REFLECTION_MAP 0x8512
#define GL_TEXTURE_WRAP_R 0x8072
#endif

#ifndef GL_LIGHT_MODEL_COLOR_CONTROL
#define GL_LIGHT_MODEL_COLOR_CONTROL 0x81F8
#define GL_SINGLE_COLOR 0x81F9
#define GL_SEPARATE_SPECULAR_COLOR 0x81FA
#endif
#ifndef GL_COMPRESSED_RGB
#define GL_COMPRESSED_RGB 0x84ED
#endif

/* World layout. The camera begins on +Z and flies toward -Z. */
#define PLANET_X       0.0f
#define PLANET_Y       0.0f
#define PLANET_Z    (-190.0f)
#define PLANET_RADIUS 30.0f
#define BELT_INNER    55.0f
#define BELT_OUTER   110.0f
#define BELT_HALF_H    9.0f
#define CAMERA_START_Z 28.0f
#define CAMERA_END_Z (-155.0f)

static Display *dpy;
static Window win;
static unsigned W, H;
static int running = 1;

static float anim_time = 0.0f;
static float cam_x = 0.0f, cam_y = 0.0f, cam_z = CAMERA_START_Z;
static float belt_angle = 0.0f;
static float planet_angle = 0.0f;

static GLuint planet_tex = 0;
static GLuint planet_detail_tex = 0;
static GLuint asteroid_cube_tex = 0;
static GLuint sphere_list = 0;
static GLuint asteroid_lists[ASTEROID_VARIANTS];

struct Asteroid {
    float lx, lz;           /* local belt-plane X/Z position around the planet */
    float y;                /* belt thickness */
    float scale;
    float sx, sy, sz;       /* per-object nonuniform scale */
    float spin_speed;
    float spin_phase;
    float axis_x, axis_y, axis_z;
    float shade;
    unsigned char variant;
};

struct Star {
    float x, y, z;
    float b;
};

static struct Asteroid asteroids[NUM_ASTEROIDS];
static struct Star stars[NUM_STARS];
static unsigned rng_state = 0x12345678u;

struct Options {
    int msaa_samples;
    int dither;
    int point_smooth;
    int mipmap;
    int multitex;
    int alpha_to_coverage;
    int local_viewer;
    int separate_specular;
    int nicest;
    int compress_textures;
    int cube_reflect;
    int fog;
    int disable_vsync;
    int positional_light;
    float sample_coverage;
    /*
     * Wall-clock length of the run.  The default is the 10 s flight; a longer
     * value makes the flight LOOP so a profiler can attach to a steady state
     * (perf must never see the load or the first seconds).  The gate uses the
     * default, so its frames are unchanged.
     */
    double seconds;
};

static struct Options opt = {
    0,  /* msaa_samples */
    0,  /* dither */
    0,  /* point_smooth */
    0,  /* mipmap */
    0,  /* multitex */
    0,  /* alpha_to_coverage */
    0,  /* local_viewer */
    0,  /* separate_specular */
    0,  /* nicest */
    0,  /* compress_textures */
    0,  /* cube_reflect */
    1,  /* fog */
    1,  /* disable_vsync */
    0,  /* positional_light */
    1.0f, /* sample_coverage */
    BENCHMARK_DURATION,  /* seconds */
};

static int actual_msaa_samples = 0;
static int max_texture_units = 1;

static void print_usage(const char *argv0)
{
    printf("Usage: %s [options]\n\n", argv0);
    printf("OpenGL 1.3 quality / stress options:\n");
    printf("  --msaa N               Request N samples (0,2,4,8,16); falls back if needed\n");
    printf("  --mipmap               Trilinear mipmapping for procedural planet textures\n");
    printf("  --multitex              2nd procedural planet detail layer via GL 1.3 combine\n");
    printf("  --dither                Enable GL_DITHER\n");
    printf("  --point-smooth          Antialiased star points\n");
    printf("  --alpha-to-coverage     Use MSAA alpha-to-coverage on atmosphere shell\n");
    printf("  --coverage F            GL_SAMPLE_COVERAGE in range 0..1 (default 1)\n");
    printf("  --local-viewer          Enable per-vertex local-viewer lighting\n");
    printf("  --separate-specular     Specular color after texturing\n");
    printf("  --compress-textures     Request core GL 1.3 driver texture compression\n");
    printf("  --cube-reflect          GL 1.3 cube-map reflection texgen on asteroids\n");
    printf("  --nicest                Set applicable fixed-function hints to GL_NICEST\n");
    printf("  --no-fog                Disable distance fog\n");
    printf("  --positional-light      Positional (w=1) light instead of the directional\n");
    printf("                          default -- the form headed for hardware next\n");
    printf("  --vsync                 Do not force swap interval 0\n");
    printf("  --seconds S             Run for S seconds, looping the 10 s flight\n");
    printf("                          (profiling aid; the default flight is unchanged)\n");
    printf("  --quality               Good-looking preset (4x MSAA + all visual features)\n");
    printf("  --max                   Heavier preset (8x MSAA + all visual features)\n");
    printf("  -h, --help              Show this help\n\n");
    printf("Examples:\n");
    printf("  %s --quality\n", argv0);
    printf("  %s --msaa 8 --mipmap --multitex --dither --point-smooth\n", argv0);
}

static int parse_msaa_value(const char *s)
{
    int n = atoi(s);
    if (n == 0 || n == 2 || n == 4 || n == 8 || n == 16)
        return n;
    return -1;
}

static void enable_quality_preset(int samples)
{
    opt.msaa_samples = samples;
    opt.dither = 1;
    opt.point_smooth = 1;
    opt.mipmap = 1;
    opt.multitex = 1;
    opt.alpha_to_coverage = 1;
    opt.local_viewer = 1;
    opt.separate_specular = 1;
    opt.nicest = 1;
}

static int parse_options(int argc, char **argv)
{
    int i;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            print_usage(argv[0]);
            return 0;
        } else if (!strcmp(a, "--quality")) {
            enable_quality_preset(4);
        } else if (!strcmp(a, "--max")) {
            enable_quality_preset(8);
            opt.compress_textures = 1;
            opt.cube_reflect = 1;
        } else if (!strcmp(a, "--msaa")) {
            int n;
            if (++i >= argc || (n = parse_msaa_value(argv[i])) < 0) {
                fprintf(stderr, "--msaa requires one of: 0 2 4 8 16\n");
                return -1;
            }
            opt.msaa_samples = n;
        } else if (!strncmp(a, "--msaa=", 7)) {
            int n = parse_msaa_value(a + 7);
            if (n < 0) {
                fprintf(stderr, "--msaa requires one of: 0 2 4 8 16\n");
                return -1;
            }
            opt.msaa_samples = n;
        } else if (!strcmp(a, "--mipmap")) {
            opt.mipmap = 1;
        } else if (!strcmp(a, "--multitex")) {
            opt.multitex = 1;
        } else if (!strcmp(a, "--dither")) {
            opt.dither = 1;
        } else if (!strcmp(a, "--point-smooth")) {
            opt.point_smooth = 1;
        } else if (!strcmp(a, "--alpha-to-coverage")) {
            opt.alpha_to_coverage = 1;
        } else if (!strcmp(a, "--local-viewer")) {
            opt.local_viewer = 1;
        } else if (!strcmp(a, "--separate-specular")) {
            opt.separate_specular = 1;
        } else if (!strcmp(a, "--compress-textures")) {
            opt.compress_textures = 1;
        } else if (!strcmp(a, "--cube-reflect")) {
            opt.cube_reflect = 1;
        } else if (!strcmp(a, "--nicest")) {
            opt.nicest = 1;
        } else if (!strcmp(a, "--no-fog")) {
            opt.fog = 0;
        } else if (!strcmp(a, "--positional-light")) {
            opt.positional_light = 1;
        } else if (!strcmp(a, "--vsync")) {
            opt.disable_vsync = 0;
        } else if (!strcmp(a, "--seconds")) {
            char *end = NULL;
            double v;
            if (++i >= argc) {
                fprintf(stderr, "--seconds requires a value\n");
                return -1;
            }
            v = strtod(argv[i], &end);
            if (!end || *end || v <= 0.0) {
                fprintf(stderr, "--seconds requires a positive number\n");
                return -1;
            }
            opt.seconds = v;
        } else if (!strcmp(a, "--coverage")) {
            char *end = NULL;
            double v;
            if (++i >= argc) {
                fprintf(stderr, "--coverage requires a value from 0 to 1\n");
                return -1;
            }
            v = strtod(argv[i], &end);
            if (!end || *end != '\0' || v < 0.0 || v > 1.0) {
                fprintf(stderr, "--coverage requires a value from 0 to 1\n");
                return -1;
            }
            opt.sample_coverage = (float)v;
        } else if (!strncmp(a, "--coverage=", 11)) {
            char *end = NULL;
            double v = strtod(a + 11, &end);
            if (!end || *end != '\0' || v < 0.0 || v > 1.0) {
                fprintf(stderr, "--coverage requires a value from 0 to 1\n");
                return -1;
            }
            opt.sample_coverage = (float)v;
        } else {
            fprintf(stderr, "Unknown option: %s\n", a);
            print_usage(argv[0]);
            return -1;
        }
    }
    return 1;
}

static int has_extension(const char *list, const char *ext)
{
    const char *p;
    size_t n;
    if (!list || !ext || !*ext || strchr(ext, ' ')) return 0;
    n = strlen(ext);
    p = list;
    while ((p = strstr(p, ext)) != NULL) {
        if ((p == list || p[-1] == ' ') && (p[n] == '\0' || p[n] == ' '))
            return 1;
        p += n;
    }
    return 0;
}

static XVisualInfo *try_glx_visual(int samples, int depth_bits)
{
    if (samples > 0) {
        int attribs_msaa[] = {
            GLX_RGBA,
            GLX_DOUBLEBUFFER,
            GLX_DEPTH_SIZE, depth_bits,
            GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
            GLX_SAMPLE_BUFFERS_ARB, 1,
            GLX_SAMPLES_ARB, samples,
            None
        };
        return glXChooseVisual(dpy, DefaultScreen(dpy), attribs_msaa);
    }

    {
        int attribs[] = {
            GLX_RGBA,
            GLX_DOUBLEBUFFER,
            GLX_DEPTH_SIZE, depth_bits,
            GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
            None
        };
        return glXChooseVisual(dpy, DefaultScreen(dpy), attribs);
    }
}

static XVisualInfo *choose_glx_visual(int requested_samples, int *selected_samples)
{
    const char *exts = glXQueryExtensionsString(dpy, DefaultScreen(dpy));
    int samples = requested_samples;
    XVisualInfo *vi = NULL;

    *selected_samples = 0;

    if (samples > 0 && !has_extension(exts, "GLX_ARB_multisample")) {
        fprintf(stderr, "[!] GLX_ARB_multisample not available; falling back to no MSAA\n");
        samples = 0;
    }

    while (samples > 0) {
        vi = try_glx_visual(samples, 24);
        if (!vi)
            vi = try_glx_visual(samples, 16);
        if (vi) {
            *selected_samples = samples;
            return vi;
        }
        fprintf(stderr, "[!] %dx MSAA visual unavailable; trying a lower sample count\n", samples);
        if (samples >= 16) samples = 8;
        else if (samples >= 8) samples = 4;
        else if (samples >= 4) samples = 2;
        else samples = 0;
    }

    vi = try_glx_visual(0, 24);
    if (!vi)
        vi = try_glx_visual(0, 16);
    return vi;
}

static double get_time(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec / 1000000.0;
}

static unsigned rng_u32(void)
{
    /* Deterministic LCG so benchmark geometry is identical every run. */
    rng_state = rng_state * 1664525u + 1013904223u;
    return rng_state;
}

static float frand01(void)
{
    return (float)(rng_u32() >> 8) * (1.0f / 16777216.0f);
}

static float frand_range(float a, float b)
{
    return a + (b - a) * frand01();
}

static float clampf(float x, float lo, float hi)
{
    if (x < lo) return lo;
    if (x > hi) return hi;
    return x;
}

static void normalize3(float *x, float *y, float *z)
{
    float d = sqrtf((*x) * (*x) + (*y) * (*y) + (*z) * (*z));
    if (d > 1.0e-8f) {
        *x /= d;
        *y /= d;
        *z /= d;
    }
}

static void face_normal(const float a[3], const float b[3], const float c[3],
                        float *nx, float *ny, float *nz)
{
    float ux = b[0] - a[0];
    float uy = b[1] - a[1];
    float uz = b[2] - a[2];
    float vx = c[0] - a[0];
    float vy = c[1] - a[1];
    float vz = c[2] - a[2];

    *nx = uy * vz - uz * vy;
    *ny = uz * vx - ux * vz;
    *nz = ux * vy - uy * vx;
    normalize3(nx, ny, nz);
}

static void setup_projection(void)
{
    const GLfloat zNear = 0.35f;
    const GLfloat zFar = 520.0f;
    const GLfloat fov = 64.0f;
    GLfloat aspect, fH, fW;

    if (H == 0) H = 1;
    glViewport(0, 0, (GLsizei)W, (GLsizei)H);

    aspect = (GLfloat)W / (GLfloat)H;
    fH = tanf((fov * 0.5f) * (PI_F / 180.0f)) * zNear;
    fW = fH * aspect;

    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glFrustum(-fW, fW, -fH, fH, zNear, zFar);

    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
}

static unsigned char hash_noise(int x, int y)
{
    unsigned v = (unsigned)x * 374761393u + (unsigned)y * 668265263u + 0x9e3779b9u;
    v = (v ^ (v >> 13)) * 1274126177u;
    v ^= v >> 16;
    return (unsigned char)(v & 255u);
}

static void upload_rgb_texture(GLuint tex_id, int w, int h,
                               const unsigned char *base)
{
    unsigned char *level_data = NULL;
    int lw = w, lh = h, level = 0;
    GLint internal_format = opt.compress_textures ? GL_COMPRESSED_RGB : GL_RGB;

    glBindTexture(GL_TEXTURE_2D, tex_id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);

    if (!opt.mipmap) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexImage2D(GL_TEXTURE_2D, 0, internal_format, w, h,
                     0, GL_RGB, GL_UNSIGNED_BYTE, base);
        return;
    }

    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    level_data = (unsigned char *)malloc((size_t)w * (size_t)h * 3u);
    if (!level_data) {
        fprintf(stderr, "Out of memory building mipmaps\n");
        exit(1);
    }
    memcpy(level_data, base, (size_t)w * (size_t)h * 3u);

    for (;;) {
        unsigned char *next;
        int nw, nh, x, y, c;

        glTexImage2D(GL_TEXTURE_2D, level, internal_format, lw, lh,
                     0, GL_RGB, GL_UNSIGNED_BYTE, level_data);
        if (lw == 1 && lh == 1)
            break;

        nw = lw > 1 ? lw / 2 : 1;
        nh = lh > 1 ? lh / 2 : 1;
        next = (unsigned char *)malloc((size_t)nw * (size_t)nh * 3u);
        if (!next) {
            free(level_data);
            fprintf(stderr, "Out of memory building mipmaps\n");
            exit(1);
        }

        for (y = 0; y < nh; y++) {
            for (x = 0; x < nw; x++) {
                int x0 = x * 2;
                int y0 = y * 2;
                int x1 = (x0 + 1 < lw) ? x0 + 1 : x0;
                int y1 = (y0 + 1 < lh) ? y0 + 1 : y0;
                for (c = 0; c < 3; c++) {
                    unsigned sum =
                        level_data[(y0 * lw + x0) * 3 + c] +
                        level_data[(y0 * lw + x1) * 3 + c] +
                        level_data[(y1 * lw + x0) * 3 + c] +
                        level_data[(y1 * lw + x1) * 3 + c];
                    next[(y * nw + x) * 3 + c] = (unsigned char)(sum / 4u);
                }
            }
        }

        free(level_data);
        level_data = next;
        lw = nw;
        lh = nh;
        level++;
    }

    free(level_data);
}

static void create_planet_texture(void)
{
    unsigned char *tex;
    int x, y;

    tex = (unsigned char *)malloc((size_t)PLANET_TEX_W * PLANET_TEX_H * 3u);
    if (!tex) {
        fprintf(stderr, "Out of memory creating planet texture\n");
        exit(1);
    }

    for (y = 0; y < PLANET_TEX_H; y++) {
        float lat = ((float)y / (float)(PLANET_TEX_H - 1) - 0.5f) * PI_F;
        float alat = fabsf(lat) / (0.5f * PI_F);

        for (x = 0; x < PLANET_TEX_W; x++) {
            float lon = ((float)x / (float)PLANET_TEX_W) * 2.0f * PI_F;
            float n, coast, detail;
            int r, g, b;
            unsigned char h = hash_noise(x, y);

            n = 0.42f * sinf(lon * 2.1f + sinf(lat * 3.2f) * 1.6f)
              + 0.28f * sinf(lon * 5.3f - lat * 2.7f)
              + 0.18f * cosf(lon * 9.1f + lat * 6.4f)
              + 0.10f * sinf(lon * 17.0f - lat * 11.0f);
            detail = ((float)h / 255.0f - 0.5f) * 0.12f;
            n += detail;
            coast = 0.18f + alat * 0.16f;

            if (alat > 0.84f) {
                int ice = 205 + (h >> 3);
                r = ice; g = ice + 8; b = ice + 16;
            } else if (n > coast) {
                float elev = clampf((n - coast) * 1.8f, 0.0f, 1.0f);
                r = (int)(42.0f + elev * 90.0f + (float)(h & 15));
                g = (int)(82.0f + elev * 72.0f + (float)((h >> 4) & 15));
                b = (int)(45.0f + elev * 35.0f);
            } else {
                float equ = 1.0f - alat;
                r = (int)(10.0f + equ * 10.0f);
                g = (int)(38.0f + equ * 34.0f + (float)(h & 7));
                b = (int)(74.0f + equ * 78.0f + (float)((h >> 3) & 7));
            }

            tex[(y * PLANET_TEX_W + x) * 3 + 0] = (unsigned char)clampf((float)r, 0.0f, 255.0f);
            tex[(y * PLANET_TEX_W + x) * 3 + 1] = (unsigned char)clampf((float)g, 0.0f, 255.0f);
            tex[(y * PLANET_TEX_W + x) * 3 + 2] = (unsigned char)clampf((float)b, 0.0f, 255.0f);
        }
    }

    glGenTextures(1, &planet_tex);
    upload_rgb_texture(planet_tex, PLANET_TEX_W, PLANET_TEX_H, tex);
    glBindTexture(GL_TEXTURE_2D, 0);
    free(tex);
}

static void create_planet_detail_texture(void)
{
    unsigned char *tex;
    int x, y;

    if (!opt.multitex)
        return;

    tex = (unsigned char *)malloc((size_t)PLANET_DETAIL_W * PLANET_DETAIL_H * 3u);
    if (!tex) {
        fprintf(stderr, "Out of memory creating planet detail texture\n");
        exit(1);
    }

    for (y = 0; y < PLANET_DETAIL_H; y++) {
        for (x = 0; x < PLANET_DETAIL_W; x++) {
            float fx = (float)x / (float)PLANET_DETAIL_W;
            float fy = (float)y / (float)PLANET_DETAIL_H;
            float waves = 0.5f
                + 0.18f * sinf(fx * 31.0f + fy * 8.0f)
                + 0.12f * cosf(fx * 57.0f - fy * 19.0f)
                + 0.10f * sinf(fx * 93.0f + fy * 41.0f);
            float noise = ((float)hash_noise(x * 3 + 17, y * 5 + 29) / 255.0f - 0.5f) * 0.18f;
            int v = (int)(clampf(waves + noise, 0.0f, 1.0f) * 255.0f);
            tex[(y * PLANET_DETAIL_W + x) * 3 + 0] = (unsigned char)v;
            tex[(y * PLANET_DETAIL_W + x) * 3 + 1] = (unsigned char)v;
            tex[(y * PLANET_DETAIL_W + x) * 3 + 2] = (unsigned char)v;
        }
    }

    glGenTextures(1, &planet_detail_tex);
    upload_rgb_texture(planet_detail_tex, PLANET_DETAIL_W, PLANET_DETAIL_H, tex);
    glBindTexture(GL_TEXTURE_2D, 0);
    free(tex);
}

static void create_asteroid_cubemap(void)
{
    static const GLenum targets[6] = {
        GL_TEXTURE_CUBE_MAP_POSITIVE_X, GL_TEXTURE_CUBE_MAP_NEGATIVE_X,
        GL_TEXTURE_CUBE_MAP_POSITIVE_Y, GL_TEXTURE_CUBE_MAP_NEGATIVE_Y,
        GL_TEXTURE_CUBE_MAP_POSITIVE_Z, GL_TEXTURE_CUBE_MAP_NEGATIVE_Z
    };
    unsigned char *face;
    GLint internal_format = opt.compress_textures ? GL_COMPRESSED_RGB : GL_RGB;
    int f, x, y;

    if (!opt.cube_reflect)
        return;

    face = (unsigned char *)malloc((size_t)ASTEROID_CUBE_SIZE * ASTEROID_CUBE_SIZE * 3u);
    if (!face) {
        fprintf(stderr, "Out of memory creating asteroid cube map\n");
        exit(1);
    }

    glGenTextures(1, &asteroid_cube_tex);
    glBindTexture(GL_TEXTURE_CUBE_MAP, asteroid_cube_tex);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP);
    glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP);

    for (f = 0; f < 6; f++) {
        for (y = 0; y < ASTEROID_CUBE_SIZE; y++) {
            for (x = 0; x < ASTEROID_CUBE_SIZE; x++) {
                unsigned char h = hash_noise(x + f * 31, y + f * 47);
                float fx = ((float)x + 0.5f) / (float)ASTEROID_CUBE_SIZE - 0.5f;
                float fy = ((float)y + 0.5f) / (float)ASTEROID_CUBE_SIZE - 0.5f;
                float radial = clampf(1.0f - (fx * fx + fy * fy) * 1.4f, 0.0f, 1.0f);
                int base = 122 + f * 7 + (int)(radial * 48.0f) + (int)(h & 15u);
                int i = (y * ASTEROID_CUBE_SIZE + x) * 3;
                face[i + 0] = (unsigned char)clampf((float)(base + 18), 0.0f, 255.0f);
                face[i + 1] = (unsigned char)clampf((float)(base + 10), 0.0f, 255.0f);
                face[i + 2] = (unsigned char)clampf((float)(base + 2), 0.0f, 255.0f);
            }
        }
        glTexImage2D(targets[f], 0, internal_format,
                     ASTEROID_CUBE_SIZE, ASTEROID_CUBE_SIZE, 0,
                     GL_RGB, GL_UNSIGNED_BYTE, face);
    }

    glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
    free(face);
}

static void build_sphere_list(void)
{
    int stack, slice;

    sphere_list = glGenLists(1);
    if (!sphere_list) {
        fprintf(stderr, "glGenLists failed for sphere\n");
        exit(1);
    }

    glNewList(sphere_list, GL_COMPILE);
    for (stack = 0; stack < PLANET_STACKS; stack++) {
        float v0 = (float)stack / (float)PLANET_STACKS;
        float v1 = (float)(stack + 1) / (float)PLANET_STACKS;
        float lat0 = -0.5f * PI_F + v0 * PI_F;
        float lat1 = -0.5f * PI_F + v1 * PI_F;
        float y0 = sinf(lat0), r0 = cosf(lat0);
        float y1 = sinf(lat1), r1 = cosf(lat1);

        glBegin(GL_QUAD_STRIP);
        for (slice = 0; slice <= PLANET_SLICES; slice++) {
            float u = (float)slice / (float)PLANET_SLICES;
            float lon = u * 2.0f * PI_F;
            float c = cosf(lon), s = sinf(lon);
            float x0 = r0 * c, z0 = r0 * s;
            float x1 = r1 * c, z1 = r1 * s;

            glNormal3f(x0, y0, z0);
            glMultiTexCoord2f(GL_TEXTURE0, u, v0);
            if (max_texture_units >= 2)
                glMultiTexCoord2f(GL_TEXTURE1, u, v0);
            glVertex3f(x0, y0, z0);

            glNormal3f(x1, y1, z1);
            glMultiTexCoord2f(GL_TEXTURE0, u, v1);
            if (max_texture_units >= 2)
                glMultiTexCoord2f(GL_TEXTURE1, u, v1);
            glVertex3f(x1, y1, z1);
        }
        glEnd();
    }
    glEndList();
}

static float variant_factor(int variant, int vertex)
{
    unsigned v = (unsigned)(variant + 1) * 0x9e3779b9u ^ (unsigned)(vertex + 7) * 0x85ebca6bu;
    v ^= v >> 15;
    v *= 0xc2b2ae35u;
    v ^= v >> 16;
    return 0.78f + (float)(v & 1023u) * (0.42f / 1023.0f);
}

static void build_asteroid_lists(void)
{
    static const float raw[12][3] = {
        {-1,  1.618034f, 0}, { 1,  1.618034f, 0},
        {-1, -1.618034f, 0}, { 1, -1.618034f, 0},
        {0, -1,  1.618034f}, {0,  1,  1.618034f},
        {0, -1, -1.618034f}, {0,  1, -1.618034f},
        { 1.618034f, 0, -1}, { 1.618034f, 0,  1},
        {-1.618034f, 0, -1}, {-1.618034f, 0,  1}
    };
    static const unsigned char faces[20][3] = {
        {0,11,5}, {0,5,1}, {0,1,7}, {0,7,10}, {0,10,11},
        {1,5,9}, {5,11,4}, {11,10,2}, {10,7,6}, {7,1,8},
        {3,9,4}, {3,4,2}, {3,2,6}, {3,6,8}, {3,8,9},
        {4,9,5}, {2,4,11}, {6,2,10}, {8,6,7}, {9,8,1}
    };
    int variant, i, f;

    for (variant = 0; variant < ASTEROID_VARIANTS; variant++) {
        float vtx[12][3];
        float ax = 0.88f + 0.05f * (float)((variant * 3 + 1) % 5);
        float ay = 0.82f + 0.06f * (float)((variant * 5 + 2) % 4);
        float az = 0.91f + 0.04f * (float)((variant * 7 + 3) % 6);

        for (i = 0; i < 12; i++) {
            float x = raw[i][0], y = raw[i][1], z = raw[i][2];
            float k = variant_factor(variant, i);
            normalize3(&x, &y, &z);
            vtx[i][0] = x * k * ax;
            vtx[i][1] = y * k * ay;
            vtx[i][2] = z * k * az;
        }

        asteroid_lists[variant] = glGenLists(1);
        if (!asteroid_lists[variant]) {
            fprintf(stderr, "glGenLists failed for asteroid variant %d\n", variant);
            exit(1);
        }

        glNewList(asteroid_lists[variant], GL_COMPILE);
        glBegin(GL_TRIANGLES);
        for (f = 0; f < 20; f++) {
            const float *a = vtx[faces[f][0]];
            const float *b = vtx[faces[f][1]];
            const float *c = vtx[faces[f][2]];
            float nx, ny, nz;
            face_normal(a, b, c, &nx, &ny, &nz);
            glNormal3f(nx, ny, nz);
            glVertex3fv(a);
            glVertex3fv(b);
            glVertex3fv(c);
        }
        glEnd();
        glEndList();
    }
}

static void init_scene(void)
{
    int i;
    rng_state = 0x5eed1234u;

    for (i = 0; i < NUM_ASTEROIDS; i++) {
        float u = frand01();
        float radius;
        float a;
        float thick;
        float base_scale;

        /* sqrt distribution gives roughly uniform surface density across annulus. */
        radius = sqrtf(BELT_INNER * BELT_INNER +
                       u * (BELT_OUTER * BELT_OUTER - BELT_INNER * BELT_INNER));
        a = frand_range(0.0f, 2.0f * PI_F);

        /* Three uniforms approximate a center-heavy bell-shaped belt thickness. */
        thick = (frand01() + frand01() + frand01() - 1.5f) * (BELT_HALF_H * 0.88f);

        asteroids[i].lx = cosf(a) * radius;
        asteroids[i].lz = sinf(a) * radius;
        asteroids[i].y = thick;

        base_scale = frand_range(0.55f, 1.65f);
        if ((rng_u32() % 97u) == 0u)
            base_scale *= frand_range(1.7f, 2.6f); /* occasional large close-pass rock */

        asteroids[i].scale = base_scale;
        asteroids[i].sx = frand_range(0.72f, 1.28f);
        asteroids[i].sy = frand_range(0.72f, 1.28f);
        asteroids[i].sz = frand_range(0.72f, 1.28f);
        asteroids[i].spin_speed = frand_range(-95.0f, 95.0f);
        asteroids[i].spin_phase = frand_range(0.0f, 360.0f);
        asteroids[i].axis_x = frand_range(-1.0f, 1.0f);
        asteroids[i].axis_y = frand_range(-1.0f, 1.0f);
        asteroids[i].axis_z = frand_range(-1.0f, 1.0f);
        normalize3(&asteroids[i].axis_x, &asteroids[i].axis_y, &asteroids[i].axis_z);
        asteroids[i].shade = frand_range(0.45f, 0.82f);
        asteroids[i].variant = (unsigned char)(rng_u32() % ASTEROID_VARIANTS);
    }

    /* Static star field surrounding the flight corridor. */
    for (i = 0; i < NUM_STARS; i++) {
        stars[i].x = frand_range(-230.0f, 230.0f);
        stars[i].y = frand_range(-125.0f, 125.0f);
        stars[i].z = frand_range(-430.0f, 30.0f);
        stars[i].b = frand_range(0.35f, 1.0f);
    }
}

static float flight_ease(float p)
{
    /* Fast approach into the belt, slower dramatic arrival at the planet. */
    p = clampf(p, 0.0f, 1.0f);
    return 1.0f - powf(1.0f - p, 1.38f);
}

static void update_scene(float elapsed)
{
    float p, q;

    /* Use small wall-clock elapsed time, never Unix epoch time cast to float.
     * This keeps motion smooth and guarantees the full flight even on slow GPUs. */
    anim_time = clampf(elapsed, 0.0f, (float)BENCHMARK_DURATION);

    p = anim_time / (float)BENCHMARK_DURATION;
    q = flight_ease(p);

    cam_z = CAMERA_START_Z + (CAMERA_END_Z - CAMERA_START_Z) * q;

    /* Gentle weaving makes nearby asteroids sweep past both sides of the camera. */
    cam_x = sinf(anim_time * 0.72f) * 3.6f + sinf(anim_time * 0.19f) * 1.8f;
    cam_y = sinf(anim_time * 0.47f + 0.6f) * 1.5f;

    /* The entire belt visibly rotates while the rocks also spin individually. */
    belt_angle = anim_time * 13.5f;
    planet_angle = anim_time * 7.0f;
}

static void apply_camera(void)
{
    float dx = PLANET_X - cam_x;
    float dy = PLANET_Y - cam_y;
    float dz = PLANET_Z - cam_z;
    float horiz = sqrtf(dx * dx + dz * dz);
    float yaw = atan2f(dx, -dz) * DEG_PER_RAD;
    float pitch = -atan2f(dy, horiz) * DEG_PER_RAD;

    /* Add small cinematic look-around and roll while still tracking the planet. */
    yaw += sinf(anim_time * 0.58f) * 3.8f;
    pitch += sinf(anim_time * 0.31f) * 1.5f;

    glRotatef(sinf(anim_time * 0.41f) * 1.1f, 0.0f, 0.0f, 1.0f);
    glRotatef(pitch, 1.0f, 0.0f, 0.0f);
    glRotatef(yaw, 0.0f, 1.0f, 0.0f);
    glTranslatef(-cam_x, -cam_y, -cam_z);
}

static void draw_stars(void)
{
    int i;

    glDisable(GL_LIGHTING);
    if (max_texture_units >= 2) {
        glActiveTexture(GL_TEXTURE1);
        glDisable(GL_TEXTURE_2D);
    }
    glActiveTexture(GL_TEXTURE0);
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_TEXTURE_CUBE_MAP);
    glDisable(GL_FOG);
    glDepthMask(GL_FALSE);
    glPointSize(1.35f);

    if (opt.point_smooth) {
        glEnable(GL_POINT_SMOOTH);
        glHint(GL_POINT_SMOOTH_HINT, opt.nicest ? GL_NICEST : GL_DONT_CARE);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    }

    glBegin(GL_POINTS);
    for (i = 0; i < NUM_STARS; i++) {
        float b = stars[i].b;
        glColor4f(b * 0.82f, b * 0.90f, b, b);
        glVertex3f(stars[i].x, stars[i].y, stars[i].z);
    }
    glEnd();

    if (opt.point_smooth) {
        glDisable(GL_BLEND);
        glDisable(GL_POINT_SMOOTH);
    }
    glDepthMask(GL_TRUE);
}

static void draw_planet(void)
{
    GLfloat specular[4] = {0.22f, 0.22f, 0.22f, 1.0f};
    GLfloat shininess = 18.0f;

    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glEnable(GL_LIGHTING);
    glEnable(GL_LIGHT0);
    glEnable(GL_NORMALIZE);
    glDisable(GL_BLEND);
    if (opt.fog) glEnable(GL_FOG); else glDisable(GL_FOG);

    glActiveTexture(GL_TEXTURE0);
    glDisable(GL_TEXTURE_CUBE_MAP);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, planet_tex);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);

    if (opt.multitex) {
        glActiveTexture(GL_TEXTURE1);
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, planet_detail_tex);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
        glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_ADD_SIGNED);
        glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, GL_PREVIOUS);
        glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB, GL_SRC_COLOR);
        glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, GL_TEXTURE);
        glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_RGB, GL_SRC_COLOR);

        /* Slowly scroll the second texture unit independently. */
        glMatrixMode(GL_TEXTURE);
        glPushMatrix();
        glLoadIdentity();
        glTranslatef(anim_time * 0.008f, 0.0f, 0.0f);
        glMatrixMode(GL_MODELVIEW);
        glActiveTexture(GL_TEXTURE0);
    }

    glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, specular);
    glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, shininess);
    glColor3f(1.0f, 1.0f, 1.0f);

    glPushMatrix();
    glTranslatef(PLANET_X, PLANET_Y, PLANET_Z);
    glRotatef(-12.0f, 0.0f, 0.0f, 1.0f);
    glRotatef(planet_angle, 0.0f, 1.0f, 0.0f);
    glScalef(PLANET_RADIUS, PLANET_RADIUS, PLANET_RADIUS);
    glCallList(sphere_list);
    glPopMatrix();

    if (opt.multitex) {
        glActiveTexture(GL_TEXTURE1);
        glMatrixMode(GL_TEXTURE);
        glPopMatrix();
        glMatrixMode(GL_MODELVIEW);
        glBindTexture(GL_TEXTURE_2D, 0);
        glDisable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    }
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glDisable(GL_TEXTURE_2D);

    /* Thin additive atmosphere shell. Alpha-to-coverage is applied only here. */
    glDisable(GL_LIGHTING);
    glDisable(GL_FOG);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE);
    glDepthMask(GL_FALSE);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_FRONT);
    if (opt.alpha_to_coverage && actual_msaa_samples > 0)
        glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
    glColor4f(0.12f, 0.32f, 0.75f,
              (opt.alpha_to_coverage && actual_msaa_samples > 0) ? 0.20f : 0.10f);

    glPushMatrix();
    glTranslatef(PLANET_X, PLANET_Y, PLANET_Z);
    glScalef(PLANET_RADIUS * 1.035f,
             PLANET_RADIUS * 1.035f,
             PLANET_RADIUS * 1.035f);
    glCallList(sphere_list);
    glPopMatrix();

    if (opt.alpha_to_coverage && actual_msaa_samples > 0)
        glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
    glCullFace(GL_BACK);
    glDisable(GL_BLEND);
    glDepthMask(GL_TRUE);
}

static void draw_asteroids(void)
{
    int i;
    float a = belt_angle * (PI_F / 180.0f);
    float cb = cosf(a), sb = sinf(a);
    GLfloat no_specular[4] = {0.02f, 0.02f, 0.02f, 1.0f};

    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glEnable(GL_LIGHTING);
    glEnable(GL_LIGHT0);
    glEnable(GL_NORMALIZE);
    glEnable(GL_COLOR_MATERIAL);
    glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
    glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, no_specular);
    glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 2.0f);
    if (max_texture_units >= 2) {
        glActiveTexture(GL_TEXTURE1);
        glDisable(GL_TEXTURE_2D);
    }
    glActiveTexture(GL_TEXTURE0);
    glDisable(GL_TEXTURE_2D);
    if (opt.cube_reflect) {
        glEnable(GL_TEXTURE_CUBE_MAP);
        glBindTexture(GL_TEXTURE_CUBE_MAP, asteroid_cube_tex);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glTexGeni(GL_S, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
        glTexGeni(GL_T, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
        glTexGeni(GL_R, GL_TEXTURE_GEN_MODE, GL_REFLECTION_MAP);
        glEnable(GL_TEXTURE_GEN_S);
        glEnable(GL_TEXTURE_GEN_T);
        glEnable(GL_TEXTURE_GEN_R);
    } else {
        glDisable(GL_TEXTURE_CUBE_MAP);
    }
    glDisable(GL_BLEND);
    if (opt.fog) glEnable(GL_FOG); else glDisable(GL_FOG);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);

    for (i = 0; i < NUM_ASTEROIDS; i++) {
        const struct Asteroid *as = &asteroids[i];
        float rx = as->lx * cb + as->lz * sb;
        float rz = -as->lx * sb + as->lz * cb;
        float x = PLANET_X + rx;
        float y = PLANET_Y + as->y;
        float z = PLANET_Z + rz;
        float s = as->scale;
        float shade = as->shade;

        /* Warm-gray rock, with slight per-rock variation. */
        glColor3f(shade * 0.92f, shade * 0.79f, shade * 0.63f);

        glPushMatrix();
        glTranslatef(x, y, z);
        glRotatef(as->spin_phase + anim_time * as->spin_speed,
                  as->axis_x, as->axis_y, as->axis_z);
        glRotatef((float)(i % 360), 0.31f, 0.73f, 0.22f);
        glScalef(s * as->sx, s * as->sy, s * as->sz);
        glCallList(asteroid_lists[as->variant]);
        glPopMatrix();
    }

    if (opt.cube_reflect) {
        glDisable(GL_TEXTURE_GEN_S);
        glDisable(GL_TEXTURE_GEN_T);
        glDisable(GL_TEXTURE_GEN_R);
        glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
        glDisable(GL_TEXTURE_CUBE_MAP);
    }
    glDisable(GL_COLOR_MATERIAL);
}

static void draw_scene(void)
{
    /*
     * DIRECTIONAL by default (w = 0): a positional light is the one lighting
     * form this hardware's single-light routine cannot take, so w = 1 turned
     * the whole scene into a software-lighting benchmark.  The direction is
     * the old lamp position's bearing, so the look barely changes.
     * --positional-light restores the old scene as an opt-in arm, ready for
     * the planned hardware positional-light work.
     */
    GLfloat light_pos[4] = {-90.0f, 85.0f, 45.0f, 0.0f};
    GLfloat light_amb[4] = {0.08f, 0.08f, 0.10f, 1.0f};
    GLfloat light_diff[4] = {1.00f, 0.94f, 0.82f, 1.0f};

    if (opt.positional_light)
        light_pos[3] = 1.0f;

    glClearColor(0.002f, 0.003f, 0.008f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    apply_camera();

    /* In world space either way: transformed by the active camera matrix. */
    glLightfv(GL_LIGHT0, GL_POSITION, light_pos);
    glLightfv(GL_LIGHT0, GL_AMBIENT, light_amb);
    glLightfv(GL_LIGHT0, GL_DIFFUSE, light_diff);

    draw_stars();

    /* Draw planet first; depth testing correctly hides far-side asteroids later. */
    draw_planet();
    draw_asteroids();

    glDisable(GL_CULL_FACE);
    glDisable(GL_LIGHTING);
    glDisable(GL_FOG);
    glDepthMask(GL_TRUE);
}

static void print_gl_error(const char *where)
{
    GLenum e;
    int n = 0;
    while ((e = glGetError()) != GL_NO_ERROR && n < 16) {
        fprintf(stderr, "OpenGL error 0x%04x at %s\n", (unsigned)e, where);
        n++;
    }
}

int main(int argc, char **argv)
{
    XVisualInfo *vi;
    GLXContext ctx;
    XSetWindowAttributes swa;
    XEvent xev;
    const char *renderer;
    const char *version;
    double bench_start, report_start, current_time;
    int frames = 0;
    unsigned long total_frames = 0;
    int i;
    int parse_result;

    parse_result = parse_options(argc, argv);
    if (parse_result <= 0)
        return parse_result < 0 ? 1 : 0;

    dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "Cannot open X display\n");
        return 1;
    }

    W = (unsigned)DisplayWidth(dpy, DefaultScreen(dpy));
    H = (unsigned)DisplayHeight(dpy, DefaultScreen(dpy));

    vi = choose_glx_visual(opt.msaa_samples, &actual_msaa_samples);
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

    XStoreName(dpy, win, "Planet + Asteroid Belt - OpenGL 1.3 Feature Benchmark");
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

    {
        GLint sb = 0, smp = 0, units = 1;
        glGetIntegerv(GL_SAMPLE_BUFFERS, &sb);
        glGetIntegerv(GL_SAMPLES, &smp);
        glGetIntegerv(GL_MAX_TEXTURE_UNITS, &units);
        if (sb > 0 && smp > 0) actual_msaa_samples = smp;
        else actual_msaa_samples = 0;
        max_texture_units = units > 0 ? units : 1;
        if (opt.multitex && max_texture_units < 2) {
            fprintf(stderr, "[!] Only %d texture unit available; disabling --multitex\n", max_texture_units);
            opt.multitex = 0;
        }
    }

    printf("GL_RENDERER : %s\n", renderer ? renderer : "(null)");
    printf("GL_VERSION  : %s\n", version ? version : "(null)");
    printf("Resolution  : %ux%u\n", W, H);
    printf("Asteroids   : %d x %d triangles = ~%d triangles/frame\n",
           NUM_ASTEROIDS, ASTEROID_TRIS, NUM_ASTEROIDS * ASTEROID_TRIS);
    printf("Planet      : %d x %d sphere (~%d triangles/frame)\n",
           PLANET_SLICES, PLANET_STACKS,
           PLANET_SLICES * PLANET_STACKS * 2);
    printf("Stars       : %d points\n", NUM_STARS);
    printf("Flight      : through rotating belt toward planet\n");
    printf("Benchmark   : %.0f seconds\n", opt.seconds);
    printf("MSAA        : requested %dx, active %dx\n", opt.msaa_samples, actual_msaa_samples);
    printf("Texture units: %d (multitex %s)\n", max_texture_units, opt.multitex ? "ON" : "OFF");
    printf("Mipmaps     : %s%s\n", opt.mipmap ? "trilinear" : "OFF",
           opt.compress_textures ? " + compressed" : "");
    printf("Cube reflect: %s (fixed-function reflection texgen)\n",
           opt.cube_reflect ? "ON" : "OFF");
    printf("Dither      : %s | point AA: %s | alpha-to-coverage: %s\n",
           opt.dither ? "ON" : "OFF", opt.point_smooth ? "ON" : "OFF",
           (opt.alpha_to_coverage && actual_msaa_samples > 0) ? "ON" : "OFF");
    printf("Lighting    : %s light | local viewer %s | separate specular %s\n",
           opt.positional_light ? "POSITIONAL" : "directional",
           opt.local_viewer ? "ON" : "OFF", opt.separate_specular ? "ON" : "OFF");
    printf("Fog         : %s | hints: %s | sample coverage: %.2f\n\n",
           opt.fog ? "ON" : "OFF", opt.nicest ? "NICEST" : "default",
           opt.sample_coverage);

    /* Explicit OpenGL 1.x fixed-function state. */
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glDepthMask(GL_TRUE);
    glShadeModel(GL_FLAT);
    glEnable(GL_NORMALIZE);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    glFrontFace(GL_CCW);
    if (opt.dither) glEnable(GL_DITHER); else glDisable(GL_DITHER);

    glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, opt.local_viewer ? GL_TRUE : GL_FALSE);
    glLightModeli(GL_LIGHT_MODEL_COLOR_CONTROL,
                  opt.separate_specular ? GL_SEPARATE_SPECULAR_COLOR : GL_SINGLE_COLOR);

    glHint(GL_PERSPECTIVE_CORRECTION_HINT, opt.nicest ? GL_NICEST : GL_DONT_CARE);
    glHint(GL_FOG_HINT, opt.nicest ? GL_NICEST : GL_DONT_CARE);
    glHint(GL_POINT_SMOOTH_HINT, opt.nicest ? GL_NICEST : GL_DONT_CARE);
    glHint(GL_LINE_SMOOTH_HINT, opt.nicest ? GL_NICEST : GL_DONT_CARE);
    glHint(GL_POLYGON_SMOOTH_HINT, opt.nicest ? GL_NICEST : GL_DONT_CARE);

    if (actual_msaa_samples > 0) {
        glEnable(GL_MULTISAMPLE);
        if (opt.sample_coverage < 0.9999f) {
            glEnable(GL_SAMPLE_COVERAGE);
            glSampleCoverage(opt.sample_coverage, GL_FALSE);
        } else {
            glDisable(GL_SAMPLE_COVERAGE);
        }
    } else {
        glDisable(GL_MULTISAMPLE);
        glDisable(GL_SAMPLE_COVERAGE);
    }

    setup_projection();

    if (opt.fog) glEnable(GL_FOG); else glDisable(GL_FOG);
    glFogi(GL_FOG_MODE, GL_LINEAR);
    {
        GLfloat fog_color[4] = {0.002f, 0.003f, 0.008f, 1.0f};
        glFogfv(GL_FOG_COLOR, fog_color);
    }
    glFogf(GL_FOG_START, 235.0f);
    glFogf(GL_FOG_END, 445.0f);

    create_planet_texture();
    create_planet_detail_texture();
    create_asteroid_cubemap();
    build_sphere_list();
    build_asteroid_lists();
    init_scene();
    print_gl_error("initialization");

    /* Disable VSync where GLX_EXT_swap_control is available unless --vsync was requested. */
    if (opt.disable_vsync) {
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
    report_start = bench_start;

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
        if (current_time - bench_start >= opt.seconds)
            break;

        {
            /* Beyond the flight's own length the flight repeats (--seconds). */
            double t = current_time - bench_start;
            if (opt.seconds > BENCHMARK_DURATION)
                t = fmod(t, BENCHMARK_DURATION);
            update_scene((float)t);
        }
        draw_scene();
        glXSwapBuffers(dpy, win);

        frames++;
        total_frames++;

        if (current_time - report_start >= 1.0) {
            float dist_to_planet = PLANET_Z - cam_z;
            if (dist_to_planet < 0.0f) dist_to_planet = -dist_to_planet;
            printf("FPS: %-5d  camera Z: %7.1f  planet distance: %6.1f\n",
                   frames, cam_z, dist_to_planet);
            frames = 0;
            report_start = current_time;
        }

    }

    {
        double total_elapsed;

        /*
         * glXSwapBuffers is asynchronous, so without this the average counts
         * frames the GPU has not finished and reports a rate the hardware
         * never achieved. Drain first, then stop the clock.
         */
        glFinish();
        total_elapsed = get_time() - bench_start;
        double fps = total_elapsed > 0.0 ? (double)total_frames / total_elapsed : 0.0;
        double million_tris = fps *
            (double)(NUM_ASTEROIDS * ASTEROID_TRIS +
                     PLANET_SLICES * PLANET_STACKS * 2) / 1000000.0;

        printf("\n========================================================\n");
        printf("Planet + Asteroid Belt benchmark complete\n");
        printf("Elapsed time        : %.2f seconds\n", total_elapsed);
        printf("Total frames        : %lu\n", total_frames);
        printf("Average FPS         : %.2f\n", fps);
        printf("Approx geometry rate: %.2f million triangles/sec\n", million_tris);
        printf("========================================================\n");
    }

    print_gl_error("shutdown");

    if (planet_tex)
        glDeleteTextures(1, &planet_tex);
    if (planet_detail_tex)
        glDeleteTextures(1, &planet_detail_tex);
    if (asteroid_cube_tex)
        glDeleteTextures(1, &asteroid_cube_tex);
    if (sphere_list)
        glDeleteLists(sphere_list, 1);
    for (i = 0; i < ASTEROID_VARIANTS; i++) {
        if (asteroid_lists[i])
            glDeleteLists(asteroid_lists[i], 1);
    }

    glXMakeCurrent(dpy, None, NULL);
    glXDestroyContext(dpy, ctx);
    XDestroyWindow(dpy, win);
    XFree(vi);
    XCloseDisplay(dpy);

    return 0;
}
