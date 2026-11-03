// SPDX-License-Identifier: MIT
/* KMS gamma/DPMS witness. Uses DRM and guarded debugfs, never a user BAR map.
 * Run with X down; the original CRTC is restored on every normal exit.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

static int fd, failures;
static uint32_t crtc_id, connector_id, gamma_id, dpms_id;
static uint32_t *pixels, pitch, width, height, fb_id;
static uint32_t initial_gamma, initial_dpms;

static void check(int ok, const char *name)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
	failures += !ok;
}

static uint32_t property(uint32_t object, uint32_t type, const char *name)
{
	drmModeObjectPropertiesPtr props = drmModeObjectGetProperties(fd, object, type);
	uint32_t id = 0;

	if (!props)
		return 0;
	for (uint32_t i = 0; i < props->count_props; i++) {
		drmModePropertyPtr p = drmModeGetProperty(fd, props->props[i]);

		if (p && !strcmp(p->name, name)) {
			id = p->prop_id;
			if (!strcmp(name, "GAMMA_LUT"))
				initial_gamma = props->prop_values[i];
			if (!strcmp(name, "WILDCAT_DPMS"))
				initial_dpms = props->prop_values[i];
		}
		if (p)
			drmModeFreeProperty(p);
	}
	drmModeFreeObjectProperties(props);
	return id;
}

static int gamma_blob(const void *data, size_t bytes, int test_only)
{
	drmModeAtomicReqPtr req = drmModeAtomicAlloc();
	uint32_t blob = 0;
	int ret = -1;

	if (!req || (data && drmModeCreatePropertyBlob(fd, data, bytes, &blob)))
		goto out;
	if (drmModeAtomicAddProperty(req, crtc_id, gamma_id, blob) < 0)
		goto out;
	ret = drmModeAtomicCommit(fd, req, test_only ? DRM_MODE_ATOMIC_TEST_ONLY : 0, NULL);
out:
	if (blob)
		drmModeDestroyPropertyBlob(fd, blob);
	if (req)
		drmModeAtomicFree(req);
	return ret;
}

static int signature(uint32_t *value)
{
	FILE *f = fopen("/sys/kernel/debug/dri/0/wildcat_misr", "r");
	char line[200];
	unsigned int count = 0, previous = 0;
	int bad = 0;

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		unsigned int i, raw, sig, valid;

		if (sscanf(line, "misr[%u] %x sig=%x valid=%u", &i, &raw, &sig, &valid) != 4)
			continue;
		if (!valid || (count > 1 && previous != sig))
			bad = 1;
		previous = sig;
		count++;
	}
	bad |= ferror(f) || count != 4;
	fclose(f);
	*value = previous;
	printf("MISR %08x (%u samples, stable=%d)\n", previous, count, !bad);
	return bad ? -1 : 0;
}

static void paint(int inverted)
{
	for (uint32_t y = 0; y < height; y++)
		for (uint32_t x = 0; x < width; x++) {
			uint32_t c = ((x & 255) << 16) | ((y & 255) << 8) | ((x + y) & 255);

			pixels[y * (pitch / 4) + x] = inverted ? c ^ 0xffffff : c;
		}
	drmModeClip clip = { .x2 = width, .y2 = height };
	check(!drmModeDirtyFB(fd, fb_id, &clip, 1), "upload pattern");
	usleep(100000);
}

static uint32_t display_reg(uint32_t offset)
{
	FILE *f = fopen("/sys/kernel/debug/dri/0/wildcat_display", "r");
	unsigned int reg, value, result = UINT32_MAX;

	if (!f)
		return result;
	while (fscanf(f, "%x %x", &reg, &value) == 2)
		if (reg == offset)
			result = value;
	fclose(f);
	return result;
}

int main(int argc, char **argv)
{
	struct drm_mode_create_dumb cd = { .bpp = 32 };
	struct drm_mode_map_dumb md = { 0 };
	drmModeModeInfo mode;
	drmModeCrtcPtr saved;
	drmModeResPtr res;
	drmModeConnectorPtr conn;
	drmModePropertyBlobPtr saved_gamma = NULL;
	struct drm_color_lut lut[256];
	uint16_t ramp[256], readback[256 * 3];
	uint16_t saved_ramp[256 * 3];
	uint32_t direct = 0, identity = 0, inverse = 0, expected = 0;
	int ret = 1;

	setvbuf(stdout, NULL, _IOLBF, 0);
	fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (fd < 0 || drmSetMaster(fd) || drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1)) {
		perror("DRM master/atomic (stop X first)");
		return 1;
	}
	res = drmModeGetResources(fd);
	if (!res || !res->count_crtcs || !res->count_connectors)
		return 1;
	crtc_id = res->crtcs[0];
	connector_id = res->connectors[0];
	saved = drmModeGetCrtc(fd, crtc_id);
	conn = drmModeGetConnector(fd, connector_id);
	if (!saved || !conn || !conn->count_modes)
		return 1;
	mode = conn->modes[0];
	if (argc > 1 && !strcmp(argv[1], "interlace")) {
		int found = 0;

		for (int i = 0; i < conn->count_modes; i++)
			if (conn->modes[i].flags & DRM_MODE_FLAG_INTERLACE) {
				mode = conn->modes[i];
				found = 1;
				break;
			}
		if (!found) {
			fprintf(stderr, "No admitted EDID interlaced timing\n");
			return 1;
		}
	}
	/* Deliberate generator-only large-mode lab; this monitor need not lock.
	 * Same known porch/sync widths, 60 Hz nominal. Restored below.
	 */
	if (argc > 1 && !strcmp(argv[1], "large")) {
		mode.hdisplay = 1920;
		mode.hsync_start = 2008;
		mode.hsync_end = 2052;
		mode.htotal = 2200;
		mode.vdisplay = 1600;
		mode.vsync_start = 1604;
		mode.vsync_end = 1609;
		mode.vtotal = 1645;
		mode.clock = 217140;
		mode.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC;
		snprintf(mode.name, sizeof(mode.name), "1920x1600-lab");
	}
	if (argc > 1 && !strcmp(argv[1], "wide")) {
		mode.hdisplay = 2304;
		mode.hsync_start = 2392;
		mode.hsync_end = 2436;
		mode.htotal = 2600;
		mode.vdisplay = 1024;
		mode.vsync_start = 1028;
		mode.vsync_end = 1033;
		mode.vtotal = 1065;
		mode.clock = 166140;
		mode.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC;
		snprintf(mode.name, sizeof(mode.name), "2304x1024-lab");
	}
	width = cd.width = mode.hdisplay;
	height = cd.height = mode.vdisplay;
	printf("Testing %s %ux%u clock %u flags %x; max %ux%u\n", mode.name,
	       width, height, mode.clock, mode.flags, res->max_width, res->max_height);
	gamma_id = property(crtc_id, DRM_MODE_OBJECT_CRTC, "GAMMA_LUT");
	dpms_id = property(connector_id, DRM_MODE_OBJECT_CONNECTOR, "WILDCAT_DPMS");
	check(gamma_id != 0, "GAMMA_LUT property");
	check(saved->gamma_size == 256, "legacy gamma size 256");
	check(dpms_id != 0, "four-state DPMS property");
	if (initial_gamma)
		saved_gamma = drmModeGetPropertyBlob(fd, initial_gamma);
	if ((initial_gamma && !saved_gamma) ||
	    drmModeCrtcGetGamma(fd, crtc_id, 256, saved_ramp,
			    saved_ramp + 256, saved_ramp + 512))
		goto out;
	if (!gamma_id || drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd))
		goto out;
	pitch = cd.pitch;
	if (drmModeAddFB(fd, width, height, 24, 32, pitch, cd.handle, &fb_id))
		goto out;
	md.handle = cd.handle;
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &md))
		goto out;
	pixels = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, md.offset);
	if (pixels == MAP_FAILED)
		goto out;
	if (dpms_id)
		drmModeConnectorSetProperty(fd, connector_id, dpms_id, DRM_MODE_DPMS_ON);
	sync();
	if (drmModeSetCrtc(fd, crtc_id, fb_id, 0, 0, &connector_id, 1, &mode)) {
		perror("set mode");
		goto restore;
	}
	{
		FILE *f = fopen("/sys/kernel/debug/dri/0/wildcat_display", "r");
		char line[256];

		if (f) {
			while (fgets(line, sizeof(line), f))
				fputs(line, stdout);
			fclose(f);
		}
	}
	if (mode.flags & DRM_MODE_FLAG_INTERLACE) {
		struct timespec start, end;
		drmVBlank vb = { .request = { .type = DRM_VBLANK_RELATIVE, .sequence = 1 } };
		int ok = 1;

		clock_gettime(CLOCK_MONOTONIC, &start);
		for (int i = 0; i < 60; i++) {
			vb.request.type = DRM_VBLANK_RELATIVE;
			vb.request.sequence = 1;
			if (drmWaitVBlank(fd, &vb)) {
				ok = 0;
				break;
			}
		}
		clock_gettime(CLOCK_MONOTONIC, &end);
		double elapsed = end.tv_sec - start.tv_sec + (end.tv_nsec - start.tv_nsec) * 1e-9;

		printf("interlaced retrace rate %.3f Hz\n", 60 / elapsed);
		double nominal = mode.clock * 1000.0 / mode.htotal / mode.vtotal;

		check(ok && 60 / elapsed > nominal * .94 && 60 / elapsed < nominal * 1.06,
		      "60 full-frame interlaced vblank events at the expected rate");
	}
	check(!gamma_blob(NULL, 0, 0), "atomic gamma bypass");
	paint(0);
	check(!signature(&direct), "direct scanout signature");
	for (int i = 0; i < 256; i++) {
		ramp[i] = i * 257;
		lut[i] = (struct drm_color_lut) { ramp[i], ramp[i], ramp[i], 0 };
	}
	check(!gamma_blob(lut, sizeof(lut), 0), "atomic identity LUT");
	check(!signature(&identity) && identity == direct, "identity is bit-exact with bypass");
	check(gamma_blob(lut, sizeof(lut) - sizeof(lut[0]), 1) != 0 && errno == EINVAL,
	      "reject 255 entries");
	check(gamma_blob(lut, sizeof(lut) - 1, 1) != 0 && errno == EINVAL,
	      "reject partial LUT entry");
	check(!gamma_blob(NULL, 0, 0), "restore bypass");
	paint(1);
	check(!signature(&expected), "direct inverted reference");
	paint(0);
	for (int i = 0; i < 256; i++)
		ramp[i] = (255 - i) * 257;
	check(!drmModeCrtcSetGamma(fd, crtc_id, 256, ramp, ramp, ramp), "legacy inverse gamma");
	check(!drmModeCrtcGetGamma(fd, crtc_id, 256, readback, readback + 256,
				 readback + 512) && !memcmp(ramp, readback, sizeof(ramp)),
	      "legacy gamma readback");
	check(!signature(&inverse) && inverse == expected && inverse != direct,
	      "legacy gamma matches actual inverted scanout");
	check(!drmModeSetCrtc(fd, crtc_id, 0, 0, 0, NULL, 0, NULL), "disable CRTC");
	check(gamma_blob(lut, sizeof(lut) - 1, 1) != 0 && errno == EINVAL,
	      "reject malformed LUT while inactive");
	check(!drmModeSetCrtc(fd, crtc_id, fb_id, 0, 0, &connector_id, 1, &mode), "re-enable CRTC");
	check(!signature(&identity) && identity == inverse, "gamma survives disable/enable");
	check(!gamma_blob(NULL, 0, 0), "clear gamma after witness");
	check(!signature(&identity) && identity == direct, "cleared LUT restores direct pixels");
	if (dpms_id) {
		uint32_t vtg = display_reg(0x80ec);

		for (uint32_t p = DRM_MODE_DPMS_STANDBY; p <= DRM_MODE_DPMS_OFF; p++) {
			char label[80];

			sync();
			check(!drmModeConnectorSetProperty(fd, connector_id, dpms_id, p), "DPMS set");
			usleep(200000);
			snprintf(label, sizeof(label), "DPMS %u: sync enables and VTG blank", p);
			check(display_reg(0x80e4) == 3 - p &&
			      display_reg(0x80ec) == (vtg | 2), label);
			check(!drmModeConnectorSetProperty(fd, connector_id, dpms_id, 0), "DPMS On");
			check(display_reg(0x80e4) == 3 && display_reg(0x80ec) == vtg,
			      "On restores timing control exactly");
			check(!signature(&identity) && identity == direct,
			      "On restores actual scanout without modeset");
		}
	}
	ret = failures != 0;
	if (getenv("WC_DISPLAY_HOLD"))
		sleep(atoi(getenv("WC_DISPLAY_HOLD")));
