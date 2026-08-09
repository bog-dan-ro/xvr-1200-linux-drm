// SPDX-License-Identifier: MIT
/*
 * What does a GL client see when it asks the kernel for the scanout?
 *
 * mesa/src/gallium/drivers/wildcat/wildcat_cs.c:wildcat_cs_query_scanout()
 * walks drmModeGetResources()/drmModeGetCrtc() and takes the first CRTC whose
 * mode_valid, hdisplay and vdisplay are all set.  When that walk finds
 * nothing, wildcat_vbuf_target() drops every batch with
 *
 *     "wildcat: no CRTC is scanning out, so there is no render target"
 *
 * and the client renders nothing at all -- neither on the hardware nor in
 * software, because our vbuf_render replaced softpipe's.  This reproduces
 * exactly that walk and prints what it found, so the difference between a
 * client that renders and one that does not can be read off rather than
 * inferred.
 *
 * Build:
 *   cc -O2 -Wall -o wccrtcprobe wccrtcprobe.c $(pkg-config --cflags --libs libdrm)
 * Run:
 *   ./wccrtcprobe               # default /dev/dri/card0
 *   ./wccrtcprobe /dev/dri/renderD128
 */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/dev/dri/card0";
	drmModeRes *res;
	int fd, found = 0;

	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		printf("open %s: %s\n", path, strerror(errno));
		return 1;
	}

	drmVersionPtr v = drmGetVersion(fd);
	printf("fd %d on %s: driver %s, master=%s\n", fd, path,
	       v ? v->name : "?",
	       drmIsMaster(fd) ? "yes" : "no");
	if (v)
		drmFreeVersion(v);

	res = drmModeGetResources(fd);
	if (!res) {
		printf("drmModeGetResources failed: %s\n", strerror(errno));
		printf("RESULT: no scanout (this fd cannot read KMS at all)\n");
		close(fd);
		return 2;
	}
	printf("resources: %d crtcs, %d connectors, %d encoders, %d fbs\n",
	       res->count_crtcs, res->count_connectors, res->count_encoders,
	       res->count_fbs);

	for (int i = 0; i < res->count_crtcs; i++) {
		drmModeCrtc *c = drmModeGetCrtc(fd, res->crtcs[i]);

		if (!c) {
			printf("  crtc[%d] id %u: GETCRTC failed: %s\n",
			       i, res->crtcs[i], strerror(errno));
			continue;
		}
		printf("  crtc[%d] id %u: mode_valid=%d buffer_id=%u "
		       "x=%d y=%d mode=\"%s\" %ux%u\n",
		       i, c->crtc_id, c->mode_valid, c->buffer_id, c->x, c->y,
		       c->mode_valid ? c->mode.name : "-",
		       c->mode.hdisplay, c->mode.vdisplay);
		if (c->mode_valid && c->mode.hdisplay && c->mode.vdisplay)
			found = 1;
		drmModeFreeCrtc(c);
	}

	for (int i = 0; i < res->count_connectors; i++) {
		drmModeConnector *n = drmModeGetConnector(fd, res->connectors[i]);

		if (!n)
			continue;
		printf("  connector[%d] id %u: connection=%d encoder=%u modes=%d\n",
		       i, n->connector_id, n->connection, n->encoder_id,
		       n->count_modes);
		drmModeFreeConnector(n);
	}

	printf("RESULT: %s\n", found
	       ? "scanout found -- a GL client here would render"
	       : "no scanout -- every native batch would be dropped");
	drmModeFreeResources(res);
	close(fd);
	return found ? 0 : 2;
}
