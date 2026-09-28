/*
 * wcsnapwide -- probe: an engine copy into a texture wider than 1024 texels.
 *
 * Every composited hang so far had a client wider than 1024 pixels, whose
 * power-of-two texture is therefore 2048 wide; every clean run was 1024 wide or
 * less.  The copy (ICDCopyTexels, the TEXCOPY / SNAPSHOT COPY packet) writes
 * into the texture as a render destination, and was only ever proven into
 * 64x64 and 1024x512 textures.  This separates the two candidate limits:
 *
 *   control  1024x720 target -> 1024x1024 texture
 *   dst2048  1024x720 target -> 2048x1024 texture   (wide destination)
 *   copy1280 1280x720 target -> 2048x1024 texture   (wide copy)
 *
 * Each case CLEARs a render-node target, ATTACHes the texture to a buffer as its
 * snapshot, COPYs, FINISHes, and reads back a 64x64 corner.  A case that wedges
 * the engine does not return: the banner printed (and synced) before it names
 * it.  Run with X down; the card may need a power cycle afterwards.
 *
 * All three survived, alone: the composited hang needs a real game's rendering
 * as well.  The kernel now refuses a copy into a texture wider than
 * WC_ENGINE_COPY_MAX_WIDTH (1024) with E2BIG, so against it the two wide cases
 * report that refusal and pass -- the probe then shows the stopgap is in
 * force.  A kernel without it copies, as the probe was first run.
 *
 *   usage: wcsnapwide [control|dst2048|copy1280|all]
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

#define COLOUR 0x00c03a7fu	/* ARGB */

static int fd, failures;

static int ioc(unsigned long req, void *arg)
{
	return drmIoctl(fd, req, arg) ? -errno : 0;
}

