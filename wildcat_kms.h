/* SPDX-License-Identifier: GPL-2.0 */
/*
 * wildcat_kms — shared internal definitions for the DRM/KMS driver.
 *
 * The driver is split across several translation units that together build
 * the single wildcat_kms.ko module:
 *
 *   wildcat_main.c     PCI probe/remove/shutdown, drm_driver, fops, ioctls,
 *                      module parameters and the module glue.
 *   wildcat_modeset.c  video PLL, GSR/CMC programming, the real hardware
 *                      mode-set (ported from the Solaris 9 jfb driver).
 *   wildcat_display.c  primary-plane scanout (XRGB8888 / RGB332), the simple
 *                      display pipe, connector and framebuffer/mode_config.
 *   wildcat_dma.c      DMA engine + IRQ, the scanout ring, the image-write
 *                      primitive, probe self-tests and DMA setup/teardown.
 *   wildcat_ucode.c    Tomcat microcode upload (pass-through + full geometry).
 *   wildcat_cursor.c   the 32x32 hardware cursor sprite plane.
 *   wildcat_i2c.c      bit-banged I2C (thermal sensor + monitor DDC) and the
 *                      LM75 hwmon channel.
 *
 * See wildcat_main.c for the hardware/bring-up overview and safety notes.
 */
#ifndef _WILDCAT_KMS_H_
#define _WILDCAT_KMS_H_

#include "wildcat_compat.h"

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/hwmon.h>
#include <linux/hrtimer.h>
#include <linux/interrupt.h>
#include <linux/ktime.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>
#include <linux/i2c.h>
#include <linux/i2c-algo-bit.h>
#include <linux/iosys-map.h>
#include <linux/log2.h>
#include <linux/sizes.h>
#if WC_KERNEL_AT_LEAST(6, 12, 0)
#include <linux/unaligned.h>
#else
#include <asm/unaligned.h>
#endif
#include <linux/workqueue.h>
#include <linux/prefetch.h>
#include <linux/sched.h>

#include <linux/aperture.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_color_mgmt.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_edid.h>
#if WC_KERNEL_AT_LEAST(6, 12, 0)
#include <drm/drm_fbdev_shmem.h>
#else
#include <drm/drm_fbdev_generic.h>
#endif
#ifdef DRM_FBDEV_SHMEM_DRIVER_OPS
#include <drm/clients/drm_client_setup.h>
#endif
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_managed.h>
#include <drm/drm_mode_config.h>
#include <drm/drm_modes.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_print.h>
#include <drm/drm_plane.h>
#include <drm/drm_plane_helper.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>
#include <drm/drm_vblank.h>

#include "wildcat_regs.h"
#include "wildcat_drm.h"
#include "wildcat_3d_bootstrap.h"
#include "wildcat_texcopy_probe.h"
#include "wildcat_mipmap_probe.h"
#include "wildcat_zs_write.h"
#include "wildcat_scanout.h"

struct drm_gem_object *wc_gem_create_object(struct drm_device *dev, size_t size);
int wc_gem_create_ioctl(struct drm_device *dev, void *data,
			struct drm_file *file);
int wc_gem_mmap_offset_ioctl(struct drm_device *dev, void *data,
			     struct drm_file *file);
const void *wc_gem_scanout_read_map(struct drm_gem_object *obj);

/* Scanout ring geometry. WC_RING_SLOTS must be a power of two (masked
 * indexing) and WC_RING_SLOTS * WC_CB_BYTES must fit one page (the CBs share a
 * single coherent page). WC_RING_SLOT_BYTES caps one image-write command's
 * payload; kept comfortably under the vendor's dwCmdBufferThreshold (~384 KB)
 * so a slot is never split.  64 * 256 KiB = 16 MiB of coherent DMA memory.
 * (These, and the ucode counts below, are needed by struct wildcat_device.) */
/*
 * 64.  Ring depth is the client's run-ahead: every slot
 * queued behind a held swap is a frame's worth of CPU work that can overlap
 * the vblank wait.  With 16, matrix filled the ring ~0.4 times per frame and
 * slept 2.7 ms/frame in the hold wait once its CLEAR stopped waiting (see
 * docs/06-dma-and-memory.md section 6.7).  Cost: 64 x 256 KiB of
 * coherent bounce; the CB page holds 256 blocks.
 */
#define WC_RING_SLOTS		64
#define WC_RING_MASK		(WC_RING_SLOTS - 1)
#define WC_RING_SLOT_BYTES	(256 * 1024)

/*
 * How long wc_ring_drain()'s two stages poll before they sleep, in their own
 * units (docs/06-dma-and-memory.md section 6.7.5).
 *
 * WC_DRAIN_SPINS x udelay(10) is the ring ladder, kept because the engine is
 * normally within tens of microseconds of done and a wakeup costs more than the
 * wait; WC_ROP_SPINS x udelay(1) covers an ordinary 2D op at the register
 * poll's own granularity.  Past either budget the wait is long enough that
 * giving the CPU back is the whole point -- a fill-bound frame is ~40 ms, so
 * 640 us of spin is under 2% of it.
 */
#define WC_DRAIN_SPINS		64
#define WC_ROP_SPINS		200

#define WC_UCODE_SEGMENT_COUNT	13
#define WC_UCODE_TYPE_COUNT	3
#define WC_GAMMA_SIZE		256

/* Cross-file sizing constants. */
/*
 * CB payload / command / scanout-strip / texture-upload bounce.
 *
 * SZ_2M rather than SZ_1M because a 512x512 RGBA8 texture is exactly 1 MiB of
 * texels and so did not fit alongside the 0x100 header -- and 512x512 is one
 * of the commonest texture sizes there is (all of Quake 3's are), which meant
 * the driver silently drew them untextured.  The same buffer bounds the
 * scanout strip, so the larger size also means fewer strip flushes per frame.
 */
#define WC_DMABUF_SIZE	SZ_2M

/* Largest texel payload in the shared DMA bounce, after its command header
 * and close block.  Larger TEX_READBACK maps use a chain of bounded coherent
 * receive buffers; the 0x42 command itself still saves the whole map.
 * TEX_UPLOAD streams larger maps as PassThrough segments. */
#define WC_TEX_CHUNK_TEXEL_BYTES	(WC_DMABUF_SIZE - 0x100 - 0x200)
#define WC_TEX_MAX_READBACK_BYTES	WC_TEX_MAX_TEXEL_BYTES
/*
 * Largest texel payload a TEX_UPLOAD can carry, and what
 * drm_wildcat_get_info.max_texture_bytes reports: the sampler's configuration
 * word describes at most 2048 in each extent (wc3d_build_texture_upload), so
 * 2048 x 2048 x 4 bytes is the whole of what can ever be sampled.
 */
#define WC_TEX_MAX_TEXEL_BYTES	(2048u * 2048u * 4u)
/* Solaris jfb's framebuffer PM producer never submits arbitrary state-store
 * sizes.  The 8 KiB fbmem allocation quantum becomes 512 words after the
 * allocation is split over its four engine regions; larger transfers are
 * capped by g_dwPmChunkWords = 0x2000.  Keep the diagnostic ABI inside that
 * exact producer domain. */
#define WC_FB_MIN_TRANSFER_WORDS 0x00000200u
#define WC_FB_MAX_TRANSFER_WORDS 0x00002000u
#define WC_FB_WORD_ALIGNMENT     0x00000800u
#define WC_FB_ADDRESS_WINDOW_WORDS 0x00010000u
#define WC_MAX_WIDTH	4096u
#define WC_MAX_HEIGHT	4096u
#define WC_SCRATCH_SIZE	(2048u * 1200u)	/* 8bpp shadow: max stride * height */

/* Solaris jfb_thermal_arm() uses these exact LM75 thresholds.  Linux keeps
 * the sensor's firmware-programmed T_os/T_hyst registers untouched and uses
 * the values as a software submission guard. */
#define WC_THERMAL_TRIP_MDEG	70000
#define WC_THERMAL_HYST_MDEG	65000
#define WC_THERMAL_POLL_MS	1000
#define WC_THERMAL_RECHECK_MS	20
/* In interrupt-driven mode the trip is delivered by hardware, so the poll
 * survives only as telemetry for hwmon and the debugfs sample counter. */
#define WC_THERMAL_IRQ_POLL_MS	10000
/* Backoff before re-arming after an I2C failure in the worker.  Re-enabling a
 * source whose condition may still be asserted is the storm case, so we retry
 * the read rather than the arm. */
#define WC_THERMAL_IRQ_RETRY_MS	200
/* Consecutive OS-leaf-clear WC_INTR_TOMCAT passes tolerated before we conclude
 * the group is being held by a member we do not own and stop enabling it. */
#define WC_THERMAL_IRQ_SPURIOUS_MAX	32

/* One bit-banged I2C bus on a Cougar GPIO register (WC_I2C_SENSOR carries
 * the board's LM75 thermal sensor, WC_I2C_DDC the monitor's DDC/EDID; see
 * wildcat_regs.h for the RE trail). Bit layout per head nibble: drive
 * SDA=bit0 SCL=bit1 (1 = released), sense SDA=bit2 SCL=bit3. Wrapped in
 * i2c-algo-bit so the kernel does the protocol (incl. DDC clock
 * stretching), exactly like every other GPU DDC implementation. */
struct wc_i2c_bus {
	struct i2c_adapter adap;
	struct i2c_algo_bit_data algo;
	void __iomem *ctl;	/* BAR1 + WC_I2C_* register */
	int shift;		/* 0 = head0/sensor, 4 = head1 */
	u32 out;		/* currently driven SDA|SCL state */
	/* Bits OR'd into every drive write.  The vendor stores a bare 2-bit
	 * value and so zeroes everything else in the register on every I2C
	 * edge - including WC_I2C_SENSOR_INT_EN, which its own jfb_thermal_arm
	 * had just set.  We keep the arm bit here so a transaction cannot
	 * silently disarm the thermal interrupt.  Written only under the i2c
	 * core's adapter lock, or before the adapter is registered; the ISR
	 * never touches it. */
	u32 sticky;
	/* Another adapter whose bus lock this one takes instead of its own:
	 * head 1's DDC nibble lives in head 0's register, and each bit-bang
	 * write stores the whole word, so the two must never interleave.  Set
	 * before registering; NULL for an adapter with its own lock. */
	struct i2c_adapter *lock_with;
};

struct wc_ucode_segment {
	const u8 *code;
	u32 id;
	u32 type;
	u32 addr;
	u32 units;
};

enum wc_job_type {
	WC_JOB_NONE,
	WC_JOB_SCANOUT,
	WC_JOB_GEOMETRY,
	WC_JOB_TEXTURE,		/* an ordered texture upload segment chunk */
};

/*
 * Phase-2 jobs have exactly the lifetime of their coherent ring slot.  DMA
 * completion makes the source slot reusable; it is deliberately distinct
 * from a future Tomcat/Cougar render-finished indication.
 */
struct wc_job {
	enum wc_job_type type;
	u64 sequence;
	int error;
	bool dma_consumed;
	bool render_finished;
};

/*
 * Phase-3 deliberately has one device context.  saved_bdu_valid preserves the
 * proved Solaris virgin/save/restore distinction without pretending that
 * multi-context switching exists yet.
 */
