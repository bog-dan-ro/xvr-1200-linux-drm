/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The DRM API differences between the kernels this driver is built for.
 *
 * Compiled against the Blade 6.6, 6.12, 6.18 and 7.4 kernels on sparc64.
 * Most of what changed between them can be written once for both and so is
 * written once, in the driver itself:
 *
 *   - <linux/aperture.h> and aperture_remove_conflicting_pci_devices() exist
 *     in both; only the drm_aperture.h wrapper around them was removed.
 *   - drm_atomic_get_new_crtc_state() exists in both and returns what
 *     drm_atomic_get_existing_crtc_state() used to return during a check;
 *     the latter went away with __drm_crtcs_state.state after 6.18.
 *   - <drm/drm_print.h> is no longer reached by another header, so the driver
 *     includes it itself.
 *
 * Function prototypes and header locations differ across these releases,
 * which is what is left here. The fbdev path is a feature test where possible:
 * DRM_FBDEV_SHMEM_DRIVER_OPS appears exactly when drm_fbdev_shmem_setup()
 * goes away.
 *
 * 6.13 is where the three below are FIRST KNOWN to differ: 6.12 has the old
 * form and 6.18 already has the new one.  Nothing was built in between, so a
 * kernel in that range may need the boundary moved -- move it rather than
 * growing a third variant.
 */
#ifndef WILDCAT_COMPAT_H
#define WILDCAT_COMPAT_H

#include <linux/hrtimer.h>
#include <linux/version.h>

#define WC_KERNEL_AT_LEAST(a, b, c) \
	(LINUX_VERSION_CODE >= KERNEL_VERSION(a, b, c))

/* hrtimer_setup() gained the callback argument in 6.13. */
static inline void wc_hrtimer_setup(struct hrtimer *timer,
				   enum hrtimer_restart (*function)(struct hrtimer *),
				   clockid_t clock_id, enum hrtimer_mode mode)
{
#if WC_KERNEL_AT_LEAST(6, 13, 0)
	hrtimer_setup(timer, function, clock_id, mode);
#else
	hrtimer_init(timer, clock_id, mode);
	timer->function = function;
#endif
}

/* DRM renamed the atomic callback argument in 7.2. */
#if WC_KERNEL_AT_LEAST(7, 2, 0)
#define WC_ATOMIC_STATE struct drm_atomic_commit
#else
#define WC_ATOMIC_STATE struct drm_atomic_state
#endif

/* Simple KMS replaced plane reset with state creation in 7.4. */
#if WC_KERNEL_AT_LEAST(7, 4, 0)
#define WC_SIMPLE_PIPE_SHADOW_STATE_FUNC \
	.create_plane_state = drm_gem_simple_kms_create_shadow_plane_state
#else
#define WC_SIMPLE_PIPE_SHADOW_STATE_FUNC \
	.reset_plane = drm_gem_simple_kms_reset_shadow_plane
#endif

#if WC_KERNEL_AT_LEAST(6, 13, 0)
/* &drm_connector_helper_funcs.mode_valid takes the mode by const pointer. */
#define WC_MODE_VALID_CONST		const
/* &drm_plane_helper_funcs.atomic_async_check gained the flip flag. */
#define WC_ASYNC_CHECK_FLIP_ARG		, bool flip
/*
 * &drm_mode_config_funcs.fb_create and drm_gem_fb_create_with_funcs() take the
 * format the caller has already resolved, instead of looking it up again.
 */
#define WC_FB_CREATE_INFO_ARG		const struct drm_format_info *info,
#define WC_FB_CREATE_INFO_PASS		info,
#else
#define WC_MODE_VALID_CONST
#define WC_ASYNC_CHECK_FLIP_ARG
#define WC_FB_CREATE_INFO_ARG
#define WC_FB_CREATE_INFO_PASS
#endif

#endif /* WILDCAT_COMPAT_H */
