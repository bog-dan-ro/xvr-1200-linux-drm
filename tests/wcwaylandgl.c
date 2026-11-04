// SPDX-License-Identifier: MIT
/*
 * W5: the smallest accelerated Wayland client that can answer a yes/no.
 *
 * eglgears and weston-simple-egl each answer a different question than the one
 * being asked -- one wants a depth buffer, the other wants GLES2, which this
 * build does not have -- so neither can distinguish "the render-node path does
 * not work" from "this client wanted something else".  This one asks for
 * exactly the narrow contract the driver claims to support and nothing more:
 * desktop OpenGL, one 32-bit colour buffer, NO depth, NO stencil, no
 * multisample.
 *
 * It prints GL_RENDERER, because a client reaching the screen is not evidence
 * that it reached the hardware (docs/15-testing-and-instruments.md section 15.6.2), and -d adds a depth
 * buffer so the same binary can show whether depth is what excludes a drawable
 * from the native path.
 *
 *   usage: wcwaylandgl [-d|-z] [-s WxH] [-f frames] [-r WxH]
 * -z asks for 24-bit depth and 8-bit stencil, like windowed Quake III.
 * -r resizes to a second size for the middle third, then returns. A size
 * larger than the CRTC exercises failed target replacement and recovery.
 * WCWL_RESIZE_EVERY=N repeats the -r transition every N frames for a soak.
 * WCWL_FULLSCREEN_EVERY=N alternates fullscreen/windowed every N frames.
 * WCWL_TEXTURE_CHURN=1 also checks that deleted native textures are reclaimed
 * before context exit (requires readable debugfs wildcat_state).
 * WCWL_COMPLEX_DRAW=1 opts into a textured, blended, depth-tested draw on
 * every frame.  With -d -s 1280x720 this is the game-free wide-copy probe.
 * WCWL_FRAME_PAUSE_US pauses after each swap so the compositor can copy the
 * just-committed frame before this client begins drawing the next one.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <wayland-client.h>
#include <wayland-egl.h>
#include <EGL/egl.h>
#include <GL/gl.h>

#include "xdg-shell-client-protocol.h"

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct xdg_wm_base *wm_base;
static struct wl_surface *surface;
static struct xdg_surface *xsurf;
static struct xdg_toplevel *toplevel;
static int configured;

static void wm_ping(void *d, struct xdg_wm_base *b, uint32_t serial)
{
   (void)d;
   xdg_wm_base_pong(b, serial);
}
static const struct xdg_wm_base_listener wm_listener = { wm_ping };

static void xsurf_configure(void *d, struct xdg_surface *s, uint32_t serial)
{
   (void)d;
   xdg_surface_ack_configure(s, serial);
   configured = 1;
}
static const struct xdg_surface_listener xsurf_listener = { xsurf_configure };

static void tl_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h,
                         struct wl_array *states)
{
   (void)d; (void)t; (void)w; (void)h; (void)states;
}
static void tl_close(void *d, struct xdg_toplevel *t) { (void)d; (void)t; }
static const struct xdg_toplevel_listener tl_listener = {
   tl_configure, tl_close,
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t version)
{
   (void)data; (void)version;
   if (!strcmp(iface, "wl_compositor"))
      compositor = wl_registry_bind(reg, name, &wl_compositor_interface, 1);
   else if (!strcmp(iface, "xdg_wm_base"))
      wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n)
{
   (void)d; (void)r; (void)n;
}
static const struct wl_registry_listener reg_listener = {
   reg_global, reg_remove,
};

static int free_texture_blocks(void)
{
   FILE *f = fopen("/sys/kernel/debug/dri/0/wildcat_state", "r");
   char line[512];
   unsigned total, available;
   int result = -1;

   if (!f)
      return -1;
   while (fgets(line, sizeof(line), f)) {
      if (sscanf(line, "tex_blocks %u total, %u free", &total, &available) == 2) {
         result = (int)available;
         break;
      }
   }
   fclose(f);
   return result;
}

/* No swaps in this phase: keep the compositor quiet while deleting textures
 * in a still-live GL context. Process exit would hide a residency leak. */