/*
 * Texture memory: the block allocator (ABI 1.15).
 *
 * Texture memory is a SEPARATE address space with no base: the RHEL3 kernel
 * seeds each Cougar's free list with one block {address 0, size >> 11} and
 * never adds a VRAM or aperture offset anywhere in the path
 * (docs/11-textures.md section 11.3).  So a bad address here
 * cannot reach the framebuffer.
 *
 * One allocator block is 2048 bytes and the `address` field counts 4-byte
 * units, so one block is WC_TEX_BLOCK_ADDRS address units.  Both facts are
 * pinned by CGTexGetFromFreeListCommon@0002570d and CGTexReturnToFreeList@
 * 000258ac, which compute `blocks * 0x200 + address` throughout.
 *
 * This IS the vendor allocator's degenerate case, deliberately: best fit over a
 * free-extent list, split at plain block granularity, coalescing both ways on
 * free.  What is NOT ported is the mipmap `addrMatch` locality preference (it
 * exists to keep a texture's LODs in one quarter of the pool, and a
 * level-0-only driver always hits its "no previous LOD" arm) and the 64-region
 * kernel-side LRU eviction search -- eviction lives in Mesa, which knows the
 * GL-level access order, and ALLOC simply returns -ENOSPC here
 * (docs/11-textures.md section 11.3.2).
 */
#define WC_TEX_BLOCK_BYTES_LOG2	11
#define WC_TEX_BLOCK_ADDRS	0x200u	/* 2048 bytes / 4-byte address unit */
#define WC_TEX_POOL_BYTES_MIN	0x1000000u	/* smallest DDX-reported size */

/*
 * There is deliberately NO separate cap on the allocation count.
 *
 * There used to be one (1024), as a guard against an unbounded list.  It is
 * unnecessary: every allocation takes at least one block, so `num_allocs` can
 * never exceed `total_blocks` -- the pool refuses first, which is the bound the
 * client can actually reason about.  At 64 MB that is 32768 allocations, and
 * since `address` is block-aligned by construction, `address / WC_TEX_BLOCK_ADDRS`
 * indexes them directly (`pby_block` below).  So the count costs an O(1) lookup
 * rather than a list walk, however many are live.
 *
 * That matters because the CMD_STATE_TEXTURE validator resolves a bind address
 * on EVERY textured draw, ~92 times a frame in ioquake3.  A linear search there
 * would make a large resident set cost more than it saves.
 */

/* One live texture allocation.  `blocks` is what was taken from the free list,
 * so FREE returns exactly that; target/width/height/depth are what the sampler's
 * configuration word is validated against, which is what stops a client
 * declaring a texture larger than it owns. */
struct wc_tex_alloc {
	struct list_head link;
	u32 address;		/* encoded hardware address returned to userspace */
	u32 logical_address;	/* linear allocator address, in 4-byte units */
	u32 blocks;		/* 2048-byte allocator blocks */
	u32 target;
	u32 width, height, depth;
	/* ABI 1.92: DRM_WILDCAT_TEX_FORMAT_* the map was allocated for; the
	 * sampler's configuration word must carry its memory_format. */
	u32 format;
	/* File that allocated it: postclose frees every one it owns, or a
	 * crashed client would leak texture memory until module unload.  NULL
	 * for an orphaned snapshot (below). */
	struct drm_file *owner;
	/*
	 * ABI 1.66 snapshot: the GEM object this texture belongs to (no
	 * reference -- the object's free hook clears it), under snapshot_lock;
	 * and the files other than the owner that may sample it, under
	 * dma_mutex, which is what the DRAW validator holds.
	 *
	 * A snapshot outlives its owner's interest: when the owner frees it or
	 * closes while the object is alive, it is ORPHANED (owner NULL, link and
	 * grants kept) so a compositor still holding the buffer goes on sampling
	 * its last frame.  The reaper frees an orphan once the object is gone.
	 */
	struct drm_gem_object *snapshot_obj;
	struct drm_file *grants[DRM_WILDCAT_SNAPSHOT_MAX_GRANTS];
	/* Holds the attached buffer's frame: filled by the owner since the ATTACH
	 * (COPY or TEX_UPLOAD), not since INVALIDATE or a failed COPY.  BIND
	 * requires it.  Under dma_mutex. */
	bool snapshot_filled;
	u32 snapshot_serial, snapshot_previous;
	u32 snapshot_width, snapshot_height, snapshot_box[4];
	u64 snapshot_generation;
	u64 snapshot_target_generation;
	u32 snapshot_source;
};

/* A free extent of the pool.  Sorted by address so coalescing is O(1) against
 * both neighbours, exactly as CGTexReturnToFreeList walks its list. */
struct wc_tex_extent {
	struct list_head link;
	u32 address;
	u32 blocks;
};

struct wc_tex_pool {
	u32 total_blocks;	/* usable pool across both texture banks */
	u32 bank_placed;	/* ABI 1.54 allocations that got their preferred bank */
	u32 free_blocks;
	u32 num_allocs;
	u32 peak_used_blocks;	/* high-water, for the residency report */
	u32 orphans;		/* ABI 1.66 snapshots kept for their buffer */
	/* Maps the boundary-blind fit would have placed across the texture bank
	 * boundary: refused and placed in the other bank, or allowed under
	 * tex_allow_straddle=1. */
	u32 straddles_avoided;
	u32 straddles_allowed;
	struct list_head allocs;	/* struct wc_tex_alloc */
	struct list_head free;		/* struct wc_tex_extent, address order */
	/*
	 * total_blocks entries, indexed by address / WC_TEX_BLOCK_ADDRS, holding
	 * the allocation that STARTS at that block (NULL otherwise).  This is what
	 * makes the per-draw bind-address lookup O(1); `allocs` stays for the
	 * close-path sweep, where walking is fine.
	 */
	struct wc_tex_alloc **pby_block;
};

/* File-owned target. A bound render-node object owns a private VRAM extent. */
struct wc_render_target {
	struct list_head link;
	struct drm_file *owner;
	u32 cookie;
	u32 width;
	u32 height;
	struct wc3d_target layout;
	bool initialized;
	/* ABI 1.60 diagnostic count of successful engine copies. */
	u32 copies;
	/*
	 * ABI 1.64 completed-frame token.  The private render target is one scratch
	 * store shared by every rotating window-system buffer.  FRAME establishes
	 * a stable point; the next target write or attachment change consumes it.
	 * TEXCOPY/PRESENT_COPY may read the live private target only while this is
	 * true and attached_obj is the object supplied by the consumer.
	 * Protected by dma_mutex; target lifetime also by render_target_mutex.
	 */
	bool frame_ready;
	/*
	 * The sequence of a SNAPSHOT COPY queued on the ring since this target was
	 * last written, else 0.  The copy follows every draw of the frame, so the
	 * frame's FRAME may return it without draining; the render finish that
	 * witnesses the copy publishes it.  Protected by dma_mutex.
	 */
	u64 snapshot_seq;
	/* The copy sequence the previous drain-free FRAME returned.  The next one
	 * waits until it is DMA-consumed, so a producer that does not wait for
	 * frame callbacks keeps one frame in flight instead of filling the ring
	 * ahead of the compositor.  Protected by dma_mutex. */
	u64 frame_throttle_seq;
	/* Latest GEM object naming this target.  The target owns this reference;
	 * updates take render_target_mutex -> dma_mutex so a scanout lease can
	 * snapshot a frame object while holding dma_mutex alone. */
	struct drm_gem_object *attached_obj;
};

enum wc_scanout_frame_state {
	WC_SCANOUT_FRAME_IDLE,
	WC_SCANOUT_FRAME_DRAWING,
	WC_SCANOUT_FRAME_READY,
};

/* ABI 1.62 exclusive fullscreen handoff.  All fields are protected by
 * dma_mutex; object/target lifetime changes additionally hold
 * render_target_mutex in the established lock order. */
struct wc_scanout_lease {
	bool active;
	struct drm_file *master;
	struct drm_file *producer;
	struct wc_render_target *target;
	enum wc_scanout_frame_state state;
	struct drm_gem_object *frame_obj;
	u8 frame_image;
	struct drm_gem_object *presented_obj;
	u8 presented_image;
	/* One image retained across explicit REVOKE for the first TEXCOPY fallback. */
	struct drm_file *retired_producer;
	struct drm_gem_object *retired_obj;
	struct wc3d_target retired_target;
	u64 acquired;
	u64 presented;
	u64 revoked;
};

/* Hidden IMAGE1 is shared scratch space, not an allocation per window. */
/*
 * The pre-wedge DMA event trace (RAM only).  Every start of the DMA engine,
 * every ring append with the engine registers the producer already reads,
 * and the transitions the ring-wedge record correlates with (target
 * switches, swaps, mode sets) go into a 128-entry ring.  It is read through
 * debugfs wildcat_dmatrace, which touches no register, and a copy taken at
 * the moment of a wedge is printed from a work item, so it reaches the
 * journal even when nothing may read the card any more.
 * findings/phase4_memory_dma/ring_wedge_nextcb_equals_curcb_2026-09-19.md.
 */
enum wc_dmatrace_kind {
	WC_DT_NONE = 0,
	WC_DT_KICK_IDLE,	/* append to an idle ring: NEXTCB := a, GO; b type, c bytes */
	WC_DT_LINK,		/* append behind a busy chain: a CB, b NEXTCB, c CURCB, d ctrl */
	WC_DT_KICK_PRODUCER,	/* ... the engine had parked: NEXTCB := a, GO */
	WC_DT_LINK_HELD,	/* append behind a held swap FILL: a CB */
	WC_DT_HOLD,		/* swap FILL appended as a held boundary: a CB, b fresh */
	WC_DT_RELEASE,		/* held FILL started: a CB, b from VRT, c fresh */
	WC_DT_KICK_REAPER,	/* parked-chain restart: NEXTCB := a; b CURCB, c ctrl */
	WC_DT_KICK_SYNC,	/* synchronous chain: NEXTCB := a, GO */
	WC_DT_SELECT,		/* programmed destination: a explicit, b front, c gen */
	WC_DT_SWAP,		/* a displayed image, b next drawn image, c seq */
	WC_DT_MODESET,		/* target re-plan: a width, b height */
	WC_DT_WEDGE,		/* the wedge itself */
	WC_DT_STUCK,		/* a wait timed out (slot = site): a PY_GRFSTAT, b TC_CSR, c CG_CSR, d PY_CSR */
	WC_DT_STUCK_TC,		/* ... and the Tomcats: a LAST_VAL_HDR, b TC_CSR(1), c LAST_VAL_HDR(1) */
	WC_DT_KINDS
};

struct wc_dmatrace_ev {
	u64 ns;			/* ktime_get_ns() */
	u32 a, b, c, d;
	u16 head, tail;		/* ring_head / ring_tail, low 16 bits */
	u8 kind, slot;
	u16 pad;
};

#define WC_DMATRACE_LEN	128	/* a power of two */

struct wildcat_file {
	/* Render-node binding and its validation generation, under dma_mutex. */
	struct wc_render_target *render_target;
	u64 render_target_generation;
	bool hidden_draw;	/* protected by dma_mutex */
	/* ABI 1.112 TARGET_DISPLAY_IMAGE FRONT: while this file is the exclusive
	 * double-buffer owner its display draws go to the displayed image
	 * (GL_FRONT).  Protected by dma_mutex. */
	bool draw_front;
	bool x11_client;
	bool x11_granted;
	bool x11_suspended;
	u32 x11_cookie;
	struct drm_file *file;
	struct drm_file *x11_master;
	struct list_head x11_link;
};