static int run(const char *name, uint32_t tw, uint32_t th, uint32_t tex_w,
	       uint32_t tex_h)
{
	struct drm_wildcat_render_target rt = { .size = sizeof(rt) };
	struct drm_wildcat_clear clear = {
		.size = sizeof(clear),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
		.color = COLOUR,
	};
	struct drm_wildcat_texture tex = {
		.size = sizeof(tex),
		.op = DRM_WILDCAT_TEX_ALLOC,
		.format = DRM_WILDCAT_TEX_FORMAT_RGBA8,
		.target = DRM_WILDCAT_TEX_TARGET_2D,
		.depth = 1,
	};
	struct drm_wildcat_gem_create create = { .size = 4096 };
	struct drm_wildcat_snapshot snap = { .size = sizeof(snap) };
	struct drm_wildcat_submit finish = {
		.size = sizeof(finish),
		.op = DRM_WILDCAT_SUBMIT_FINISH,
	};
	uint8_t *texels = NULL;
	uint32_t cookie, address;
	unsigned wrong = 0;
	int ret;

	printf("== %s: %ux%u target -> %ux%u texture\n", name, tw, th, tex_w, tex_h);
	rt.op = DRM_WILDCAT_RENDER_TARGET_CREATE;
	rt.width = tw;
	rt.height = th;
	if ((ret = ioc(DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt))) {
		printf("  RENDER_TARGET CREATE: %s\n", strerror(-ret));
		return 1;
	}
	cookie = rt.cookie;
	memset(&rt, 0, sizeof(rt));
	rt.size = sizeof(rt);
	rt.op = DRM_WILDCAT_RENDER_TARGET_BIND;
	rt.cookie = cookie;
	if ((ret = ioc(DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt)) ||
	    (ret = ioc(DRM_IOCTL_WILDCAT_CLEAR, &clear))) {
		printf("  BIND/CLEAR: %s\n", strerror(-ret));
		return 1;
	}
	tex.width = tex_w;
	tex.height = tex_h;
	if ((ret = ioc(DRM_IOCTL_WILDCAT_TEXTURE, &tex))) {
		printf("  TEX_ALLOC: %s\n", strerror(-ret));
		return 1;
	}
	address = tex.address;
	snap.op = DRM_WILDCAT_SNAPSHOT_ATTACH;
	if ((ret = ioc(DRM_IOCTL_WILDCAT_GEM_CREATE, &create)) ||
	    (snap.gem_handle = create.handle, snap.tex_address = address,
	     (ret = ioc(DRM_IOCTL_WILDCAT_SNAPSHOT, &snap)))) {
		printf("  GEM_CREATE/ATTACH: %s\n", strerror(-ret));
		return 1;
	}

	printf("  COPY %ux%u into the %u-wide texture (engine; a wedge stops here)\n",
	       tw < tex_w ? tw : tex_w, th < tex_h ? th : tex_h, tex_w);
	fflush(stdout);
	sync();
	memset(&snap, 0, sizeof(snap));
	snap.size = sizeof(snap);
	snap.op = DRM_WILDCAT_SNAPSHOT_COPY;
	snap.gem_handle = create.handle;
	ret = ioc(DRM_IOCTL_WILDCAT_SNAPSHOT, &snap);
	printf("  COPY: %s\n", ret ? strerror(-ret) : "ok");
	if (ret == -E2BIG && tex_w > 1024) {
		printf("  PASS: refused -- the kernel does no engine copy wider than 1024\n");
		return 0;
	}
	if (!ret)
		ret = ioc(DRM_IOCTL_WILDCAT_SUBMIT, &finish);
	printf("  FINISH after the copy: %s\n", ret ? strerror(-ret) : "ok");
	fflush(stdout);
	if (ret) {
		failures++;
		return 1;
	}

	/* The copied corner must be the cleared colour: a 64x64 map at the
	 * texture's own address would describe a different geometry, so read the
	 * whole map when it fits the readback, else trust survival alone. */
	if ((uint64_t)tex_w * tex_h * 4 <= (2u << 20) - 0x300) {
		texels = malloc((size_t)tex_w * tex_h * 4);
		memset(&tex, 0, sizeof(tex));
		tex.size = sizeof(tex);
		tex.op = DRM_WILDCAT_TEX_READBACK;
		tex.format = DRM_WILDCAT_TEX_FORMAT_RGBA8;
		tex.target = DRM_WILDCAT_TEX_TARGET_2D;
		tex.width = tex_w;
		tex.height = tex_h;
		tex.depth = 1;
		tex.address = address;
		tex.data = (uintptr_t)texels;
		tex.data_size = (uint64_t)tex_w * tex_h * 4;
		ret = texels ? ioc(DRM_IOCTL_WILDCAT_TEXTURE, &tex) : -ENOMEM;
		if (ret) {
			printf("  readback: %s\n", strerror(-ret));
		} else {
			for (unsigned y = 0; y < 64; y++)
				for (unsigned x = 0; x < 64; x++) {
					const uint8_t *t = texels + ((size_t)y * tex_w + x) * 4;

					wrong += t[0] != 0xc0 || t[1] != 0x3a || t[2] != 0x7f;
				}
			printf("  readback corner: %u of 4096 texels not the cleared colour\n",
			       wrong);
			if (wrong)
				failures++;
		}
		free(texels);
	} else {
		printf("  readback skipped: the map exceeds the readback bounce\n");
	}

	memset(&rt, 0, sizeof(rt));
	rt.size = sizeof(rt);
	rt.op = DRM_WILDCAT_RENDER_TARGET_UNBIND;
	rt.cookie = cookie;
	(void)ioc(DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt);
	rt.op = DRM_WILDCAT_RENDER_TARGET_DESTROY;
	(void)ioc(DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt);
	printf("  PASS: the engine survived\n");
	return 0;
}

int main(int argc, char **argv)
{
	const char *which = argc > 1 ? argv[1] : "all";
	int all = !strcmp(which, "all");

	fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror("/dev/dri/renderD128");
		return 1;
	}
	if ((all || !strcmp(which, "control")) && run("control", 1024, 720, 1024, 1024))
		goto out;
	if ((all || !strcmp(which, "dst2048")) && run("dst2048", 1024, 720, 2048, 1024))
		goto out;
	if (all || !strcmp(which, "copy1280"))
		run("copy1280", 1280, 720, 2048, 1024);
out:
	close(fd);
	printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
	return failures ? 1 : 0;
}