static int texture_churn(void)
{
   unsigned char *pixels = malloc(256 * 256 * 4);
   int before = free_texture_blocks(), after;

   if (!pixels || before < 0) {
      free(pixels);
      fprintf(stderr, "FAIL: churn needs memory and readable wildcat_state\n");
      return 1;
   }
   for (int i = 0; i < 256 * 256; ++i) {
      pixels[i * 4] = pixels[i * 4 + 2] = 0;
      pixels[i * 4 + 1] = pixels[i * 4 + 3] = 255;
   }
   for (int i = 0; i < 64; ++i) {
      GLuint tex;
      unsigned char sample[4] = {0};

      glGenTextures(1, &tex);
      glBindTexture(GL_TEXTURE_2D, tex);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 256, 0,
                   GL_RGBA, GL_UNSIGNED_BYTE, pixels);
      glEnable(GL_TEXTURE_2D);
      glColor3f(1, 1, 1);
      glBegin(GL_QUADS);
      glTexCoord2f(0, 0); glVertex2f(-1, -1);
      glTexCoord2f(1, 0); glVertex2f(1, -1);
      glTexCoord2f(1, 1); glVertex2f(1, 1);
      glTexCoord2f(0, 1); glVertex2f(-1, 1);
      glEnd();
      glFinish();
      glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, sample);
      glDisable(GL_TEXTURE_2D);
      glBindTexture(GL_TEXTURE_2D, 0);
      glDeleteTextures(1, &tex);
      glFinish();
      if (glGetError() != GL_NO_ERROR || sample[0] > 40 ||
          sample[1] < 200 || sample[2] > 40) {
         free(pixels);
         fprintf(stderr, "FAIL: churn texture %d did not render green\n", i);
         return 1;
      }
   }
   free(pixels);
   after = free_texture_blocks();
   /* Allow two 256x256 allocations for the last bound sampler and a pending
    * compositor frame. The broken cache retains all 64 (8192 blocks). */
   if (after < 0 || before - after > 256) {
      printf("FAIL: texture churn retained %d blocks (%d -> %d free)\n",
             before - after, before, after);
      return 1;
   }
   printf("PASS: 64 deleted textures, %d -> %d free blocks, context still alive\n",
          before, after);
   return 0;
}

static int complex_draw_setup(GLuint textures[4])
{
   unsigned char pixels[64 * 64 * 4];

   glGenTextures(4, textures);
   for (int t = 0; t < 4; t++) {
      for (int y = 0; y < 64; y++) {
         for (int x = 0; x < 64; x++) {
            unsigned char *p = &pixels[(y * 64 + x) * 4];
            int checker = ((x / 8) ^ (y / 8)) & 1;

            p[0] = (unsigned char)(32 + 52 * t + 64 * checker);
            p[1] = (unsigned char)(180 - 36 * t + 24 * checker);
            p[2] = (unsigned char)(48 + 40 * t + 32 * checker);
            p[3] = (unsigned char)(checker ? 192 : 128);
         }
      }
      glBindTexture(GL_TEXTURE_2D, textures[t]);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0,
                   GL_RGBA, GL_UNSIGNED_BYTE, pixels);
   }
   return glGetError() == GL_NO_ERROR ? 0 : -1;
}