struct wc_3d_context {
	bool bootstrap_emitted;
	bool execute_table_emitted;
	u8 execute_table_function;
	bool saved_bdu_valid;
	bool machine_3d;	/* fragment work selected 3D shared machine state */
	bool double_buffered;
	bool msaa_active;
	/* Client that asked for the current buffering mode via
	 * DRM_WILDCAT_SUBMIT_DOUBLE_BUFFER; NULL means the module-parameter
	 * default is in force.  Reverted in wildcat_postclose(). */
	struct drm_file *double_buffer_owner;
	/*
	 * ABI 1.55 hidden-draw files: windowed clients that asked to draw into
	 * the hidden image without ever presenting.  They may coexist with each
	 * other, but not with another file's exclusive owner; the device stays
	 * double-buffered while any remain. Membership lives in driver_priv,
	 * so the number of windows is bounded only by open DRM files. See
	 * docs/12-buffers-and-presentation.md section 12.10.5.
	 */
	unsigned int hidden_draw_count;
	/* ABI 1.39 native-window multisample store/resolver ownership. */
	struct drm_file *msaa_owner;
	/*
	 * ABI 1.40 accumulation memory persists across operations.  The first
	 * CLEAR/LOAD claims it until that DRM file closes or changes target.
	 */
	struct drm_file *accum_owner;
	u32 accum_cookie;
	/* The legacy primary-node binding uses the private arena exclusively. */
	struct drm_file *target_owner;
	/*
	 * The binding is a per-file selection that other files draw beside:
	 * an ABI 1.111 bind that kept the display buffering of the exclusive
	 * owner or a hidden-image holder. Every
	 * other file keeps drawing into the shared target, which the bind
	 * left as it was.  False only for the legacy primary-node bind, which
	 * replaced the device's buffering and so holds the sole binding.
	 */
	bool target_owner_coexists;
	bool target_owner_color_only;
	/* The programmed display descriptor routes to the displayed image (a
	 * TARGET_DISPLAY_IMAGE FRONT owner's): never with an explicit one. */
	bool front_programmed;
	/*
	 * Hardware fast clear (docs/10-fragment-pipeline.md section 10.17).  An
	 * armed tag means the colour (and optionally
	 * depth) of the whole target exists ONLY as control-plane tags -- nothing
	 * wrote the colour planes.  Measured: engine readback and
	 * SCANOUT both resolve a tag, so neither needs materializing; the CPU
	 * BAR0 aperture does NOT, so every CPU-visible consumer must retire the
	 * tag first.  `owner` exists so a file that dies mid-tag cannot leave one
	 * outstanding: wildcat_postclose() retires unconditionally, which is the
	 * leak the Solaris kernel has by design (its release is conditional on the
	 * CLOSING thread's ktid matching the ACQUIRING thread's).
	 */
	struct wc3d_fastclear_tag fastclear;
	struct drm_file *fastclear_owner;
	/*
	 * fastclear=2 (auto): once a DRAW has had to materialize an armed tag,
	 * this context's clears go the ordinary ring way until a clear again
	 * survives to a present untouched.  A game pays a synchronous drain +
	 * full-surface fill per frame otherwise (matrix 52 -> 61 fps, 09-02).
	 */
	bool fastclear_draw_retired;
	u64 fastclear_auto_skipped;
	u64 fastclear_generation;
	/* Quotability: a run only counts if these say the path was taken. */
	u64 fastclear_armed_count;
	u64 fastclear_retired_count;
	/* Bit n: IMAGEn was drawn into (DRAW, CLEAR, a present copy, a lease
	 * frame) since it last became the drawn image.  A swap whose drawn
	 * image has no bit has no new frame to present, so it keeps showing the
	 * current one.  Per image, and untouched by a target bind (ABI 1.111):
	 * an excursion into an explicit target draws into neither image, and a
	 * single-buffered draw into IMAGE0 is not a frame in IMAGE1. */
	u8 drawn_images;
	u8 display_image;
	u8 draw_image;
	u64 target_generation;
	struct wc3d_msaa_layout msaa_layout;
	u32 msaa_msctrl;
	u32 msaa_saved_resolver;
	u32 msaa_saved_link[4];
	u32 msaa_saved_msctrl;
	u32 msaa_saved_rd_base;
	u32 msaa_saved_wr_base;
	struct wc3d_target display_target;
	struct wc3d_target private_target;
	/*
	 * shared_target serves display drawing, and explicit_target serves the
	 * legacy primary-node binding. Render nodes use their object's layout.
	 * target is the descriptor selected for the next command builder.
	 * See docs/12-buffers-and-presentation.md section 12.2.6.
	 */
	struct wc3d_target shared_target;
	struct wc3d_target explicit_target;
	bool explicit_programmed;
	struct wc3d_target target;
};

struct wc_soft_vblank {
	struct hrtimer timer;
	struct drm_crtc *crtc;
	ktime_t period;
};

struct wildcat_device {
	struct drm_device drm;
	struct drm_simple_display_pipe pipe;
	struct drm_connector connector;
	struct drm_property *dpms_property;
	u32 display_dpms;		/* applied DRM_MODE_DPMS_* state */
	struct drm_plane cursor;	/* hardware cursor sprite (32x32 4bpp) */
	u32 cursor_shape[WC_CURSOR_SHAPE_DWORDS];	/* ARGB->nibble build buffer */
	struct drm_plane cursor1;
	u32 cursor_shape1[WC_CURSOR_SHAPE_DWORDS];
	struct wc_soft_vblank soft_vblank[2];

	void __iomem *regs;		/* BAR1 register block */
	void __iomem *fb;		/* BAR0 aperture */
	u32 cpu_vram_bytes;		/* descriptor-covered span below FB_INVALID */
	u32 img0;			/* byte offset of the 32bpp IMAGE0 buffer */
	/*
	 * ...and of IMAGE1, the second physical 32bpp buffer, which is where a
	 * double-buffered client's back buffer lives half the time.  Needed
	 * because a readback of "the colour buffer" has to follow the DRAW image,
	 * not IMAGE0: glReadPixels on a double-buffered context means GL_BACK.
	 */
	u32 img1;
	u32 buf0, buf1;			/* byte offsets of the 8bpp overlay pair */
	u32 width, height;
	/* Bumped by every modeset's 3D re-plan, under dma_mutex.  Reported by
	 * DRM_WILDCAT_X11_QUERY so a windowed client can notice that the size
	 * it cached for the scanout is gone (ABI 1.120). */
	u32 mode_serial;
	u32 stride_px;			/* hw scanout stride (== bytes/line at 8bpp) */
	bool truecolor;			/* 32bpp IMAGE-plane scanout (else RGB332) */
	bool heal;			/* 8bpp: engine broadcasts buf0->buf1 (else CPU mirror) */
	u8 *scratch;			/* 8bpp: RGB332 conversion target, one screen */
	__le32 *linebuf;		/* 32bpp: one LE-swabbed staging row */

	struct wc_i2c_bus i2c_sensor;	/* LM75 thermal (WC_I2C_SENSOR) */
	struct wc_i2c_bus i2c_ddc;	/* head-0 monitor DDC (WC_I2C_DDC) */
	/* Head-1 DDC, nibble 7:4 of WC_I2C_DDC: read-only (EDID reads from 0x50
	 * only), sharing head 0's bus lock.  No connector uses it. */
	struct wc_i2c_bus i2c_ddc1;
	bool have_sensor, have_ddc, have_ddc1;
	bool mem_info_sysfs;		/* standard DRM VRAM attributes registered */
	struct delayed_work thermal_work;
	bool thermal_monitor_active;
	bool thermal_sensor_present;
	bool thermal_throttled;
	s32 thermal_mdeg;
	u32 thermal_samples;
	u32 thermal_read_errors;
	u32 thermal_throttle_events;
	/* Interrupt-driven mode (module parameter thermal_irq).  thermal_irq_armed
	 * is the steady state "WC_INTR_TOMCAT should be enabled" flag;
	 * thermal_irq_pending is set by the ISR when it has masked the source and
	 * handed the LM75 read to thermal_irq_work, and cleared by that worker only
	 * once the OS leaf reads clear again.  Both are read by
	 * wc_intr_enable_mask() under irq_lock. */
	struct work_struct thermal_irq_work;
	bool thermal_irq_armed;
	bool thermal_irq_pending;
	u32 thermal_irqs;		/* WC_INTR_TOMCAT passes with the OS leaf set */
	u32 thermal_irq_spurious;	/* ... with the OS leaf clear */
	u32 connect_acks;		/* monitor-connect leaf acknowledgements */
	u32 connect_polled;		/* ... of which the telemetry pass found */
	u8 connect_status;		/* 0x31c0 low byte at the last look */
	/* Each acknowledgement schedules one HOTPLUG=1 uevent, sent from process
	 * context (the group handler runs in hardirq); a burst coalesces. */
	struct delayed_work connect_work;	/* debounced: WC_CONNECT_SETTLE_MS */
	u32 connect_uevents;		/* uevents connect_work has sent */
	u32 connect_head0_changes;	/* of them, full hot-plug events: head 0's
					 * present bit changed */
	u32 thermal_irq_spurious_run;	/* ... consecutively, right now */
	u32 thermal_irq_rearms;
	/* Set when the group has asserted WC_THERMAL_IRQ_SPURIOUS_MAX times in a
	 * row with neither leaf we service set (the LM75 OS pin, the monitor-
	 * connect leaf at 0x31c0 bit 1).  Acknowledging a level-driven member we
	 * do not know without masking it would livelock the shared line.  Sticky:
	 * we give the interrupt up for the life of the module and fall back to
	 * the poll, because re-arming into a still-asserted leaf just re-storms. */
	bool thermal_irq_stormed;
	u16 thermal_saved_tos, thermal_saved_thyst;
	u8 thermal_saved_conf;
	bool thermal_regs_saved;

	/* mode-set state (config-header straps + pipe-0 routing words) */
	u32 fb_base32;			/* low 32 bits of BAR0 bus address */
	u32 num_cougars;		/* rasterizers driving head 0 (strap) */
	u32 clkgen_c2;			/* SelectedClkGenCFreqTimes2 (strap MHz*2) */
	bool vtg_bit18;			/* strap: VTG_CONTROL base 0x40002 not 2 */
	bool suppress_1c_vcc_bit1;	/* strap bit7 (1-cougar boards only) */
	u32 gsr_main, gsr_load, gsr_slave;
	/* Non-zero while a routing that is NOT a superset of gsr_main is
	 * installed.  WC_INTR_SUBSYS is masked for the duration: the top-level
	 * source is LEVEL-driven by the OR of the cougar leaves, but a leaf ACK
	 * only reaches the cougars the routing write-enables, so an armed but
	 * unreachable leaf is an unbounded livelock -- measured at
	 * roughly 1.5 M interrupts/s.  Depth, not bool, so parks nest.
	 * Written under irq_lock. */
	u32 gsr_park_depth;
	u32 gsr_park_saved;		/* routing to restore at depth 0 */
	/* The routing wc_write_gsr() last installed; 0 = unknown.  Lets a
	 * producer skip re-asserting it while a ring copy may be executing
	 * (texcopy_irq_masked), when no Cougar-side register may be read. */
	u32 gsr_shadow;

