/* SPDX-License-Identifier: MIT */
/* ABI 1.114 snapshot preservation: exact odd rectangles, unknown/stale
 * generations, empty damage, invalidation and rejected overflow shapes. */
#include "../wildcat_drm.h"
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xf86drm.h>
static int fd, failures, checks;
static uint32_t gem, address, serial;
static int io(unsigned long op, void *a)
{
	int ret = drmIoctl(fd, op, a) ? -errno : 0;
	if (ret == -EIO || ret == -ETIMEDOUT) {
		sync();
		fprintf(stderr, "device loss; stopping before any further hardware access\n");
		exit(2);
	}
	return ret;
}
static void check(int ok, const char *what)
{
	checks++;
	if (!ok)
		failures++;
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
}
static int fill(uint32_t c)
{
	struct drm_wildcat_clear a = {
	    .size = sizeof(a), .buffers = DRM_WILDCAT_CLEAR_COLOR, .color = c};
	return io(DRM_IOCTL_WILDCAT_CLEAR, &a);
}
static int copy(uint32_t expected, unsigned x, unsigned y, unsigned w, unsigned h, unsigned dw,
		unsigned dh, int full)
{
	struct drm_wildcat_snapshot a = {.size = sizeof(a),
					 .op = DRM_WILDCAT_SNAPSHOT_COPY_DAMAGE,
					 .gem_handle = gem,
					 .tex_address = expected,
					 .width = dw,
					 .height = dh,
					 .reserved = {x, y, w, h}};
	int ret = io(DRM_IOCTL_WILDCAT_SNAPSHOT, &a);
	if (!ret) {
		serial = a.tex_address;
		check(a.reserved[2] == (full ? dw : w) && a.reserved[3] == (full ? dh : h),
		      full ? "unknown/stale lineage copies full extent"
			   : "valid lineage copies only damage");
	}
	return ret;
}
static void pixels(unsigned x, unsigned y, unsigned w, unsigned h, int partial)
{
	uint8_t data[128 * 64 * 4];
	struct drm_wildcat_texture a = {.size = sizeof(a),
					.op = DRM_WILDCAT_TEX_READBACK,
					.target = DRM_WILDCAT_TEX_TARGET_2D,
					.format = DRM_WILDCAT_TEX_FORMAT_RGBA8,
					.width = 128,
					.height = 64,
					.depth = 1,
					.address = address,
					.data = (uintptr_t)data,
					.data_size = sizeof(data)};
	int ret = io(DRM_IOCTL_WILDCAT_TEXTURE, &a), wrong = 0;
	if (!ret)
		for (unsigned j = 0; j < 47; j++)
			for (unsigned i = 0; i < 65; i++) {
				unsigned sy = 46 - j;
				int green =
				    !partial || (i >= x && i < x + w && sy >= y && sy < y + h);
				const uint8_t *p = &data[(j * 128 + i) * 4];
				wrong += p[0] != (green ? 0 : 255) || p[1] != (green ? 255 : 0) ||
					 p[2] != 0;
			}
	check(!ret && !wrong, "every copied and preserved pixel matches CPU region model");
}
int main(void)
{
	struct drm_wildcat_get_info info = {.size = sizeof(info)};
	struct drm_wildcat_render_target rt = {
	    .size = sizeof(rt), .op = DRM_WILDCAT_RENDER_TARGET_CREATE, .width = 65, .height = 47};
	struct drm_wildcat_gem_create gc = {.size = 4096};
	struct drm_wildcat_texture tex = {.size = sizeof(tex),
					  .op = DRM_WILDCAT_TEX_ALLOC,
					  .target = DRM_WILDCAT_TEX_TARGET_2D,
					  .format = DRM_WILDCAT_TEX_FORMAT_RGBA8,
					  .width = 128,
					  .height = 64,
					  .depth = 1};
	struct drm_wildcat_snapshot a = {.size = sizeof(a), .op = DRM_WILDCAT_SNAPSHOT_ATTACH};
	fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return 2;
	if (io(DRM_IOCTL_WILDCAT_GET_INFO, &info))
		return 2;
	sync();
	if (io(DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt))
		return 2;
	uint32_t cookie = rt.cookie;
	memset(&rt, 0, sizeof(rt));
	rt.size = sizeof(rt);
	rt.op = DRM_WILDCAT_RENDER_TARGET_BIND;
	rt.flags = info.abi_minor >= 118 ? DRM_WILDCAT_RENDER_TARGET_SHARED : 0;
	rt.cookie = cookie;
	if (io(DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt) || io(DRM_IOCTL_WILDCAT_GEM_CREATE, &gc) ||
	    io(DRM_IOCTL_WILDCAT_TEXTURE, &tex))
		return 2;
	gem = gc.handle;
	address = tex.address;
	a.gem_handle = gem;
	a.tex_address = address;
	if (io(DRM_IOCTL_WILDCAT_SNAPSHOT, &a) || fill(0xffff0000))
		return 2;
	check(!copy(0, 3, 5, 7, 9, 65, 47, 1), "first partial request initializes full drawable");
	uint32_t first = serial;
	check(!fill(0xff00ff00) && !copy(serial, 3, 5, 7, 9, 65, 47, 0),
	      "odd partial copy accepted");
	pixels(3, 5, 7, 9, 1);
	uint32_t second = serial;
	check(!copy(serial, 0, 0, 0, 0, 65, 47, 0) && serial == second,
	      "empty damage preserves serial and existing delta");
	a = (struct drm_wildcat_snapshot){
	    .size = sizeof(a), .op = DRM_WILDCAT_SNAPSHOT_BIND_DAMAGE, .gem_handle = gem};
	check(!io(DRM_IOCTL_WILDCAT_SNAPSHOT, &a) && a.flags == second && a.grants == first &&
		  a.reserved[0] == 3 && a.reserved[1] == 5 && a.reserved[2] == 7 &&
		  a.reserved[3] == 9,
	      "consumer sees exact preceding serial and last nonempty delta");
	check(!copy(first, 1, 1, 1, 1, 65, 47, 1), "stale serial takes correct full fallback");
	pixels(0, 0, 65, 47, 0);
	a = (struct drm_wildcat_snapshot){
	    .size = sizeof(a), .op = DRM_WILDCAT_SNAPSHOT_INVALIDATE, .gem_handle = gem};
	check(!io(DRM_IOCTL_WILDCAT_SNAPSHOT, &a), "explicit invalidation");
	a.op = DRM_WILDCAT_SNAPSHOT_BIND_DAMAGE;
	check(io(DRM_IOCTL_WILDCAT_SNAPSHOT, &a) == -ENODATA, "unknown contents cannot be bound");
	check(!copy(serial, 3, 5, 7, 9, 65, 47, 1), "invalid contents take full fallback");
	pixels(0, 0, 65, 47, 0);
	/* A PRIME holder may sample, but cannot mutate a foreign snapshot. */
	int shared = -1, other = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	uint32_t imported = 0;
	check(other >= 0 && !drmPrimeHandleToFD(fd, gem, DRM_CLOEXEC, &shared) &&
		  !drmPrimeFDToHandle(other, shared, &imported),
	      "second file imports snapshot backing");
	if (other >= 0 && imported) {
		a = (struct drm_wildcat_snapshot){.size = sizeof(a),
						  .op = DRM_WILDCAT_SNAPSHOT_COPY_DAMAGE,
						  .gem_handle = imported,
						  .tex_address = serial,
						  .width = 65,
						  .height = 47,
						  .reserved = {1, 1, 3, 3}};
		check(drmIoctl(other, DRM_IOCTL_WILDCAT_SNAPSHOT, &a) == -1 && errno == EACCES,
		      "foreign owner cannot copy or invalidate snapshot");
	}
	if (shared >= 0)
		close(shared);
	if (other >= 0)
		close(other);
	/* Rebinding after another producer wrote the same private reservation
	 * must break source lineage even when the old serial is still current. */
	other = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	int original = fd;
	if (other < 0)
		return 2;
	fd = other;
	struct drm_wildcat_render_target competing = {.size = sizeof(competing),
						      .op = DRM_WILDCAT_RENDER_TARGET_CREATE,
						      .width = 65,
						      .height = 47};
	if (io(DRM_IOCTL_WILDCAT_RENDER_TARGET, &competing))
		return 2;
	uint32_t other_cookie = competing.cookie;
	competing = (struct drm_wildcat_render_target){.size = sizeof(competing),
						       .op = DRM_WILDCAT_RENDER_TARGET_BIND,
						       .flags = rt.flags,
						       .cookie = other_cookie};
	if (info.abi_minor >= 118) {
		check(!io(DRM_IOCTL_WILDCAT_RENDER_TARGET, &competing) && fill(0xff0000ff) == 0,
		      "second producer writes its own target");
		fd = original;
		check(!copy(serial, 1, 1, 3, 3, 65, 47, 0),
		      "second producer preserves the first target and its damage lineage");
		pixels(0, 0, 65, 47, 0);
	} else {
		check(io(DRM_IOCTL_WILDCAT_RENDER_TARGET, &competing) == -EBUSY,
		      "live backing refuses a competing target owner");
	}
	fd = original;
	rt.op = DRM_WILDCAT_RENDER_TARGET_UNBIND;
	rt.flags = 0;
	if (io(DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt))
		return 2;
	fd = other;
	if (io(DRM_IOCTL_WILDCAT_RENDER_TARGET, &competing) || fill(0xff0000ff))
		return 2;
	close(other);
	fd = original;
	rt.op = DRM_WILDCAT_RENDER_TARGET_BIND;
	rt.flags = competing.flags;
	if (io(DRM_IOCTL_WILDCAT_RENDER_TARGET, &rt) || fill(0xff00ff00))
		return 2;
	check(!copy(serial, 1, 1, 3, 3, 65, 47, 1),
	      "ownership and backing change force full fallback");
	pixels(0, 0, 65, 47, 0);
	check(copy(serial, UINT32_MAX, 0, 1, 1, 65, 47, 0) == -EINVAL,
	      "overflow-shaped rectangle rejected");
	check(!copy(serial, 1, 1, 3, 3, 65, 47, 1), "failed copy invalidates prior validity");
	check(!copy(serial, 1, 1, 3, 3, 63, 45, 1), "extent change forces full initialization");
	close(fd);
	printf("%s: %d snapshot damage checks, %d failures\n", failures ? "FAIL" : "PASS", checks,
	       failures);
	return failures ? 1 : 0;
}
