// SPDX-License-Identifier: MIT
/*
 * Planet + Rotating Asteroid Belt - OpenGL 1.3 / GLX Benchmark
 *
 * A self-contained Linux fixed-function OpenGL benchmark. The camera flies
 * through a dense, rotating asteroid belt toward a procedurally textured
 * planet. No shaders, GLU, external textures, models, or font files are used.
 *
 * Workload (default):
 *   - 6,000 independently spinning asteroids
 *   - 20 triangles per asteroid (~120,000 asteroid triangles/frame)
 *   - procedural 64 x 32 planet sphere (~4,096 triangles/frame)
 *   - 1,800 stars
 *   - depth testing, fixed-function lighting, fog, texturing and blending
 *   - thousands of model-view matrix transforms / display-list calls per frame
 *
 * Build:
 *   cc -O2 -Wall -Wextra -std=c99 -o planet_asteroid_belt_bench \
 *      planet_asteroid_belt_bench.c -lGL -lX11 -lm
 *
 * Run:
 *   ./planet_asteroid_belt_bench
 *
 * Keys:
 *   Esc / Q  quit early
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

#define NUM_ASTEROIDS       600
#define NUM_STARS           1800
#define ASTEROID_VARIANTS   5
#define ASTEROID_TRIS       20
#define PLANET_SLICES       64
#define PLANET_STACKS       32
#define PLANET_TEX_W        256
#define PLANET_TEX_H        128
#define BENCHMARK_DURATION  10.0

#define PI_F 3.14159265358979323846f
#define DEG_PER_RAD (180.0f / PI_F)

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

            /* Several cheap waves produce deterministic continent-like masses. */
            n = 0.42f * sinf(lon * 2.1f + sinf(lat * 3.2f) * 1.6f)
              + 0.28f * sinf(lon * 5.3f - lat * 2.7f)
              + 0.18f * cosf(lon * 9.1f + lat * 6.4f)
              + 0.10f * sinf(lon * 17.0f - lat * 11.0f);
            detail = ((float)h / 255.0f - 0.5f) * 0.12f;
            n += detail;
            coast = 0.18f + alat * 0.16f;

            if (alat > 0.84f) {
                /* Ice caps. */
                int ice = 205 + (h >> 3);
                r = ice;
                g = ice + 8;
                b = ice + 16;
            } else if (n > coast) {
                /* Land: dark forest to dry highlands. */
                float elev = clampf((n - coast) * 1.8f, 0.0f, 1.0f);
                r = (int)(42.0f + elev * 90.0f + (float)(h & 15));
                g = (int)(82.0f + elev * 72.0f + (float)((h >> 4) & 15));
                b = (int)(45.0f + elev * 35.0f);
            } else {
                /* Ocean, slightly lighter toward the equator. */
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
    glBindTexture(GL_TEXTURE_2D, planet_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, PLANET_TEX_W, PLANET_TEX_H,
                 0, GL_RGB, GL_UNSIGNED_BYTE, tex);
    glBindTexture(GL_TEXTURE_2D, 0);

    free(tex);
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
            glTexCoord2f(u, v0);
            glVertex3f(x0, y0, z0);

            glNormal3f(x1, y1, z1);
            glTexCoord2f(u, v1);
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
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_FOG);
    glDepthMask(GL_FALSE);
    glPointSize(1.35f);

    glBegin(GL_POINTS);
    for (i = 0; i < NUM_STARS; i++) {
        float b = stars[i].b;
        glColor3f(b * 0.82f, b * 0.90f, b);
        glVertex3f(stars[i].x, stars[i].y, stars[i].z);
    }
    glEnd();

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
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, planet_tex);
    glDisable(GL_BLEND);
    glEnable(GL_FOG);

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

    glBindTexture(GL_TEXTURE_2D, 0);
    glDisable(GL_TEXTURE_2D);

    /* Thin additive atmosphere shell, rendered back-face only for a limb glow. */
    glDisable(GL_LIGHTING);
    glDisable(GL_FOG);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE);
    glDepthMask(GL_FALSE);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_FRONT);
    glColor4f(0.12f, 0.32f, 0.75f, 0.10f);

    glPushMatrix();
    glTranslatef(PLANET_X, PLANET_Y, PLANET_Z);
    glScalef(PLANET_RADIUS * 1.035f,
             PLANET_RADIUS * 1.035f,
             PLANET_RADIUS * 1.035f);
    glCallList(sphere_list);
    glPopMatrix();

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
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_BLEND);
    glEnable(GL_FOG);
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

    glDisable(GL_COLOR_MATERIAL);
}

static void draw_scene(void)
{
    GLfloat light_pos[4] = {-90.0f, 85.0f, 45.0f, 1.0f};
    GLfloat light_amb[4] = {0.08f, 0.08f, 0.10f, 1.0f};
    GLfloat light_diff[4] = {1.00f, 0.94f, 0.82f, 1.0f};

    glClearColor(0.002f, 0.003f, 0.008f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    apply_camera();

    /* Positional light in world space: transformed by the active camera matrix. */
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

    XStoreName(dpy, win, "Planet + Rotating Asteroid Belt - OpenGL 1.3 Benchmark");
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
    printf("Benchmark   : %.0f seconds\n\n", BENCHMARK_DURATION);

    /* Explicit OpenGL 1.x fixed-function state. */
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glDepthMask(GL_TRUE);
    glShadeModel(GL_FLAT);
    glEnable(GL_NORMALIZE);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    glFrontFace(GL_CCW);
    glDisable(GL_DITHER); /* more reproducible benchmark workload */
    glHint(GL_PERSPECTIVE_CORRECTION_HINT, GL_NICEST);

    setup_projection();

    glEnable(GL_FOG);
    glFogi(GL_FOG_MODE, GL_LINEAR);
    {
        GLfloat fog_color[4] = {0.002f, 0.003f, 0.008f, 1.0f};
        glFogfv(GL_FOG_COLOR, fog_color);
    }
    glFogf(GL_FOG_START, 235.0f);
    glFogf(GL_FOG_END, 445.0f);

    create_planet_texture();
    build_sphere_list();
    build_asteroid_lists();
    init_scene();
    print_gl_error("initialization");

    /* Disable VSync where GLX_EXT_swap_control is available. */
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
        if (current_time - bench_start >= BENCHMARK_DURATION)
            break;

        update_scene((float)(current_time - bench_start));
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
        double total_elapsed = get_time() - bench_start;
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