	/* drm_simple_display_pipe's initialized vtables, extended only with the
	 * read-only CG_FRMLN scanout callback and DRM's standard precise-vblank
	 * timestamp helper.  Keeping per-device copies preserves every simple-pipe
	 * callback without duplicating the helper's private wrappers.
	 */
	struct drm_crtc_funcs crtc_funcs;
	struct drm_crtc_helper_funcs crtc_helper_funcs;
	atomic_t scanout_queries;
	atomic_t scanout_deferred;
	u32 scanout_last_raw;
	s32 scanout_last_vpos;
	s32 scanout_last_hpos;

	/* Tomcat firmware state.  Full geometry firmware remains referenced so
	 * later native-GL work can swap the ARB-imaging overlay segments without
	 * reparsing or copying Sun's container. */
	const struct firmware *geometry_fw;
	const u8 *ucode_init;
	struct wc_ucode_segment ucode_segments[WC_UCODE_SEGMENT_COUNT];
	u8 ucode_order[WC_UCODE_SEGMENT_COUNT];
	u32 ucode_n_init;
	u32 ucode_version;
	u32 ucode_resident[WC_UCODE_TYPE_COUNT];
	u32 ucode_mode;
	bool raw_dma_blocked;
	bool indirect_exec_enabled;

	/* DMA engine + IRQ. wc->cb/dmabuf back the single-CB SYNCHRONOUS
	 * path (wc_dma_submit_sync): probe self-tests, ucode upload and wait-all.
	 * The ring below backs asynchronous scanout and geometry jobs. */
	bool dma_ok;
	bool dma_stopping;		/* detach: reject new submissions */
	bool irq_requested;		/* devm IRQ exists; synchronize on detach */
	bool vblank_irq_enabled;	/* DRM has demand for VRT */
	bool texcopy_irq_masked;	/* defer Cougar leaf during copy */
	bool texcopy_vblank_update;	/* apply demand changed during copy */
	bool vblank_polling;		/* precise poll temporarily owns bit 24 */
	bool swap_vrt_armed;		/* an async swap is waiting for VRT */
	/* Set when the routed subsystem source asserted WC_SUBSYS_NOLEAF_MAX
	 * times in a row with nothing pending in the leaf we can reach -- the
	 * signature of a leaf armed on a cougar the current routing does not
	 * write-enable.  The source is a level, so acking without masking is an
	 * unbounded livelock (measured: 11 280 843 interrupts in 5 s,
	 * 2.26 M/s, from a routing parked at 0x010f0101).  Cleared by any
	 * deliberate re-arm, so recovery needs no new path. */
	bool subsys_stormed;
	spinlock_t irq_lock;		/* ISR vs. submit/reap register access */
	/*
	 * ABI 1.66: the texture <-> GEM snapshot link, both directions.  Innermost:
	 * a GEM object can be freed with dma_mutex held (ATTACH_GEM drops the old
	 * object under it), so its free hook cannot take dma_mutex.
	 */
	spinlock_t snapshot_lock;
	struct list_head x11_clients;	/* dma_mutex */
	u32 x11_cookie_next;
	u64 x11_front_draws;
	u64 snapshot_pixels, snapshot_full_pixels, snapshot_partial, snapshot_fallback;
	struct drm_file *snapshot_writer[3];
	u64 snapshot_generation[3];
	u32 snapshot_serial_next;
	u32 snapshot_copies;		/* successful SNAPSHOT COPY operations */
	/*
	 * SNAPSHOT COPY as a RING job (texcopy_ring=1).  While a copy may be
	 * executing, no Cougar register may be read (docs/11-textures.md
	 * section 11.14.6), so texcopy_irq_masked is set from the moment the
	 * engine can reach a queued copy -- its append, or the release of the
	 * hold it sits behind -- until a render finish run against the drained
	 * ring has witnessed it.  texcopy_ring_queued counts copies appended
	 * and not yet witnessed, under irq_lock.
	 */
	u32 texcopy_ring_queued;
	struct work_struct texcopy_witness_work;
	u32 texcopy_ring_jobs;		/* copies queued on the ring */
	u32 texcopy_ring_witnessed;	/* render finishes that retired them */
	u32 texcopy_ring_by_worker;	/* ... of which the witness worker ran */
	u32 texcopy_frame_unblocked;	/* FRAMEs that needed no drain */
	u32 texcopy_frame_throttled;	/* ... that waited for the previous one */
	/* LAB swap_stream_wait: per swap, the time from the swap packet's GO to
	 * the render finish behind it, and where the beam was at that point. */
	u32 swap_wait_runs, swap_wait_in_blank, swap_wait_after_blank;
	u32 swap_wait_mid_frame;
	int swap_wait_last_vpos;
	u64 swap_wait_ns, swap_wait_max_ns;
	u64 texcopy_frame_throttle_ns;
	u64 texcopy_masked_ns;		/* time the routed IRQ spent deferred */
	ktime_t texcopy_masked_at;
	/* Frees orphaned snapshots whose buffer the free hook just released. */
	struct work_struct snapshot_reap_work;
	struct mutex dma_mutex;		/* single producer for both paths */
	/* Lock order is render_target_mutex -> dma_mutex. */
	struct mutex render_target_mutex;
	/*
	 * The engine side of a dma_mutex section: held across every drain,
	 * dedicated control-block run and ring link.  Taken inside dma_mutex,
	 * never the reverse, and released by wc_dma_unlock().  See
	 * docs/06-dma-and-memory.md section 6.7.7.
	 */
	struct mutex engine_mutex;
	struct task_struct *engine_owner;
	u32 engine_lock_misses;		/* engine primitive run without it */
	struct completion dma_done;
	bool dma_irq_seen;		/* set by ISR on DMA-done; polled by submit */
	__le32 *cb;			/* one control block (coherent) */
	dma_addr_t cb_bus;
	void *dmabuf;			/* payload bounce buffer (coherent) */
	dma_addr_t dmabuf_bus;
	u32 intrs, dma_intrs;		/* debug counters */
	u32 vblank_intrs, pause_intrs;
	u32 poll_fallbacks;		/* submits where the IRQ did not complete in time */
	/*
	 * Where SUBMIT_SWAP's time goes.  It was 29% of ioquake3's frame time at
	 * 122 ms per swap and nobody had checked which of the three phases that
	 * was, so the phases are timed separately and the ring-drain sleeps are
	 * counted: msleep(1) at CONFIG_HZ=100 costs at least 10 ms whatever the
	 * hardware is doing, so a sleep count times 10 ms is directly comparable
	 * to the measured total.  Reported by wc_dma_shutdown().
	 */
	u32 swap_count;
	u64 swap_drain_ns, swap_finish_ns, swap_packet_ns;
	/* swap_packet_ns spans both the vertical-blanking wait and the FILL's
	 * DMA, and those are very different things: one is unavoidable display
	 * synchronisation, the other is engine work.  Time the wait separately
	 * so the swap cost can be attributed instead of inferred. */
	u64 swap_vblank_wait_ns;
	u32 drain_calls, drain_sleeps;	/* every wc_ring_drain caller */
	u32 drain_spins;		/* short-spin polls before the first sleep */
	u32 drain_poll_timeouts;	/* missed-IRQ hrtimer fallback wakeups */
	u64 drain_wait_ns;		/* wall time in the ring waitqueue */
	u32 drain_idle_spins;		/* rasterizer DONE spins (was wc_rop_wait) */
	u32 drain_idle_sleeps;		/* rasterizer DONE polling fallback */
	u32 drain_idle_timeouts;	/* DONE never arrived; proceeded anyway */
	u32 settle_count;		/* 3D-to-2D restores that had to wait */
	u32 settle_max_us;		/* ... the longest such wait */
	u64 settle_ns;			/* ... all of them */
	u64 drain_idle_ns;
	/* The ioctls as the client sees them, so the difference from the phase
	 * totals above is the dma_mutex wait -- which is the only other thing in
	 * SUBMIT_SWAP, and the DDX holds that lock too. */
	u64 swap_ioctl_ns, swap_lock_ns;
	/* Successful PRESENT_COPY calls, serialized by dma_mutex. */
	u32 present_copy_count;
	u64 present_copy_lock_ns, present_copy_select_ns;
	u64 present_copy_prepare_ns, present_copy_dma_ns, present_copy_idle_ns;
	u64 present_copy_total_ns;
	u32 target_switch_count[2]; /* shared / explicit destination */
	u64 target_switch_drain_ns[2], target_switch_finish_ns[2];
	u32 target_switch_queued;
	u32 swap_handler_count;		/* the whole SUBMIT_SWAP handler */
	u64 swap_handler_ns;
	u32 wait_count, wait_sleeps;
	u64 wait_ns;
	u32 accum_ops[6];		/* successful CLEAR..ADD typed operations */
	u32 accum_failures;		/* accepted ioctls that failed in the engine path */
	/*
	 * Which physical IMAGE each DRAW went into and each SWAP completed, plus
	 * how many times the 2D/scanout path wrote IMAGE0 underneath.  Sampling
	 * BAR0 found IMAGE0 empty and IMAGE1 full on every sample of a
	 * double-buffered menu, which is either "the draw image stopped
	 * alternating" or "IMAGE0 is being repainted black by the DDX" -- and
	 * counting is the only way to tell those apart.
	 */
	u32 swap_vblank_hits, swap_vblank_misses;
	/* Swaps short-circuited because nothing was drawn into the back buffer. */
	u32 swap_skipped_undrawn;
	/* ABI 1.111 binds and unbinds that kept the display buffering. */
	u32 target_keep_buffering;
	/* ABI 1.112 switches of the programmed display image between the
	 * drawn image and the displayed one. */
	u32 front_image_switches;
	/* Swaps that found another file's explicit target programmed and had to
	 * switch back to the shared display target before the display FILL. */
	u32 swap_after_explicit;
	u32 draw_img[2], swap_img[2], scanout_writes;
	u32 scanout_writes_suppressed;	/* skipped under a double-buffered client */
	u32 last_irq_status;		/* last InterruptStatus seen in the ISR */
	u32 subsys_noleaf;		/* ISR passes: SUBSYS set, leaf showed nothing */
	u32 subsys_noleaf_run;		/* consecutive such passes */
	atomic_t engine_wedged;		/* terminal runtime fault; reject new work */
	struct wc_reinit_state *reinit;	/* healthy vendor reset snapshot */
	struct work_struct recovery_work;
	struct task_struct *recovery_task;
	bool recovery_ready, recovery_active, recovery_needs_prime;
	u32 recovery_attempts, recovery_successes;
	int recovery_result;
	/* Head-1 first light (wildcat_two_pipe.c): the board is in the vendor's
	 * two-pipe topology while this is set.  Only the instrument writes it,
	 * under drm_modeset_lock_all + dma_mutex; readers use READ_ONCE. */
	bool two_pipe;
	struct wc_reinit_state *two_pipe_reinit;
	/*
	 * dual_head=1: the two-pipe topology chosen at probe (wildcat_two_pipe.c),
	 * one Cougar per head.  Head 1 is the second simple pipe and connector.
	 * Every pixel goes through the engine with the head's own pipeline routing
	 * (CPU stores through BAR0 reach Cougar 0 only); no hardware vblank, no 3D.
	 */
	bool dual_head;
	u32 clkgen_c2_dual;		/* dwSelectedClkGenCFreqTimes2, two pipes */
	struct drm_simple_display_pipe pipe1;
	struct drm_connector connector1;
	u32 h1_width, h1_height;	/* head 1's scanout geometry */
	u32 display_dpms1;
	bool head_mode_ready[2];	/* prevent uploads after a refused mode set */

