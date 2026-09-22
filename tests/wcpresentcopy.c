// SPDX-License-Identifier: MIT
/* Opt-in PRESENT_COPY probe. X/BQS must be stopped; this takes DRM master.
 * No mode changes. Exercise both hidden images and the handle/lifetime gates.
 * Solid colours do NOT prove orientation; that requires the patterned arm. */
#include <errno.h>
#include <endian.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include "../wildcat_drm.h"
#include "../wildcat_3d_client.h"

static int failures;

static int call(int fd, unsigned long request, void *args, const char *what)
{
	if (!drmIoctl(fd, request, args))
		return 0;
	fprintf(stderr, "FAIL: %s: %s\n", what, strerror(errno));
	failures++;
	return -1;
}

static void refused(int fd, struct drm_wildcat_present_copy *copy,
		    int expected, const char *what)
{
	int ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_PRESENT_COPY, copy);
	int error = ret ? errno : 0;
	printf("%s: %s (errno %d, expected %d)\n",
	       ret && error == expected ? "PASS" : "FAIL", what, error, expected);
	if (!ret || error != expected)
		failures++;
}

static int pattern(int fd, uint32_t width, uint32_t height)
{
	uint32_t words[256], le[256], i;
	struct wc3c_entry entries[64];
	struct wc3c_stream stream = { .words = words, .capacity = 256,
		.entries = entries, .entry_capacity = 64 };
	const float vertices[] = {
		1, 0, 0, -0.9f, -0.9f, 0,
		1, 0, 0,  0.1f, -0.9f, 0,
		1, 0, 0, -0.9f,  0.3f, 0,
	};
	struct drm_wildcat_submit submit = { .size = sizeof(submit),
		.op = DRM_WILDCAT_SUBMIT_DRAW, .commands = (uintptr_t)le,
		.entries = (uintptr_t)entries };
	struct drm_wildcat_submit finish = { .size = sizeof(finish),
		.op = DRM_WILDCAT_SUBMIT_FINISH };

	if (wc3c_build_draw(&stream, width, height, vertices, 3)) {
		failures++;
		return -1;
	}
	for (i = 0; i < stream.count; i++)
		le[i] = htole32(words[i]);
	submit.command_words = stream.count;
	submit.num_entries = stream.entry_count;
	return call(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit, "asymmetric triangle") ||
	       call(fd, DRM_IOCTL_WILDCAT_SUBMIT, &finish, "finish triangle");
}

