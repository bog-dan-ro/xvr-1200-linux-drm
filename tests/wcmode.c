/* wcmode — minimal KMS modeset test for the wildcat_kms driver.
 * Picks a connector mode by WxH[@Hz], creates a dumb XRGB8888 buffer,
 * draws SMPTE-ish color bars + white border, SetCrtc, holds, exits
 * (fbcon restores via the fbdev-emulation lastclose path).
 *
 *   gcc -o wcmode wcmode.c -I/usr/include/libdrm -ldrm
 *   ./wcmode 1024 768 [refresh] [hold_seconds]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdint.h>
#include <sys/mman.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

int main(int argc, char **argv)
{
	int w = argc > 1 ? atoi(argv[1]) : 1024;
	int h = argc > 2 ? atoi(argv[2]) : 768;
	int hz = argc > 3 ? atoi(argv[3]) : 0;
	int hold = argc > 4 ? atoi(argv[4]) : 10;
	static const uint32_t bars[8] = {
		0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00,
		0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000,
	};
	drmModeConnector *conn = NULL;
	drmModeModeInfo *mode = NULL;
	struct drm_mode_create_dumb cd = {0};
	struct drm_mode_map_dumb md = {0};
	uint32_t fb_id, *px;
	drmModeRes *res;
	int fd, i, x, y;

	fd = open("/dev/dri/card0", O_RDWR);
	if (fd < 0) { perror("open card0"); return 1; }
	/* SetCrtc needs DRM master.  Over ssh we are not the active VT owner and
	 * the in-kernel fbdev client holds the device, so an implicit promotion on
	 * open does not happen and setcrtc returns EACCES.  Ask explicitly, and say
	 * plainly what to do if it is refused -- silently failing here looked like
	 * "the modeset did nothing", which is exactly the wrong diagnosis. */
	if (drmSetMaster(fd)) {
		perror("drmSetMaster");
		fprintf(stderr,
			"cannot become DRM master: stop X, and if fbcon holds it, "
			"bind the console away or run from the active VT\n");
		return 1;
	}
	res = drmModeGetResources(fd);
	if (!res || !res->count_connectors) { fprintf(stderr, "no resources\n"); return 1; }
	conn = drmModeGetConnector(fd, res->connectors[0]);
	if (!conn) { fprintf(stderr, "no connector\n"); return 1; }
	for (i = 0; i < conn->count_modes; i++) {
		drmModeModeInfo *m = &conn->modes[i];

		if (m->hdisplay == w && m->vdisplay == h &&
		    (!hz || m->vrefresh == (uint32_t)hz)) { mode = m; break; }
	}
	if (!mode) { fprintf(stderr, "no %dx%d@%d in mode list\n", w, h, hz); return 1; }
	printf("using %s@%u (clock %u kHz)\n", mode->name, mode->vrefresh, mode->clock);

	cd.width = w; cd.height = h; cd.bpp = 32;
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd)) { perror("create_dumb"); return 1; }
	if (drmModeAddFB(fd, w, h, 24, 32, cd.pitch, cd.handle, &fb_id)) { perror("addfb"); return 1; }
	md.handle = cd.handle;
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md)) { perror("map_dumb"); return 1; }
	px = mmap(0, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, md.offset);
	if (px == MAP_FAILED) { perror("mmap"); return 1; }

	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++) {
			uint32_t c = bars[x * 8 / w];

			if (x == 0 || y == 0 || x == w - 1 || y == h - 1)
				c = 0xffffffff;	/* 1px white border */
			px[y * (cd.pitch / 4) + x] = c;
		}

	if (drmModeSetCrtc(fd, res->crtcs[0], fb_id, 0, 0,
			   &res->connectors[0], 1, mode)) {
		perror("setcrtc");
		return 1;
	}
	printf("mode set — holding %d s\n", hold);
	fflush(stdout);
	sleep(hold);
	return 0;	/* close -> fbcon restores its own mode */
}