	/* Chained DMA ring for scanout and geometry jobs. The
	 * process-context producer appends CBs to a hardware chain the engine
	 * walks continuously; the ISR (and process-context polling fallback)
	 * reaps completed slots. Port of WCQueueDmaDescriptor @0x3bafd /
	 * WCRemoveCompletedDescriptors @0x3b63e with single-CB descriptors.
	 * in-flight = (u32)(ring_head - ring_tail); slot = idx & WC_RING_MASK.
	 * ring_head advances in the producer (under dma_mutex + irq_lock);
	 * ring_tail advances in the reaper (under irq_lock). */
	bool ring_ok;
	__le32 *cbring;			/* WC_RING_SLOTS control blocks (coherent) */
	dma_addr_t cbring_bus;
	void *slot_buf[WC_RING_SLOTS];	/* per-slot payload bounce (coherent) */
	dma_addr_t slot_bus[WC_RING_SLOTS];
	struct wc_job ring_job[WC_RING_SLOTS];	/* same lifetime as slot_buf[] */
	u32 ring_head, ring_tail;	/* free-running submit / reap counters */
	wait_queue_head_t ring_wq;	/* producer waits here for a free slot */
	u32 ring_submitted, ring_reaped;/* debug counters */
	u32 ring_restarts;		/* engine-drained-before-link race restarts */
	/*
	 * Both restart sites write NEXTCB and issue GO on an engine they have
	 * just sampled as parked, from three separate MMIO reads.  If the engine
	 * moves between the sample and the write, NEXTCB can end up pointing at
	 * the block the engine is already executing -- which is exactly the
	 * state both observed wedges reported (`ctrl 00000007, NEXTCB == CURCB`,
	 * docs/06-dma-and-memory.md section 6.7.6).  That is a hypothesis, not a
	 * finding, so the evidence to test it is captured here and printed by the
	 * drain timeout rather than acted on.
	 */
	u32 ring_restart_producer;	/* kicked from wc_ring_append_ctrl_locked */
	u32 ring_restart_reaper;	/* kicked from wc_ring_reap */
	u32 ring_restart_addr;		/* the last value written to NEXTCB */
	u32 ring_restart_slot;		/* the ring slot it was kicked for */
	ktime_t ring_restart_at;	/* when, so the drain can say "N ms ago" */
	/* The pre-wedge trace (wc_dmatrace()): the live ring, and the copy taken
	 * when the engine wedged, printed by dmatrace_dump_work. */
	struct wc_dmatrace_ev dmatrace[WC_DMATRACE_LEN];
	atomic_t dmatrace_pos;
	struct wc_dmatrace_ev dmatrace_wedge[WC_DMATRACE_LEN];
	unsigned int dmatrace_wedge_pos;
	bool dmatrace_wedge_valid;
	struct work_struct dmatrace_dump_work;
	/* Who built the chain __wc_dma_kick_wait_locked() is about to start. */
	unsigned long dma_sync_caller;
	u32 dma_sync_len, dma_sync_tbus;
	u32 ring_full_waits, ring_timeouts;
	u32 tex_ring_uploads;		/* uploads that went through the ring */
	/* DRAW rejections by site, for debugfs: the per-entry validator, the
	 * whole-stream tail check, and the build/submit after validation.  The
	 * once-only log line is consumed by the first bad stream of a module
	 * load (piglit provokes some on purpose), so these count instead. */
	u32 draw_reject_entry, draw_reject_tail, draw_reject_build;
	u32 draw_reject_last_index, draw_reject_last_type, draw_reject_last_hdr;
	int draw_reject_last_ret;
	/* How often indirect execution rewrites the five live Tomcat primitive
	 * slots.  Each update adds WC3D_EXEC_ADDRESS_WORDS to a DRAW prefix; a
	 * function histogram distinguishes a real execution-path cost from ring
	 * or presentation waits in controlled game A/B runs. */
	u32 execute_table_updates;
	u32 execute_table_function_updates[0x26];

	/*
	 * Asynchronous swap.
	 *
	 * The display-select FILL is not a register write, so it is not atomic
	 * against scanout and has to land inside the ~650 us blanking interval.
	 * Waiting for that interval inside the ioctl costs 5.9 ms of every frame
	 * (measured), all of it dead: the client cannot build the next frame
	 * while it sits there.
	 *
	 * So the FILL is appended to the ring like any other job, but the CHAIN
	 * IS HELD -- built and linked, never started -- and the VRT interrupt
	 * starts it.  Anything the client submits next links behind it and
	 * inherits the ordering for free, which is what lets SUBMIT_SWAP return
	 * immediately instead of blocking: the draws that follow a swap must
	 * execute after its flip, and now they do because the engine says so
	 * rather than because the client waited.
	 *
	 * ring_held_cb is the swap control block's bus address while held.  The
	 * hold is released by the VRT interrupt, or forced by any process-context
	 * path that cannot proceed without the engine (a drain, a full ring) --
	 * a tear beats a deadlock, exactly as the old poll's timeout said.
	 */
	bool ring_held;
	u32 ring_held_cb;
	ktime_t ring_held_at;
	/*
	 * The ASYNC swap generalizes the hold to a mid-chain BOUNDARY: the FILL
	 * may be appended while earlier CBs are still executing.  It is then
	 * appended UNLINKED (its predecessor's linkAddress stays 0), so the
	 * engine executes everything before it and parks; the VRT interrupt
	 * restarts the chain AT the FILL once the reaper has retired everything
	 * before it.  ring_held_pos is the FILL's free-running ring position
	 * (compare against ring_tail); ring_held_fresh says the ring was empty
	 * at the hold (the original fresh-chain release form applies);
	 * ring_held_seq is the swap's sequence, published when the FILL is
	 * actually issued -- the ioctl no longer publishes it.
	 */
	u32 ring_held_pos;
	bool ring_held_fresh;
	u64 ring_held_seq;
	u32 swap_async_notready;	/* edges skipped: work before the FILL */
	/*
	 * swap_queue=3, the WORKER TRIPLET.  The flush/DB-read pair may only
	 * run against a quiesced engine (the triplet law,
	 * docs/12-buffers-and-presentation.md section 12.4.4), and the queued swap's whole point is that no CLIENT
	 * waits for that quiesce.  So the swap ioctl hold-appends the FILL
	 * unflushed and queues this worker, which polls (mutex-free) for the
	 * ring to retire to the boundary and the register ladder to read
	 * idle -- the engine getting there on its own -- then takes dma_mutex
	 * briefly and runs the DEDICATED finish pair in exactly the sync
	 * path's proven idle context.  Only a flushed hold may be released;
	 * every readiness check requires ring_held_flushed, so an unflushed
	 * hold can never flip with dirty span caches (the =2a partial-frame
	 * bug), and a worker failure surfaces as a loud drain timeout rather
	 * than a silent wrong frame.
	 */
	bool ring_held_flushed;
	struct work_struct swap_flush_work;
	u32 swap_worker_runs, swap_worker_gaveup;
	u32 swap_async_vrt;		/* holds released by the VRT interrupt */
	u32 swap_async_forced;		/* holds released by a blocked producer */
	u64 swap_async_hold_ns;
	/* Producers that slept in wc_swap_wait_release until the edge -- the
	 * hold's REAL cost: it books itself into the caller's wall time and no
	 * cycles profile ever sees it. */
	u32 hold_waiters;
	u64 hold_wait_ns;
	/* Interrupt-entry to GO, i.e. how much of the ~650 us blanking interval
	 * this driver spends before the display-select FILL is even started.
	 * What it CANNOT see is the dispatch latency before entry. */
	u64 swap_isr_ns;
	u32 swap_isr_max_ns;
	/*
	 * VRT edge history, which is how a LATE interrupt is recognised.
	 *
	 * The driver's own path from interrupt entry to the display-select GO is
	 * 12 us against a blanking interval of ~530 us, so it is never the
	 * problem.  What is, about once in two thousand swaps, is dispatch
	 * latency before entry -- this board runs console=ttyS0,9600 with
	 * ignore_loglevel, where a single unrelated printk holds interrupts off
	 * for tens of milliseconds.  Servicing that edge would put the FILL
	 * outside the interval and tear one frame.
	 *
	 * It cannot be measured directly (the edge time is unknown), but it can
	 * be inferred: with VRT armed continuously, consecutive serviced edges
	 * are one refresh period apart, so an interval materially LONGER than a
	 * period means this one was serviced late.  Then hold for the next edge
	 * instead: a dropped frame is invisible, a torn one is not.
	 *
	 * vrt_period_ns is the running minimum of observed intervals, which is
	 * the period by construction, and is reset when the mode changes.
	 */
	ktime_t vrt_last;
	u32 vrt_period_ns;
	u32 vrt_period_samples;
	u32 swap_async_late;		/* edges skipped as too late to be safe */

	/*
	 * Native 3D submit (ABI 1.1).  DRAW returns after its slot is queued.
	 * The IRQ-first ring reaper (with producer/poll fallback) advances
	 * submit_seq_dma_done only after the terminal DMA control block has been
	 * consumed and the source slot is reusable.  That is not a render finish.
	 *
	 * submit_seq_render_done is the separate fragment-pipeline-drained point
	 * (ABI 1.3).  FINISH and display-target SWAP advance it only after their
	 * ordered flush command plus fragment-dependent device-to-host read has
	 * returned; the raw DMA IRQ must never advance it.
	 */
	u64 submit_seq_next;		/* last assigned submit sequence (0 = none) */
	u64 submit_seq_dma_done;	/* last source-buffer-reusable sequence */
	u64 submit_seq_render_done;	/* last fragment-drained sequence (FINISH) */
	u64 submit_seq_failed;		/* pre-reset fences invalidated by reset */
	wait_queue_head_t submit_wq;	/* WAIT sleeps for DMA consumption */
	struct wc_3d_context context3d;	/* sole kernel-owned Phase-3 context */
	struct list_head render_targets;
	struct wc_render_target *bound_render_target;	/* primary-node object */
	struct wc_render_target *programmed_render_target;
	unsigned int render_target_count;	/* bound render-node objects */
	bool render_targets_exclusive;		/* unflagged render-node bind */
	u32 render_target_cookie_next;
	struct wc_scanout_lease scanout_lease;
	wait_queue_head_t scanout_lease_wq;
	struct wc_tex_pool tex;		/* texture memory, multi-slot (ABI 1.15) */
	u32 tex_mem_bytes;		/* strap-reported texture memory, 0 = unknown */
	u32 tex_wrap_bit;		/* bank span in dwords; bit 31 selects bank 1 */
};

#define to_wildcat(dev) container_of(dev, struct wildcat_device, drm)

/* Record one pre-wedge trace event.  Lock-free: concurrent recorders take
 * distinct entries, and a reader may see one torn entry. */
