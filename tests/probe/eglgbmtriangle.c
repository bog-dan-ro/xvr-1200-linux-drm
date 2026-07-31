// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <gbm.h>

static int egl_fail(const char *what)
{
	fprintf(stderr, "%s failed: EGL error 0x%x\n", what, eglGetError());
	return 1;
}

int main(int argc, char **argv)
{
	static const EGLint config_attribs[] = {
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
		EGL_RED_SIZE, 8,
		EGL_GREEN_SIZE, 8,
		EGL_BLUE_SIZE, 8,
		EGL_NONE,
	};
	const char *path = argc > 1 ? argv[1] : "/dev/dri/card0";
	struct gbm_device *gbm;
	struct gbm_surface *gbm_surface;
	EGLDisplay display;
	EGLConfig config = NULL;
	EGLConfig *configs;
	EGLContext context;
	EGLSurface surface;
	EGLint major, minor, count, native_visual;
	int fd;

	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(path);
		return 1;
	}
	gbm = gbm_create_device(fd);
	if (!gbm) {
		fprintf(stderr, "gbm_create_device failed\n");
		return 1;
	}
	display = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, NULL);
	if (display == EGL_NO_DISPLAY)
		return egl_fail("eglGetPlatformDisplay(GBM)");
	if (!eglInitialize(display, &major, &minor))
		return egl_fail("eglInitialize");
	if (!eglBindAPI(EGL_OPENGL_API))
		return egl_fail("eglBindAPI(OpenGL)");
	if (!eglChooseConfig(display, config_attribs, NULL, 0, &count) ||
	    count < 1) {
		fprintf(stderr, "eglChooseConfig counted %d configs\n", count);
		return 1;
	}
	configs = calloc((size_t)count, sizeof(*configs));
	if (!configs) {
		perror("calloc EGLConfigs");
		return 1;
	}
	if (!eglChooseConfig(display, config_attribs, configs, count, &count)) {
		free(configs);
		return egl_fail("eglChooseConfig");
	}
	for (EGLint i = 0; i < count; i++) {
		if (!eglGetConfigAttrib(display, configs[i], EGL_NATIVE_VISUAL_ID,
					&native_visual)) {
			free(configs);
			return egl_fail("eglGetConfigAttrib(EGL_NATIVE_VISUAL_ID)");
		}
		if ((uint32_t)native_visual == GBM_FORMAT_XRGB8888) {
			config = configs[i];
			break;
		}
	}
	free(configs);
	if (!config) {
		fprintf(stderr, "no XR24 EGLConfig among %d candidates\n", count);
		return 1;
	}

	gbm_surface = gbm_surface_create(gbm, 640, 480,
					 GBM_FORMAT_XRGB8888,
					 GBM_BO_USE_RENDERING);
	if (!gbm_surface) {
		fprintf(stderr, "gbm_surface_create failed\n");
		return 1;
	}
	surface = eglCreatePlatformWindowSurface(display, config, gbm_surface,
						 NULL);
	if (surface == EGL_NO_SURFACE)
		return egl_fail("eglCreatePlatformWindowSurface");
	context = eglCreateContext(display, config, EGL_NO_CONTEXT, NULL);
	if (context == EGL_NO_CONTEXT)
		return egl_fail("eglCreateContext");
	if (!eglMakeCurrent(display, surface, surface, context))
		return egl_fail("eglMakeCurrent");

	printf("egl=%d.%d visual=XR24 vendor=%s version=%s apis=%s\n",
	       major, minor, eglQueryString(display, EGL_VENDOR),
	       eglQueryString(display, EGL_VERSION),
	       eglQueryString(display, EGL_CLIENT_APIS));
	printf("gl_vendor=%s\n", glGetString(GL_VENDOR));
	printf("gl_renderer=%s\n", glGetString(GL_RENDERER));
	printf("gl_version=%s\n", glGetString(GL_VERSION));

	glViewport(0, 0, 640, 480);
	glClearColor(0.04f, 0.06f, 0.10f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glBegin(GL_TRIANGLES);
	glColor3f(1.0f, 0.1f, 0.1f);
	glVertex2f(-0.75f, -0.65f);
	glColor3f(0.1f, 1.0f, 0.1f);
	glVertex2f(0.75f, -0.65f);
	glColor3f(0.1f, 0.2f, 1.0f);
	glVertex2f(0.0f, 0.75f);
	glEnd();
	if (!eglSwapBuffers(display, surface))
		return egl_fail("eglSwapBuffers");
	glFinish();
	printf("gl_error=0x%x\n", glGetError());

	eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(display, context);
	eglDestroySurface(display, surface);
	eglTerminate(display);
	gbm_surface_destroy(gbm_surface);
	gbm_device_destroy(gbm);
	close(fd);
	return 0;
}