static void complex_draw_frame(const GLuint textures[4], int frame,
                               int use_texture, int use_blend, int use_depth,
                               int quads)
{
   if (use_depth) {
      glEnable(GL_DEPTH_TEST);
      glDepthFunc(GL_LEQUAL);
   }
   if (use_blend) {
      glEnable(GL_BLEND);
      glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
   }
   if (use_texture)
      glEnable(GL_TEXTURE_2D);
   glColor4ub(255, 255, 255, use_texture ? 255 : 192);
   for (int n = 0; n < quads; n++) {
      int gx = n & 15, gy = n / 16;
      float x = -1.0f + gx * 0.125f + ((frame + n) & 3) * 0.004f;
      float y = -1.0f + gy * 0.1666667f;
      float z = -0.8f + (float)((n * 7 + frame) & 31) * 0.05f;

      if (use_texture)
         glBindTexture(GL_TEXTURE_2D, textures[(n + frame / 8) & 3]);
      glBegin(GL_QUADS);
      glTexCoord2f(0, 0); glVertex3f(x, y, z);
      glTexCoord2f(1, 0); glVertex3f(x + 0.17f, y, z);
      glTexCoord2f(1, 1); glVertex3f(x + 0.17f, y + 0.21f, z);
      glTexCoord2f(0, 1); glVertex3f(x, y + 0.21f, z);
      glEnd();
   }
   if (use_texture)
      glDisable(GL_TEXTURE_2D);
   if (use_blend)
      glDisable(GL_BLEND);
   if (use_depth)
      glDisable(GL_DEPTH_TEST);
}