static inline void wc_dmatrace(struct wildcat_device *wc, u8 kind, u8 slot,
			       u32 a, u32 b, u32 c, u32 d)
{
	unsigned int i = (unsigned int)atomic_inc_return(&wc->dmatrace_pos) - 1;
	struct wc_dmatrace_ev *e = &wc->dmatrace[i & (WC_DMATRACE_LEN - 1)];

	e->ns = ktime_get_ns();
	e->a = a;
	e->b = b;
	e->c = c;
	e->d = d;
	e->head = (u16)wc->ring_head;
	e->tail = (u16)wc->ring_tail;
	e->slot = slot;
	WRITE_ONCE(e->kind, kind);
}

static inline bool wc_engine_is_wedged(struct wildcat_device *wc)
{
	return atomic_read(&wc->engine_wedged) != 0 ||
		(READ_ONCE(wc->recovery_active) &&
		 (in_interrupt() || READ_ONCE(wc->recovery_task) != current));
}

/*
 * The engine lock (docs/06-dma-and-memory.md section 6.7.7).  dma_mutex still
 * excludes every other producer, so it never contends today: it marks the part
 * of each dma_mutex section that drives the engine.  Taking it again from the
 * same task is a no-op, and wc_dma_unlock() ends the span with the section.
 */
static inline void wc_engine_lock(struct wildcat_device *wc)
{
	lockdep_assert_held(&wc->dma_mutex);
	if (READ_ONCE(wc->engine_owner) == current)
		return;
	mutex_lock(&wc->engine_mutex);
	WRITE_ONCE(wc->engine_owner, current);
}

static inline bool wc_engine_held(struct wildcat_device *wc)
{
	return READ_ONCE(wc->engine_owner) == current;
}

static inline void wc_dma_unlock(struct wildcat_device *wc)
{
	if (wc_engine_held(wc)) {
		WRITE_ONCE(wc->engine_owner, NULL);
		mutex_unlock(&wc->engine_mutex);
	}
	mutex_unlock(&wc->dma_mutex);
}

void wc_engine_assert_held(struct wildcat_device *wc, const char *where);
#define WC_ENGINE_ASSERT(wc)	wc_engine_assert_held((wc), __func__)

void wc_recovery_init(struct wildcat_device *wc);
bool wc_recovery_requested(void);
void wc_recovery_start(struct wildcat_device *wc);
void wc_recovery_queue(struct wildcat_device *wc);
void wc_recovery_stop(struct wildcat_device *wc);
int wc_display_recover(struct wildcat_device *wc);
void wc_cursor_recover(struct wildcat_device *wc);
int wc_dma_recovery_prime(struct wildcat_device *wc);

static inline u32 wc_xrgb_to_rlow(u32 v)
{
	return (v & 0xff00ff00) | ((v >> 16) & 0xff) | ((v & 0xff) << 16);
}

/*
 * Return the in-memory little-endian image-write/aperture representation.
 * On a big-endian CPU, cpu_to_le32(wc_xrgb_to_rlow(v)) is exactly an
 * eight-bit rotate: XXRRGGBB -> RRGGBBXX.  Spelling that identity directly
 * avoids the compiler expanding the two byte permutations into a long scalar
 * sequence in the scanout loop.  Keep the generic expression on LE targets.
 */
static inline u32 wc_xrgb_to_dma(u32 v)
{
#ifdef __BIG_ENDIAN
	return rol32(v, 8);
#else
	return cpu_to_le32(wc_xrgb_to_rlow(v));
#endif
}

/*
 * Convert one primary-plane pixel to the Wildcat's in-memory [R,G,B,X]
 * image-write representation.  DRM_FORMAT_HOST_XRGB8888 is a CPU-native
 * 0x00RRGGBB word, which is what wc_xrgb_to_dma() has always consumed.
 * Canonical DRM_FORMAT_XRGB8888 is different on a big-endian host: its bytes
 * are [B,G,R,X], so first turn that byte array into the native XRGB word.
 *
 * Both formats are advertised on sparc64: BX24 is used by fbdev/Xorg while
 * software Wayland compositors such as Weston allocate canonical XR24 dumb
 * buffers.  Treating XR24 as the host-order alias turns blue into yellow.
 */
static inline u32 wc_fb_pixel_to_dma(u32 v, u32 format)
{
#ifdef __BIG_ENDIAN
	if (format == DRM_FORMAT_XRGB8888)
		return rol32(swab32(v), 8);
#else
	(void)format;
#endif
	return wc_xrgb_to_dma(v);
}

#ifdef __BIG_ENDIAN
/*
 * Two pixels per 64-bit load.  On a big-endian host the first pixel of the
 * pair is the high word, so each half gets exactly the per-pixel conversion:
 * the host-order word [X,R,G,B] rotates to [R,G,B,X], and canonical
 * XRGB8888 bytes [B,G,R,X] swap bytes 0 and 2 to give the same [R,G,B,X].
 */
static inline u64 wc_host_xrgb_pair_to_dma(u64 q)
{
	return ((q << 8) & 0xffffff00ffffff00ULL) |
	       ((q >> 24) & 0x000000ff000000ffULL);
}

static inline u64 wc_xrgb8888_pair_to_dma(u64 q)
{
	return (q & 0x00ff00ff00ff00ffULL) |
	       ((q >> 16) & 0x0000ff000000ff00ULL) |
	       ((q << 16) & 0xff000000ff000000ULL);
}
#endif

/*
 * Convert one row of primary-plane pixels into image-write words.  The format
 * is decided once per row: in the per-pixel loop `fb->format->format` was
 * reloaded for every pixel, because the store into the slot may alias it.
 *
 * The loop is memory-bound, not arithmetic-bound.  X wrote the shadow a
 * window or a frame earlier and the ring cycles 64 slots of 256 KiB, so both
 * streams are cold; 79% of the per-pixel loop's samples waited on the source
 * load.  Each stream is prefetched one 256-byte step ahead, once per 64-byte
 * line, the source with 64-bit loads.  Prefetches may run past either
 * buffer: a prefetch never faults, which U3memcpy relies on as well.  See
 * docs/06-dma-and-memory.md section 6.8.3.
 */
static inline void wc_fb_row_to_dma(u32 *dst, const u32 *src, unsigned int n,
				    u32 format)
{
#ifdef __BIG_ENDIAN
	const bool canonical = format == DRM_FORMAT_XRGB8888;
	const u64 *pair;
	unsigned int i, pairs;

	if (n && ((unsigned long)src & 4)) {
		*dst++ = wc_fb_pixel_to_dma(*src++, format);
		n--;
	}
	pair = (const u64 *)src;
	pairs = n / 2;
	for (i = 0; i < pairs; i++) {
		u64 v;

		if (!(i & 7)) {
			prefetch(pair + i + 32);
			prefetchw(dst + 2 * i + 64);
		}
		v = canonical ? wc_xrgb8888_pair_to_dma(pair[i]) :
				wc_host_xrgb_pair_to_dma(pair[i]);
		dst[2 * i] = v >> 32;
		dst[2 * i + 1] = v;
	}
	if (n & 1)
		dst[n - 1] = wc_fb_pixel_to_dma(src[n - 1], format);
#else
	unsigned int i;

	for (i = 0; i < n; i++)
		dst[i] = wc_fb_pixel_to_dma(src[i], format);
#endif
}

/* ---- module parameters (defined in wildcat_main.c) ---------------------- */
extern int param_heal, param_truecolor, param_dma, param_dmatest;
extern int param_unwedge;
extern int param_lifecycle;

/*
 * Wedge breadcrumb, persisted in the device's own PCI config space.
 *
 * On sparc64 an MMIO bus error is a DEFERRED error trap and
 * arch/sparc/kernel/traps_64.c:cheetah_deferred_handler() forces
 * recoverable = 0 whenever the AFAR is not main memory, then panics -- the
 * exception-table fixup lives inside the is_memory arm, and the only escape
 * hatch (pci_poke_in_progress, arch/sparc/kernel/pci_impl.h) is arch-private
 * and never EXPORT_SYMBOL'd, so no module can arm it.  There is also no
 * pci_error_handlers path in the sparc64 arch code.  Therefore the FIRST
 * readl() on a wedge-poisoned aperture panics the machine and nothing in this
 * driver can make it not.  Measured twice.
 *
 * PCI CONFIG space is a different mechanism and stays safe: sun4u_read_pci_cfg()
 * pre-sets the caller's variable and pci_config_read32() only writes it back
 * when the poke did not fault, so a dead device reads 0xffffffff instead of
 * panicking.  ⚠ DWORD READS ONLY -- the size-1 and size-2 paths launder the
 * value through an uninitialised local (tmp8/tmp16) and overwrite the safe
 * preset with stack garbage on a fault.
 */
/* IEEE-754 single-precision bit patterns, for command words built without
 * floating point in the kernel. */
/* WC_F32_ONE is shared with the portable emitters in wildcat_cougar_regs.h. */

/* The driver's own poison for buffers it expects the engine to overwrite. */
#define WC_POISON_BYTE		0xa5
#define WC_POISON_WORD		0xa5a5a5a5u
/* A second, distinct poison: the texcopy probe fills the two Cougar replicas with
 * different bytes to prove the readback's replica selector actually selects,
 * before believing "the replicas are identical". */
#define WC_TEXCOPY_POISON2_BYTE	0x5c

#define WC_MARK_CLEAR	0x00	/* clean shutdown; board believed sane */
#define WC_MARK_ACTIVE	0x5a	/* driving the engine right now */
#define WC_MARK_WEDGED	0x5b	/* engine wedged; refuse re-probe until reset */
void wc_mark_write(struct pci_dev *pdev, u8 mark);
extern int param_dma_scanout, param_dma_drain, param_dma_irq, param_dma_ring;
extern int param_dmabench, param_ucode, param_occlusion_probe;
extern int param_readback_probe, param_present_probe, param_display_target;
extern int param_fastclear_probe;
extern int param_fastclear;
extern int param_pbuffer_bar0_probe;
extern int param_msaa_probe;
extern int param_readback_engine;
extern int param_zs_readback_explicit;
extern int param_target_trace;
extern int param_line_aa_quality;
extern int param_alpha_buffer;
extern int param_pbuffer_clear, param_swap_vblank, param_swap_async;
extern int param_swap_queue;
extern int param_target_switch_queued;
extern int param_thermal_irq;
/* The single computer of the PY_CSR enable byte.  Every site that writes the
 * enable byte must go through this, or it will silently drop a demand-armed
 * source that it does not know about.  Caller holds wc->irq_lock. */
u32 wc_intr_enable_mask(const struct wildcat_device *wc);
/* Install the current interrupt enable mask.  Caller holds wc->irq_lock. */
void wc_intr_rearm(struct wildcat_device *wc);
extern bool param_double_buffer;

/* ---- cross-file data objects -------------------------------------------- */
extern const struct hwmon_chip_info wc_hwmon_chip;		/* wildcat_i2c.c */
extern const u32 wc_cmc_console[4];				/* wildcat_modeset.c */
extern const u64 wildcat_modifiers[];				/* wildcat_cursor.c */
extern const struct drm_simple_display_pipe_funcs wildcat_pipe_funcs;
void wc_install_scanout_position(struct wildcat_device *wc);
int wc_display_properties_init(struct wildcat_device *wc);
void wildcat_restore_scanout(struct wildcat_device *wc);
extern const struct drm_connector_funcs wildcat_conn_funcs;
extern const struct drm_connector_helper_funcs wildcat_conn_helper_funcs;
extern const struct drm_connector_funcs wildcat_conn1_funcs;
extern const struct drm_connector_helper_funcs wildcat_conn1_helper_funcs;
extern const struct drm_mode_config_funcs wildcat_mode_config_funcs;

