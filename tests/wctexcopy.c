/*
 * wctexcopy -- ABI 1.60: one file's render target copied by the engine into
 * another file's texture.
 *
 * This is the accelerated composition transport. The path it replaces reads the
 * target back into a shared buffer and has the consumer upload it again, which
 * measured ~8 Mpixel/s and put 88% of a compositor's CPU in pixel unpacking.
 * The copy stays in VRAM and performs the split-across-two-Cougars to mirrored
 * transform in silicon.
 *
 * Two render nodes, no primary node and no authentication anywhere:
 *
 *   producer  binds a render target, clears it to a known colour, and names the
 *             target with a GEM object it exports through PRIME;
 *   consumer  imports that fd, allocates a texture of its own, asks for the
 *             copy, and reads the texture back.
 *
 * The boundaries matter as much as the copy: a handle that names no target must
 * be refused, and so must a destination that is not the caller's own texture --
 * a file may only ever sample what it allocated.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>

#include "../wildcat_drm.h"

#define TEX_W 64
#define TEX_H 64
#define CLEAR_COLOUR 0x003e7fc1u

static int failures;

static void fail(const char *what)
{
	fprintf(stderr, "FAIL: %s\n", what);
	failures++;
}

static void ok(const char *what)
{
	printf("PASS: %s\n", what);
}

int main(void)
{
	struct drm_wildcat_render_target rt = {0};
	struct drm_wildcat_gem_create create = {0};
	struct drm_wildcat_texture tex = {0};
	struct drm_wildcat_texcopy copy = {0};
	struct drm_wildcat_clear clear = {0};
	struct drm_wildcat_submit frame = {
		.size = sizeof(frame),
		.op = DRM_WILDCAT_SUBMIT_FRAME,
	};
	int producer, consumer, dmafd = -1;
	uint32_t imported = 0, address, cookie;
	uint32_t *texels;
	size_t i, wrong = 0;

	producer = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	consumer = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	if (producer < 0 || consumer < 0) {
		fprintf(stderr, "FAIL: cannot open the render node\n");
		return 1;
	}

	/* --- producer: a target, cleared, named by a GEM object --- */
	rt.size = sizeof(rt);
	rt.op = DRM_WILDCAT_RENDER_TARGET_CREATE;
	rt.width = TEX_W;
	rt.height = TEX_H;
	if (drmIoctl(producer, DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt)) {
		fprintf(stderr, "FAIL: RENDER_TARGET CREATE: %s\n", strerror(errno));
		return 1;
	}
	{
		cookie = rt.cookie;

		memset(&rt, 0, sizeof(rt));
		rt.size = sizeof(rt);
		rt.op = DRM_WILDCAT_RENDER_TARGET_BIND;
		rt.cookie = cookie;
		if (drmIoctl(producer, DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt)) {
			fprintf(stderr, "FAIL: RENDER_TARGET BIND: %s\n", strerror(errno));
			return 1;
		}

		clear.size = sizeof(clear);
		clear.buffers = DRM_WILDCAT_CLEAR_COLOR;
		clear.color = CLEAR_COLOUR;
		if (drmIoctl(producer, DRM_IOCTL_WILDCAT_CLEAR, &clear)) {
			fprintf(stderr, "FAIL: CLEAR: %s\n", strerror(errno));
			return 1;
		}

		create.size = 4096;
		if (drmIoctl(producer, DRM_IOCTL_WILDCAT_GEM_CREATE, &create)) {
			fprintf(stderr, "FAIL: GEM_CREATE: %s\n", strerror(errno));
			return 1;
		}

		memset(&rt, 0, sizeof(rt));
		rt.size = sizeof(rt);
		rt.op = DRM_WILDCAT_RENDER_TARGET_ATTACH_GEM;
		rt.cookie = cookie;
		rt.gem_handle = create.handle;
		if (drmIoctl(producer, DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt))
			fail("ATTACH_GEM");
		else
			ok("target named by a GEM object");
	}

	if (drmPrimeHandleToFD(producer, create.handle, DRM_CLOEXEC, &dmafd)) {
		fprintf(stderr, "FAIL: PRIME export: %s\n", strerror(errno));
		return 1;
	}
	if (drmPrimeFDToHandle(consumer, dmafd, &imported)) {
		fprintf(stderr, "FAIL: PRIME import: %s\n", strerror(errno));
		return 1;
	}
	ok("the naming object crossed to a second render node");

	/* --- consumer: its own texture, then the copy --- */
	tex.size = sizeof(tex);
	tex.op = DRM_WILDCAT_TEX_ALLOC;
	tex.format = DRM_WILDCAT_TEX_FORMAT_RGBA8;
	tex.target = DRM_WILDCAT_TEX_TARGET_2D;
	tex.width = TEX_W;
	tex.height = TEX_H;
	tex.depth = 1;
	if (drmIoctl(consumer, DRM_IOCTL_WILDCAT_TEXTURE, &tex)) {
		fprintf(stderr, "FAIL: TEX_ALLOC: %s\n", strerror(errno));
		return 1;
	}
	address = tex.address;

	copy.size = sizeof(copy);
	copy.src_gem_handle = imported;
	copy.dst_address = address;
	copy.tex_width = TEX_W;
	copy.tex_height = TEX_H;
	copy.width = TEX_W;
	copy.height = TEX_H;
	errno = 0;
	if (!drmIoctl(consumer, DRM_IOCTL_WILDCAT_TEXCOPY, &copy))
		fail("live target copied without a completed-frame token");
	else if (errno != EBUSY)
		fail("unfinished live target was refused, but not with EBUSY");
	else
		ok("unfinished live target is refused without engine work");
	if (drmIoctl(producer, DRM_IOCTL_WILDCAT_SUBMIT, &frame)) {
		fprintf(stderr, "FAIL: SUBMIT_FRAME: %s\n", strerror(errno));
		return 1;
	}
	if (drmIoctl(consumer, DRM_IOCTL_WILDCAT_TEXCOPY, &copy)) {
		fprintf(stderr, "FAIL: TEXCOPY: %s\n", strerror(errno));
		return 1;
	}
	ok("engine copy accepted across the two files");

	memset(&rt, 0, sizeof(rt));
	rt.size = sizeof(rt);
	rt.op = DRM_WILDCAT_RENDER_TARGET_ATTACH_GEM;
	rt.cookie = cookie;
	rt.gem_handle = create.handle;
	if (drmIoctl(producer, DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt))
		fail("repeat ATTACH_GEM");
	else if (rt.copies)
		fail("a non-leased TEXCOPY incorrectly disabled producer staging");
	else
		ok("a non-leased target continues to require producer staging");

	if (drmIoctl(producer, DRM_IOCTL_WILDCAT_CLEAR, &clear)) {
		fprintf(stderr, "FAIL: second CLEAR: %s\n", strerror(errno));
		return 1;
	}
	errno = 0;
	if (!drmIoctl(consumer, DRM_IOCTL_WILDCAT_TEXCOPY, &copy))
		fail("next-frame write did not consume the completed-frame token");
	else if (errno != EBUSY)
		fail("copy after next-frame write was refused, but not with EBUSY");
	else
		ok("the next target write consumes the completed-frame token");
	if (drmIoctl(producer, DRM_IOCTL_WILDCAT_SUBMIT, &frame) ||
	    drmIoctl(consumer, DRM_IOCTL_WILDCAT_TEXCOPY, &copy)) {
		fprintf(stderr, "FAIL: second FRAME/TEXCOPY: %s\n", strerror(errno));
		return 1;
	}
	ok("a new completed-frame token enables the next copy");

	texels = calloc((size_t)TEX_W * TEX_H, sizeof(*texels));
	if (!texels)
		return 1;
	memset(&tex, 0, sizeof(tex));
	tex.size = sizeof(tex);
	tex.op = DRM_WILDCAT_TEX_READBACK;
	tex.format = DRM_WILDCAT_TEX_FORMAT_RGBA8;
	tex.target = DRM_WILDCAT_TEX_TARGET_2D;
	tex.width = TEX_W;
	tex.height = TEX_H;
	tex.depth = 1;
	tex.address = address;
	tex.data = (uintptr_t)texels;
	tex.data_size = (uint64_t)TEX_W * TEX_H * 4;
	if (drmIoctl(consumer, DRM_IOCTL_WILDCAT_TEXTURE, &tex)) {
		fprintf(stderr, "FAIL: TEX_READBACK: %s\n", strerror(errno));
		return 1;
	}

	/*
	 * CLEAR takes a canonical ARGB word and TEX_READBACK returns RGBA
	 * texels, so the same colour is the same bytes rotated by one: compare
	 * the converted value rather than assuming they share a layout. An
	 * earlier version of this test read 3e7fc100 against 003e7fc1 and
	 * called a working copy a failure.
	 */
	{
		const uint32_t want = ((CLEAR_COLOUR & 0x00ffffffu) << 8) |
				      ((CLEAR_COLOUR >> 24) & 0xffu);

		for (i = 0; i < (size_t)TEX_W * TEX_H; i++)
			if ((texels[i] & 0xffffff00u) != (want & 0xffffff00u))
				wrong++;
		if (wrong) {
			fprintf(stderr,
				"FAIL: %zu of %d texels are not the cleared "
				"colour (first %08x, wanted %08x)\n",
				wrong, TEX_W * TEX_H, texels[0], want);
			failures++;
		} else {
			printf("PASS: every copied texel carries the producer's "
			       "clear colour (%08x -> %08x)\n",
			       CLEAR_COLOUR, texels[0]);
		}
	}

	/* --- the boundaries --- */
	{
		struct drm_wildcat_gem_create plain = { .size = 4096 };
		uint32_t stranger = 0;
		int fd2 = -1;

		if (!drmIoctl(producer, DRM_IOCTL_WILDCAT_GEM_CREATE, &plain) &&
		    !drmPrimeHandleToFD(producer, plain.handle, DRM_CLOEXEC, &fd2) &&
		    !drmPrimeFDToHandle(consumer, fd2, &stranger)) {
			copy.src_gem_handle = stranger;
			copy.dst_address = address;
			errno = 0;
			if (!drmIoctl(consumer, DRM_IOCTL_WILDCAT_TEXCOPY, &copy))
				fail("a GEM object naming no target was copied from");
			else if (errno != ENOENT)
				fail("a GEM object naming no target was refused, "
				     "but not with ENOENT");
			else
				ok("a GEM object naming no target is refused");
		}
		if (fd2 >= 0)
			close(fd2);
	}
	{
		/* The producer's own texture address is not the consumer's. */
		struct drm_wildcat_texture other = {0};

		other.size = sizeof(other);
		other.op = DRM_WILDCAT_TEX_ALLOC;
		other.format = DRM_WILDCAT_TEX_FORMAT_RGBA8;
		other.target = DRM_WILDCAT_TEX_TARGET_2D;
		other.width = TEX_W;
		other.height = TEX_H;
		other.depth = 1;
		if (!drmIoctl(producer, DRM_IOCTL_WILDCAT_TEXTURE, &other)) {
			copy.src_gem_handle = imported;
			copy.dst_address = other.address;
			errno = 0;
			if (!drmIoctl(consumer, DRM_IOCTL_WILDCAT_TEXCOPY, &copy))
				fail("copied into ANOTHER file's texture");
			else if (errno != EACCES)
				fail("another file's texture was refused, but not "
				     "with EACCES");
			else
				ok("another file's texture is refused");
		}
	}

	printf("SUMMARY: %d failure(s); two render nodes, no primary and no auth\n",
	       failures);
	return failures ? 1 : 0;
}
