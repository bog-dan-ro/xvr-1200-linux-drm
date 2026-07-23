/* SPDX-License-Identifier: MIT */
#ifndef _UAPI_WILDCAT_DRM_H_
#define _UAPI_WILDCAT_DRM_H_

#ifdef __KERNEL__
#include <drm/drm.h>
#else
#include "drm.h"
#endif

#define DRM_WILDCAT_ABI_MAJOR	1
#define DRM_WILDCAT_ABI_MINOR	0

#define DRM_WILDCAT_UCODE_NONE		0
#define DRM_WILDCAT_UCODE_PASSTHROUGH	1
#define DRM_WILDCAT_UCODE_GEOMETRY	2

#define DRM_WILDCAT_FEATURE_DMA		(1ULL << 0)
#define DRM_WILDCAT_FEATURE_GEOMETRY_UCODE	(1ULL << 1)
#define DRM_WILDCAT_FEATURE_SUBMIT	(1ULL << 2)
#define DRM_WILDCAT_FEATURE_ACCEL_2D	(1ULL << 3)	/* DRM_IOCTL_WILDCAT_2D */

/*
 * Read-only device/firmware discovery.  flags and pad0 must be zero.
 * A general command-buffer submit ioctl is deliberately not part of ABI 1.0
 * (FEATURE_SUBMIT stays clear); max_command_bytes is 0 because the 2D ABI below
 * accepts no client-supplied command words — only whitelisted op + rectangle.
 */
struct drm_wildcat_get_info {
	__u32 size;
	__u32 flags;
	__u32 abi_major;
	__u32 abi_minor;

	__u32 pci_device_id;
	__u32 pci_subsystem_vendor;
	__u32 pci_subsystem_device;
	__u32 num_cougars;

	__u32 firmware_mode;
	__u32 firmware_version;
	__u32 resident_group_a;
	__u32 resident_group_b;

	__u32 max_command_bytes;
	__u32 pad0;
	__u64 features;
	__u64 vram_bytes;
};

#define DRM_WILDCAT_GET_INFO	0x00
#define DRM_IOCTL_WILDCAT_GET_INFO \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_WILDCAT_GET_INFO, \
		 struct drm_wildcat_get_info)

/*
 * Hardware 2D acceleration on the active scanout (Cougar 2D engine).
 *
 * Exposes exactly two whitelisted, kernel-constructed primitives — a solid
 * colour FILL and an overlap-safe screen->screen COPY — that draw directly into
 * the currently scanned-out framebuffer (the 32bpp IMAGE plane). The op targets
 * that live scanout surface; `handle` must be the file-owned GEM handle of the
 * framebuffer currently bound to the CRTC (the kernel verifies this), so a
 * caller can only drive the engine over a buffer it owns and is displaying.
 *
 * The kernel owns all MMIO, routing, serialization (shared with scanout DMA),
 * drain and timeout: it NEVER accepts raw FIFO words, pointers or physical
 * addresses. All rectangles are validated against the live mode and rejected on
 * any overflow/out-of-bounds. DRM_MASTER only; no render node (DRIVER_RENDER off)
 * and FEATURE_SUBMIT stays reserved. Truecolor scanout only.
 *
 * FILL:  fills the (dst_x,dst_y,w,h) rect with `color` (canonical XRGB8888
 *        0x00RRGGBB; the kernel converts to the hardware pixel order).
 *        src_x/src_y must be 0.
 * COPY:  copies the (src_x,src_y,w,h) rect to (dst_x,dst_y); overlap-safe (the
 *        kernel picks the scan direction). `color` must be 0.
 * All coordinates are in pixels; every field not used by the op must be 0.
 */
#define DRM_WILDCAT_2D_FILL	1
#define DRM_WILDCAT_2D_COPY	2

struct drm_wildcat_2d {
	__u32 op;		/* DRM_WILDCAT_2D_FILL | DRM_WILDCAT_2D_COPY */
	__u32 handle;		/* GEM handle of the active scanout framebuffer */
	__u32 flags;		/* must be 0 */
	__u32 color;		/* FILL: XRGB8888; COPY: must be 0 */
	__u32 dst_x;
	__u32 dst_y;
	__u32 w;
	__u32 h;
	__u32 src_x;		/* COPY source; FILL: must be 0 */
	__u32 src_y;
	__u32 pad;		/* must be 0 */
};

#define DRM_WILDCAT_2D		0x01
#define DRM_IOCTL_WILDCAT_2D \
	DRM_IOW(DRM_COMMAND_BASE + DRM_WILDCAT_2D, struct drm_wildcat_2d)

#endif