/* ---- wildcat_i2c.c ------------------------------------------------------ */
int wc_i2c_register(struct device *parent, struct wc_i2c_bus *bus,
		    const char *name, void __iomem *ctl, int shift,
		    bool scl_sense);
int wc_ddc1_register(struct device *parent, struct wildcat_device *wc);
int wc_ddc1_read_edid(struct wildcat_device *wc, u8 *buf, size_t size,
		      size_t *len);
int wc_lm75_read16(struct wc_i2c_bus *bus, u8 reg, s32 *mdeg);
void wc_thermal_monitor_start(struct wildcat_device *wc);
void wc_thermal_monitor_stop(struct wildcat_device *wc, bool hardware_ok);
int wc_thermal_guard(struct wildcat_device *wc);
/* Called from the hardirq with irq_lock held, after WC_INTR_TOMCAT was seen.
 * Returns true if the source was masked and work was queued. */
bool wc_thermal_irq(struct wildcat_device *wc);
struct seq_file;
int wc_thermal_probe_run(struct seq_file *m, struct wildcat_device *wc);

/* ---- wildcat_modeset.c -------------------------------------------------- */
enum drm_mode_status wc_mode_check(struct wildcat_device *wc,
				   const struct drm_display_mode *mode);
void wc_write_gsr(struct wildcat_device *wc, u32 val);
/* Install a routing that may write-enable fewer cougars than gsr_main, with
 * the routed subsystem interrupt masked for the duration.  Parks nest.  Both
 * take wc->irq_lock internally; neither may be called with it held. */
void wc_gsr_park(struct wildcat_device *wc, u32 route);
void wc_gsr_unpark(struct wildcat_device *wc);
void wc_write_cmc(struct wildcat_device *wc, const u32 cmc[4]);
bool wc_vblank_window_open(struct wildcat_device *wc, bool may_sleep);
void wc_vblank_window_close(struct wildcat_device *wc);
int wc_modeset(struct wildcat_device *wc, const struct drm_display_mode *mode);

/* What jfb keeps per pipe (aPipes[pipe], DetermineConfiguration3@0x001180f4)
 * and per topology, as wc_modeset_pipe() needs it. */
struct wc_pipe_cfg {
	u32 pipe;		/* 0, or 1 = head 1 (two pipes only) */
	u32 n;			/* Cougars in this pipe (sc->dwNumCougars) */
	u32 main, load, slave;	/* dwSubsysRouting{Main,Load,Slave} */
	u32 clkgen_c2;		/* dwSelectedClkGenCFreqTimes2 */
	bool two_pipes;		/* dwNumPipes == 2: per-pipe PLL bank, DACFG */
	bool adopt;		/* take this pipe's geometry as wc->width/... */
};
int wc_modeset_pipe(struct wildcat_device *wc,
		    const struct drm_display_mode *mode,
		    const struct wc_pipe_cfg *cfg);

/* ---- wildcat_two_pipe.c: head-1 first light (lab instrument) ------------ */
void wc_two_pipe_init(struct wildcat_device *wc);
bool wc_two_pipe_active(const struct wildcat_device *wc);
/* dual_head=1: the two-pipe topology for the life of the module */
int wc_two_pipe_probe(struct wildcat_device *wc);
void wc_two_pipe_teardown(struct wildcat_device *wc);
int wc_dual_head_wait_idle(struct wildcat_device *wc);
int wc_dual_head_init_planes(struct wildcat_device *wc, unsigned int head,
			     u32 w, u32 h);

/* aPipes[head].dwSubsysRoutingMain == Load with one Cougar per pipe
 * (DetermineConfiguration3@0x00118280): 0x010f0101 / 0x010f0202. */
static inline u32 wc_head_route(unsigned int head)
{
	return WC_GSR_ROUTE_BASE | WC_GSR_ROUTE_COUGAR(head);
}

/* ---- wildcat_dma.c ------------------------------------------------------ */
void wc_engine_wedge(struct wildcat_device *wc, const char *where);
void wc_dmatrace_init(struct wildcat_device *wc);
void wc_dmatrace_show(struct seq_file *m, const struct wc_dmatrace_ev *ev,
		      unsigned int pos);
void wc_engine_wedge_finish(struct wildcat_device *wc, const char *where,
			    bool newly_wedged);
int wc_dma_submit_sync(struct wildcat_device *wc, dma_addr_t bus,
		       u32 len, u32 tbus, u32 ctrl_extra);
void wc_dma_init(struct wildcat_device *wc, struct pci_dev *pdev);
void wc_dma_shutdown(struct wildcat_device *wc, struct pci_dev *pdev);
void wc_swap_flush_work_init(struct wildcat_device *wc);
void wc_swap_flush_work_cancel(struct wildcat_device *wc);
void wc_texcopy_witness_init(struct wildcat_device *wc);
void wc_texcopy_witness_cancel(struct wildcat_device *wc);
int wc_enable_vblank(struct drm_simple_display_pipe *pipe);
int wc_soft_vblank_enable(struct drm_simple_display_pipe *pipe);
void wc_soft_vblank_disable(struct drm_simple_display_pipe *pipe);
void wc_soft_vblank_init(struct wildcat_device *wc);
void wc_display_hotplug(struct wildcat_device *wc);
void wc_disable_vblank(struct drm_simple_display_pipe *pipe);
void wc_dma_fence_test(struct wildcat_device *wc);
void wc_dma_warmup(struct wildcat_device *wc);
int wc_dma_establish_2d(struct wildcat_device *wc);
void wc_dma_fifo_test(struct wildcat_device *wc);
void wc_dma_image_test(struct wildcat_device *wc);
void wc_dma_wide_test(struct wildcat_device *wc);
void wc_dma_bench(struct wildcat_device *wc);
void wc_ring_drain(struct wildcat_device *wc);
void wc_ring_drain_unlocked(struct wildcat_device *wc);
void wc_swap_release_hold(struct wildcat_device *wc);
void wc_vrt_forget_period(struct wildcat_device *wc);
void wc_vrt_arm(struct wildcat_device *wc, u32 period_ns);
void wc_vrt_disarm(struct wildcat_device *wc);
void wc_ring_poll(struct wildcat_device *wc);
void wc_flush_rect32_dma(struct wildcat_device *wc, u32 cougar_mask,
			 struct drm_plane_state *state,
			 const struct drm_rect *rect);
int wc_2d_op(struct wildcat_device *wc, struct drm_file *submit_file,
	     bool is_copy,
	     u32 dx, u32 dy, u32 w, u32 h, u32 sx, u32 sy, u32 rlow_color,
	     u64 *out_seq);
int wc_2d_upload(struct wildcat_device *wc, u32 dx, u32 dy, u32 w, u32 h,
		 const u32 *pixels);
int wc_3d_submit(struct wildcat_device *wc, struct drm_file *file,
		 const u32 *cmd_le, u32 n_words, u64 target_generation,
		 bool expected_msaa, u32 execute_function, u32 msctrl,
		 bool x11_front, u64 *out_seq);
int wc_3d_clear(struct wildcat_device *wc, struct drm_file *file,
		 u32 buffers, u32 clear_color, u32 clear_depth,
		 u32 color_write_mask, bool alpha_buffer, u32 stencil_word,
		 u64 *out_seq);
int wc_3d_accum(struct wildcat_device *wc, struct drm_file *file,
		u32 context_cookie, u32 op, u32 factor_bits,
		const s32 clear[4], u32 color_write_mask,
		bool alpha_buffer, u32 x, u32 y, u32 width, u32 height,
		u64 *out_seq);
void wc_3d_accum_release(struct wildcat_device *wc, struct drm_file *file,
			 u32 context_cookie);
int wc_3d_render_finish(struct wildcat_device *wc, struct drm_file *file,
			u64 *out_seq);
int wc_3d_frame_finish(struct wildcat_device *wc, struct drm_file *file,
		       u64 *out_seq);
int wc_msaa_probe_run(struct seq_file *m, struct wildcat_device *wc);
int wc_3d_set_msaa(struct wildcat_device *wc, struct drm_file *file,
		   u32 samples);
int wc_3d_force_msaa_off(struct wildcat_device *wc);
int wc_3d_set_double_buffer(struct wildcat_device *wc, bool enable);
bool wc_3d_hidden_draw_has(const struct wildcat_device *wc,
			   const struct drm_file *file);
struct wc3d_target wc_3d_target_for_locked(struct wildcat_device *wc,
					   struct drm_file *file);
struct wc_render_target *wc_render_target_bound(struct wildcat_device *wc,
					       const struct drm_file *file);
u64 wc_3d_target_generation_locked(struct wildcat_device *wc,
				   const struct drm_file *file);
int wc_render_target_layout_locked(struct wildcat_device *wc,
				   struct wc_render_target *target,
				   const struct wc_render_target *replace,
				   struct wc3d_target *layout);
int wc_3d_release_render_target_locked(struct wildcat_device *wc,
				       struct wc_render_target *target,
				       bool closing);
u32 wc_gem_render_target_cookie(struct drm_gem_object *obj);
void wc_gem_set_render_target_cookie(struct drm_gem_object *obj, u32 cookie);
struct wc_tex_alloc *wc_gem_snapshot(struct drm_gem_object *obj);
void wc_gem_set_snapshot(struct drm_gem_object *obj, struct wc_tex_alloc *al);
void wc_snapshot_gem_free(struct wildcat_device *wc, struct drm_gem_object *obj);
void wc_snapshot_reap_worker(struct work_struct *work);
/*
 * The widest texture an engine copy (TEXCOPY, SNAPSHOT COPY) may write.
 * 2048 is the tested maximum supported by the packet builder and texture
 * allocator.  A copy defers the routed Cougar leaf IRQ until an ordered finish
 * proves it drained: the Cougar cannot answer that status read while a copy
 * completes.  See docs/11-textures.md section 11.14.6.
 */
#define WC_ENGINE_COPY_MAX_WIDTH	2048u
/* The limit in force, overridable for the 1024-width regression control. */
unsigned int wc_engine_copy_max_width(void);

int wc_3d_snapshot_copy(struct wildcat_device *wc, struct drm_file *file,
			struct drm_gem_object *obj, u32 width, u32 height,
			u32 *out_grants, struct drm_wildcat_snapshot *damage);
struct wc_tex_alloc *wc_tex_find(struct wildcat_device *wc,
				 struct drm_file *file, u32 address);
int wc_3d_texcopy_target(struct wildcat_device *wc, struct drm_file *file,
			 u32 address, u32 tex_w, u32 tex_h, u32 src_x,
			 u32 src_y, u32 dst_x, u32 dst_y, u32 w, u32 h);
int wc_3d_generate_mipmap(struct wildcat_device *wc, struct drm_file *file,
			   u32 width, u32 height, u32 levels,
			   const u32 *address);
int wc_3d_texcopy(struct wildcat_device *wc, struct drm_file *file,
		  struct drm_file *src_owner, struct drm_gem_object *src_obj,
		  u32 address, u32 tex_w, u32 tex_h,
		  u32 src_x, u32 src_y, u32 dst_x, u32 dst_y, u32 w, u32 h);
int wc_3d_select_target_locked(struct wildcat_device *wc,
			       struct drm_file *file);