int main(void)
{
	struct drm_wildcat_present_copy copy = { .size = sizeof(copy) };
	struct drm_wildcat_submit db = { .size = sizeof(db),
		.op = DRM_WILDCAT_SUBMIT_DOUBLE_BUFFER,
		.flags = DRM_WILDCAT_DOUBLE_BUFFER_ENABLE };
	struct drm_wildcat_submit swap = { .size = sizeof(swap),
		.op = DRM_WILDCAT_SUBMIT_SWAP };
	struct drm_wildcat_render_target rt = { .size = sizeof(rt),
		.op = DRM_WILDCAT_RENDER_TARGET_CREATE };
	struct drm_wildcat_gem_create gem = { .size = 4096 };
	drmModeRes *res;
	uint32_t cookie = 0, handle = 0;
	int producer = -1, consumer = -1, dmafd = -1, i, frame;
	int patterned = getenv("WC_PRESENT_PATTERN") != NULL;

	setvbuf(stdout, NULL, _IOLBF, 0);
	consumer = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	producer = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	if (consumer < 0 || producer < 0 || drmSetMaster(consumer)) {
		perror("open nodes / DRM master (stop X/BQS first)");
		failures++;
		goto out;
	}
	res = drmModeGetResources(consumer);
	if (!res) {
		failures++;
		goto out;
	}
	for (i = 0; i < res->count_crtcs; i++) {
		drmModeCrtc *crtc = drmModeGetCrtc(consumer, res->crtcs[i]);
		if (crtc && crtc->mode_valid) {
			copy.width = crtc->mode.hdisplay;
			copy.height = crtc->mode.vdisplay;
		}
		drmModeFreeCrtc(crtc);
	}
	drmModeFreeResources(res);
	if (!copy.width || !copy.height) {
		fprintf(stderr, "FAIL: no active CRTC\n");
		failures++;
		goto out;
	}
	printf("Active display %ux%u\n", copy.width, copy.height);
	if (call(consumer, DRM_IOCTL_WILDCAT_SUBMIT, &db, "double buffer"))
		goto out;
	if (getenv("WC_PRESENT_IMAGE0")) {
		struct drm_wildcat_clear clear = { .size = sizeof(clear),
			.buffers = DRM_WILDCAT_CLEAR_COLOR, .color = 0x00112233 };
		if (call(consumer, DRM_IOCTL_WILDCAT_CLEAR, &clear, "prime image1") ||
		    call(consumer, DRM_IOCTL_WILDCAT_SUBMIT, &swap, "prime swap"))
			goto out;
		printf("Primed one swap: first copy targets IMAGE0\n");
	}
	rt.width = copy.width;
	rt.height = copy.height;
	if (call(producer, DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt, "create"))
		goto out;
	cookie = rt.cookie;
	rt = (struct drm_wildcat_render_target) {
		.size = sizeof(rt), .op = DRM_WILDCAT_RENDER_TARGET_BIND,
		.cookie = cookie };
	if (call(producer, DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt, "bind") ||
	    call(producer, DRM_IOCTL_WILDCAT_GEM_CREATE, &gem, "name GEM"))
		goto out;
	rt.op = DRM_WILDCAT_RENDER_TARGET_ATTACH_GEM;
	rt.gem_handle = gem.handle;
	if (call(producer, DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt, "attach"))
		goto out;
	if (drmPrimeHandleToFD(producer, gem.handle, DRM_CLOEXEC, &dmafd) ||
	    drmPrimeFDToHandle(consumer, dmafd, &handle)) {
		perror("PRIME share");
		failures++;
		goto out;
	}
	copy.src_gem_handle = handle;
	for (frame = 0; frame < 4; frame++) {
		const uint32_t colors[] = { 0x003e7fc1, 0x00d24b19,
					    0x004eb729, 0x009d23e8 };
		struct drm_wildcat_clear clear = { .size = sizeof(clear),
			.buffers = DRM_WILDCAT_CLEAR_COLOR, .color = colors[frame] };
		int wrong = 0;
		uint32_t samples[9];

		if (call(producer, DRM_IOCTL_WILDCAT_CLEAR, &clear, "source clear"))
			goto out;
		if (patterned && pattern(producer, copy.width, copy.height))
			goto out;
		{
			uint32_t pixel = 0;
			struct drm_wildcat_readback read = { .size = sizeof(read),
				.x = copy.width / 2, .y = copy.height / 2,
				.width = 1, .height = 1, .data = (uintptr_t)&pixel,
				.data_size = sizeof(pixel) };
			if (call(producer, DRM_IOCTL_WILDCAT_READBACK, &read, "read source"))
				goto out;
			printf("Source centre = %08x, expected %08x\n", pixel, colors[frame]);
			if ((pixel & 0xffffff) != colors[frame]) {
				failures++;
				goto out;
			}
		}
		for (i = 0; i < 9; i++) {
			struct drm_wildcat_readback read = { .size = sizeof(read),
				.x = (i % 3 + 1) * copy.width / 4,
				.y = (i / 3 + 1) * copy.height / 4,
				.width = 1, .height = 1, .data = (uintptr_t)&samples[i],
				.data_size = sizeof(samples[i]) };
			if (call(producer, DRM_IOCTL_WILDCAT_READBACK, &read, "source grid"))
				goto out;
		}
		if (patterned) {
			int red = 0;
			for (i = 0; i < 9; i++)
				red += (samples[i] & 0xffffff) == 0xff0000;
			if (!red || red == 9) {
				printf("FAIL: asymmetric source pattern has %d/9 red samples\n", red);
				failures++;
				goto out;
			}
			printf("Pattern source: %d/9 red samples\n", red);
		}
		if (call(consumer, DRM_IOCTL_WILDCAT_PRESENT_COPY, &copy, "present copy"))
			goto out;
		for (i = 0; i < 9; i++) {
			uint32_t pixel = 0;
			struct drm_wildcat_readback read = { .size = sizeof(read),
				.x = patterned ? (i % 3 + 1) * copy.width / 4 :
					(i % 3) * (copy.width - 1) / 2,
				.y = patterned ? (i / 3 + 1) * copy.height / 4 :
					(i / 3) * (copy.height - 1) / 2,
				.width = 1, .height = 1, .data = (uintptr_t)&pixel,
				.data_size = sizeof(pixel) };
			if (call(consumer, DRM_IOCTL_WILDCAT_READBACK, &read, "read hidden image"))
				goto out;
			uint32_t expected = patterned ? samples[i] & 0xffffff : colors[frame];
			if ((pixel & 0xffffff) != expected) {
				printf("pixel %u,%u = %08x wanted %08x\n",
				       read.x, read.y, pixel, expected);
				wrong++;
			}
		}
		printf("%s: frame %d, hidden image, %d/9 wrong samples\n",
		       wrong ? "FAIL" : "PASS", frame, wrong);
		if (wrong) {
			failures++;
			goto out;
		}
		if (call(consumer, DRM_IOCTL_WILDCAT_SUBMIT, &swap, "swap"))
			goto out;
	}
	refused(producer, &copy, EACCES, "render node cannot present");
	copy.flags = 1;
	refused(consumer, &copy, EINVAL, "unknown flag");
	copy.flags = 0;
	copy.width--;
	refused(consumer, &copy, EINVAL, "mismatching source dimensions");
	copy.width++;
	copy.src_gem_handle = 0;
	refused(consumer, &copy, ENOENT, "missing handle");
	copy.src_gem_handle = handle;
	rt.op = DRM_WILDCAT_RENDER_TARGET_UNBIND;
	rt.gem_handle = 0;
	if (call(producer, DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt, "unbind"))
		goto out;
	refused(consumer, &copy, ESTALE, "unbound source");
	rt.op = DRM_WILDCAT_RENDER_TARGET_DESTROY;
	if (call(producer, DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt, "destroy"))
		goto out;
	refused(consumer, &copy, ENOENT, "destroyed source");
out:
	if (dmafd >= 0)
		close(dmafd);
	if (producer >= 0)
		close(producer);
	if (consumer >= 0)
		close(consumer);
	printf("SUMMARY: %d failure(s)\n", failures);
	return failures ? 1 : 0;
}
