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

/*
 * Read-only device/firmware discovery.  flags and pad0 must be zero.
 * A native-submit ioctl is deliberately not part of ABI 1.0 yet.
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

#endif