int wc_3d_select_shared_locked(struct wildcat_device *wc);
bool wc_3d_display_write_allowed_locked(struct wildcat_device *wc,
					struct drm_file *file);
void wc_3d_note_drawn_locked(struct wildcat_device *wc,
			     struct drm_file *file);
int wc_3d_hidden_draw_add(struct wildcat_device *wc, struct drm_file *file);
bool wc_3d_hidden_draw_remove(struct wildcat_device *wc,
			      const struct drm_file *file);
int wc_3d_settle_buffering(struct wildcat_device *wc);
int wc_3d_set_target(struct wildcat_device *wc, struct drm_file *file,
		     bool offscreen, u32 width, u32 height,
		     struct wc_render_target *object);
bool wc_3d_target_color_only_locked(const struct wildcat_device *wc,
				  const struct drm_file *file);
int wc_tex_transfer(struct wildcat_device *wc, bool upload, u32 target,
		    u32 width, u32 height, u32 depth, u32 address,
		    u32 map_format, u32 host_format, void *buffer);
/* The part of a 2D map a TEX_UPLOAD loads: a band of rows (ABI 1.67),
 * narrowed to a window of columns (ABI 1.70), read from rows `stride` bytes
 * apart in the caller's memory.  All zero: the whole map, packed. */
struct wc_tex_region {
	u32 x, y, cols, rows, stride;
};
int wc_tex_upload_user(struct wildcat_device *wc, u32 target, u32 width,
		       u32 height, u32 depth, u32 address, u32 map_format,
		       u32 host_format, const struct wc_tex_region *region,
		       const void __user *texels, bool *handled);
int wc_fbmem_transfer(struct wildcat_device *wc, bool upload, u32 cougar,
		      u32 region, u32 word_offset, u32 word_count,
		      u32 *buffer);
int wc_3d_swap(struct wildcat_device *wc, struct drm_file *file,
	       u64 *out_seq);

/* ---- wildcat_3d.c ------------------------------------------------------- */
void wc_3d_context_init(struct wildcat_device *wc);
void wc_3d_target_update(struct wildcat_device *wc);
void wc_3d_target_update_locked(struct wildcat_device *wc);
int wc_3d_prepare_modeset_locked(struct wildcat_device *wc);
void wc_3d_trace_target_locked(struct wildcat_device *wc, struct drm_file *file,
			       const char *event, int ret);
int wc_3d_build_stream_locked(struct wildcat_device *wc, __le32 *dst,
			      u32 capacity_words, const u32 *client_le,
			      u32 client_words, u32 clear_probe,
			      bool reset_depthvis, bool use_execute_table,
			      u32 execute_function,
			      u32 *out_words,
			      bool *out_first_use,
			      bool *out_execute_table);
int wc_3d_build_fastclear_arm_locked(struct wildcat_device *wc, __le32 *dst,
				     u32 capacity_words,
				     const struct wc3d_target *target,
				     const struct wc3d_fastclear_tag *tag,
				     bool first_use, u32 *out_words);
int wc_3d_build_fastclear_retire_locked(struct wildcat_device *wc, __le32 *dst,
					u32 capacity_words,
					const struct wc3d_target *target,
					const struct wc3d_fastclear_tag *tag,
					u32 *out_words);
int wc_3d_fastclear_retire_locked(struct wildcat_device *wc);
int wc_3d_fastclear_retire(struct wildcat_device *wc);
int wc_3d_build_fastclear_probe_locked(struct wildcat_device *wc, __le32 *dst,
			     u32 capacity_words, u32 mode, u32 buffers,
			     u32 clear_color, u32 clear_depth,
			     u32 color_write_mask, bool alpha_buffer,
			     u32 stencil_word,
			     u32 *out_words, bool *out_first_use);
int wc_3d_build_clear_locked(struct wildcat_device *wc, __le32 *dst,
			     u32 capacity_words, u32 buffers,
			     u32 clear_color, u32 clear_depth,
			     u32 color_write_mask, bool alpha_buffer,
			     u32 stencil_word,
			     u32 *out_words, bool *out_first_use);
int wc_3d_build_accum_locked(struct wildcat_device *wc, __le32 *dst,
			     u32 capacity_words, u32 op, u32 factor_bits,
			     const s32 clear[4], u32 color_write_mask,
			     bool alpha_buffer, u32 x, u32 y, u32 width,
			     u32 height, u32 *out_words,
			     bool *out_first_use);
int wc_3d_build_fragment_flush(__le32 *dst, u32 capacity_words,
			       u32 num_cougars, u32 *out_words);
int wc_3d_build_swap(__le32 *dst, u32 capacity_words, u32 buffer,
		     u32 width, u32 height, u32 *out_words);
int wc_3d_build_swap_vendor_pieces(__le32 *preamble, __le32 *stop,
				   __le32 *swap, u32 capacity_words,
				   const struct wc3d_target *target,
				   u32 buffer, u32 width, u32 height, u32 slots,
				   u32 *preamble_words, u32 *stop_words,
				   u32 *swap_words);
int wc_3d_build_swap_wait_for_target(__le32 *dst, u32 capacity_words,
				     const struct wc3d_target *target,
				     u32 buffer, u32 width, u32 height,
				     u32 mode, u32 *out_words);
int wc_3d_build_swap_for_target(__le32 *dst, u32 capacity_words,
				const struct wc3d_target *target, u32 buffer,
				u32 width, u32 height, u32 *out_words);
int wc_3d_build_readback_locked(struct wildcat_device *wc,
				__le32 *setup, u32 setup_capacity,
				__le32 *close, u32 close_capacity,
				u32 x, u32 y, u32 width, u32 height,
				u32 render_command, bool opposite_image,
				u32 *setup_words, u32 *close_words);
/*
 * One bounded engine-readback chunk.  The width limit is the widest run the
 * vendor descriptor is built for here; the height limit keeps the pixel buffer
 * inside the synchronous coherent DMA page, so a taller rectangle is walked in
 * strips (wc_depth_readback_locked / wc_color_readback_locked).
 */
#define WC_READBACK_MAX_WIDTH	2048u
#define WC_READBACK_MAX_HEIGHT	32u

int wc_depth_readback_locked(struct wildcat_device *wc, u32 x, u32 y,
			     u32 width, u32 height, u32 *out);
int wc_stencil_readback_locked(struct wildcat_device *wc, u32 x, u32 y,
			       u32 width, u32 height, u32 *out);
int wc_color_readback_locked(struct wildcat_device *wc, u32 x, u32 y,
			     u32 width, u32 height, u32 *out,
			     bool opposite_image);
/* The texcopy lab probe: run the engine-side framebuffer-to-texture copy and report
 * whether it moved the right pixels.  Behind texcopy_probe=1 and a named
 * debugfs read; caller holds dma_mutex and owns the texture allocation. */
int wc_texcopy_probe_run(struct seq_file *m, struct wildcat_device *wc,
			 u32 address, u32 tex_w, u32 tex_h);
/* The depth-write lab probe: the depth DrawPixels stream with its overlay
 * swapped in and out, checked against a full depth readback.  Behind
 * zswrite_probe=1 and a named debugfs read; caller holds dma_mutex. */
int wc_zswrite_probe_run(struct seq_file *m, struct wildcat_device *wc);
/* ABI 1.69/1.101: host depth or stencil words into the selected plane, in the
 * matching readback layout and encoding.  Caller holds dma_mutex, has retired
 * any fast-clear tag and drained the ring; complete when it returns. */
/* Whether DRM_IOCTL_WILDCAT_ZS_WRITE can be served at all. */
bool wc_zs_write_available(const struct wildcat_device *wc);
int wc_zs_write_locked(struct wildcat_device *wc, u32 x, u32 y, u32 width,
		       u32 height, const u32 *depth, u32 stride);
int wc_stencil_write_locked(struct wildcat_device *wc, u32 x, u32 y,
			    u32 width, u32 height, const u32 *stencil,
			    u32 stride);
/* ABI 1.45: one in-framebuffer rectangle copy through the ordered engine
 * FIFO (the ICDCopyPixels frame); coordinates are top-origin device rows.
 * Caller holds dma_mutex, has retired any fast-clear tag and drained the
 * ring.  Waits for the raster operation to go idle before returning. */
extern int param_copy_gcr;
extern int param_copy_anchor;
extern int param_copy_pos_scale;
int wc_copy_rect_locked(struct wildcat_device *wc, u32 src_x, u32 src_y,
			u32 dst_x, u32 dst_y, u32 width, u32 height,
			u32 zoom_x, u32 zoom_y);
int wc_3d_present_copy(struct wildcat_device *wc, struct drm_file *file,
		       struct wc_render_target *src_target,
		       struct drm_gem_object *src_obj,
		       u32 width, u32 height);
int wc_scanout_lease_acquire(struct wildcat_device *wc,
			     struct drm_file *master,
			     struct wc_render_target *target,
			     struct drm_gem_object *obj,
			     u32 width, u32 height);
int wc_scanout_lease_present(struct wildcat_device *wc,
			     struct drm_file *master,
			     struct drm_gem_object *obj,
			     u32 width, u32 height, u64 *out_seq);
int wc_scanout_lease_revoke(struct wildcat_device *wc,
			    struct drm_file *master,
			    struct drm_gem_object *obj, u64 *out_seq);
void wc_scanout_lease_drop_locked(struct wildcat_device *wc);
void wc_scanout_lease_drop_file(struct wildcat_device *wc,
				struct drm_file *file);
int wc_3d_build_present_copy_locked(struct wildcat_device *wc, __le32 *dst,
				    u32 capacity_words,
				    const struct wc3d_target *source,
				    u32 *out_words);
int wc_3d_build_copy_locked(struct wildcat_device *wc, __le32 *dst,
			    u32 capacity_words, u32 src_x, u32 src_y,
			    u32 dst_x, u32 dst_y, u32 width, u32 height,
			    u32 zoom_x, u32 zoom_y, u32 *out_words);
void wc_3d_state_queued_locked(struct wildcat_device *wc, bool first_use,
			       bool execute_table, u32 execute_function);
int wc_3d_build_tex_upload(__le32 *dst, u32 capacity_words, u32 target,
			   u32 width, u32 height, u32 depth, u32 address, u32 load_mask,
			   u32 route_mask, u32 payload_words, u32 y, u32 rows,
			   u32 x, u32 cols, u32 map_format, u32 host_format,
			   u32 *out_words);
int wc_3d_build_tex_upload_continue(__le32 *dst, u32 capacity_words,
				    u32 payload_words, u32 *out_words);
int wc_3d_build_tex_readback(__le32 *dst, u32 capacity_words, u32 target,
			     u32 width, u32 height, u32 depth, u32 address, u32 cougar,
			     u32 map_format, u32 host_format, u32 *out_words);
int wc_3d_build_tex_close(__le32 *dst, u32 capacity_words, u32 *out_words);

/* ---- wildcat_ucode.c ---------------------------------------------------- */
void wc_ucode_load(struct wildcat_device *wc);
int wc_ucode_load_passthrough(struct wildcat_device *wc);
void wc_ucode_clear_geometry(struct wildcat_device *wc);

/* ---- wildcat_cursor.c --------------------------------------------------- */
void wildcat_cursor_init(struct wildcat_device *wc);

#endif /* _WILDCAT_KMS_H_ */
