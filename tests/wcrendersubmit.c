// SPDX-License-Identifier: MIT
/*
 * K2 boundary regression: what a render-node client may and may not submit.
 *
 * Written BEFORE the ioctl flags change, so it records the current boundary
 * first -- the discipline W1 used for the allocation boundary. Every case here
 * asserts the state the driver is in today; the ones marked "phase 2" are the
 * ones that must INVERT when SUBMIT/WAIT/TEXTURE gain DRM_RENDER_ALLOW, and
 * they are written now so the change is measured rather than asserted.
 *
 * The point the audit turned on (findings/phase7_dri/
 * k2_render_submit_audit_2026-09-19.md): the handler-side ownership gate is
 * already present on the DRAW path -- wc_3d_submit() calls
 * wc_3d_display_write_allowed_locked(), the same gate CLEAR proved. So what
 * refuses a render client today is the ioctl FLAG, not a missing boundary, and
 * this test distinguishes the two by showing CLEAR succeed on an owned target
 * in the same breath that SUBMIT is refused.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>

#include "../wildcat_drm.h"

static int failures;

static void check(int condition, const char *what)
{
	printf("%s %s\n", condition ? "PASS" : "FAIL", what);
	if (!condition)
		failures++;
}

static void expect_error(int ret, int error, int expected, const char *what)
{
	if (ret != -1 || error != expected)
		printf("     (got ret %d errno %d, wanted errno %d)\n",
		       ret, ret == -1 ? error : 0, expected);
	check(ret == -1 && error == expected, what);
}

static int target_op(int fd, uint32_t op, uint32_t cookie,
		     uint32_t width, uint32_t height, uint32_t *out_cookie)
{
	struct drm_wildcat_render_target target = {
		.size = sizeof(target),
		.op = op,
		.cookie = cookie,
		.width = width,
		.height = height,
	};
	int ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_RENDER_TARGET, &target);

	if (!ret && out_cookie)
		*out_cookie = target.cookie;
	return ret;
}

static int submit_op(int fd, uint32_t op, uint32_t flags)
{
	struct drm_wildcat_submit submit = {
		.size = sizeof(submit),
		.op = op,
		.flags = flags,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_SUBMIT, &submit);
}

static int submit_finish(int fd)
{
	return submit_op(fd, DRM_WILDCAT_SUBMIT_FINISH, 0);
}

static int wait_poll(int fd)
{
	struct drm_wildcat_wait wait = {
		.size = sizeof(wait),
		.sequence = 1,
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_WAIT, &wait);
}

static int tex_alloc(int fd, uint32_t *out_address)
{
	struct drm_wildcat_texture tex = {
		.size = sizeof(tex),
		.op = DRM_WILDCAT_TEX_ALLOC,
		.format = DRM_WILDCAT_TEX_FORMAT_RGBA8,
		.target = DRM_WILDCAT_TEX_TARGET_2D,
		.width = 64,
		.height = 64,
		.depth = 1,
	};
	int ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_TEXTURE, &tex);

	if (!ret && out_address)
		*out_address = tex.address;
	return ret;
}

static int read_depth(int fd)
{
	uint32_t pixel;
	struct drm_wildcat_readback readback = {
		.size = sizeof(readback),
		.flags = DRM_WILDCAT_READBACK_DEPTH,
		.width = 1,
		.height = 1,
		.data = (uintptr_t)&pixel,
		.data_size = sizeof(pixel),
	};

	return drmIoctl(fd, DRM_IOCTL_WILDCAT_READBACK, &readback);
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : "/dev/dri/renderD128";
	struct drm_wildcat_get_info info = { .size = sizeof(info) };
	struct drm_wildcat_clear clear = {
		.size = sizeof(clear),
		.buffers = DRM_WILDCAT_CLEAR_COLOR,
		.color = 0x00246813,
	};
	uint32_t mine = 0, theirs = 0, address = 0;
	int fd = -1, fd2 = -1, ret, error;
	int phase2;

	fd = open(path, O_RDWR | O_CLOEXEC);
	fd2 = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0 || fd2 < 0) {
		perror("open render node twice");
		return 1;
	}
	check(drmGetNodeTypeFromFd(fd) == DRM_NODE_RENDER &&
	      drmGetNodeTypeFromFd(fd2) == DRM_NODE_RENDER,
	      "two independent render-node files, no primary and no auth");
	check(!drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info) &&
	      info.abi_major == DRM_WILDCAT_ABI_MAJOR,
	      "GET_INFO works on a render node");

	/*
	 * Phase 2 is detected, not assumed: if SUBMIT still returns EACCES with
	 * nothing bound we are before the flag change, and the inverted cases
	 * below are skipped rather than reported as failures.
	 */
	errno = 0;
	ret = submit_finish(fd);
	error = errno;
	phase2 = !(ret == -1 && error == EACCES);
	printf("## boundary: SUBMIT %s on a render node\n",
	       phase2 ? "is REACHABLE (phase 2)" : "is refused (phase 1)");

	if (!phase2) {
		expect_error(ret, error, EACCES,
			     "SUBMIT refused on a render node");
		errno = 0;
		ret = wait_poll(fd);
		error = errno;
		expect_error(ret, error, EACCES,
			     "WAIT refused on a render node");
		errno = 0;
		ret = tex_alloc(fd, NULL);
		error = errno;
		expect_error(ret, error, EACCES,
			     "TEXTURE refused on a render node");
	}

	/*
	 * The discriminator.  CLEAR is render-allowed and its handler enforces
	 * the ownership gate, so it must be refused with nothing bound and must
	 * succeed on an owned, bound target -- in the same session where SUBMIT
	 * is refused.  That is what shows the refusal is the flag and not a
	 * missing boundary.
	 */
	errno = 0;
	ret = drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &clear);
	error = errno;
	expect_error(ret, error, EACCES,
		     "CLEAR refused with no bound target (handler gate is live)");

	check(!target_op(fd, DRM_WILDCAT_RENDER_TARGET_CREATE, 0,
			 127, 73, &mine) && mine,
	      "own target created");
	check(!target_op(fd2, DRM_WILDCAT_RENDER_TARGET_CREATE, 0,
			 65, 33, &theirs) && theirs,
	      "second file creates its own target");
	check(!target_op(fd, DRM_WILDCAT_RENDER_TARGET_BIND, mine, 0, 0, NULL),
	      "own target bound");
	check(!drmIoctl(fd, DRM_IOCTL_WILDCAT_CLEAR, &clear) &&
	      clear.out_sequence,
	      "CLEAR succeeds on the owned bound target");

	errno = 0;
	ret = drmIoctl(fd2, DRM_IOCTL_WILDCAT_CLEAR, &clear);
	error = errno;
	expect_error(ret, error, EACCES,
		     "the OTHER file cannot clear into the bound target");
	errno = 0;
	ret = read_depth(fd2);
	error = errno;
	expect_error(ret, error, EACCES,
		     "the OTHER file cannot read the bound target's depth store");

	if (phase2) {
		/*
		 * What the flag change must make true -- and, more importantly,
		 * what it must NOT.  Only DRAW and FINISH are safe to hand a
		 * render node: SUBMIT_CLEAR falls through to the ungated 2D
		 * engine and would clear the whole screen, DOUBLE_BUFFER changes
		 * scanout buffering, and SWAP can present.
		 */
		check(!submit_finish(fd),
		      "phase 2: FINISH accepted from the target's owner");
		/* FINISH has no destination: it drains and publishes a sequence,
		 * so it is correct for it to work from any render file. */
		check(!submit_finish(fd2),
		      "phase 2: FINISH is a drain, so it needs no target");

		errno = 0;
		ret = submit_op(fd, DRM_WILDCAT_SUBMIT_SWAP, 0);
		error = errno;
		expect_error(ret, error, EACCES,
			     "phase 2: SWAP still refused -- a render node never presents");
		errno = 0;
		ret = submit_op(fd, DRM_WILDCAT_SUBMIT_CLEAR, 0);
		error = errno;
		expect_error(ret, error, EACCES,
			     "phase 2: SUBMIT_CLEAR still refused -- it reaches the ungated 2D engine");
		errno = 0;
		ret = submit_op(fd, DRM_WILDCAT_SUBMIT_DOUBLE_BUFFER,
				DRM_WILDCAT_DOUBLE_BUFFER_ENABLE);
		error = errno;
		expect_error(ret, error, EACCES,
			     "phase 2: DOUBLE_BUFFER still refused -- scanout buffering is device-global");

		errno = 0;
		ret = wait_poll(fd);
		error = errno;
		check(!ret || error == ETIME || error == ETIMEDOUT,
		      "phase 2: WAIT reachable from a render node");
		check(!tex_alloc(fd, &address),
		      "phase 2: a render node can allocate a texture");
		/* GET_INFO fills the whole struct, `size` included, so a reused
		 * one fails its own size check on the next call. */
		info = (struct drm_wildcat_get_info){ .size = sizeof(info) };
		check(!drmIoctl(fd, DRM_IOCTL_WILDCAT_GET_INFO, &info) &&
		      info.abi_minor >= 58 &&
		      (info.features & DRM_WILDCAT_FEATURE_RENDER_SUBMIT),
		      "phase 2: GET_INFO advertises render submission");
	} else {
		printf("## phase 2 cases skipped: SUBMIT/WAIT/TEXTURE are still DRM_AUTH\n");
	}

	check(!target_op(fd, DRM_WILDCAT_RENDER_TARGET_UNBIND, mine, 0, 0, NULL) &&
	      !target_op(fd, DRM_WILDCAT_RENDER_TARGET_DESTROY, mine, 0, 0, NULL),
	      "owner unbinds and destroys its target");
	check(!target_op(fd2, DRM_WILDCAT_RENDER_TARGET_DESTROY,
			 theirs, 0, 0, NULL),
	      "second file destroys its unbound target");

	close(fd);
	close(fd2);
	printf("SUMMARY: %d failure(s); render nodes used no primary/auth path\n",
	       failures);
	return failures ? 1 : 0;
}
