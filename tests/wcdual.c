// SPDX-License-Identifier: MIT
/* Two independent KMS heads: pixels, PLLs, private ABI isolation, gamma,
 * DPMS, cursors and software-paced events. Root, no display server.
 * Reads only RAM health and the driver's guarded, serialized wildcat_heads.
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include "../wildcat_drm.h"

struct buffer {
	uint32_t fb, handle, pitch, w, h;
	uint64_t size;
	uint32_t *map;
};
struct head {
	uint32_t conn, crtc, plane, dpms;
	struct buffer buf;
	drmModeModeInfo mode;
};
struct sample {
	unsigned sig[2], vtg[2], ramdac[2], sync[2];
	unsigned valid[2], line0[2], line1[2];
};
static int fd, checks;
static struct head heads[2];

static void require(int ok, const char *name)
{
	printf("%s: %s (errno %d)\n", ok ? "PASS" : "FAIL", name, ok ? 0 : errno);
	fflush(stdout);
	checks++;
	if (!ok) {
		sync();
		exit(1);
	}
}
static void healthy(void)
{
	char line[128] = {0};
	FILE *f = fopen("/sys/kernel/debug/dri/0/wildcat_health", "r");
	int good = f && fread(line, 1, sizeof(line) - 1, f) > 0;
	if (f)
		fclose(f);
	if (!good || !strstr(line, "wedged 0\n") || !strstr(line, "recovering 0\n")) {
		fprintf(stderr, "STOP: RAM health unavailable or wedged: %s\n", line);
		sync();
		exit(1);
	}
}
static uint32_t property(uint32_t object, uint32_t type, const char *name)
{
	drmModeObjectProperties *props = drmModeObjectGetProperties(fd, object, type);
	uint32_t id = 0;
	require(props != NULL, "get properties");
	for (uint32_t i = 0; i < props->count_props; i++) {
		drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);
		if (p && !strcmp(name, p->name))
			id = p->prop_id;
		if (p)
			drmModeFreeProperty(p);
	}
	drmModeFreeObjectProperties(props);
	require(id != 0, name);
	return id;
}
static drmModeModeInfo mode(unsigned width, int hz)
{
	drmModeModeInfo m = {
		.clock = width == 1280 ? 74250 : hz == 30 ? 74250 : 148500,
		.hdisplay = width, .hsync_start = width == 1280 ? 1390 : 2008,
		.hsync_end = width == 1280 ? 1430 : 2052,
		.htotal = width == 1280 ? 1650 : 2200,
		.vdisplay = width == 1280 ? 720 : 1080,
		.vsync_start = width == 1280 ? 725 : 1084,
		.vsync_end = width == 1280 ? 730 : 1089,
		.vtotal = width == 1280 ? 750 : 1125,
		.vrefresh = hz, .type = DRM_MODE_TYPE_DRIVER,
		.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC,
	};
	snprintf(m.name, sizeof(m.name), "%ux%u", m.hdisplay, m.vdisplay);
	return m;
}
static struct buffer buffer(unsigned w, unsigned h)
{
	struct drm_mode_create_dumb cd = { .width = w, .height = h, .bpp = 32 };
	struct drm_mode_map_dumb md = {0};
	struct buffer b = {.w = w, .h = h};
	require(!drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd), "create dumb buffer");
	b.handle = cd.handle; b.pitch = cd.pitch; b.size = cd.size;
	require(!drmModeAddFB(fd, w, h, 24, 32, b.pitch, b.handle, &b.fb), "add framebuffer");
	md.handle = b.handle;
	require(!drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md), "map dumb offset");
	b.map = mmap(NULL, b.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, md.offset);
	require(b.map != MAP_FAILED, "map buffer");
	return b;
}
static void destroy(struct buffer *b)
{
	struct drm_mode_destroy_dumb d = { .handle = b->handle };
	munmap(b->map, b->size);
	drmModeRmFB(fd, b->fb);
	drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
}
static void paint(unsigned h, unsigned pattern, int inverse)
{
	struct buffer *b = &heads[h].buf;
	for (unsigned y = 0; y < b->h; y++)
		for (unsigned x = 0; x < b->w; x++) {
			uint32_t c = pattern ? (((x / 64) ^ (y / 64)) & 1 ? 0xffffff : 0xff) :
				((x & 255) << 16) | ((y & 255) << 8) | ((x + y) & 255);
			b->map[y * (b->pitch / 4) + x] = inverse ? c ^ 0xffffff : c;
		}
	drmModeClip clip = { .x2 = b->w, .y2 = b->h };
	healthy();
	require(!drmModeDirtyFB(fd, b->fb, &clip, 1), "upload head pattern");
}
static void set_mode(unsigned h, unsigned width, int hz)
{
	struct head *hd = &heads[h];
	healthy(); sync();
	hd->mode = mode(width, hz);
	printf("MODE head %u %ux%u clock %u kHz\n", h, width, hd->mode.vdisplay, hd->mode.clock);
	require(!drmModeSetCrtc(fd, hd->crtc, hd->buf.fb, 0, 0, &hd->conn, 1, &hd->mode), "set head mode");
}
static struct sample sample(int timing)
{
	struct sample s = {0};
	unsigned c, csr, resolver, raw, sig, vtg, ramdac, a, b, seen = 0, timed = 0;
	unsigned long long ns;
	int clock, ht, vt;
	unsigned active, dpms;
	char line[512];
	healthy();
	FILE *f = fopen("/sys/kernel/debug/dri/0/wildcat_heads", "r");
	require(f != NULL, "guarded per-head diagnostics");
	while (fgets(line, sizeof(line), f)) {
		fputs(line, stdout);
		if (sscanf(line, "cougar %u: cg_csr %x vtg %x ramdac %x resolver %x frame_line %x -> %x misr %x sig %x",
			   &c, &csr, &vtg, &ramdac, &resolver, &a, &b, &raw, &sig) == 9 && c < 2) {
			s.sig[c] = sig; s.vtg[c] = vtg; s.ramdac[c] = ramdac;
			s.line0[c] = a; s.line1[c] = b; s.valid[c] = !!(raw & 0x80000000);
			seen |= 1u << c;
		}
		unsigned sync;
		if (sscanf(line, "sync %u: %u", &c, &sync) == 2 && c < 2)
			s.sync[c] = sync;
		if (timing && sscanf(line, "timing %u: elapsed_ns %llu clock_khz %d htotal %d vtotal %d active %u dpms %u",
				     &c, &ns, &clock, &ht, &vt, &active, &dpms) == 7 && c < 2) {
			timed |= 1u << c;
			int frames = ((s.line1[c] >> 16) - (s.line0[c] >> 16)) & 31;
			int halves = frames * 2 * vt + (s.line1[c] & 0xffff) - (s.line0[c] & 0xffff);
			double measured = (double)halves * ht * 500000.0 / ns;
			printf("CLOCK head %u measured %.2f requested %d kHz\n", c, measured, clock);
			require(active && !dpms && clock == (int)heads[c].mode.clock &&
				fabs(measured - clock) < clock * .03, "independent measured pixel clock");
		}
	}
	require(!ferror(f) && seen == 3 && (!timing || timed == 3), "both Cougars sampled with requested timing coverage");
	fclose(f);
	healthy();
	return s;
}
static void private_guards(int node)
{
	static const unsigned long cmds[] = {
		DRM_IOCTL_WILDCAT_X11, DRM_IOCTL_WILDCAT_RENDER_TARGET,
		DRM_IOCTL_WILDCAT_TEXCOPY, DRM_IOCTL_WILDCAT_SNAPSHOT,
		DRM_IOCTL_WILDCAT_PRESENT_COPY, DRM_IOCTL_WILDCAT_SCANOUT_LEASE,
		DRM_IOCTL_WILDCAT_2D, DRM_IOCTL_WILDCAT_2D_UPLOAD,
		DRM_IOCTL_WILDCAT_SUBMIT, DRM_IOCTL_WILDCAT_WAIT,
		DRM_IOCTL_WILDCAT_CLEAR, DRM_IOCTL_WILDCAT_TEXTURE,
		DRM_IOCTL_WILDCAT_MIPMAP, DRM_IOCTL_WILDCAT_READBACK,
		DRM_IOCTL_WILDCAT_COPY, DRM_IOCTL_WILDCAT_ZS_WRITE,
		DRM_IOCTL_WILDCAT_FB_TRANSFER, DRM_IOCTL_WILDCAT_TARGET,
		DRM_IOCTL_WILDCAT_MSAA, DRM_IOCTL_WILDCAT_ACCUM,
	};
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	require(!drmIoctl(node, DRM_IOCTL_WILDCAT_GET_INFO, &info), "GET_INFO allowed");
	require(info.abi_minor >= 113 && info.features2 == DRM_WILDCAT_FEATURE2_DUAL_HEAD &&
		!(info.features & ~(DRM_WILDCAT_FEATURE_RENDER_GEM | DRM_WILDCAT_FEATURE_DMA)), "dual-head feature contract");
	for (unsigned i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
		unsigned char data[65536] = {0};
		errno = 0;
		require(drmIoctl(node, cmds[i], data) == -1 && errno == EOPNOTSUPP, "private ioctl refused");
		errno = 0;
		require(drmIoctl(node, cmds[i], (void *)1) == -1 && errno == EOPNOTSUPP, "refused before argument access");
	}
	struct drm_wildcat_gem_create gem = { .size = 4096 };
	require(!drmIoctl(node, DRM_IOCTL_WILDCAT_GEM_CREATE, &gem), "RAM GEM create allowed");
	struct drm_wildcat_gem_mmap_offset map = { .handle = gem.handle };
	require(!drmIoctl(node, DRM_IOCTL_WILDCAT_GEM_MMAP_OFFSET, &map), "RAM GEM mmap allowed");
	struct drm_gem_close close_gem = { .handle = gem.handle };
	require(!drmIoctl(node, DRM_IOCTL_GEM_CLOSE, &close_gem), "core GEM close allowed");
}
static void set_gamma(unsigned h, int invert)
{
	uint16_t ramp[256];
	for (int i = 0; i < 256; i++)
		ramp[i] = (invert ? 255 - i : i) * 257;
	healthy();
	require(!drmModeCrtcSetGamma(fd, heads[h].crtc, 256, ramp, ramp, ramp), "per-head gamma");
}
static double seconds(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}
static void pacing(unsigned h)
{
	drmVBlank v = {0};
	v.request.type = DRM_VBLANK_RELATIVE | (h ? DRM_VBLANK_SECONDARY : 0);
	v.request.sequence = 6;
	double start = seconds();
	require(!drmWaitVBlank(fd, &v), "per-head vblank wait");
	double dt = seconds() - start;
	double expected = 6.0 * heads[h].mode.htotal * heads[h].mode.vtotal / (heads[h].mode.clock * 1000.0);
	printf("PACING head %u: %.6f s expected %.6f s sequence %u\n", h, dt, expected, v.reply.sequence);
	require(dt > expected * .7 && dt < expected * 1.8, "refresh-specific software pacing");
}
struct flip { int done; unsigned frame; };
static void flip_done(int event_fd, unsigned frame, unsigned sec, unsigned usec, void *data)
{
	struct flip *f = data;
	(void)event_fd; (void)sec; (void)usec;
	f->done = 1; f->frame = frame;
}
static void flip_pacing(unsigned h)
{
	drmEventContext ev = {.version = DRM_EVENT_CONTEXT_VERSION, .page_flip_handler = flip_done};
	struct pollfd pollfd = {.fd = fd, .events = POLLIN};
	double start = seconds();
	unsigned last = 0;
	for (unsigned i = 0; i < 12; i++) {
		struct flip flip = {0};
		require(!drmModePageFlip(fd, heads[h].crtc, heads[h].buf.fb,
				       DRM_MODE_PAGE_FLIP_EVENT, &flip), "queue head page flip");
		while (!flip.done) {
			require(poll(&pollfd, 1, 2000) > 0, "flip event ready");
			require(!drmHandleEvent(fd, &ev), "dispatch flip event");
		}
		require(!i || flip.frame > last, "flip sequence advances");
		last = flip.frame;
	}
	double dt = seconds() - start;
	double expected = 12.0 * heads[h].mode.htotal * heads[h].mode.vtotal / (heads[h].mode.clock * 1000.0);
	printf("FLIP PACING head %u %.6f expected %.6f s\n", h, dt, expected);
	require(dt > expected * .7 && dt < expected * 1.8, "page flips complete at per-head software ticks");
}
static void add(drmModeAtomicReq *req, unsigned obj, unsigned type, const char *name, uint64_t value)
{
	require(drmModeAtomicAddProperty(req, obj, property(obj, type, name), value) >= 0, "atomic property");
}
static void admission(unsigned h)
{
	struct head *hd = &heads[h];
	struct buffer b = buffer(4096, 1200);
	drmModeModeInfo m = mode(1920, 60);
	m.clock = 300000; m.hdisplay = 4096; m.hsync_start = 4144;
	m.hsync_end = 4200; m.htotal = 4400;
	m.vdisplay = 1200; m.vsync_start = 1203; m.vsync_end = 1209; m.vtotal = 1250;
	snprintf(m.name, sizeof(m.name), "4096x1200");
	uint32_t blob;
	require(!drmModeCreatePropertyBlob(fd, &m, sizeof(m), &blob), "large mode blob");
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	require(req != NULL, "atomic allocation");
	add(req, hd->conn, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", hd->crtc);
	add(req, hd->crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", blob);
	add(req, hd->crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", 1);
	add(req, hd->plane, DRM_MODE_OBJECT_PLANE, "FB_ID", b.fb);
	add(req, hd->plane, DRM_MODE_OBJECT_PLANE, "CRTC_ID", hd->crtc);
	add(req, hd->plane, DRM_MODE_OBJECT_PLANE, "SRC_X", 0);
	add(req, hd->plane, DRM_MODE_OBJECT_PLANE, "SRC_Y", 0);
	add(req, hd->plane, DRM_MODE_OBJECT_PLANE, "SRC_W", (uint64_t)b.w << 16);
	add(req, hd->plane, DRM_MODE_OBJECT_PLANE, "SRC_H", (uint64_t)b.h << 16);
	add(req, hd->plane, DRM_MODE_OBJECT_PLANE, "CRTC_X", 0);
	add(req, hd->plane, DRM_MODE_OBJECT_PLANE, "CRTC_Y", 0);
	add(req, hd->plane, DRM_MODE_OBJECT_PLANE, "CRTC_W", b.w);
	add(req, hd->plane, DRM_MODE_OBJECT_PLANE, "CRTC_H", b.h);
	errno = 0;
	require(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) != 0 && errno == EINVAL,
		"reject descriptor ladder over 64 MiB without touching hardware");
	drmModeDestroyPropertyBlob(fd, blob);
	m.vdisplay = 1024; m.vsync_start = 1027; m.vsync_end = 1033; m.vtotal = 1050;
	snprintf(m.name, sizeof(m.name), "4096x1024");
	require(!drmModeCreatePropertyBlob(fd, &m, sizeof(m), &blob), "boundary mode blob");
	add(req, hd->crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", blob);
	add(req, hd->plane, DRM_MODE_OBJECT_PLANE, "SRC_H", (uint64_t)1024 << 16);
	add(req, hd->plane, DRM_MODE_OBJECT_PLANE, "CRTC_H", 1024);
	require(!drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET, NULL),
		"admit descriptor ladder exactly 64 MiB (TEST_ONLY)");
	drmModeAtomicFree(req);
	drmModeDestroyPropertyBlob(fd, blob);
	destroy(&b);
}
static void discover(void)
{
	drmModeRes *res = drmModeGetResources(fd);
	require(res && res->count_crtcs == 2 && res->count_connectors == 2, "two CRTCs and connectors");
	drmModePlaneRes *planes = drmModeGetPlaneResources(fd);
	require(planes != NULL, "plane resources");
	for (unsigned h = 0; h < 2; h++) {
		drmModeConnector *conn = drmModeGetConnector(fd, res->connectors[h]);
		require(conn && conn->connection == DRM_MODE_CONNECTED, "monitor connected");
		heads[h].conn = conn->connector_id;
		heads[h].crtc = res->crtcs[h];
		heads[h].dpms = property(heads[h].conn, DRM_MODE_OBJECT_CONNECTOR, "WILDCAT_DPMS");
		for (unsigned i = 0; i < planes->count_planes; i++) {
			drmModePlane *p = drmModeGetPlane(fd, planes->planes[i]);
			if (p && (p->possible_crtcs & (1u << h))) {
				drmModeObjectProperties *ps = drmModeObjectGetProperties(fd, p->plane_id, DRM_MODE_OBJECT_PLANE);
				for (unsigned j = 0; ps && j < ps->count_props; j++) {
					drmModePropertyRes *pr = drmModeGetProperty(fd, ps->props[j]);
					if (pr && !strcmp(pr->name, "type") && ps->prop_values[j] == DRM_PLANE_TYPE_PRIMARY)
						heads[h].plane = p->plane_id;
					if (pr) drmModeFreeProperty(pr);
				}
				if (ps) drmModeFreeObjectProperties(ps);
			}
			if (p) drmModeFreePlane(p);
		}
		require(heads[h].plane != 0, "per-head primary plane");
		drmModeFreeConnector(conn);
		heads[h].buf = buffer(1920, 1080);
	}
	drmModeFreePlaneResources(planes);
	drmModeFreeResources(res);
}
static void pan_viewport(unsigned h, const char *axis, unsigned pixels)
{
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	require(req != NULL, "allocate viewport move");
	add(req, heads[h].plane, DRM_MODE_OBJECT_PLANE, axis, (uint64_t)pixels << 16);
	healthy(); sync();
	/* No mode or FB change, and no damage supplied by this client. */
	require(!drmModeAtomicCommit(fd, req, 0, NULL), "atomic viewport move without modeset");
	drmModeAtomicFree(req);
}
static void shared_viewports(struct sample base, int vertical)
{
	struct buffer b = buffer(vertical ? 1920 : 3840, vertical ? 2160 : 1080);
	unsigned ox = vertical ? 0 : 1920, oy = vertical ? 1080 : 0;
	for (unsigned h = 0; h < 2; h++)
		for (unsigned y = 0; y < 1080; y++)
			memcpy(&b.map[(y + h * oy) * (b.pitch / 4) + h * ox],
			       &heads[h].buf.map[y * (heads[h].buf.pitch / 4)], 1920 * 4);
	for (unsigned h = 0; h < 2; h++)
		require(!drmModeSetCrtc(fd, heads[h].crtc, b.fb, h * ox, h * oy,
				      &heads[h].conn, 1, &heads[h].mode), "shared framebuffer viewport");
	struct sample s = sample(1);
	require(s.sig[0] == base.sig[0] && s.sig[1] == base.sig[1],
		vertical ? "double-high source offsets preserve per-head references" :
			   "double-wide source offsets preserve per-head references");
	pan_viewport(1, vertical ? "SRC_Y" : "SRC_X", 0);
	s = sample(1);
	require(s.sig[0] == base.sig[0] && s.sig[1] == base.sig[0], "head 1 pans to head 0 reference on unchanged framebuffer");
	pan_viewport(1, vertical ? "SRC_Y" : "SRC_X", vertical ? oy : ox);
	s = sample(1);
	require(s.sig[0] == base.sig[0] && s.sig[1] == base.sig[1], "head 1 pan back restores references");
	pan_viewport(0, vertical ? "SRC_Y" : "SRC_X", vertical ? oy : ox);
	s = sample(1);
	require(s.sig[0] == base.sig[1] && s.sig[1] == base.sig[1], "head 0 pans to head 1 reference on unchanged framebuffer");
	pan_viewport(0, vertical ? "SRC_Y" : "SRC_X", 0);
	s = sample(1);
	require(s.sig[0] == base.sig[0] && s.sig[1] == base.sig[1], "head 0 pan back restores references");
	for (unsigned y = 0; y < 1080; y++)
		for (unsigned x = 0; x < 1920; x++)
			b.map[(y + oy) * (b.pitch / 4) + ox + x] ^= 0xffffff;
	drmModeClip clip = {.x1 = ox, .y1 = oy, .x2 = ox + 1920, .y2 = oy + 1080};
	require(!drmModeDirtyFB(fd, b.fb, &clip, 1), "damage second viewport");
	s = sample(1);
	require(s.sig[0] == base.sig[0] && s.sig[1] != base.sig[1], "viewport damage isolated");
	set_mode(0, 1920, 60); set_mode(1, 1920, 60);
	s = sample(1);
	require(s.sig[0] == base.sig[0] && s.sig[1] == base.sig[1], "restore independent framebuffer references");
	destroy(&b);
}
int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	healthy(); sync();
	fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	require(fd >= 0 && !drmSetMaster(fd), "DRM master");
	require(!drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1), "atomic client");
	private_guards(fd);
	int render = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	require(render >= 0, "render node");
	private_guards(render);
	close(render);
	discover();
	paint(0, 0, 0); paint(1, 1, 0);
	set_mode(0, 1920, 60); set_mode(1, 1920, 30);
	struct sample base = sample(1), repeat = sample(1), s;
	require(base.valid[0] && base.valid[1] && base.sig[0] == repeat.sig[0] && base.sig[1] == repeat.sig[1], "stable per-Cougar references at 148.5/74.25 MHz");
	pacing(0); pacing(1); flip_pacing(0); flip_pacing(1);
	for (unsigned h = 0; h < 2; h++) {
		admission(h);
		paint(h, h, 1); s = sample(1);
		require(s.sig[h] != base.sig[h] && s.sig[1-h] == base.sig[1-h], "pixel upload isolated to one Cougar");
		unsigned inverted = s.sig[h];
		paint(h, h, 0); set_gamma(h, 1); s = sample(1);
		require(s.sig[h] == inverted && s.sig[1-h] == base.sig[1-h], "gamma matches inverted-pixel reference and isolates other head");
		set_gamma(h, 0); s = sample(1);
		require(s.sig[0] == base.sig[0] && s.sig[1] == base.sig[1], "identity gamma restores both references");
		for (unsigned p = 1; p <= 3; p++) {
			healthy(); sync();
			require(!drmModeConnectorSetProperty(fd, heads[h].conn, heads[h].dpms, p), "per-head DPMS set");
			s = sample(0);
			require((s.vtg[h] & 2) && !(s.vtg[1-h] & 2) && s.sync[h] == 3-p && s.sync[1-h] == 3 && s.sig[1-h] == base.sig[1-h], "DPMS hardware bits and other head isolated");
			require(!drmModeConnectorSetProperty(fd, heads[h].conn, heads[h].dpms, 0), "DPMS on");
			s = sample(1);
			require(s.sig[0] == base.sig[0] && s.sig[1] == base.sig[1], "DPMS restores both pixel references");
		}
		struct buffer cursor = buffer(32, 32);
		for (unsigned y = 0; y < 32; y++)
			for (unsigned x = 0; x < 32; x++)
				cursor.map[y * (cursor.pitch/4) + x] = 0xffffffff;
		require(!drmModeMoveCursor(fd, heads[h].crtc, 100, 100) &&
			!drmModeSetCursor(fd, heads[h].crtc, cursor.handle, 32, 32), "per-head hardware cursor");
		s = sample(1);
		require(s.sig[h] != base.sig[h] && s.sig[1-h] == base.sig[1-h], "cursor affects its own head only");
		require(!drmModeMoveCursor(fd, heads[h].crtc, 400, 300), "move head cursor");
		unsigned cursor_sig = s.sig[h]; s = sample(1);
		require(s.sig[h] != cursor_sig && s.sig[1-h] == base.sig[1-h], "cursor move isolated");
		require(!drmModeSetCursor(fd, heads[h].crtc, 0, 0, 0), "hide cursor");
		s = sample(1);
		require(s.sig[0] == base.sig[0] && s.sig[1] == base.sig[1], "cursor hide restores references");
		destroy(&cursor);
	}
	set_mode(0, 1280, 60); s = sample(1);
	require(s.sig[1] == base.sig[1], "head-0 clock change preserves head 1");
	set_mode(0, 1920, 60); s = sample(1);
	require(s.sig[0] == base.sig[0] && s.sig[1] == base.sig[1], "head-0 mode restores reference");
	set_mode(1, 1280, 60); s = sample(1);
	require(s.sig[0] == base.sig[0], "head-1 clock change preserves head 0");
	set_mode(1, 1920, 60); s = sample(1);
	require(s.sig[0] == base.sig[0] && s.sig[1] == base.sig[1], "head-1 mode restores reference at 148.5 MHz");
	shared_viewports(base, 0); shared_viewports(base, 1);
	set_mode(0, 1280, 60); sample(1);
	healthy();
	drmDropMaster(fd);
	close(fd);
	printf("PASS: dual-head gate (%d checks)\n", checks);
	return 0;
}