restore:
	if (dpms_id)
		drmModeConnectorSetProperty(fd, connector_id, dpms_id, 0);
	drmModeCrtcSetGamma(fd, crtc_id, 256, saved_ramp,
			    saved_ramp + 256, saved_ramp + 512);
	if (saved_gamma)
		gamma_blob(saved_gamma->data, saved_gamma->length, 0);
	else
		gamma_blob(NULL, 0, 0);
	if (saved->mode_valid)
		drmModeSetCrtc(fd, crtc_id, saved->buffer_id, saved->x, saved->y,
			       &connector_id, 1, &saved->mode);
	else
		drmModeSetCrtc(fd, crtc_id, 0, 0, 0, NULL, 0, NULL);
	if (dpms_id)
		drmModeConnectorSetProperty(fd, connector_id, dpms_id, initial_dpms);
out:
	if (fb_id)
		drmModeRmFB(fd, fb_id);
	if (pixels && pixels != MAP_FAILED)
		munmap(pixels, cd.size);
	if (cd.handle) {
		struct drm_mode_destroy_dumb destroy = { .handle = cd.handle };

		drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
	}
	drmModeFreeConnector(conn);
	if (saved_gamma)
		drmModeFreePropertyBlob(saved_gamma);
	drmModeFreeCrtc(saved);
	drmModeFreeResources(res);
	close(fd);
	printf("wcdisplay: %s (%d failures)\n", ret ? "FAIL" : "PASS", failures);
	return ret;
}