int main(int argc, char **argv)
{
   int want_depth = 0, want_stencil = 0, frames = 30, i;
   const char *stress_env = getenv("WCWL_COMPLEX_DRAW");
   int complex_draw = stress_env && strcmp(stress_env, "0");
   const char *pause_env = getenv("WCWL_FRAME_PAUSE_US");
   unsigned frame_pause_us = pause_env ? (unsigned)strtoul(pause_env, NULL, 10) : 0;
   const char *resize_env = getenv("WCWL_RESIZE_EVERY");
   unsigned resize_every = resize_env ? (unsigned)strtoul(resize_env, NULL, 10) : 0;
   const char *fullscreen_env = getenv("WCWL_FULLSCREEN_EVERY");
   unsigned fullscreen_every = fullscreen_env ?
      (unsigned)strtoul(fullscreen_env, NULL, 10) : 0;
   const char *quads_env = getenv("WCWL_COMPLEX_QUADS");
   int complex_quads = quads_env ? atoi(quads_env) : 192;
   int complex_texture = !getenv("WCWL_COMPLEX_TEXTURE") ||
                         strcmp(getenv("WCWL_COMPLEX_TEXTURE"), "0");
   int complex_blend = !getenv("WCWL_COMPLEX_BLEND") ||
                       strcmp(getenv("WCWL_COMPLEX_BLEND"), "0");
   int complex_depth = !getenv("WCWL_COMPLEX_DEPTH") ||
                       strcmp(getenv("WCWL_COMPLEX_DEPTH"), "0");
   GLuint stress_textures[4] = {0};
   /* -k: the same clear colour every frame, so the scanout signature of a
    * correctly composed frame never changes (tests/probe misr-watch). */
   int constant_color = 0;
   /* The transport cost per frame scales with area, and 256x256 hides it
    * entirely under a 60 Hz frame callback. */
   int win_w = 256, win_h = 256;
   int original_w, original_h, resize_w = 0, resize_h = 0;
   EGLDisplay edpy;
   EGLConfig config;
   EGLContext ctx;
   EGLSurface esurf;
   struct wl_egl_window *egl_window;
   struct wl_registry *registry;
   EGLint major, minor;
   EGLint attrs[] = {
      EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
      EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
      EGL_DEPTH_SIZE, 0,
      EGL_STENCIL_SIZE, 0,
      EGL_NONE
   };
   const EGLint ctx_attrs[] = { EGL_NONE };

   for (i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "-d"))
         want_depth = 1;
      else if (!strcmp(argv[i], "-z"))
         want_depth = want_stencil = 1;
      else if (!strcmp(argv[i], "-k"))
         constant_color = 1;
      else if (!strcmp(argv[i], "-s") && i + 1 < argc) {
         if (sscanf(argv[++i], "%dx%d", &win_w, &win_h) != 2 ||
             win_w <= 0 || win_h <= 0) {
            fprintf(stderr, "FAIL: -s wants WxH\n");
            return 1;
         }
      }
      else if (!strcmp(argv[i], "-f") && i + 1 < argc)
         frames = atoi(argv[++i]);
      else if (!strcmp(argv[i], "-r") && i + 1 < argc) {
         if (sscanf(argv[++i], "%dx%d", &resize_w, &resize_h) != 2 ||
             resize_w <= 0 || resize_h <= 0) {
            fprintf(stderr, "FAIL: -r wants WxH\n");
            return 1;
         }
      }
   }
   if (frames < (resize_w ? 3 : 1)) {
      fprintf(stderr, "FAIL: too few frames\n");
      return 1;
   }
   if (complex_draw && !want_depth) {
      fprintf(stderr, "FAIL: WCWL_COMPLEX_DRAW needs -d\n");
      return 1;
   }
   if (complex_draw && (complex_quads < 1 || complex_quads > 1024)) {
      fprintf(stderr, "FAIL: WCWL_COMPLEX_QUADS wants 1..1024\n");
      return 1;
   }
   original_w = win_w;
   original_h = win_h;
   if (want_depth)
      attrs[11] = want_stencil ? 24 : 16;	/* EGL_DEPTH_SIZE's value */
   if (want_stencil)
      attrs[13] = 8;			/* EGL_STENCIL_SIZE's value */

   display = wl_display_connect(NULL);
   if (!display) {
      fprintf(stderr, "FAIL: no Wayland display\n");
      return 1;
   }
   registry = wl_display_get_registry(display);
   wl_registry_add_listener(registry, &reg_listener, NULL);
   wl_display_roundtrip(display);
   if (!compositor || !wm_base) {
      fprintf(stderr, "FAIL: compositor=%p xdg_wm_base=%p\n",
              (void *)compositor, (void *)wm_base);
      return 1;
   }
   xdg_wm_base_add_listener(wm_base, &wm_listener, NULL);

   edpy = eglGetDisplay((EGLNativeDisplayType)display);
   if (!eglInitialize(edpy, &major, &minor)) {
      fprintf(stderr, "FAIL: eglInitialize\n");
      return 1;
   }
   if (!eglBindAPI(EGL_OPENGL_API)) {
      fprintf(stderr, "FAIL: eglBindAPI(EGL_OPENGL_API)\n");
      return 1;
   }
   /*
    * EGL config attributes are MINIMUMS, not equalities: asking for
    * EGL_DEPTH_SIZE 0 happily returns a config with 24-bit depth, so "I did not
    * ask for depth" is not the same as "this surface has none".  That caught me
    * once already -- a no-depth and a with-depth run behaved identically and
    * looked like proof that depth was irrelevant.  Enumerate and pick exactly.
    */
   {
      EGLConfig all[64];
      EGLint count = 0, j, d, s, samples;
      int found = -1;

      if (!eglChooseConfig(edpy, attrs, all, 64, &count) || count < 1) {
         fprintf(stderr, "FAIL: no EGL config at all\n");
         return 1;
      }
      for (j = 0; j < count; j++) {
         EGLint r, g, b;

         eglGetConfigAttrib(edpy, all[j], EGL_DEPTH_SIZE, &d);
         eglGetConfigAttrib(edpy, all[j], EGL_STENCIL_SIZE, &s);
         eglGetConfigAttrib(edpy, all[j], EGL_SAMPLES, &samples);
         eglGetConfigAttrib(edpy, all[j], EGL_RED_SIZE, &r);
         eglGetConfigAttrib(edpy, all[j], EGL_GREEN_SIZE, &g);
         eglGetConfigAttrib(edpy, all[j], EGL_BLUE_SIZE, &b);
         if (samples)
            continue;
         /*
          * EXACTLY 8 bits per channel.  EGL_RED_SIZE 8 in the attribute list
          * is a MINIMUM, and this driver's 24 configs include 10-bit ones --
          * asking for 8 selected XR30 (rgba 10/10/10/0), which the hardware
          * does not do, and the driver correctly refused the framebuffer.
          * That read as a driver limitation for an embarrassingly long time.
          * The same minimum-not-equality rule already cost one wrong
          * conclusion about depth; it applies to every channel.
          */
         if (r != 8 || g != 8 || b != 8)
            continue;
         if (want_stencil ? (d >= 24 && s >= 8) :
             want_depth ? (d > 0 && s == 0) : (d == 0 && s == 0)) {
            found = j;
            break;
         }
      }
      if (found < 0) {
         fprintf(stderr, "FAIL: no 8-bit config with depth/stencil %s among %d\n",
                 want_stencil ? ">= 24/8" :
                 want_depth ? "> 0/0" : "0/0", count);
         return 1;
      }
      config = all[found];
      eglGetConfigAttrib(edpy, config, EGL_DEPTH_SIZE, &d);
      eglGetConfigAttrib(edpy, config, EGL_STENCIL_SIZE, &s);
      eglGetConfigAttrib(edpy, config, EGL_SAMPLES, &samples);
      {
         EGLint vid = 0, r = 0, g = 0, b = 0, a = 0;

         eglGetConfigAttrib(edpy, config, EGL_NATIVE_VISUAL_ID, &vid);
         eglGetConfigAttrib(edpy, config, EGL_RED_SIZE, &r);
         eglGetConfigAttrib(edpy, config, EGL_GREEN_SIZE, &g);
         eglGetConfigAttrib(edpy, config, EGL_BLUE_SIZE, &b);
         eglGetConfigAttrib(edpy, config, EGL_ALPHA_SIZE, &a);
         /* The native visual id on the Wayland platform IS the DRM fourcc,
          * which is what names the pixel layout the driver will be handed. */
         printf("config: depth=%d stencil=%d samples=%d rgba=%d%d%d%d "
                "fourcc=0x%08x '%c%c%c%c' (of %d configs)\n",
                d, s, samples, r, g, b, a, vid,
                (char)(vid & 0xff), (char)((vid >> 8) & 0xff),
                (char)((vid >> 16) & 0xff), (char)((vid >> 24) & 0xff),
                count);
      }
   }
   ctx = eglCreateContext(edpy, config, EGL_NO_CONTEXT, ctx_attrs);
   if (ctx == EGL_NO_CONTEXT) {
      fprintf(stderr, "FAIL: eglCreateContext\n");
      return 1;
   }

   surface = wl_compositor_create_surface(compositor);
   xsurf = xdg_wm_base_get_xdg_surface(wm_base, surface);
   xdg_surface_add_listener(xsurf, &xsurf_listener, NULL);
   toplevel = xdg_surface_get_toplevel(xsurf);
   xdg_toplevel_add_listener(toplevel, &tl_listener, NULL);
   xdg_toplevel_set_title(toplevel, "wcwaylandgl");
   wl_surface_commit(surface);
   wl_display_roundtrip(display);
   while (!configured && wl_display_dispatch(display) != -1)
      ;

   egl_window = wl_egl_window_create(surface, win_w, win_h);
   esurf = eglCreateWindowSurface(edpy, config,
                                  (EGLNativeWindowType)egl_window, NULL);
   if (esurf == EGL_NO_SURFACE) {
      fprintf(stderr, "FAIL: eglCreateWindowSurface\n");
      return 1;
   }
   if (!eglMakeCurrent(edpy, esurf, esurf, ctx)) {
      fprintf(stderr, "FAIL: eglMakeCurrent\n");
      return 1;
   }

   printf("GL_RENDERER: %s\n", (const char *)glGetString(GL_RENDERER));
   printf("GL_VERSION:  %s\n", (const char *)glGetString(GL_VERSION));
   printf("depth requested: %d\n", want_depth ? 16 : 0);
   if (complex_draw) {
      if (complex_texture && complex_draw_setup(stress_textures)) {
         fprintf(stderr, "FAIL: complex draw texture setup\n");
         return 1;
      }
      printf("complex draw: %d quads/frame texture=%d blend=%d depth=%d\n",
             complex_quads, complex_texture, complex_blend, complex_depth);
   }

   struct timespec t0, t1;
   clock_gettime(CLOCK_MONOTONIC, &t0);
   for (i = 0; i < frames; i++) {
      if (resize_w && (resize_every ? i > 0 && (unsigned)i % resize_every == 0 :
                      i == frames / 3 || i == 2 * frames / 3)) {
         int alternate = resize_every ? ((unsigned)i / resize_every) & 1 :
                                       i == frames / 3;
         win_w = alternate ? resize_w : original_w;
         win_h = alternate ? resize_h : original_h;
         wl_egl_window_resize(egl_window, win_w, win_h, 0, 0);
         fprintf(stderr, "RESIZE: frame %d to %dx%d\n", i, win_w, win_h);
      }
      if (fullscreen_every && i > 0 && (unsigned)i % fullscreen_every == 0) {
         int fullscreen = ((unsigned)i / fullscreen_every) & 1;
         if (fullscreen)
            xdg_toplevel_set_fullscreen(toplevel, NULL);
         else
            xdg_toplevel_unset_fullscreen(toplevel);
         wl_surface_commit(surface);
         wl_display_roundtrip(display);
         fprintf(stderr, "FULLSCREEN: frame %d enabled %d\n", i, fullscreen);
      }
      /* An asymmetric colour per frame, so a screenshot cannot be mistaken for
       * a still one, and a flat clear is enough to exercise the whole path. */
      glViewport(0, 0, win_w, win_h);
      glClearColor(constant_color ? 0.5f : (i % 16) / 15.0f, 0.25f, 0.75f,
                   1.0f);
      glClear(GL_COLOR_BUFFER_BIT | (want_depth ? GL_DEPTH_BUFFER_BIT : 0));
      if (complex_draw) {
         complex_draw_frame(stress_textures, i, complex_texture,
                            complex_blend, complex_depth, complex_quads);
      } else {
         glBegin(GL_TRIANGLES);
         glColor3f(1.0f, 0.0f, 0.0f); glVertex2f(-0.6f, -0.5f);
         glColor3f(0.0f, 1.0f, 0.0f); glVertex2f(0.6f, -0.5f);
         glColor3f(0.0f, 0.0f, 1.0f); glVertex2f(0.0f, 0.6f);
         glEnd();
      }
      if (!eglSwapBuffers(edpy, esurf)) {
         fprintf(stderr, "FAIL: eglSwapBuffers at frame %d, eglGetError %#x\n",
                 i, eglGetError());
         return 1;
      }
      wl_display_dispatch_pending(display);
      if (frame_pause_us)
         usleep(frame_pause_us);
   }
   if (complex_draw && complex_texture)
      glDeleteTextures(4, stress_textures);
   clock_gettime(CLOCK_MONOTONIC, &t1);
   {
      const double secs = (t1.tv_sec - t0.tv_sec) +
                          (t1.tv_nsec - t0.tv_nsec) / 1e9;
      printf("PASS: %d frames swapped, %dx%d, %.2f s = %.1f fps (%.2f ms/frame)\n",
             frames, win_w, win_h, secs, frames / secs, secs * 1000.0 / frames);
   }

   if (getenv("WCWL_TEXTURE_CHURN") && texture_churn())
      return 1;

   /*
    * Frames swapped and draws counted are not the same as the right image, and
    * for a long time nobody here had compared a single pixel.  Render one
    * deterministic frame and read it back: flat green triangle on black, with
    * the readback going through the engine's ordered chain -- which on a
    * render node reads the target this file bound and nothing else.
    */
   {
      unsigned char centre[4] = {0}, corner[4] = {0};
      int bad = 0;

      glViewport(0, 0, win_w, win_h);
      glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
      glClear(GL_COLOR_BUFFER_BIT | (want_depth ? GL_DEPTH_BUFFER_BIT : 0));
      if (want_depth) {
         glEnable(GL_DEPTH_TEST);
         glDepthFunc(GL_LESS);
      }
      glBegin(GL_TRIANGLES);
      glColor3f(0.0f, 1.0f, 0.0f);
      glVertex2f(-0.6f, -0.5f);
      glVertex2f(0.6f, -0.5f);
      glVertex2f(0.0f, 0.6f);
      glEnd();
      glFinish();

      /*
       * The triangle is in NDC, so it scales with the viewport and the sample
       * points have to as well: hardcoded 256x256 points read black on a larger
       * surface and look exactly like a rendering failure.
       */
      glReadPixels(win_w / 2, (int)(win_h * 0.40), 1, 1, GL_RGBA,
                   GL_UNSIGNED_BYTE, centre);
      glReadPixels(win_w / 32 + 1, win_h - win_h / 32 - 1, 1, 1, GL_RGBA,
                   GL_UNSIGNED_BYTE, corner);
      if (want_depth) {
         GLfloat centre_z = -1, corner_z = -1;

         glReadPixels(win_w / 2, (int)(win_h * 0.40), 1, 1,
                      GL_DEPTH_COMPONENT, GL_FLOAT, &centre_z);
         glReadPixels(win_w / 32 + 1, win_h - win_h / 32 - 1, 1, 1,
                      GL_DEPTH_COMPONENT, GL_FLOAT, &corner_z);
         if (!(centre_z > 0.499f && centre_z < 0.501f &&
               corner_z > 0.999f && corner_z < 1.001f)) {
            printf("FAIL: depth inside %.4f outside %.4f, wanted 0.5 and 1\n",
                   centre_z, corner_z);
            bad = 1;
         } else {
            printf("PASS: depth verified -- inside %.4f outside %.4f\n",
                   centre_z, corner_z);
         }
      }

      /*
       * When a probe point disagrees, print the frame rather than reason about
       * it: one whole-buffer read, reduced to a coarse map, says at once
       * whether the triangle is absent, displaced or the wrong colour.
       */
      if (getenv("WCWL_MAP")) {
         unsigned char *buf = malloc(256 * 256 * 4);

         if (buf) {
            int gy, gx;

            glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, buf);
            printf("frame map (row 0 = top, '#' green, '.' black, '?' other):\n");
            for (gy = 15; gy >= 0; gy--) {
               printf("  ");
               for (gx = 0; gx < 16; gx++) {
                  const unsigned char *px =
                     buf + (((size_t)gy * 16 + 8) * 256 + gx * 16 + 8) * 4;
                  char c = '?';

                  if (px[1] > 200 && px[0] < 40 && px[2] < 40)
                     c = '#';
                  else if (px[0] < 40 && px[1] < 40 && px[2] < 40)
                     c = '.';
                  putchar(c);
               }
               putchar('\n');
            }
            free(buf);
         }
      }

      if (centre[0] > 40 || centre[1] < 200 || centre[2] > 40) {
         printf("FAIL: inside the triangle reads %u,%u,%u, wanted green\n",
                centre[0], centre[1], centre[2]);
         bad = 1;
      }
      if (corner[0] > 40 || corner[1] > 40 || corner[2] > 40) {
         printf("FAIL: outside the triangle reads %u,%u,%u, wanted black\n",
                corner[0], corner[1], corner[2]);
         bad = 1;
      }
      if (bad)
         return 1;
      printf("PASS: pixels verified -- inside %u,%u,%u  outside %u,%u,%u\n",
             centre[0], centre[1], centre[2],
             corner[0], corner[1], corner[2]);
   }
   return 0;
}
