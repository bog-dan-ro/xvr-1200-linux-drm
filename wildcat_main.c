// SPDX-License-Identifier: GPL-2.0
/*
 * wildcat_kms — minimal DRM/KMS driver for 3DLabs Wildcat 4 / Sun XVR-1200.
 *
 * TRUECOLOR: real 32bpp XRGB8888 scanout from the IMAGE plane, per
 * docs/04-display-and-modeset.md sections 4.3 and 4.4 (every step
 * hardware-proven):
 *
 *  - PCI probe (fn0 only); maps BAR1 (register block) and BAR0 (FB aperture).
 *  - Full hardware mode-set on every pipe enable, ported 1:1 from
 *    the Solaris 9 XVR-1200 kernel driver (/solaris9/jfb: jfb_video_init ->
 *    jfb_load_sync_regs -> jfb_video_layout -> jfb_multiview_init), per
 *    docs/04-display-and-modeset.md section 4.9. Video PLL,
 *    VTG/sync/blank timing, pixel FIFO, RAMDAC routing and the scanout
 *    buffer layout are all computed from the requested drm_display_mode;
 *    board parameters (cougar count, clkgen frequency, VTG strap) are read
 *    from the config-header straps like the vendor driver does. The DMT
 *    mode list up to 1280x1024 is exposed; every formula was verified
 *    byte-exact against the live OBP-programmed 1280x1024@60 registers.
 *  - One drm_simple_display_pipe = connector + CRTC + plane + encoder.
 *  - TRUECOLOR (truecolor=1, default): after every modeset the driver fires
 *    the 2D-engine FAST-CLEAR (wc_fast_clear — the RHEL3 WCClearFrameBuffer
 *    packet), which (re)initialises the hidden per-pixel sample/WID/buffer
 *    tag planes the CPU cannot address; without it the IMAGE plane scans out
 *    as tile-alternating garbage (the "checkerboard"). Then all four CMC
 *    descriptors are set to WC_CMC_IMAGE32 and both 8bpp overlay buffers are
 *    filled with the 0xFF transparency key so every pixel shows the IMAGE
 *    plane. Scanout is then a plain CPU copy of XRGB8888 into IMAGE0 ONLY
 *    (single buffer — post-clear IMAGE1 is not scanned, hw-proven), stored
 *    little-endian (the aperture is LE; source is read CPU-native, the
 *    proven endian model).
 *  - FALLBACK (truecolor=0): the proven-clean 8bpp overlay path — each
 *    frame converted to RGB332 (host-endian, see wc_convert_rect) and put
 *    into BOTH physical overlay buffers (WC_FB8_ADDR0/1; the RAMDAC picks
 *    buffer 0 or 1 per tile), fixed 3-3-2 CLUT ramp. Coarse colour, kept as
 *    the known-good path and for console-restore experiments.
 *
 *  - dumb GEM = shmem (system RAM). Scanout is still a CPU copy, exactly like
 *    the fbdev deferred-io path. The JFB 2D command engine (VRAM->VRAM,
 *    proven) may replace this CPU copy in a later increment (engine ops are
 *    tag-aware, and post-fast-clear the tags are sane).
 *
 *  - fbdev-over-KMS via drm_fbdev_shmem (Linux text console on /dev/dri/card0).
 *
 * SAFETY: this is a SEPARATE module from the fbdev wildcat.ko. Both match the
 * same PCI ID, so only ONE may be bound at a time. No MODULE_DEVICE_TABLE, so
 * udev cannot autoload it.
 */
#include "wildcat_kms.h"
#include "wildcat_3d_bootstrap.h"
#include <linux/math64.h>
#include <linux/bitops.h>
#include <linux/overflow.h>
#include <linux/file.h>
#include <linux/uaccess.h>
#include <linux/seq_file.h>
#include <drm/drm_debugfs.h>
#include <drm/drm_gem.h>
#include <drm/drm_auth.h>
#ifdef CONFIG_SPARC64
#include <asm/asi.h>
#endif

/* heal=1 (default): after writing the converted rows to physical buffer 0,
 * broadcast them into buffer 1 with ONE JFB engine copy instead of a second
 * CPU memcpy_toio. This is EXPERIMENTAL — it tests the open hardware question
 * "does the 2D engine's screen->screen copy read from buffer 0?" (never
 * resolved this because both buffers were always identical). If it works it
 * halves the slow uncached PIO for every update (including full-screen scroll)
 * and stays correct for all clients. heal=0 = the proven CPU mirror to both
 * buffers. See docs/04-display-and-modeset.md section 4.3. */
int param_heal = 1;
module_param_named(heal, param_heal, int, 0444);
MODULE_PARM_DESC(heal, "8bpp fallback only: 1=engine identity-copy heals buf1 from buf0 (halves PIO), 0=CPU mirror to both buffers");

/* truecolor=1 (default): 32bpp XRGB8888 scanout from the IMAGE plane (engine
 * fast-clear + CMC 0x10000 + transparent overlay), hardware-proven.
 * truecolor=0: the 8bpp RGB332 overlay path (coarse colour, known-good). */
int param_truecolor = 1;
module_param_named(truecolor, param_truecolor, int, 0444);
static bool param_dual_head;
module_param_named(dual_head, param_dual_head, bool, 0444);
MODULE_PARM_DESC(dual_head,
	"two heads: one Cougar per head, 2D only (no native GL), software-paced vblank; incompatible with auto_recover (default 0)");
MODULE_PARM_DESC(truecolor, "1=32bpp IMAGE-plane scanout (default), 0=8bpp RGB332 overlay fallback");

/* DMA engine + interrupts (docs/06-dma-and-memory.md sections 6.2-6.5).
 * dma=1 requests the (shared) PCI IRQ, arms ONLY the DMA-completion interrupt
 * pair, and allocates the CB/bounce DMA memory. Everything soft-fails: any
 * setup error just leaves the driver in the proven PIO-only mode. */
int param_dma = 1;
module_param_named(dma, param_dma, int, 0444);
MODULE_PARM_DESC(dma, "1=set up DMA engine + IRQ (default), 0=PIO only");

int param_dmatest;
module_param_named(dmatest, param_dmatest, int, 0444);
MODULE_PARM_DESC(dmatest, "probe-time DMA self-test: 0=none (default), 1=no-op fence (invisible), 2=2D fill via FIFO DMA (8bpp; brief rect), 3=host->IMAGE0 image-write via DMA (truecolor; scanout primitive)");

/* dma_scanout=1 (default): truecolor flush uploads each damage rect to IMAGE0
 * via a DMA'd image-write (the chained ring) instead of the CPU memcpy_toio
 * path — ~16x faster. The CPU still R/B-swaps pixels into a cacheable bounce,
 * and the engine does the VRAM write. Now the default: with the cursor plane's
 * flush-guard (cursor moves no longer spuriously repaint the screen) the ring
 * is fast AND clean in Xorg (user-confirmed). dma_scanout=0 = CPU path
 * (fallback / A-B); =2 adds verbose per-flush logging. */
int param_dma_scanout = 1;
module_param_named(dma_scanout, param_dma_scanout, int, 0644);
MODULE_PARM_DESC(dma_scanout, "truecolor flush: 1=DMA ring image-write (default), 0=CPU memcpy_toio, 2=+verbose per-flush log");

/* dma_drain=1 (default): wc_rop_wait (engine idle) before the strip loop and
 * after each strip's DMA. Toggle to 0 to bisect whether these drains cause the
 * flush regression. */
int param_dma_drain = 1;
module_param_named(dma_drain, param_dma_drain, int, 0644);
MODULE_PARM_DESC(dma_drain, "1=wc_rop_wait engine-drain around DMA scanout strips (default), 0=off (bisect)");

/* swap_vblank=1 (default): land SWAP's display-select FILL inside vertical
 * blanking.  The FILL is not atomic with respect to scanout, so issued
 * mid-frame it switches part way down the screen and the top keeps sourcing the
 * plane that is now the draw target -- measured at ~10% of frames with
 * wcswapmisr.  Set to 0 to A/B the tear back. */
int param_swap_vblank = 1;
module_param_named(swap_vblank, param_swap_vblank, int, 0644);
MODULE_PARM_DESC(swap_vblank, "1=issue the SWAP display-select inside vblank (default), 0=immediately (tears)");

/* swap_async=1 (default): reach that blanking interval WITHOUT blocking in the
 * ioctl.  The FILL is queued into the DMA ring and the chain is held, unstarted,
 * until the VRT interrupt releases it; anything the client submits meanwhile
 * links behind the FILL and so is still ordered after the flip.  The interval is
 * then spent by the client building its next frame -- 5.9 ms of every Quake III
 * frame, measured -- instead of by a thread spinning on WC_STATUS.  Set to 0 for
 * the original synchronous precise poll (wc_vblank_window_open), which is the
 * A/B arm and the fallback whenever the ring or the IRQ is unavailable. */
int param_swap_async = 1;
module_param_named(swap_async, param_swap_async, int, 0644);
MODULE_PARM_DESC(swap_async, "1=queue SWAP's display-select and let the VRT interrupt issue it (default), 0=block in the ioctl polling for vblank");
/* swap_queue=1: the ABI 1.47 FULLY asynchronous swap -- the fragment flush and
 * its ordered drain-read become ring jobs and the ioctl returns without
 * draining; the VRT interrupt starts the FILL once everything before it has
 * retired.  OPT-IN while it is being hardware-proven: its first full gate run
 * starved the box and the root cause on silicon is not yet
 * pinned, so the default is the proven drain-then-hold arm. */
int param_swap_queue;
module_param_named(swap_queue, param_swap_queue, int, 0644);
MODULE_PARM_DESC(swap_queue, "0=drain+finish in the ioctl then hold the FILL (default, proven); 3=queued swap, the WORKER runs the finish triplet at the quiesced boundary (client never blocks); 1/2=broken diagnostics kept for the record (1 chains the triplet and wedges; 2 skips the flush and presents dirty caches)");

/*
 * A default SWAP has already drained and fragment-finished the shared target
 * before it parks its display-select FILL. Let the render-node client queue
 * its next private-target frame behind that sole, flushed hold instead of
 * waiting for the blanking edge a second time. Set to 0 for the legacy
 * drain-on-every-target-switch diagnostic.
 */
int param_target_switch_queued = 1;
module_param_named(target_switch_queued, param_target_switch_queued, int, 0644);
MODULE_PARM_DESC(target_switch_queued, "1=queue a private target behind a sole, already-flushed held swap (default), 0=drain at every target switch");

/* occlusion_probe=1: reset and read the geometry depth-visibility bits through
 * Solaris' ordered DMA path.  This is a debug measurement of whether any
 * samples passed; it is not a render-completion ABI. */
int param_occlusion_probe;
module_param_named(occlusion_probe, param_occlusion_probe, int, 0644);
MODULE_PARM_DESC(occlusion_probe, "1=reset and DMA-read depth visibility after each DRAW (debug)");

/*
 * readback_probe=N: after each native DRAW, run the vendor's ordered
 * setup -> contiguous DB read -> close sequence against a centred NxN square
 * of the kernel-owned pbuffer (1..32).  present_probe=2 expands the width to
 * one scanline while retaining N rows; mode 3 walks the full target in N-row
 * strips.  This is a bounded bring-up diagnostic, not a render-completion ABI.
 */
/* readback_engine=1 (default): serve the colour half of
 * DRM_IOCTL_WILDCAT_READBACK with the vendor's ordered engine readback (RHEL3
 * ICDReadPixels: PassThrough open -> DB-read descriptor carrying the 17-word
 * read frame -> close) instead of a CPU load from the BAR0 aperture.
 *
 * A drained ring means the command was CONSUMED, not that the rasterizer's
 * pixel writes are visible to a PCI read, and three conformance tests behaved
 * exactly as if they were not -- gl-1.0-read-cache-stress-test returned the
 * previous quad's colour for the fourth quad.  The engine path is ordered
 * behind the draws by construction and fixes all three, at no measurable cost
 * (Quake III 30.2 fps against 30.1 with the aperture read; it barely reads
 * pixels, and no gate moved).
 *
 * Set to 0 for the aperture read, which cannot wedge the engine because it
 * issues no command stream at all.  That is the only thing it has going for it.
 */
/* line_aa_quality=1 forces a GL_LINE_SMOOTH line's Tomcat quality word to the
 * vendor's xorg.conf preference-1 value 0x8991.  The default 0 leaves whatever
 * the client sent, which is the DDX default of zero -- the mode that puts an
 * antialiased line's whole coverage on its centre row, and the one
 * line-smooth-coverage and line-smooth-stipple require.  Both values are proved
 * vendor states; this is the A/B, not a policy.
 */
int param_line_aa_quality;
module_param_named(line_aa_quality, param_line_aa_quality, int, 0644);
MODULE_PARM_DESC(line_aa_quality, "1=smooth lines use Tomcat line mode 0x8991, 0=the client's word, which is the DDX default of zero (default)");

int param_readback_engine = 1;
/* ABI 1.45 bring-up aids: override the copy frame's GCR word, float anchor
 * and raster-position scale at run time (0 = the built-in value).  Writable
 * so a hardware sweep needs no reload; production leaves all three at 0. */
int param_copy_gcr;
module_param_named(copy_gcr, param_copy_gcr, int, 0644);
MODULE_PARM_DESC(copy_gcr, "debug: override the copy frame's geometry-control word (0 = built-in)");
int param_copy_anchor;
module_param_named(copy_anchor, param_copy_anchor, int, 0644);
MODULE_PARM_DESC(copy_anchor, "debug: override the copy frame's float destination anchor (0 = built-in 2048)");
int param_copy_pos_scale;
module_param_named(copy_pos_scale, param_copy_pos_scale, int, 0644);
MODULE_PARM_DESC(copy_pos_scale, "debug: override the copy raster-position scale (0 = built-in 2048)");
int param_zs_readback_explicit = 1;
int param_target_trace;
static int param_present_copy = 1;
module_param_named(present_copy, param_present_copy, int, 0644);
MODULE_PARM_DESC(present_copy, "Enable master-only direct presentation copy and scanout lease (default 1)");
module_param_named(target_trace, param_target_trace, int, 0644);
MODULE_PARM_DESC(target_trace, "log target ownership transitions and selection results (default 0)");
module_param_named(zs_readback_explicit, param_zs_readback_explicit, int, 0644);
MODULE_PARM_DESC(zs_readback_explicit, "Allow owner-bound explicit targets to read depth and stencil (default 1; 0 disables explicit depth/stencil readback)");
module_param_named(readback_engine, param_readback_engine, int, 0644);
MODULE_PARM_DESC(readback_engine, "1=colour readback through the vendor engine chain, ordered behind the draws (default), 0=CPU aperture read");

int param_readback_probe;
module_param_named(readback_probe, param_readback_probe, int, 0644);
MODULE_PARM_DESC(readback_probe, "N=read an NxN square or N-row presentation strips (1..32, debug)");

/*
 * After a successful readback_probe, copy the returned rectangle into the
 * matching part of linear IMAGE0 through the proved CPU aperture.  Mode 1
 * keeps the square, mode 2 expands it to one full-width strip, and mode 3
 * walks all pbuffer rows in at-most-32-row strips.
 */
int param_present_probe;
module_param_named(present_probe, param_present_probe, int, 0644);
MODULE_PARM_DESC(present_probe, "1=copy square, 2=copy centered strip, 3=copy full pbuffer to IMAGE0 (debug)");

/*
 * Hardware fast clear, ladder steps 3-5.  DEFAULT OFF, and deliberately not
 * a production feature gate: every mode here is self-retiring, so no tag can
 * outlive the ioctl that armed it.  That property is what makes these steps
 * recoverable, because on this platform a wedged engine is a PHYSICAL POWER
 * CYCLE -- an MMIO bus error on sparc64/Cheetah+ is an unconditional panic and
 * there is no software recovery path (docs/03-probe-init-and-safety.md
 * section 3.14).
 *
 *   1 = QUIESCE ONLY.  Emit the 12-word untag+disarm on a board where nothing
 *       has ever been armed, then the ordinary clear.  This is the cheapest
 *       possible probe of the two words every later step depends on.
 *   2 = ARM + FILL + QUIESCE in one submission.  Proves the 38-word arm frame
 *       is accepted and that nothing persists past the call.
 *   3 = ARM + QUIESCE, no fill.  A safety probe: proves arm-then-untag returns
 *       the device to rest.  It CANNOT answer whether tags resolve, because the
 *       untag removes the tag before the ioctl returns.
 *   4 = ARM ONLY, nothing retired.  THE experiment: the tag survives the ioctl
 *       so the next readback can see whether the hardware resolves it.  This is
 *       the only mode that leaves state behind; retire it with a mode-1 clear
 *       immediately afterwards and never leave it set across a modeset, an
 *       unload or a reboot.
 *
 * Modes 2 and 3 emit an operation word whose semantics are proved on paper only
 * (RHEL3 CGClearFC + Solaris ogl_ifb_fast_clear); mode 1 emits none.  Run them
 * one per boot, in order, with `sync` before every rmmod and insmod.
 */
int param_fastclear_probe;
module_param_named(fastclear_probe, param_fastclear_probe, int, 0644);
MODULE_PARM_DESC(fastclear_probe, "fast-clear ladder: 1=quiesce only, 2=arm+fill+quiesce, 3=arm+quiesce, 4=arm only/NOT retired (debug, default 0=off)");

/*
 * Production hardware fast clear.  An eligible full-target colour clear is
 * turned into a control-plane TAG instead of a full-surface fill: 0.233 ms
 * against 2.176 ms at 1920x1080, measured interleaved.
 *
 * This is only safe because two things were measured, not assumed: an engine
 * readback resolves a tag, and so does SCANOUT (tests/wcfcscanout.c, against a
 * passing positive control -- an ordinary fill of two colours must produce two
 * distinct MISR signatures before the tag arm proves anything).  So neither
 * readback nor swap has to materialize, which is exactly what keeps this a win;
 * retiring at every present would cost arm+fill and be a net regression.
 *
 * What the CPU sees is the exception: a raw BAR0 aperture read does NOT resolve
 * a tag, so every CPU-visible consumer retires first.  See
 * wc_3d_fastclear_retire_locked() for the list and the evidence.
 *
 * WILDCAT_FASTCLEAR=0 (or fastclear=0) is the reference arm for an A/B.
 *
 * Default ON (docs/10-fragment-pipeline.md section 10.17).  The
 * RE gate is closed and the correctness case is proven on hardware: with the
 * tag armed, any draw wipes the WHOLE tag plane on this silicon, so we
 * materialize before EVERY draw (see the DRAW dispatch).  Under that rule
 * fastclear=1 is mesa 12/0 and the 26-test regression suite 26/26, and Quake III
 * is neutral within noise (28.7-29.2 fps either way) -- so ON never costs a
 * drawing workload, and clear-then-present frames with no draw get a genuine
 * win (scanout resolves the tag, no fill).
 *
 * The one Piglit regression the default first shipped with, spec/!opengl
 * 1.1/draw-pixels, was a CLEAR arriving while a tag was armed: an ordinary
 * depth- or stencil-only fill run under an armed colour tag left the later
 * expansion restoring RGB but not alpha, and a narrower re-arm dropped the
 * deferred depth (both measured with tests/probe/glwcfcalpha).
 * wc_3d_clear() now re-arms with the union of the buffers or materializes
 * first -- RHEL3 ICDClear's own order.  fastclear=0 stays the escape hatch and
 * the reference arm.
 */
int param_fastclear = 2;
module_param_named(fastclear, param_fastclear, int, 0644);
MODULE_PARM_DESC(fastclear, "2=hardware tag fast clear only while it pays, i.e. until a DRAW has to materialize it (default); 1=always arm the tag (the glwcfcalpha arm under test); 0=ordinary full-surface fill");

/*
 * display_target=1 binds the 3D render target to the live display buffer
 * instead of the kernel-owned private tiled pbuffer, by clearing the two
 * explicit-base enables in the colour-mode control word and emitting no
 * per-Cougar pitch/base frame.  Fragments then land directly in one of the two
 * physical IMAGE allocations, so presentation needs no readback or CPU copy.
 *
 * The readback/present probes describe the private pbuffer and are refused for
 * a display target; observe the scanout itself instead.  Read only at target
 * planning time (modeset), so it is 0444.
 */
/*
 * Defaults to rendering straight into the live display buffer.  That is the
 * render-target model this driver settled on ("option A",
 * docs/12-buffers-and-presentation.md section 12.2): copying a finished
 * frame out of a private pbuffer costs 3343 ms through the ioctl and 675 ms as
 * a raw userspace copy, because the uncached aperture gives 11.7 MB/s.  The
 * private pbuffer is therefore correct and unusable, and 0 is kept only for
 * the readback/present probes that explicitly want an offscreen target.
 */
int param_display_target = 1;
module_param_named(display_target, param_display_target, int, 0444);
MODULE_PARM_DESC(display_target, "0=private tiled pbuffer target, 1=render straight into the live display buffer (default)");

/* Lab-only Batch-F experiment.  With display_target=0, place the otherwise
 * unchanged explicit target over descriptor-covered IMAGE1 instead of the
 * engine-only allocation after INVALID.  This makes the tiled writes visible
 * through CPU BAR0 and proves the non-zero base/layout before any binding ABI
 * is designed.  It deliberately corrupts the display/depth allocations and
 * therefore requires an isolated nofbdev run followed by a module reload. */
int param_pbuffer_bar0_probe;
module_param_named(pbuffer_bar0_probe, param_pbuffer_bar0_probe, int, 0444);
MODULE_PARM_DESC(pbuffer_bar0_probe, "1=overlay the private target on CPU-visible IMAGE1 for the isolated Batch-F layout experiment");

/*
 * The multisample path's deliberately isolated silicon gate.  Merely selecting a stage changes
 * no hardware: the exact bounded experiment runs only when its named debugfs
 * file is read, and restores the saved resolver/link state before the read
 * returns.  Keep this separate from the production ABI until the hardware
 * resolve and hidden-tag cleanup have both been witnessed.
 */
/*
 * unwedge=1 lets a debugfs read request the same vendor recovery worker used
 * by auto_recover=1. It never clears the wedge latch without resetting.
 * Recovery is restricted to responsive apertures and released GPU resources.
 * Poisoned apertures remain a reboot/power-cycle case; see
 * docs/03-probe-init-and-safety.md section 3.14.8.
 */
/*
 * lifecycle=1 : run the lifecycle state capture on a read of
 * wildcat_recover, tier 1 only (every offset has a prior successful read on
 * this board).  lifecycle=2 : additionally read tier 2 -- offsets the vendor's
 * save list cites but which this board has never been asked for.  Tier 2 is a
 * deliberate risk: a bus error on BAR1 is a kernel panic, so each read is
 * announced first.  Default 0, lab only.
 */
int param_lifecycle;
module_param_named(lifecycle, param_lifecycle, int, 0644);
MODULE_PARM_DESC(lifecycle,
	"lab only, default 0: 1=capture lifecycle state (proven-safe offsets), 2=also read the vendor-cited offsets never read on this board");

int param_unwedge;
module_param_named(unwedge, param_unwedge, int, 0644);
MODULE_PARM_DESC(unwedge,
	"lab only, default 0: 1=wildcat_recover queues the opt-in vendor recovery worker; 0=report only");

static int param_texcopy_probe;
module_param_named(texcopy_probe, param_texcopy_probe, int, 0444);
MODULE_PARM_DESC(texcopy_probe,
	"1=allow the framebuffer-to-texture copy probe at debugfs wildcat_texcopy_probe; 0=refuse (default). It writes only its own texture allocation, but it does submit an unproven command packet to the engine.");

/*
 * ABI 1.69 ZS_WRITE.  On by default; 0 withdraws the ioctl and its feature
 * bit, so a client keeps its old latch behaviour (the software copy stays
 * authoritative) without a rebuild.
 */
static bool param_zs_write = true;
module_param_named(zs_write, param_zs_write, bool, 0644);
MODULE_PARM_DESC(zs_write,
	"1=serve DRM_IOCTL_WILDCAT_ZS_WRITE, host depth/stencil write (default); 0=refuse it and withdraw DRM_WILDCAT_FEATURE_ZS_WRITE");

/*
 * ABI 1.72 packed vertices.  On by default; 0 refuses the four packed layouts
 * and withdraws DRM_WILDCAT_FEATURE_PACKED_VERTEX, so a client falls back to
 * the float layouts without a rebuild.
 */
static bool param_packed_vertex = true;
module_param_named(packed_vertex, param_packed_vertex, bool, 0644);
MODULE_PARM_DESC(packed_vertex,
	"1=accept the packed-colour vertex layouts (default); 0=refuse them and withdraw DRM_WILDCAT_FEATURE_PACKED_VERTEX");

/*
 * ABI 1.70 TEX_UPLOAD rectangles: the load command's width word as
 * cols << 16 | x, proven on the XVR-1200 by tests/wc3dtexsub.c `rect` (odd
 * offsets, the last column, strided sources).  0 withdraws the fields and
 * FEATURE_TEX_RECT, so a client falls back to full-width row bands.
 */
static bool param_tex_rect = true;
module_param_named(tex_rect, param_tex_rect, bool, 0644);
MODULE_PARM_DESC(tex_rect,
	"1=accept TEX_UPLOAD column windows and row strides (ABI 1.70) and advertise FEATURE_TEX_RECT (default); 0=refuse them");

/*
 * ABI 1.92 native texel formats: TEX_ALLOC/UPLOAD/READBACK take any of the
 * vendor's eight systemMemoryFormat classes (wc3d_tex_formats[]).  0 accepts
 * RGBA8 alone and withdraws FEATURE2_TEXEL_FORMATS -- the A/B arm.
 */
static bool param_tex_formats = true;
module_param_named(tex_formats, param_tex_formats, bool, 0644);
MODULE_PARM_DESC(tex_formats,
	"1=accept the native texel formats in TEX_ALLOC/UPLOAD/READBACK (ABI 1.92, default); 0=RGBA8 only");

/* ABI 1.93: GL_COMBINE stage words in a texture entry (wc_tex_combine_words_valid).
 * 0 refuses them and withdraws FEATURE2_TEXENV_COMBINE. */
static bool param_texenv_combine = true;
module_param_named(texenv_combine, param_texenv_combine, bool, 0644);
MODULE_PARM_DESC(texenv_combine,
	"1=accept GL_COMBINE texture-environment words (ABI 1.93, default); 0=refuse them");

static int param_zswrite_probe;
module_param_named(zswrite_probe, param_zswrite_probe, int, 0444);
MODULE_PARM_DESC(zswrite_probe,
	"1=allow the depth-write probe at debugfs wildcat_zswrite_probe; 0=refuse (default). It clears the display target's depth plane and swaps Tomcat overlay microcode at run time, which no other path does yet.");

int param_msaa_probe;
module_param_named(msaa_probe, param_msaa_probe, int, 0444);
MODULE_PARM_DESC(msaa_probe,
	"1=fixed-store/routing only, 2=add 0x1a table transition, 3=bounded 4x draw, 4=full-frame high-tail draw/present to IMAGE1 (default 0; lab only)");

/*
 * double_buffer=1 starts with IMAGE0 displayed and routes 3D into hidden
 * IMAGE1.  SWAP drains fragments, selects that image through the proved
 * control-plane packet, then routes the next DRAW into the newly hidden image.
 * Meaningful only with display_target=1.
 */
bool param_double_buffer;
module_param_named(double_buffer, param_double_buffer, bool, 0444);
MODULE_PARM_DESC(double_buffer, "use the two physical IMAGE buffers for display-target DRAW/SWAP");

/*
 * Destination-alpha capability.  The vendor's visuals prove that the top byte
 * of the existing 32-bit target is a real 8-bit alpha channel, so this costs no
 * memory.  ABI 1.20 chooses alpha/no-alpha per bound color-buffer format in the
 * typed fragment frame; this read-only knob is now a recovery gate for that
 * feature rather than a global drawable policy.
 */
int param_alpha_buffer = 1;
module_param_named(alpha_buffer, param_alpha_buffer, int, 0444);
MODULE_PARM_DESC(alpha_buffer, "enable per-format 8-bit destination alpha (default)");

/*
 * pbuffer_clear=1: prepend the exact RHEL3 colour-only CGClear operation.
 * pbuffer_clear=2 adds the vendor depth clear at 0xffffff00.  Both restore the
 * dynamic target state before each diagnostic DRAW.
 */
int param_pbuffer_clear;
module_param_named(pbuffer_clear, param_pbuffer_clear, int, 0644);
MODULE_PARM_DESC(pbuffer_clear, "0=none, 1=opaque-black colour, 2=colour+maximum-depth clear before each DRAW (debug)");

/* dma_irq=1 (default): wait for the completion interrupt (hardware ground truth)
 * with a busy-poll fallback. 0 = register busy-poll only (can false-positive on
 * completion and drop data on fast follow-up transfers). */
int param_dma_irq = 1;
module_param_named(dma_irq, param_dma_irq, int, 0644);
MODULE_PARM_DESC(dma_irq, "1=IRQ-signalled DMA completion + poll fallback (default), 0=poll only");

/* thermal_irq=1 (default): deliver the overtemp trip through the board's own
 * interrupt (PY_CSR WC_INTR_TOMCAT, leaf WC_I2C_SENSOR_OS) the way Solaris jfb
 * does, instead of polling the LM75 once a second.  0 restores the 1 Hz poll and
 * is the reference arm.
 *
 * This shipped default-off until the one unproved hardware fact was settled on
 * silicon.  It is settled: WC_I2C_SENSOR bit 5 IS a writable
 * gate (read 0xcf, wrote 0xef, read back 0xef, restored 0xcf, module unloaded so
 * nothing could race the bus).  That makes the sticky mechanism in
 * struct wc_i2c_bus mandatory rather than merely harmless -- and it means the
 * VENDOR driver is defective here, because jfb_thermal_arm sets bit 5 and then
 * the first jfb_thermal_intr bit-bangs the same register to read the LM75 and
 * clears its own enable.
 *
 * The whole path is then hardware-proven, not just armed: with T_os forced below
 * ambient the interrupt arrives in 100 ms, leaf discrimination is exact
 * (spurious 0), and the mask -> defer -> sleeping-I2C read -> re-arm cycle
 * completes repeatably with the storm latch untouched.  See
 * docs/03-probe-init-and-safety.md section 3.10.
 *
 * Enabling it makes the LM75 T_os/T_hyst driver-owned (70/65 C, the jfb values);
 * the displaced values are restored on unload.  Telemetry drops from 1 Hz to
 * 0.1 Hz, measured.
 *
 * The group's other leaf is the monitor-connect latch, 0x31c0 bit 1.  Until
 * 2026-11-08 nothing acknowledged it, so every hot-plug held the group up for 32
 * passes, tripped the storm latch, and left the board sending no video until
 * the next mode set happened to write the bit back.  The handler now
 * acknowledges it as the vendor does (wc_connect_ack_locked()); the storm latch
 * remains for a third member nobody has seen. */
int param_thermal_irq = 1;
module_param_named(thermal_irq, param_thermal_irq, int, 0444);
MODULE_PARM_DESC(thermal_irq, "1=interrupt-driven overtemp trip (default), 0=1 Hz poll");

/* dma_ring=1 (default): DMA scanout uses the chained multi-CB ring — the
 * producer appends control blocks to a hardware chain the engine walks
 * continuously, and the ISR reaps completions (WCQueueDmaDescriptor /
 * WCRemoveCompletedDescriptors model). This replaces the per-strip
 * GO-wait-GO that intermittently STALLED the engine on rapid multi-strip
 * flushes (full-frame console, big Xorg redraws). 0 = the old synchronous
 * per-strip path (kept for A/B / bisection). */
int param_dma_ring = 1;
module_param_named(dma_ring, param_dma_ring, int, 0644);
MODULE_PARM_DESC(dma_ring, "DMA scanout: 1=chained CB ring, ISR-reaped (default), 0=synchronous per-strip");

/* dmabench=N: at probe, time N full-frame flushes each way (CPU memcpy_toio vs
 * DMA'd image-write) from a synthetic source and print µs — a one-boot A/B of
 * the scanout paths. Leaves a pattern on screen (repainted on next redraw). */
int param_dmabench;
module_param_named(dmabench, param_dmabench, int, 0444);
MODULE_PARM_DESC(dmabench, "N>0: probe-time A/B benchmark of N full-frame CPU vs DMA flushes (truecolor)");

/*
 * Defaults to the full geometry microcode.  Mode 1 cannot run GL at all, and
 * every 2D path keeps working under mode 2 because raw 2D still passes when it
 * is PassThrough-framed -- so mode 2 is a superset, and making it the default
 * is what lets a plain `insmod wildcat_kms.ko` be a working configuration for
 * both 2D and 3D.  Soft-fails to no microcode if the firmware is absent.
 */
int param_ucode = 2;
module_param_named(ucode, param_ucode, int, 0444);
MODULE_PARM_DESC(ucode, "Tomcat microcode at probe: 0=none, 1=pass-through wildcat/jfb_pt.ucode (enables 2D-over-DMA), 2=full geometry wildcat/jfb.ucode (default; GL segment streams; PassThrough-framed raw 2D still passes). Soft-fails if firmware absent");

/* ---- driver / fops ------------------------------------------------------- */

#define WC_SUBMIT_MAX_WORDS	((WC_RING_SLOT_BYTES / 4) - \
				 WC3D_MAX_DRAW_PREFIX_WORDS)

static bool wildcat_msaa_capable(struct wildcat_device *wc, u32 samples)
{
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev);
	struct wc3d_msaa_layout layout;
	u64 display_end, private_end, reserved_end;

	/* Destination-alpha support is a per-format feature and may remain enabled:
	 * the multisample visual callback exposes XRGB only, and the validator independently
	 * refuses a destination-alpha frame while the MSAA lifetime is active. */
	if (!wc->truecolor || wc->num_cougars != 2 ||
	    !wc->indirect_exec_enabled ||
	    !wc->context3d.display_target.valid ||
	    !wc->context3d.private_target.valid)
		return false;
	display_end = (u64)wc->context3d.display_target.global_byte_offset +
		wc->context3d.display_target.total_bytes;
	private_end = (u64)wc->context3d.private_target.global_byte_offset +
		wc->context3d.private_target.total_bytes;
	reserved_end = max(display_end, private_end);
	return !wc3d_plan_msaa_store(&layout, wc->width, wc->height,
				     wc->num_cougars, samples,
				     pci_resource_len(pdev, 0), reserved_end);
}

static bool wildcat_msaa_supported(struct wildcat_device *wc)
{
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev);
	struct wc3d_msaa_layout layout;

	/* FBConfigs are built while Xorg still inherits the firmware console mode.
	 * Advertise the exact proved 1024x768 capability independently of that
	 * transient layout; WILDCAT_MSAA rechecks the live mode before enabling. */
	if (!wc->truecolor || wc->num_cougars != 2 ||
	    !wc->indirect_exec_enabled)
		return false;
	return !wc3d_plan_msaa_feature_store(&layout, wc->num_cougars,
					      pci_resource_len(pdev, 0));
}

static bool wildcat_msaa8_supported(struct wildcat_device *wc)
{
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev);
	struct wc3d_msaa_layout layout;

	if (!wc->truecolor || wc->num_cougars != 2 ||
	    !wc->indirect_exec_enabled)
		return false;
	return !wc3d_plan_msaa_feature_store_at(&layout, 640, 480,
			WC3D_MSAA_SAMPLES_8, wc->num_cougars,
			pci_resource_len(pdev, 0));
}

static bool wildcat_msaa16_supported(struct wildcat_device *wc)
{
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev);
	struct wc3d_msaa_layout layout;

	if (!wc->truecolor || wc->num_cougars != 2 ||
	    !wc->indirect_exec_enabled)
		return false;
	return !wc3d_plan_msaa_feature_store_at(&layout, 640, 480,
			WC3D_MSAA_SAMPLES_16, wc->num_cougars,
			pci_resource_len(pdev, 0));
}

static int wildcat_get_info_ioctl(struct drm_device *dev, void *data,
				  struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_get_info *info = data;
	struct pci_dev *pdev = to_pci_dev(dev->dev);
	u32 size = info->size;
	u32 flags = info->flags;
	/* Output-only, but still required zero on entry: it was pad0 before
	 * ABI 1.13 and the strictness is what makes adding fields there safe. */
	u32 max_texture_bytes_in = info->max_texture_bytes;

	(void)file;
	/* ABI 1.81: the 1.80 size (no features2) is accepted too, and answered
	 * at that size: features2 stays zero below. */
	if ((size != sizeof(*info) &&
	     size != offsetof(struct drm_wildcat_get_info, features2)) ||
	    flags || max_texture_bytes_in)
		return -EINVAL;

	memset(info, 0, sizeof(*info));
	info->size = size;
	info->abi_major = DRM_WILDCAT_ABI_MAJOR;
	info->abi_minor = DRM_WILDCAT_ABI_MINOR;
	info->pci_device_id = pdev->device;
	info->pci_subsystem_vendor = pdev->subsystem_vendor;
	info->pci_subsystem_device = pdev->subsystem_device;
	info->num_cougars = wc->num_cougars;
	info->firmware_mode = wc->ucode_mode;
	info->firmware_version = wc->ucode_version;
	info->resident_group_a = wc->ucode_resident[1];
	info->resident_group_b = wc->ucode_resident[2];
	info->vram_bytes = pci_resource_len(pdev, 0);
	info->features |= DRM_WILDCAT_FEATURE_RENDER_GEM;
	if (wc->dual_head) {
		info->features2 |= DRM_WILDCAT_FEATURE2_DUAL_HEAD;
		if (wc->dma_ok)
			info->features |= DRM_WILDCAT_FEATURE_DMA;
		return 0;
	}
	if (wc->dma_ok)
		info->features |= DRM_WILDCAT_FEATURE_DMA;
	if (wc->geometry_fw)
		info->features |= DRM_WILDCAT_FEATURE_GEOMETRY_UCODE;
	/* dual_head: the 2D ioctls route to both Cougars at once, so they are
	 * not advertised; native 3D drops out below with the geometry program. */
	if (wc->truecolor && !wc->dual_head)	/* engine FILL/COPY on the IMAGE-plane scanout */
		info->features |= DRM_WILDCAT_FEATURE_ACCEL_2D;
	if (wc->truecolor && !wc->dual_head && wc->dma_ok && !wc->raw_dma_blocked &&
	    !READ_ONCE(wc->dma_stopping) && !wc_engine_is_wedged(wc))
		info->features |= DRM_WILDCAT_FEATURE_2D_UPLOAD;
	/* Native 3D submit is available only when the DMA ring, geometry
	 * dispatcher, two-Cougar topology and kernel-owned tiled target are ready. */
	if (wc->ring_ok && wc->truecolor && !wc->raw_dma_blocked &&
	    !READ_ONCE(wc->dma_stopping) &&
	    !wc_engine_is_wedged(wc) &&
	    wc->num_cougars == 2 && wc->context3d.target.valid &&
	    wc->ucode_mode == DRM_WILDCAT_UCODE_GEOMETRY) {
		info->features |= DRM_WILDCAT_FEATURE_SUBMIT |
				  DRM_WILDCAT_FEATURE_DEPTH |
				  DRM_WILDCAT_FEATURE_BLEND |
				  DRM_WILDCAT_FEATURE_TEXTURE |
				  DRM_WILDCAT_FEATURE_TEXTURE_SAMPLE |
				  DRM_WILDCAT_FEATURE_POLYGON_OFFSET |
				  DRM_WILDCAT_FEATURE_SCISSOR |
				  DRM_WILDCAT_FEATURE_HIDDEN_DRAW |
				  DRM_WILDCAT_FEATURE_HW_TNL |
				  DRM_WILDCAT_FEATURE_FB_TRANSFER |
				  DRM_WILDCAT_FEATURE_POINTS_LINES |
				  DRM_WILDCAT_FEATURE_TEXTURE_TARGETS |
				  DRM_WILDCAT_FEATURE_MULTITEXTURE |
				  DRM_WILDCAT_FEATURE_MULTITEX_COORDS |
				  DRM_WILDCAT_FEATURE_FOG |
				  DRM_WILDCAT_FEATURE_POLY_STIPPLE |
				  DRM_WILDCAT_FEATURE_LOGICOP |
				  DRM_WILDCAT_FEATURE_STENCIL |
				  DRM_WILDCAT_FEATURE_TEXENV_COLOR |
				  DRM_WILDCAT_FEATURE_TEXENV_ADD |
				  DRM_WILDCAT_FEATURE_TEXENV_DECAL |
				  DRM_WILDCAT_FEATURE_TEXTURED_FOG |
				  DRM_WILDCAT_FEATURE_FOG_TEXTURE_TARGETS |
				  DRM_WILDCAT_FEATURE_USER_CLIP |
				  DRM_WILDCAT_FEATURE_POLYGON_MODE |
				  DRM_WILDCAT_FEATURE_LIGHTING |
				  DRM_WILDCAT_FEATURE_LIGHTING_COMPLEX |
				  DRM_WILDCAT_FEATURE_COPY_ZOOM |
				  DRM_WILDCAT_FEATURE_TEXGEN |
				  DRM_WILDCAT_FEATURE_NGON |
				  DRM_WILDCAT_FEATURE_SEPARATE_SPECULAR |
				  DRM_WILDCAT_FEATURE_TWO_UNIT_FOG |
				  DRM_WILDCAT_FEATURE_LIT_FOG |
				  DRM_WILDCAT_FEATURE_FLAT_SHADE |
				  DRM_WILDCAT_FEATURE_LIGHTS_32 |
				  DRM_WILDCAT_FEATURE_LIT_TEXGEN |
				  DRM_WILDCAT_FEATURE_SMOOTH_POINT_FACE |
				  DRM_WILDCAT_FEATURE_PROJECTIVE_TEXCOORD |
				  DRM_WILDCAT_FEATURE_LINEAR_TEXGEN |
				  DRM_WILDCAT_FEATURE_TEX_LEVEL_BANK |
				  DRM_WILDCAT_FEATURE_ASYNC_SWAP;
		/* ABI 1.81: only for a caller of the full size.  The DRM core
		 * copies back as many bytes as the ioctl NUMBER says, so a
		 * 1.80-size request through the new number would otherwise see
		 * the word anyway. */
		if (size == sizeof(*info))
			info->features2 |= DRM_WILDCAT_FEATURE2_TEXGEN_FOG |
					   DRM_WILDCAT_FEATURE2_TEXGEN_MSAA |
					   DRM_WILDCAT_FEATURE2_TEXGEN_CLIP |
					   DRM_WILDCAT_FEATURE2_LIT_NGON |
					   DRM_WILDCAT_FEATURE2_TEXGEN_NGON |
					   DRM_WILDCAT_FEATURE2_TARGET_NGON |
					   DRM_WILDCAT_FEATURE2_MSAA_NGON |
					   DRM_WILDCAT_FEATURE2_CLIP_NGON |
					   DRM_WILDCAT_FEATURE2_NGON_FACES |
					   DRM_WILDCAT_FEATURE2_TWO_UNIT_NGON |
					   DRM_WILDCAT_FEATURE2_TWO_UNIT_TEXGEN |
					   DRM_WILDCAT_FEATURE2_TWO_UNIT_MIPMAP |
					   DRM_WILDCAT_FEATURE2_MIPMAP_3D |
					   DRM_WILDCAT_FEATURE2_LOD_BIAS |
					   DRM_WILDCAT_FEATURE2_TEXCOPY_TARGET |
					   DRM_WILDCAT_FEATURE2_TRI_STRIP_FAN |
					   DRM_WILDCAT_FEATURE2_LINE_STRIP_LOOP |
					   DRM_WILDCAT_FEATURE2_POLYGON_EDGE |
					   DRM_WILDCAT_FEATURE2_KEEP_BUFFERING |
					   DRM_WILDCAT_FEATURE2_FRONT_IMAGE;
		if (size == sizeof(*info) && READ_ONCE(param_tex_formats))
			info->features2 |= DRM_WILDCAT_FEATURE2_TEXEL_FORMATS;
		if (size == sizeof(*info) && READ_ONCE(param_texenv_combine))
			info->features2 |= DRM_WILDCAT_FEATURE2_TEXENV_COMBINE;
		if (wildcat_msaa_supported(wc))
			info->features |= DRM_WILDCAT_FEATURE_MSAA4;
		if (size == sizeof(*info) && wildcat_msaa8_supported(wc))
			info->features2 |= DRM_WILDCAT_FEATURE2_MSAA8;
		if (size == sizeof(*info) && wildcat_msaa16_supported(wc))
			info->features2 |= DRM_WILDCAT_FEATURE2_MSAA16;
		if (size == sizeof(*info) && wildcat_msaa_supported(wc))
			info->features2 |= DRM_WILDCAT_FEATURE2_MSAA_ALPHA;
		if (wc->context3d.display_target.valid &&
		    wc->context3d.private_target.valid) {
			info->features |= DRM_WILDCAT_FEATURE_OFFSCREEN_TARGET |
					  DRM_WILDCAT_FEATURE_ACCUM |
					  DRM_WILDCAT_FEATURE_RENDER_TARGET |
					  DRM_WILDCAT_FEATURE_RENDER_SUBMIT |
					  DRM_WILDCAT_FEATURE_RENDER_COEXIST |
					  DRM_WILDCAT_FEATURE_TEXCOPY |
					  DRM_WILDCAT_FEATURE_SNAPSHOT |
					  DRM_WILDCAT_FEATURE_TEX_ROWS;
			if (READ_ONCE(param_tex_rect))
				info->features |= DRM_WILDCAT_FEATURE_TEX_RECT;
			if (READ_ONCE(param_present_copy))
				info->features |= DRM_WILDCAT_FEATURE_PRESENT_COPY |
						  DRM_WILDCAT_FEATURE_SCANOUT_LEASE;
		}
		if (READ_ONCE(param_alpha_buffer))
			info->features |= DRM_WILDCAT_FEATURE_DEST_ALPHA;
		if (wc->truecolor && wc->fb && wc->context3d.target.valid)
			info->features |= DRM_WILDCAT_FEATURE_READBACK |
					  DRM_WILDCAT_FEATURE_COPYPIXELS;
		if (READ_ONCE(param_zs_write) && wc_zs_write_available(wc))
			info->features |= DRM_WILDCAT_FEATURE_ZS_WRITE;
		if (READ_ONCE(param_packed_vertex))
			info->features |= DRM_WILDCAT_FEATURE_PACKED_VERTEX;
		info->max_command_bytes = WC_SUBMIT_MAX_WORDS * 4;
		info->max_texture_bytes = WC_TEX_MAX_TEXEL_BYTES;
		info->tex_pool_bytes = (u64)wc->tex.total_blocks <<
				       WC_TEX_BLOCK_BYTES_LOG2;
	}

	if (((struct wildcat_file *)file->driver_priv)->x11_client)
		info->features |= DRM_WILDCAT_FEATURE_X11_CLIENT;
	return 0;
}

/* Hardware 2D on the active scanout: a whitelisted solid FILL or overlap-safe
 * COPY of the currently-displayed framebuffer's IMAGE plane. The kernel builds
 * the exact engine packets — userspace supplies only op + rectangle (+ colour),
 * never FIFO words. DRM_MASTER only (the caller must own the CRTC it draws to).
 */
static int wildcat_2d_ioctl(struct drm_device *dev, void *data,
			    struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_2d *a = data;
	struct drm_plane *plane = &wc->pipe.plane;
	struct drm_gem_object *obj;
	bool is_copy, scanout_match;
	int ret;

	if (a->flags || a->pad)
		return -EINVAL;
	if (!wc->truecolor)		/* engine surface is the IMAGE plane only */
		return -EOPNOTSUPP;
	if (!wc->width || !wc->height)	/* no modeset has established a surface */
		return -EIO;

	switch (a->op) {
	case DRM_WILDCAT_2D_FILL:
		is_copy = false;
		if (a->src_x || a->src_y)
			return -EINVAL;
		break;
	case DRM_WILDCAT_2D_COPY:
		is_copy = true;
		if (a->color)
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}

	/* Rectangle within the live mode, overflow-safe (all operands u32; the
	 * subtraction can't underflow because w<=width and h<=height are checked
	 * first). The engine would clip anyway, but we reject rather than clip. */
	if (!a->w || !a->h || a->w > wc->width || a->h > wc->height ||
	    a->dst_x > wc->width - a->w || a->dst_y > wc->height - a->h)
		return -EINVAL;
	if (is_copy &&
	    (a->src_x > wc->width - a->w || a->src_y > wc->height - a->h))
		return -EINVAL;

	/* The op draws into the live scanout surface, so the target GEM handle
	 * must be BOTH file-owned (drm_gem_object_lookup) AND the framebuffer
	 * currently bound to the CRTC's primary plane. This ties the engine to a
	 * buffer the caller owns and is actually displaying — never a raw address. */
	obj = drm_gem_object_lookup(file, a->handle);
	if (!obj)
		return -ENOENT;
	drm_modeset_lock(&plane->mutex, NULL);
	scanout_match = plane->state && plane->state->fb &&
			plane->state->fb->obj[0] == obj;
	drm_modeset_unlock(&plane->mutex);
	if (!scanout_match) {
		drm_gem_object_put(obj);
		return -EINVAL;
	}

	ret = wc_2d_op(wc, NULL, is_copy, a->dst_x, a->dst_y, a->w, a->h,
		       a->src_x, a->src_y, wc_xrgb_to_rlow(a->color), NULL);
	drm_gem_object_put(obj);
	return ret;
}

/*
 * Typed host-image upload into the active scanout.  Copy every source row into
 * page-aligned kernel memory before touching the engine: an EFAULT therefore
 * cannot leave a partially uploaded rectangle, and the caller's pointer has no
 * lifetime beyond this ioctl.  wc_2d_upload() owns conversion, whole-row
 * splitting, FIFO serialization and the render-retired completion boundary.
 */
static int wildcat_2d_upload_ioctl(struct drm_device *dev, void *data,
				    struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_2d_upload *a = data;
	struct drm_plane *plane = &wc->pipe.plane;
	struct drm_gem_object *obj;
	const u8 __user *source;
	u8 *pixels;
	size_t row_bytes, total_bytes;
	u64 last_offset, source_end;
	bool scanout_match;
	u32 row;
	int ret;

	if (a->flags || a->pad || !a->pixels)
		return -EINVAL;
	if (!wc->truecolor)
		return -EOPNOTSUPP;
	if (!wc->dma_ok || wc->raw_dma_blocked ||
	    READ_ONCE(wc->dma_stopping))
		return -EOPNOTSUPP;
	if (wc_engine_is_wedged(wc))
		return -EIO;
	if (!wc->width || !wc->height)
		return -EIO;
	if (!a->w || !a->h || a->w > wc->width || a->h > wc->height ||
	    a->dst_x > wc->width - a->w || a->dst_y > wc->height - a->h)
		return -EINVAL;
	if (check_mul_overflow((size_t)a->w, sizeof(u32), &row_bytes))
		return -EOVERFLOW;
	if (a->src_pitch < row_bytes)
		return -EINVAL;
	if (check_mul_overflow(row_bytes, (size_t)a->h, &total_bytes) ||
	    check_mul_overflow((u64)(a->h - 1), (u64)a->src_pitch,
			       &last_offset) ||
	    check_add_overflow(last_offset, (u64)row_bytes, &source_end) ||
	    check_add_overflow(a->pixels, source_end, &source_end))
		return -EOVERFLOW;

	/* vmalloc is page-aligned even for a small EXA upload. */
	pixels = vmalloc(total_bytes);
	if (!pixels)
		return -ENOMEM;
	source = u64_to_user_ptr(a->pixels);
	for (row = 0; row < a->h; row++) {
		if (copy_from_user(pixels + (size_t)row * row_bytes,
				   source + (size_t)row * a->src_pitch,
				   row_bytes)) {
			ret = -EFAULT;
			goto out_free;
		}
	}

	obj = drm_gem_object_lookup(file, a->handle);
	if (!obj) {
		ret = -ENOENT;
		goto out_free;
	}
	drm_modeset_lock(&plane->mutex, NULL);
	scanout_match = plane->state && plane->state->fb &&
			plane->state->fb->obj[0] == obj;
	drm_modeset_unlock(&plane->mutex);
	if (!scanout_match) {
		ret = -EINVAL;
		goto out_put;
	}

	ret = wc_2d_upload(wc, a->dst_x, a->dst_y, a->w, a->h,
			   (const u32 *)pixels);
out_put:
	drm_gem_object_put(obj);
out_free:
	vfree(pixels);
	return ret;
}

/* ---- native 3D submission (ABI 1.2) ------------------------------------- *
 * The client supplies only typed ordinary state, a primitive and the exact
 * finish trailer. The kernel prepends the Solaris-derived context bootstrap,
 * clip, color mode and tiled target directly in coherent memory. Client RC
 * select, BDU, SYSTEM and target packets are rejected.
 */

static inline u32 wc_cmd_word(const u32 *cmd, u32 idx)
{
#ifdef CONFIG_SPARC64
	const u32 *p = &cmd[idx];
	u32 value;

	/* cmd is the aligned, kernel-owned RAM copy, not a user/MMIO pointer.
	 * Fuse its little-endian decode into the load. The memory operand names
	 * this word; volatile keeps the load behind the caller's bounds checks. */
	asm volatile("lduwa [%1] %2, %0"
		     : "=r" (value)
		     : "r" (p), "i" (ASI_PL), "m" (*p));
	return value;
#else
	return le32_to_cpu(*(const __le32 *)&cmd[idx]);
#endif
}

static inline void wc_cmd_set_word(u32 *cmd, u32 idx, u32 value)
{
#ifdef CONFIG_SPARC64
	u32 *p = &cmd[idx];

	asm volatile("stwa %1, [%2] %3"
		     : "=m" (*p)
		     : "r" (value), "r" (p), "i" (ASI_PL));
#else
	*(__le32 *)&cmd[idx] = cpu_to_le32(value);
#endif
}

static const u32 wc_flush_trailer[] = {
	WC_CG_PACKET_HEADER(6),
	WC_CG_ENVELOPE_OPEN_TOKEN,
	WC_CG_ENVELOPE_OPEN,
	WC_CG_LOAD(0x63, CG_20C7),
	0x00000000,
	WC_CG_ENVELOPE_CLOSE,
	WC_CG_ENVELOPE_CLOSE_TOKEN,
};

static const u32 wc_sol9_viewport_companion[] = {
	WC_CG_PACKET_HEADER(11),
	WC_CG_ENVELOPE_OPEN_TOKEN,
	WC_CG_ENVELOPE_OPEN,
	WC_CG_LOAD_RANGE(0x61, CG_VPXOFF, CG_VPYOFF),
	WC_CG_VIEWPORT_ORIGIN,
	WC_CG_VIEWPORT_ORIGIN,
	WC_CG_LOAD(0x64, CG_WNDORG),
	0x00000000,	/* target-dependent window extent */
	WC_CG_LOAD(0x61, CG_GCR),
	WC_CG_GEOMETRY_MODE_BASE,
	WC_CG_ENVELOPE_CLOSE,
	WC_CG_ENVELOPE_CLOSE_TOKEN,
};

struct wc_cmd_validation {
	u32 cursor;
	u32 vertex_stride;
	u32 expected_vertex_mode;
	u32 vertex_mode;	/* last mode a VMODES entry established; 0 = none */
	u32 vertex_selector;	/* register 58 / table[vertex-state mask | 0x40] */
	u32 vertex_output;	/* register 45 / 0xbc..0xbf state function */
	/*
	 * ABI 1.41: register 50, the geometry light function
	 * (__TC3LightFunctionsTable[bLightFunctionSelector]; 0x88 = fog only,
	 * 0 = neither).  The complex vertex routines take the fog coordinate
	 * through it.  A client that never sends it (pre-1.41) is held to the
	 * states those routines were proved in without it.
	 */
	u32 light_function;
	bool light_function_seen;
	/*
	 * ABI 1.42: user clipping.  Register 32 (0xe4 on / 0xda off, 0 = never
	 * seen), register 33 (planes live), register 41 (the per-class ids the
	 * 0x24 override displaced), and whether the plane load itself was seen.
	 */
	u32 clip_mode;
	u32 clip_count;
	u32 packed_clip_ids;
	bool clip_planes_seen;
	bool packed_clip_seen;
	/*
	 * ABI 1.43: the per-face polygon-mode terms of the last VMODES entry
	 * (word 1 / word 2 & 0x00800003): 0x2 FILL, 0x800001 LINE, 0x800000
	 * POINT.  Zero until the first VMODES entry.
	 */
	u32 polygon_front;
	u32 polygon_back;
	/*
	 * ABI 1.44 lighting: register 27's light-count field, the lights the
	 * last STATE_LIGHTS block loaded (0 = none), the two ambient registers,
	 * the material block, and whether the primitive's IVA carries a normal.
	 */
	u32 light_count;
	u32 lights_loaded;
	bool lights_positional;	/* ABI 1.48: any table w word -1.0 */
	bool lights_attenuated;	/* ABI 1.48: any live words 19..21 */
	bool lights_spot;	/* ABI 1.48: any live word 7 or 11 */
	bool lights_local_viewer;	/* ABI 1.48: register 27 bit 2 */
	bool lights_two_sided;	/* ABI 1.48: register 27 bit 8 */
	/* ABI 1.44: the primitive being validated is lit; its routine id goes
	 * into the execute table like the clip routine does. */
	bool lit;
	u32 lit_exec;
	bool model_ambient_seen;
	bool scene_ambient_seen;
	bool material_seen;
	bool texture_bound;	/* a STATE_TEXTURE enable is in effect */
	u32 texture_vertex_mode; /* target contribution: 2D/3D/cube or zero */
	u32 texture_units;	/* ABI 1.24: units the last STATE_TEXTURE bound */
	bool texcoord_seen;	/* ABI 1.24: the two-unit CMD_STATE_TEXCOORD block */
	/*
	 * ABI 1.50: the one-unit CMD_STATE_TEXCOORD form carried live texgen
	 * function codes (any of 0xab/0xac/0xad in registers 110..113).  All
	 * the accepted codes consume the vertex NORMAL, so `texgen` is also
	 * what extends the has_normal pairing to unlit draws.  Cleared with
	 * the texture transition like texcoord_seen.
	 */
	bool texgen;
	/*
	 * This submission carries a live polygon stipple.  A stippled draw
	 * over an armed fast-clear tag reads back with every pixel lit --
	 * measured, wc3dstipple 10/10 red -- because the draw untags pixels the
	 * stipple then masks off, so they lose the clear colour instead of
	 * keeping it.  Every other draw shape tested coexists with a tag
	 * (wc3dtest, wc3dfog, wc3dlogicop, wc3dscene_fill, wc3dbatch), so the
	 * tag is materialized for exactly this case rather than for all draws.
	 */
	bool poly_stipple;
	/*
	 * ABI 1.31: the last STATE_FRAGMENT frame armed fog.  Read by the
	 * PRIMITIVE checks, which always follow it -- NOT by VMODES, where the
	 * texture block's earlier vertex modes make a running flag unusable.
	 */
	bool fog;
	/*
	 * ABI 1.32: a STATE_MODELVIEW entry was seen in this stream.  Paired
	 * against `fog` at PRIMITIVE time, not where either is set: the matrix
	 * comes first in the frame and fog is armed later.
	 */
	bool modelview;
	/* ABI 1.50: a STATE_NORMALMATRIX entry was seen; texgen requires it. */
	bool normal_matrix;
	/* ABI 1.51: the entry being validated is a non-FILL GL_POLYGON, whose
	 * routine 0x25 becomes the whole-submission table image. */
	bool ngon_polygon_25;
	bool point_raster_seen;
	bool line_raster_seen;
	bool line_quality_seen;
	bool point_tomcat_seen;
	bool raster_output_seen;
	bool clip_output_seen;
	bool color_only;
	bool msaa_visual;
	u32 msaa_samples;
	bool msaa_state_seen;
	bool multisample_enabled;
	bool fragment_state_seen;
	bool fragment_base_alpha_output;
	u32 point_raster_mode;
	u32 point_diameter;
	u32 point_tomcat_mode;
	u32 raster_output_front;
	u32 raster_output_back;
	u32 clip_output_front;
	u32 clip_output_back;
	u32 msctrl;
	u32 required_execute_function;
	/*
	 * ABI 1.52: the three halves of GL_SEPARATE_SPECULAR_COLOR as the
	 * stream last set them -- vertex mode bit 0x100000, geometry mode bit
	 * 0x40000 (shared registers: the last write wins, as on the chip), and
	 * the lighting stage's D0 bit 31.  The PRIMITIVE checks require all
	 * three together with clip output 0x94, or none: wc3dspec rung C is
	 * the measured wrong picture a subset paints.
	 */
	bool sepspec_vmode;
	bool sepspec_geometry;
	bool sepspec_stage;
};

/*
 * Vertex stride implied by a vertex-mode word, in floats.
 *
 * The IVA packer lays a vertex out texcoord -> colour -> normal -> position, so
 * the mode's output bits select exactly which components the client must supply:
 * bit 0x8000 adds colour alpha.  The target field adds ST2 for 2D and STR3
 * for native 3D/cube (the closed chain is recorded in
 * docs/11-textures.md section 11.4).
 *
 * ABI 1.24: bit 0x20 is "two units enabled" (__TC3ValidateFunctions ORs it as
 * `if (ef & 0x200) uVar6 |= 0x20` and nothing else changes for two 2D units), and
 * the candidate two-unit layout carries four coordinate floats.
 */
static u32 wc_vertex_mode_stride(u32 vertex_mode)
{
	u32 stride = 6 + ((vertex_mode & WC_TC_VERTEX_MODE_ALPHA_OUTPUT) ? 1 : 0);

	switch (vertex_mode & WC_TC_VERTEX_MODE_TARGET_MASK) {
	case 0:
		return (vertex_mode & 0x20) ? 0 : stride;
	case WC_TC_VERTEX_MODE_TARGET_2D:
		return stride + ((vertex_mode & 0x20) ? 4 : 2);
	case WC_TC_VERTEX_MODE_TARGET_3D:
	case WC_TC_VERTEX_MODE_TARGET_CUBE:
		/* Two units are 2D-only: the target term is only idempotent for
		 * equal targets and the layout assumes 2+2 coordinates. */
		return (vertex_mode & 0x20) ? 0 : stride + 3;
	default:
		return 0;
	}
}

/*
 * Arm the "next entry must be VMODES" requirement, but only when the fragment
 * transition actually implies a different vertex mode than the stream has
 * already established.  `vertex_mode` is 0 until the first VMODES entry, so a
 * stream that never establishes one is still forced to before it can draw.
 */
/*
 * Bit 0x20 of the vertex mode: set exactly while unit 1 is bound (ABI 1.24).
 *
 * IT BELONGS IN EVERY EXPECTED MODE TOO, not just in the VMODES check.  The
 * CMD_STATE_VMODES arm refuses a packet whose 0x20 disagrees with the unit count,
 * so a required mode composed without it is a mode no packet can satisfy: with
 * two units bound, a depth or fragment transition made every following VMODES
 * packet -EINVAL and took the whole submission with it.
 *
 * Nothing could reach that before ABI 1.26.  The two-unit streams that proved
 * 1.24 and 1.25 on hardware are probe streams with no fragment state at all
 * (wc3dmultitex passes frag = NULL), so they arm no expectation; a real GL client
 * always carries one, and the first one to try -- glnativemultitex -- was
 * rejected at its fragment block's VMODES packet.
 */
/*
 * The routing/mode word every state envelope carries (dwTcStateWord00).  Bits
 * [23:16] are a route code: 0xff broadcast, 0x08 multitexture.
 *
 * IT IS SHARED STATE, like the geometry and vertex modes, so every block emitted
 * while unit 1 is live has to carry the SAME value -- a later envelope that
 * re-broadcasts undoes the routing an earlier one established.  Measured on
 * hardware: appending a fragment block with 0xff to an otherwise-proven two-unit
 * per-attribute draw leaves unit 0 sampling correctly and unit 1 contributing
 * NOTHING (wc3dmultitex attrfrag).
 */
static u32 wc_cmd_route_word(const struct wc_cmd_validation *validation)
{
	return validation->texture_units == 2 ? WC_CG_ROUTING_TWO_UNITS : WC_CG_ROUTING_BROADCAST;
}

static u32 wc_cmd_unit1_mode_bit(const struct wc_cmd_validation *validation)
{
	return validation->texture_units == 2 ? WC_TC_VERTEX_MODE_TWO_UNITS : 0u;
}

static u32 wc_cmd_msaa_execute_function(
	const struct wc_cmd_validation *validation)
{
	/* ABI 1.82: texgen sets the complex bit 0x80 beside multisampling's
	 * 0x40, and __TC3VertexFunctionTable[0xc0..0xff] is 0x21 throughout. */
	if (validation->texture_units == 2 || validation->texgen ||
	    validation->texture_vertex_mode == WC_TC_VERTEX_MODE_TARGET_3D ||
	    validation->texture_vertex_mode == WC_TC_VERTEX_MODE_TARGET_CUBE)
		return WC_TC_EXEC_STR_PACKED;
	/* __TC3ValidateFunctions' ordinary-texture mask bit is also the fog bit:
	 * `(ef & 0x300) || bFogEnabled`.  MSAA forces bit 0x40 in addition, so
	 * an untextured fogged draw selects the same 0x1b entry as one ordinary
	 * texture, not the simple untextured 0x1a entry. */
	return validation->texture_bound || validation->fog ? WC_TC_EXEC_CULL_TEX : WC_TC_EXEC_CULL;
}

static int wc_cmd_validate_msaa_primitive(
	struct wc_cmd_validation *validation, u32 *execute_function)
{
	u32 function = 0x10;
	bool alpha_to_coverage;

	if (validation->color_only && !validation->fragment_state_seen)
		return -EACCES;
	if (!validation->msaa_visual)
		goto required;
	if (!validation->msaa_state_seen)
		return -EINVAL;
	alpha_to_coverage = validation->multisample_enabled &&
		(validation->msctrl & BIT(26));
	/*
	 * RHEL3 omits sample-alpha-to-coverage from dwEnableFlags bit 0 even
	 * though the operation consumes source alpha.  This ABI repairs that
	 * omission with the already-closed RGBA vertex layout, but admits the
	 * extra component only when it is justified by the trusted fragment
	 * state or by live MSCTRL bit 26.  Checking again here also closes a
	 * reordered stream that tried to change MSCTRL after its fragment frame.
	 */
	if (!validation->fragment_state_seen) {
		if (alpha_to_coverage)
			return -EINVAL;
	} else if (!!(validation->vertex_mode & WC_TC_VERTEX_MODE_ALPHA_OUTPUT) !=
		   (validation->fragment_base_alpha_output || alpha_to_coverage)) {
		return -EINVAL;
	}
	if (validation->multisample_enabled) {
		function = wc_cmd_msaa_execute_function(validation);
		if (validation->vertex_selector != function ||
		    !validation->raster_output_seen ||
		    !validation->clip_output_seen ||
		    validation->raster_output_front !=
			validation->raster_output_back ||
		    validation->clip_output_front != validation->clip_output_back ||
		    (validation->raster_output_front != WC_TC_RASTER_OUTPUT_FN_MSAA &&
		     validation->raster_output_front != WC_TC_RASTER_OUTPUT_FN_MSAA_FLAT &&
		     validation->raster_output_front != WC_TC_RASTER_OUTPUT_FN_MSAA_OFFSET) ||
		    validation->clip_output_front !=
			(validation->raster_output_front == WC_TC_RASTER_OUTPUT_FN_MSAA_OFFSET ? WC_TC_CLIP_OUTPUT_FN_MSAA_OFFSET : WC_TC_CLIP_OUTPUT_FN_MSAA))
			return -EINVAL;
	}
required:
	/*
	 * ABI 1.42: while a user clip plane is enabled the vendor overwrites
	 * every exec address with routine 0x24 and never combines that with
	 * multisampling in this driver's states.  The primitive arms check the
	 * plane load and the displaced ids; this is where the table image is
	 * decided -- for every visual, which is why the non-MSAA path lands
	 * here too instead of returning with the table left at 0x10.
	 */
	if (validation->clip_mode == 0xe4u) {
		if (validation->multisample_enabled ||
		    !validation->clip_planes_seen ||
		    !validation->packed_clip_seen ||
		    !validation->clip_count)
			return -EINVAL;
		function = 0x24u;
	}
	/*
	 * ABI 1.44: a lit draw's table carries its own routine (0x12 / 0x13,
	 * 0x18 / 0x1d with culling) -- the lit rows are not reached through the
	 * slots the default 0x10 image installs.  The primitive arm pins the id
	 * against the texture and cull state.
	 */
	if (validation->lit) {
		if (validation->multisample_enabled ||
		    validation->clip_mode == 0xe4u)
			return -EINVAL;
		function = validation->lit_exec;
	}
	/*
	 * ABI 1.51: a non-FILL GL_POLYGON runs routine 0x25 -- installed as
	 * the whole-submission image like 0x24, legitimate because the batch
	 * carries only polygon primitives (any other class in the same
	 * submission demands a different image and the pin below refuses).
	 */
	if (validation->ngon_polygon_25) {
		if (validation->multisample_enabled ||
		    validation->clip_mode == 0xe4u || validation->lit)
			return -EINVAL;
		function = WC_TC_EXEC_POLYGON;
	}
	if (validation->required_execute_function &&
	    validation->required_execute_function != function)
		return -EINVAL;
	validation->required_execute_function = function;
	*execute_function = function;
	return 0;
}

static void wc_cmd_require_vertex_mode(struct wc_cmd_validation *validation,
				       u32 required)
{
	validation->expected_vertex_mode =
		(required == validation->vertex_mode) ? 0 : required;
}

static bool wc_blend_selector_valid(u32 selector)
{
	return selector <= 13 || selector == 14;
}

/* Selectors 10..13 are CONSTANT_COLOR, ONE_MINUS_CONSTANT_COLOR,
 * CONSTANT_ALPHA and ONE_MINUS_CONSTANT_ALPHA (__CGBlendFactorTable@0022deec).
 * They read the blend colour register, so a control word using any of them is
 * only meaningful next to a 0x63000800 pair. */
static bool wc_blend_selector_is_constant(u32 selector)
{
	return selector >= 10 && selector <= 13;
}

static bool wc_blend_control_valid(u32 control, bool *needs_blend_color)
{
	u32 equation = control & WC_CG_BLEND_EQUATION_MASK;
	u32 i;

	*needs_blend_color = false;
	/* MIN and MAX force every factor field to ONE, so they read nothing. */
	if (control == WC_CG_BLEND_EQUATION_MIN || control == WC_CG_BLEND_EQUATION_MAX)
		return true;
	if (equation != 0x00000000 &&
	    equation != WC_CG_BLEND_EQUATION_SUBTRACT &&
	    equation != WC_CG_BLEND_EQUATION_REVERSE_SUBTRACT)
		return false;

	for (i = 0; i < 4; i++) {
		u32 selector = (control >> (i * 4)) & 0xf;

		if (!wc_blend_selector_valid(selector))
			return false;
		if (wc_blend_selector_is_constant(selector))
			*needs_blend_color = true;
	}
	return true;
}

static bool wc_rgba_byte_mask_valid(u32 mask)
{
	u32 shift;

	for (shift = 0; shift < 32; shift += 8) {
		u32 lane = (mask >> shift) & 0xff;

		if (lane && lane != 0xff)
			return false;
	}
	return true;
}

/*
 * CG_STENCTRL, ABI 1.34.  The field map is
 * docs/10-fragment-pipeline.md section 10.7:
 *
 *	 7:0	reference		15:8	value / compare mask
 *	18:16	fail			21:19	zfail			24:22	zpass
 *	27:25	compare function	28/29/30 wrap for fail/zfail/zpass
 *	31	never written by any producer in either vendor binary
 *
 * Only six of the eight code points per operation field exist -- KEEP 0, ZERO 1,
 * REPLACE 2, INCR 3, DECR 4, INVERT 5 -- and a wrap bit is meaningful only over
 * INCR or DECR, because that is how the vendor forms INCR_WRAP and DECR_WRAP
 * (code 3/4 plus the bit).  6 and 7 are unreachable from the vendor's producer,
 * so what the hardware does with them is unknown and they are refused rather
 * than passed through.
 */
static bool wc_stencil_control_valid(u32 control)
{
	static const u8 shift[3] = { 16, 19, 22 };
	static const u32 wrap[3] = { WC_CG_STENCIL_WRAP_FAIL, WC_CG_STENCIL_WRAP_ZFAIL, WC_CG_STENCIL_WRAP_ZPASS };
	u32 i;

	if (control & WC_CG_STENCIL_RESERVED)
		return false;
	for (i = 0; i < 3; i++) {
		u32 code = (control >> shift[i]) & 7;

		if (code > 5)
			return false;
		if ((control & wrap[i]) && code != 3 && code != 4)
			return false;
	}
	return true;
}

/*
 * Exact per-unit triples emitted by RHEL3 __C3ValidateTexturing for the two
 * environments this ABI exposes, across all six legacy GL base formats.
 *
 * The equation's two 4-bit source selectors hold the unit in their low two bits,
 * built by `(unit | 0xffc00008) << 9` and `(unit * 0x20 | 0xff800100) << 9`, so
 * unit 1's words are unit 0's with 0x200 and 0x4000 added.  The one exception is
 * the GL_REPLACE RGBA/LA/I arm, which the vendor writes unshifted as
 * `unit | 0x80000008 | unit * 0x20 | 0x100`.  The operand-control words carry no
 * unit term at all.
 */
static bool wc_tex_env_words_valid_unit(u32 combine, u32 rgb_operand,
					u32 alpha_operand, u32 unit)
{
	u32 alpha_only = unit ? WC_CG_TEXCTRL_ALPHA1 : WC_CG_TEXCTRL_ALPHA0;
	u32 rgb_only = unit ? WC_CG_TEXCTRL_RGB1 : WC_CG_TEXCTRL_RGB0;
	u32 modulate = unit ? WC_CG_TEXCTRL_MODULATE1 : WC_CG_TEXCTRL_MODULATE0;
	u32 replace = unit ? WC_CG_TEXCTRL_REPLACE1 : WC_CG_TEXCTRL_REPLACE0;
	/*
	 * ABI 1.35, the GL_BLEND arms of the same matrix (envMode 0xbe2).  Each
	 * is the GL_MODULATE equation for that base format plus one extra term
	 * -- 0x80000 for the colour formats, 0x1080000 for INTENSITY -- with the
	 * RGB operand word 0x183221 instead of 0x21.  GL_BLEND over GL_ALPHA is
	 * the GL_MODULATE ALPHA triple unchanged and is already accepted above.
	 */
	u32 blend_rgb = unit ? WC_CG_TEXCTRL_BLEND_RGB1 : WC_CG_TEXCTRL_BLEND_RGB0;
	u32 blend_rgba = unit ? WC_CG_TEXCTRL_BLEND_RGBA1 : WC_CG_TEXCTRL_BLEND_RGBA0;
	u32 blend_intensity = unit ? WC_CG_TEXCTRL_BLEND_INTENSITY1 : WC_CG_TEXCTRL_BLEND_INTENSITY0;

	/*
	 * ABI 1.68, the GL_ADD arms (envMode 0x104): the GL_MODULATE equation
	 * for each base format with the ADD operand word 0x8281 -- in the RGB
	 * word always, in the alpha word over INTENSITY.  GL_ADD over GL_ALPHA is
	 * the GL_MODULATE ALPHA triple and is accepted below
	 * (docs/11-textures.md section 11.10.2).
	 */
	if (rgb_operand == WC_CG_TEXOP_ADD)
		return (combine == rgb_only && alpha_operand == WC_CG_TEXOP_SOURCE0) ||
		       (combine == modulate &&
			(alpha_operand == WC_CG_TEXOP_MODULATE ||
			 alpha_operand == WC_CG_TEXOP_ADD));

	/*
	 * ABI 1.71, the GL_DECAL RGBA arm (envMode 0x2101): the texture's two
	 * source selectors `(unit | 8) << 9` and `(unit | 8) << 18`, the
	 * interpolate-by-texel-alpha term 0x400000, and RGB operand 0x183231.
	 * GL_DECAL over RGB is the GL_REPLACE RGB triple and is accepted below
	 * (docs/11-textures.md section 11.10.2).
	 */
	if (rgb_operand == WC_CG_TEXOP_ENV_DECAL)
		return combine == (unit ? WC_CG_TEXCTRL_DECAL1 : WC_CG_TEXCTRL_DECAL0) &&
		       alpha_operand == WC_CG_TEXOP_SOURCE0;

	return (combine == alpha_only && rgb_operand == WC_CG_TEXOP_SOURCE0 &&
		(alpha_operand == WC_CG_TEXOP_MODULATE ||
		 alpha_operand == WC_CG_TEXOP_SOURCE1)) ||
	       (combine == rgb_only && alpha_operand == WC_CG_TEXOP_SOURCE0 &&
		(rgb_operand == WC_CG_TEXOP_MODULATE || rgb_operand == WC_CG_TEXOP_SOURCE1)) ||
	       (combine == modulate && rgb_operand == WC_CG_TEXOP_MODULATE &&
		alpha_operand == WC_CG_TEXOP_MODULATE) ||
	       (combine == replace && rgb_operand == WC_CG_TEXOP_SOURCE0 &&
		alpha_operand == WC_CG_TEXOP_SOURCE0) ||
	       (combine == blend_rgb && rgb_operand == WC_CG_TEXOP_ENV_BLEND &&
		alpha_operand == WC_CG_TEXOP_SOURCE0) ||
	       (combine == blend_rgba && rgb_operand == WC_CG_TEXOP_ENV_BLEND &&
		alpha_operand == WC_CG_TEXOP_MODULATE) ||
	       (combine == blend_intensity && rgb_operand == WC_CG_TEXOP_ENV_BLEND &&
		alpha_operand == WC_CG_TEXOP_ENV_BLEND);
}

/*
 * GL_COMBINE (ABI 1.93, FEATURE2_TEXENV_COMBINE): the RGB or alpha word of one
 * combiner function, __C3ValidateTexturing@001037d6's envMode == 0x8570 arm,
 * for `scale` 1, 2 or 4 and the operands inverted in `inverted` (bit i:
 * argument i is GL_ONE_MINUS_*).  The client emitter's
 * wc3c_tex_combine_operand_word() is the same transcription; the two must not
 * drift (docs/11-textures.md section 11.10.7).
 */
static u32 wc_tex_combine_operand_word(u32 func, u32 scale, u32 inverted)
{
	const bool inv0 = inverted & 1u, inv1 = inverted & 2u;
	const bool inv2 = inverted & 4u;
	u32 w, base, sub;

	switch (func) {
	case 0:		/* GL_REPLACE */
		if (scale == 1)
			return inv0 ? WC_CG_TEXOP_REPLACE_INV0 : WC_CG_TEXOP_SOURCE0;
		if (scale == 2)
			return inv0 ? WC_CG_TEXOP_REPLACE_SCALE2_INV0 : WC_CG_TEXOP_REPLACE_SCALE2;
		return inv0 ? WC_CG_TEXOP_REPLACE_SCALE4_INV0 : WC_CG_TEXOP_REPLACE_SCALE4;
	case 1:		/* GL_MODULATE */
		if (scale == 1)
			return (inv0 ? WC_CG_TEXOP_MODULATE_INV0 : WC_CG_TEXOP_MODULATE) |
			       (inv1 ? WC_CG_TEXOP_MODULATE_INV1 : 0u);
		base = scale == 2 ? (inv0 ? WC_CG_TEXOP_MODULATE_INV0 : WC_CG_TEXOP_MODULATE) :
				    (inv0 ? WC_CG_TEXOP_MODULATE_SCALE4_INV0 : WC_CG_TEXOP_MODULATE_SCALE4);
		return base | (inv1 ? WC_CG_TEXOP_MODULATE_SCALED_INV1 : WC_CG_TEXOP_MODULATE_SCALED);
	case 2:		/* GL_ADD */
	case 5:		/* GL_SUBTRACT: GL_ADD's tree with 0x9281 */
		sub = func == 5 ? WC_CG_TEXOP_SUBTRACT_TERM : 0u;
		if (scale > 2) {
			base = (inv0 ? WC_CG_TEXOP_ADD_SCALE4_INV0 : WC_CG_TEXOP_ADD_SCALE4) | sub;
			w = base | (inv1 ? WC_CG_TEXOP_ADD_SCALE4_INV1 : WC_CG_TEXOP_ADD_SCALE4_TERM);
		} else {
			base = (inv0 ? WC_CG_TEXOP_ADD_INV0 : WC_CG_TEXOP_ADD) | sub;
			w = inv1 ? base | WC_CG_TEXOP_ADD_INV1 : base;
		}
		return scale >= 2 ? w | WC_CG_TEXOP_ADD_SCALED : w;
	case 3:		/* GL_ADD_SIGNED */
		w = !inv1 ? WC_CG_TEXOP_ADD : inv0 ? WC_CG_TEXOP_SIGNED_INV01 : WC_CG_TEXOP_SIGNED_INV1;
		w |= !inv0 ? WC_CG_TEXOP_SIGNED_TERM : inv1 ? WC_CG_TEXOP_SIGNED_INV01_TERM : WC_CG_TEXOP_SIGNED_INV0_TERM;
		if (scale == 1)
			w |= WC_CG_TEXOP_SIGNED_SCALE1;
		else if (scale == 4)
			w |= WC_CG_TEXOP_ADD_SCALED;
		return w;
	case 4:		/* GL_INTERPOLATE */
		if (scale == 1)
			w = (inv0 ? WC_CG_TEXOP_INTERPOLATE_INV0 : WC_CG_TEXOP_INTERPOLATE) |
			    (inv1 ? WC_CG_TEXOP_INTERPOLATE_INV1 : 0u);
		else
			w = (inv0 ? WC_CG_TEXOP_INTERPOLATE_SCALED_INV0 : WC_CG_TEXOP_INTERPOLATE_SCALED) |
			    (inv1 ? WC_CG_TEXOP_INTERPOLATE_SCALED_INV1 : WC_CG_TEXOP_INTERPOLATE_SCALED_TERM);
		if (scale > 2)
			return w | (inv2 ? WC_CG_TEXOP_INTERPOLATE_SCALE4_INV2 : WC_CG_TEXOP_INTERPOLATE_SCALE4);
		return w | (inv2 ? WC_CG_TEXOP_INTERPOLATE_INV2 : WC_CG_TEXOP_INTERPOLATE_TERM);
	case 6:		/* GL_DOT3_RGB */
	case 7:		/* GL_DOT3_RGBA: the vendor ignores scale and operands */
		return WC_CG_TEXOP_DOT3;
	default:
		return 0;
	}
}

static bool wc_tex_combine_operand_word_valid(u32 word)
{
	static const u32 scales[3] = { 1, 2, 4 };
	u32 func, s, inv;

	for (func = 0; func <= 7; func++)
		for (s = 0; s < ARRAY_SIZE(scales); s++)
			for (inv = 0; inv < 8; inv++)
				if (word &&
				    word == wc_tex_combine_operand_word(func,
								scales[s], inv))
					return true;
	return false;
}

/* A GL_COMBINE stage: three 9-bit argument controls (RGB source [3:0], the
 * read-alpha bit 4, alpha source [8:5]) under bit 31, every source previous
 * (0), primary (1), constant (2) or a BOUND texture unit (8 | unit). */
static bool wc_tex_combine_words_valid(u32 combine, u32 rgb_word,
				       u32 alpha_word, u32 units)
{
	u32 i;

	if ((combine & WC_CG_TEX_COMBINE_HEADER_MASK) != WC_CG_TEX_COMBINE_ENABLE ||
	    !wc_tex_combine_operand_word_valid(rgb_word) ||
	    !wc_tex_combine_operand_word_valid(alpha_word))
		return false;
	for (i = 0; i < 3; i++) {
		const u32 ctrl = (combine >> (9 * i)) & WC_CG_TEX_COMBINE_SOURCE_MASK;
		const u32 src[2] = { ctrl & 0xfu, ctrl >> 5 };
		u32 k;

		for (k = 0; k < 2; k++)
			if (src[k] > 2 && src[k] != 8 &&
			    !(src[k] == 9 && units > 1))
				return false;
	}
	return true;
}

static bool wc_scissor_words_valid(const struct wc3d_target *target,
				    u32 lo, u32 hi)
{
	return target->valid &&
	       (lo & 0xffff) <= (hi & 0xffff) &&
	       (lo >> 16) <= (hi >> 16) &&
	       (hi & 0xffff) < target->width &&
	       (hi >> 16) < target->height;
}

/* Positive finite IEEE-754 values compare in unsigned bit order. */
static bool wc_positive_float_le(u32 bits, u32 maximum)
{
	return bits && !(bits & WC_F32_SIGN_BIT) &&
	       (bits & WC_F32_EXPONENT_MASK) != WC_F32_EXPONENT_MASK && bits <= maximum;
}

/* Texture-memory allocator, defined with the TEXTURE ioctl below; the
 * CMD_STATE_TEXTURE validator resolves a bind address through it, and
 * wc_3d_texcopy_target its destination (wildcat_kms.h). */
static struct wc_tex_alloc *wc_tex_find_sampled(struct wildcat_device *wc,
						struct drm_file *file,
						u32 address);
static void wc_snapshot_unlink(struct wildcat_device *wc,
			       struct wc_tex_alloc *al);

/* Validate one typed command-entry against the little-endian command stream.
 * Entries must tile the whole stream contiguously (cursor tracks coverage) so
 * no undescribed word can smuggle an opcode. Each range's leading word must
 * match its class; state packets carry their payload word count in bits[15:0]
 * (proven framing rule, docs/08-command-stream.md section 8.5). */
/*
 * Level `level`'s extent of a base extent: halve, never below one.  GL's rule,
 * and the one the mip-chain validation below holds each level's allocation to.
 */
static u32 wc_mip_extent(u32 base, u32 level)
{
	u32 v = base >> level;

	return v ? v : 1u;
}

/* Slots the address header can name; bit 3 is slot 0, so 29 are reachable.  The
 * client caps chains at 13 (WC3C_TEX_MAX_LEVELS), which covers a 4096 base. */
#define WC_TEX_MAX_LEVELS 13u

/*
 * The sampler's LOD-clamp register: max in the high half, min in the low half,
 * each a signed 16-bit fixed-point LOD with 10 fractional bits saturating at
 * +/-31.0 (__CGValidateTexture@001005f8, constants at 0x0022c890).
 *
 * Only the ordering is checked, not a bound against the number of bound levels.
 * That is deliberate: the reference driver emits the fully-open 0x7c008400 for
 * single-level textures as a matter of course, so "the maximum must name a bound
 * level" is not a rule it follows, and inventing it here would refuse streams
 * the vendor produces.  The register cannot point the engine at memory in any
 * case -- the addresses above are what this function exists to police.
 */
/* The target-mode register's LOD-bias field, bits [23:15] (ABI 1.96). */
#define WC_TEX_MODE_LOD_BIAS_MASK	0x00ff8000u

static bool wc_tex_lod_clamp_valid(u32 word)
{
	s16 max_lod = (s16)(word >> 16);
	s16 min_lod = (s16)(word & 0xffffu);

	if (word == WC_CG_TEX_LOD_OPEN)		/* the open pair */
		return true;
	return max_lod >= min_lod;
}

/*
 * ABI 1.110: the framing of DRM_WILDCAT_CMD_PRIM_POLYGON_EDGE (wildcat_drm.h),
 * the vendor's per-attribute producer __TCDrawArraysGeneric@0016e992 with only
 * the edge flag, the colour and the position live:
 *
 *   [0]                  0x62019252, checked by the caller
 *   per vertex, from 1:  0x30003001 f, 0x30004003 r g b (or ...4004 + a),
 *                        exec x y z
 *   [n - 3 .. n - 1]     0x61c00000, 0x30003001, 1
 *
 * Every command word is pinned, a flag is 0 or 1, and every position word is
 * the vertex template with one routine, which is returned for the caller's
 * state checks (they hold it to 0x25) together with the count and the colour
 * width.  The trailing pair is mandatory: the edge flag is engine state that
 * outlives the primitive, and a later packed polygon must not inherit a 0.
 */
static int wc_cmd_parse_polygon_edge(const u32 *cmd, u32 off, u32 n,
				     u32 *count, u32 *exec_fn, bool *rgba)
{
	u32 vstride, color_n, nverts, v, fn = 0;

	if (n < 4 + 3 * 10)
		return -EINVAL;
	switch (wc_cmd_word(cmd, off + 3)) {
	case WC_TC_ATTRIBUTE_RGB:
		color_n = 3;
		break;
	case WC_TC_ATTRIBUTE_RGBA:
		color_n = 4;
		break;
	default:
		return -EINVAL;
	}
	vstride = 2 + 1 + color_n + 4;
	if ((n - 4) % vstride)
		return -EINVAL;
	nverts = (n - 4) / vstride;
	if (nverts < 3 || nverts > 511 ||
	    wc_cmd_word(cmd, off + n - 3) != WC_TC_PRIMITIVE_TERMINATOR ||
	    wc_cmd_word(cmd, off + n - 2) != WC_TC_ATTRIBUTE_EDGE_FLAG ||
	    wc_cmd_word(cmd, off + n - 1) != 1u)
		return -EINVAL;
	for (v = 0; v < nverts; v++) {
		u32 g = off + 1 + v * vstride;
		u32 pos = wc_cmd_word(cmd, g + 3 + color_n);
		u32 pos_fn = (pos >> 22) & 0x3f;

		if (wc_cmd_word(cmd, g) != WC_TC_ATTRIBUTE_EDGE_FLAG ||
		    wc_cmd_word(cmd, g + 1) > 1u ||
		    wc_cmd_word(cmd, g + 2) !=
			    (color_n == 4 ? WC_TC_ATTRIBUTE_RGBA : WC_TC_ATTRIBUTE_RGB) ||
		    (pos & ~WC_TC_VERTEX_EXEC_FUNCTION_MASK) != WC_TC_VERTEX_EXEC_TEMPLATE)
			return -EINVAL;
		if (v == 0)
			fn = pos_fn;
		else if (pos_fn != fn)
			return -EINVAL;
	}
	*count = nverts;
	*exec_fn = fn;
	*rgba = color_n == 4;
	return 0;
}

static int wc_check_cmd_entry(const struct drm_wildcat_cmd_entry *e,
			      u32 *cmd, u32 words,
			      const struct wc3d_target *target,
			      struct wildcat_device *wc, struct drm_file *file,
			      struct wc_cmd_validation *validation)
{
	u32 off = e->offset_words, n = e->words, hdr, top, i;
	u32 alpha_depth, geometry_mode, blend_control, vertex_mode, quality;
	u32 color_write_mask, framebuffer_mode;
	u32 combine, rgb_operand, alpha_operand, configuration;
	u32 begin, count, stride, exec_fn, msaa_exec = 0, depth_func, alpha_func;
	u32 tex_width = 0, tex_height = 0, tex_depth = 0, tex_format = 0;
	u32 texture_target = 0, texture_vertex_mode = 0;
	u32 map_count = 0, tail = 0, texcoords = 0;
	u32 addr_header = 0, addr_words = 0, mode_word = 0, last_level = 0;
	u32 texture_units = 0, unit1 = 0, unit1_off = 0, addr_words1 = 0;
	bool blend = false, scissor = false, destination_alpha = false;
	bool alpha_buffer = false;
	bool scissor_leading = false;
	bool needs_blend_color = false, blend_color_present = false;
	bool fog = false, fog_ramp = false;
	bool has_normal = false, lit = false;	/* ABI 1.44 */
	bool packed = false;			/* ABI 1.72 */
	bool filled_quads = false;		/* ABI 1.84 */
	bool strip_fan = false;			/* ABI 1.108 */
	bool edge_polygon = false, edge_rgba = false;	/* ABI 1.110 */
	u32 ptype = e->type;
	bool stencil = false, logicop_present = false;
	u32 stencil_control = 0, logicop_control = 0;
	bool depth_test, alpha_test, depth_output, alpha_output;
	bool base_alpha_output;
	bool texture, maps_valid;

	if (e->flags || off != validation->cursor ||
	    !n || off > words || n > words - off)
		return -EINVAL;
	/*
	 * Fragment registers and their dependent vertex modes are one producer
	 * transition; accepting an intervening packet could leave stale modes.
	 * The expectation is only armed when the required mode DIFFERS from the
	 * one already established (see wc_cmd_require_vertex_mode), so a stream
	 * that changes, say, the depth compare while the implied mode is
	 * unchanged does not have to re-send an identical VMODES packet -- no
	 * real producer does, and demanding it rejected the vendor-shaped
	 * depth sequence outright.
	 */
	if (validation->expected_vertex_mode &&
	    e->type != DRM_WILDCAT_CMD_STATE_VMODES)
		return -EINVAL;
	hdr = wc_cmd_word(cmd, off);

	/*
	 * ABI 1.32.  A fogged primitive needs the modelview, because without it
	 * the engine derives the fog coordinate from a transformed z instead of
	 * eye space -- the draw fogs, and comes out merely wrong rather than
	 * rejected.  Checked for every primitive class, once, here.
	 *
	 * One-directional on purpose.  Both are STICKY engine state, but on
	 * different periods: fog is armed per fragment frame and the matrix is
	 * loaded per state block, so a submission that mixes a fogged draw with
	 * an unfogged one legitimately carries a matrix that the later,
	 * unfogged primitive does not use.  Requiring equality instead rejected
	 * exactly that stream -- `DRAW rejected: entry 57/64 type 5 hdr
	 * 0x6201433a` on a mixed matrix_square_rotating submission -- and a
	 * stale matrix nothing reads is not a correctness problem.
	 */
	if ((e->type == DRM_WILDCAT_CMD_PRIM_TRIANGLES ||
	     e->type == DRM_WILDCAT_CMD_PRIM_POINTS ||
	     e->type == DRM_WILDCAT_CMD_PRIM_LINES ||
	     e->type == DRM_WILDCAT_CMD_PRIM_TRIANGLES_ATTR ||
	     e->type == DRM_WILDCAT_CMD_PRIM_QUADS_ATTR ||
	     e->type == DRM_WILDCAT_CMD_PRIM_QUAD_STRIP_ATTR ||
	     e->type == DRM_WILDCAT_CMD_PRIM_QUADS ||
	     e->type == DRM_WILDCAT_CMD_PRIM_QUAD_STRIP ||
	     e->type == DRM_WILDCAT_CMD_PRIM_POLYGON ||
	     e->type == DRM_WILDCAT_CMD_PRIM_TRIANGLE_STRIP ||
	     e->type == DRM_WILDCAT_CMD_PRIM_TRIANGLE_FAN ||
	     e->type == DRM_WILDCAT_CMD_PRIM_LINE_STRIP ||
	     e->type == DRM_WILDCAT_CMD_PRIM_LINE_LOOP ||
	     e->type == DRM_WILDCAT_CMD_PRIM_POLYGON_EDGE) &&
	    validation->fog && !validation->modelview)
		return -EINVAL;

	switch (e->type) {
	case DRM_WILDCAT_CMD_STATE_TRANSFORM:		/* combined MVP */
		if (hdr != WC_TC_LOAD_TRANSFORM_MATRIX || n != 17)
			return -EINVAL;
		if (validation->msaa_visual) {
			/* A transform starts the next vendor state block.  Its live
			 * multisample frame and output selectors must follow again. */
			validation->msaa_state_seen = false;
			validation->raster_output_seen = false;
			validation->clip_output_seen = false;
		}
		break;
	case DRM_WILDCAT_CMD_STATE_MODELVIEW:		/* eye-space fog matrix */
		if (hdr != WC_TC_LOAD_MODELVIEW_MATRIX || n != 17)
			return -EINVAL;
		/*
		 * Repeats are allowed: one submission can carry several state
		 * blocks, and each fogged one loads its own matrix.  Which is in
		 * force is the last one before the primitive, in stream order,
		 * exactly as for every other piece of sticky engine state.
		 */
		validation->modelview = true;
		break;
	case DRM_WILDCAT_CMD_STATE_VIEWPORT:
		if (hdr != WC_TC_LOAD_VIEWPORT ||
		    !target->valid ||
		    n != 7 + ARRAY_SIZE(wc_sol9_viewport_companion))
			return -EINVAL;
		for (i = 0; i < ARRAY_SIZE(wc_sol9_viewport_companion); i++)
			if (wc_cmd_word(cmd, off + 7 + i) !=
			    (i == 7 ? target->window_extent :
			     wc_sol9_viewport_companion[i]))
				return -EINVAL;
		break;
	case DRM_WILDCAT_CMD_STATE_CLIPCULL:		/* 0x1c01xxxx family */
		/*
		 * The header is <class[31:22]><register index[21:11]><payload
		 * count[10:0]>; the driver itself builds these from two separate
		 * immediates, e.g. `MOV 0x53000` + `OR 0x1c400002`
		 * (__TC3ValidateTexturing@00139561).  Class 0x1c0 always carries
		 * count 1, so the low byte and the count field agree here.
		 * 0x1c00d801 is register 27, the geometry lighting control, which
		 * sits below the 0x1c01 range only because bit 16 of the register
		 * field is clear.
		 */
		if (((hdr >> 16) != 0x1c01 && hdr != WC_TC_LOAD_GEOMETRY_LIGHTING_CONTROL) ||
		    n != 1 + (hdr & 0xff))
			return -EINVAL;
		if (hdr == WC_TC_LOAD_EXEC_FUNCTION) {
			u32 selector = wc_cmd_word(cmd, off + 1);

			/* ABI 1.44: 0x1c / 0x1d are the lit rows of the table. */
			if (selector != WC_TC_EXEC_CULL && selector != WC_TC_EXEC_CULL_TEX &&
			    selector != WC_TC_EXEC_STR_PACKED && selector != WC_TC_EXEC_LIT_PACKED &&
			    selector != WC_TC_EXEC_LIT_CULL_TEX)
				return -EINVAL;
			validation->vertex_selector = selector;
		} else if (hdr == WC_TC_LOAD_VERTEX_OUTPUT_FUNCTION) {
			u32 output = wc_cmd_word(cmd, off + 1);

			if (output < 0xbcu || output > 0xbfu)
				return -EINVAL;
			validation->vertex_output = output;
		} else if (hdr == WC_TC_LOAD_LIGHT_FUNCTION) {
			u32 function = wc_cmd_word(cmd, off + 1);

			/* ABI 1.44: 0x81 = __TC3LightFunctionsTable[3], infinite
			 * lights, no GL_NORMALIZE.  ABI 1.74: the table's fog
			 * half repeats the lit bytes ([0x13] = 0x81, [0x16] =
			 * 0x83, [0x15]/[0x17]/[0x18] = 0x85), so a lit fogged
			 * primitive carries the same function as an unfogged
			 * one; only the unlit rows move (0 -> 0x88). */
			/* ABI 1.48 adds the 0x83 (positional) and 0x85
			 * (attenuated) rows; the primitive arm derives which
			 * one the light table demands. */
			/* ABI 1.77 adds 0x82, __TC3LightFunctionsTable[4],
			 * the eye-space directional row -- which the primitive
			 * arm admits only beside texgen. */
			if (function != 0 && function != 0x88u &&
			    function != 0x81u && function != 0x82u &&
			    function != 0x83u && function != 0x85u)
				return -EINVAL;
			validation->light_function = function;
			validation->light_function_seen = true;
		} else if (hdr == WC_TC_LOAD_CLIP_MODE) {
			u32 mode = wc_cmd_word(cmd, off + 1);

			/* ABI 1.42: register 32, dwClipModeFunction. */
			if (mode != 0xdau && mode != 0xe4u)
				return -EINVAL;
			validation->clip_mode = mode;
		} else if (hdr == WC_TC_LOAD_CLIP_PLANE_ENABLE) {
			u32 planes = wc_cmd_word(cmd, off + 1);

			if (planes > 6u)
				return -EINVAL;
			validation->clip_count = planes;
		} else if (hdr == WC_TC_LOAD_CLIP_VERTEX_FUNCTION) {
			validation->packed_clip_ids = wc_cmd_word(cmd, off + 1);
			validation->packed_clip_seen = true;
		} else if (hdr == WC_TC_LOAD_GEOMETRY_LIGHTING_CONTROL) {
			u32 glc = wc_cmd_word(cmd, off + 1);

			/*
			 * ABI 1.44: register 27 carries the active light count
			 * in bits [15:11] beside unit 0's wrap nibble [7:4].
			 * GL_NORMALIZE (bit 0), the local viewer (bit 2), the
			 * two-sided flag (bit 8) and the multisample line stipple
			 * (bit 1) are not part of this ABI.
			 */
			/* ABI 1.48: bit 0 is the engine's normalize (exact on
			 * unit normals), sent with every complex lit draw;
			 * bit 2 is the LOCAL VIEWER (the engine computes the
			 * per-vertex half with the viewer at the object-space
			 * origin -- glwclight's localviewer arm). */
			/* ABI 1.48: bit 8 is two-sided lighting -- the
			 * cull-class routines compute the facing and the BDU
			 * back pairs carry the back material. */
			/* ABI 1.76: the count field is six bits, [16:11]
			 * (__TC3ValidateLightParameters@0013843c clears it with
			 * 0xfffe07ff), and takes up to 32 lights. */
			if (glc & ~WC_TC_LIGHT_CONTROL_MASK)
				return -EINVAL;
			validation->lights_two_sided = (glc & WC_TC_LIGHT_TWO_SIDED) != 0;
			validation->light_count = (glc >> 11) & 0x3fu;
			if (validation->light_count > 32u)
				return -EINVAL;
			/* ABI 1.48: bit 2 selects the 0x85 row like the
			 * spot/attenuation table words do. */
			validation->lights_local_viewer = (glc & 4u) != 0;
		}
		break;
	case DRM_WILDCAT_CMD_STATE_RASTER:		/* 0x1c40/0x1c41/0x1c42/0x1c81 */
		top = hdr >> 16;
		if ((top != 0x1c40 && top != 0x1c41 &&
		     top != 0x1c42 && top != 0x1c81 &&
		     hdr != WC_TC_LOAD_TEXTURE_WRAP_CONTROL) ||	/* register 166: texture wrap control */
		    n != 1 + (hdr & 0xff))
			return -EINVAL;
		if (hdr == WC_TC_LOAD_POINT) {
			validation->point_diameter = wc_cmd_word(cmd, off + 1);
			validation->point_tomcat_mode = wc_cmd_word(cmd, off + 2);
			validation->point_tomcat_seen = true;
		} else if (hdr == WC_TC_LOAD_RASTER_OUTPUT_FUNCTIONS) {
			validation->raster_output_front = wc_cmd_word(cmd, off + 1);
			validation->raster_output_back = wc_cmd_word(cmd, off + 2);
			validation->raster_output_seen = true;
		} else if (hdr == WC_TC_LOAD_CLIP_OUTPUT_FUNCTIONS) {
			validation->clip_output_front = wc_cmd_word(cmd, off + 1);
			validation->clip_output_back = wc_cmd_word(cmd, off + 2);
			validation->clip_output_seen = true;
		} else if (hdr == WC_TC_LOAD_MODEL_AMBIENT) {
			validation->model_ambient_seen = true;	/* ABI 1.44 */
		} else if (hdr == WC_TC_LOAD_SCENE_AMBIENT) {
			validation->scene_ambient_seen = true;	/* ABI 1.44 */
		}
		break;
	case DRM_WILDCAT_CMD_STATE_VMODES:
		/*
		 * The five-copy RHEL3 unlit vertex-mode table.  Bit 11 selects
		 * depth output, bit 15 alpha output, and the 0x70000 field the
		 * texture target class: 0x60000 is 2D, 0x70000 is 3D, and
		 * 0x30000 is cube.  Everything else must match the proved base.
		 */
		if (hdr != WC_TC_LOAD_VERTEX_MODES || n != 6)
			return -EINVAL;
		vertex_mode = wc_cmd_word(cmd, off + 5);
		/*
		 * ABI 1.31 adds bit 0x400000, set by __TC3ValidateFunctions iff
		 * enableState.bFogEnabled.
		 *
		 * It is checked further down, against the armed expectation,
		 * NOT against a running fog flag.  A flag cannot work here: the
		 * client reconstructs this one vendor register from two
		 * emitters, the texture block goes out FIRST and carries no fog
		 * term, so any "must equal the current fog state" rule would
		 * reject the texture block of every fogged draw.  Requiring an
		 * exact armed expectation is both ordering-independent and
		 * stricter -- it ties a fog vertex mode to the fragment frame
		 * that validated the fog registers.
		 */
		/* ABI 1.52: bit 0x100000 is separate specular's Tomcat half
		 * (__TC3ValidateFunctions, textured only); paired at the
		 * primitive with the other three words. */
		if ((vertex_mode & ~(WC_TC_VERTEX_MODE_FOG | WC_TC_VERTEX_MODE_SEPARATE_SPECULAR | WC_TC_VERTEX_MODE_TARGET_MASK | WC_TC_VERTEX_MODE_ALPHA_OUTPUT | WC_TC_VERTEX_MODE_DEPTH_OUTPUT | WC_TC_VERTEX_MODE_TWO_UNITS)) != WC_TC_VERTEX_MODE_BASE)
			return -EINVAL;
		validation->sepspec_vmode = !!(vertex_mode & WC_TC_VERTEX_MODE_SEPARATE_SPECULAR);
		top = vertex_mode & WC_TC_VERTEX_MODE_TARGET_MASK;
		if (top != 0 && top != WC_TC_VERTEX_MODE_TARGET_2D &&
		    top != WC_TC_VERTEX_MODE_TARGET_3D && top != WC_TC_VERTEX_MODE_TARGET_CUBE)
			return -EINVAL;
		if (top != validation->texture_vertex_mode ||
		    (!!top != validation->texture_bound))
			return -EINVAL;
		/* ABI 1.24: bit 0x20 is set exactly when unit 1 is bound. */
		if (!!(vertex_mode & 0x20) != (validation->texture_units == 2))
			return -EINVAL;
		/*
		 * ABI 1.43.  Words 1 and 2 are the front and back modes,
		 * base | term with term 0x2 FILL, 0x800001 LINE, 0x800000
		 * POINT; words 3 and 4 are those with bit 23 stripped; word 5
		 * is word 1 & 0xff7ffffc, i.e. the base every check above and
		 * below reads (__TC3ValidateFunctions@00139acc, the five
		 * dwFront/BackVertexMode* stores).  Pre-1.43 clients send FILL
		 * in both, which is the old "vertex_mode | 2" rule exactly.
		 */
		{
			u32 front = wc_cmd_word(cmd, off + 1);
			u32 back = wc_cmd_word(cmd, off + 2);
			u32 tf = front & WC_TC_VERTEX_MODE_POLYGON_MASK;
			u32 tb = back & WC_TC_VERTEX_MODE_POLYGON_MASK;

			if ((tf != 0x2u && tf != WC_TC_VERTEX_MODE_LINE && tf != WC_TC_VERTEX_MODE_POINT) ||
			    (tb != 0x2u && tb != WC_TC_VERTEX_MODE_LINE && tb != WC_TC_VERTEX_MODE_POINT) ||
			    (front & ~WC_TC_VERTEX_MODE_POLYGON_MASK) != vertex_mode ||
			    (back & ~WC_TC_VERTEX_MODE_POLYGON_MASK) != vertex_mode ||
			    wc_cmd_word(cmd, off + 3) != (front & ~WC_TC_VERTEX_MODE_POINT) ||
			    wc_cmd_word(cmd, off + 4) != (back & ~WC_TC_VERTEX_MODE_POINT))
				return -EINVAL;
			validation->polygon_front = tf;
			validation->polygon_back = tb;
		}
		/* The armed expectation never carries the separate-specular
		 * bit; compare without it. */
		if (validation->expected_vertex_mode &&
		    validation->expected_vertex_mode !=
		    (vertex_mode & ~WC_TC_VERTEX_MODE_SEPARATE_SPECULAR))
			return -EINVAL;
		/* A new fragment frame may reload the fog ramp without changing
		 * the already validated vertex mode. Its required mode is then
		 * zero; the emitter may still repeat that identical fog mode. */
		if ((vertex_mode & WC_TC_VERTEX_MODE_FOG) &&
		    validation->expected_vertex_mode !=
		    (vertex_mode & ~WC_TC_VERTEX_MODE_SEPARATE_SPECULAR) &&
		    !(validation->fog &&
		      validation->vertex_mode == vertex_mode))
			return -EINVAL;
		/*
		 * ABI 1.31.  Fog in the vertex mode is legal ONLY as part of a
		 * mode a STATE_FRAGMENT frame armed, which is what proves the
		 * fog registers were validated alongside it.  A stray fog bit
		 * would tell the geometry engine to emit a fog component with
		 * nothing programmed to consume it -- and this driver has not
		 * proved that the bit leaves the vertex stride alone, so
		 * wc_vertex_mode_stride must never see it unaccompanied.
		 */
		validation->expected_vertex_mode = 0;
		validation->vertex_mode = vertex_mode;
		validation->vertex_stride = wc_vertex_mode_stride(vertex_mode);
		if (!validation->vertex_stride)
			return -EINVAL;
		break;
	case DRM_WILDCAT_CMD_STATE_TEXTURE:
		/*
		 * ABI 1.21.  Texture unit 0 bind, transcribed from
		 * C3FillTextureFrame@00026220 and __C3ValidateTexturing.  A 2D or
		 * native-3D target carries one level-0 address (31 words); a cube
		 * carries the vendors' consecutive-slot map record (0x620001f8,
		 * faces at slots 0..5) and six ordinary 2D
		 * addresses (36 words).  Every address must resolve to a live
		 * allocation owned by this file with the exact declared shape.
		 *
		 * The disable form restores the geometry mode only; texturing needs
		 * the same explicit teardown as depth and blend because the vendor
		 * clears bit 17 (& 0xfffdffff) when no unit is active.
		 */
		/*
		 * A 2D target may also carry a MIP CHAIN -- consecutive level
		 * slots from 0, one address per level -- so the enabled length is
		 * 30 + addresses and no longer a three-value whitelist.  13 levels
		 * is the client's cap (WC3C_TEX_MAX_LEVELS), hence 43; with two
		 * units (ABI 1.94) each carries its own chain, 39 + both counts,
		 * hence 65.  The exact length is checked once the address headers
		 * have been read.
		 */
		if (n != 10 && n != 20 && (n < 31 || n > 65))
			return -EINVAL;
		texture = n >= 31;
		/*
		 * Two units are named by dwTcStateWord00's multitexture route
		 * (checked against the entry below); a single unit's chain of
		 * any length never carries it.
		 */
		unit1 = n >= 41 &&
			wc_cmd_word(cmd, off + 4) == WC_CG_ROUTING_TWO_UNITS;
		/*
		 * 20 words is the enabled->disabled teardown: both 0x6d records
		 * re-sent zeroed, which is what actually stops the unit sampling
		 * (docs/11-textures.md section 11.10.6).
		 */
		/*
		 * The header's low bits are the entry's own word count minus
		 * four.  That is not a new rule: it is what all five transcribed
		 * constants were (10->0x06, 20->0x10, 31->0x1b, 36->0x20,
		 * 41->0x25), written as the arithmetic they encode so a chain of
		 * any length is covered by the same check.
		 */
		if (hdr != WC_CG_PACKET_HEADER(n - 4u) ||
		    wc_cmd_word(cmd, off + 1) != WC_CG_ENVELOPE_OPEN_TOKEN ||
		    wc_cmd_word(cmd, off + 2) != WC_CG_ENVELOPE_OPEN ||
		    wc_cmd_word(cmd, off + 3) != WC_CG_WAIT ||
		    /*
		     * dwTcStateWord00's route/mode field: 0xff broadcast, 0x08
		     * multitexture.  __C3ValidateTexturing rewrites the context copy
		     * to 0x00080000 exactly when unit 1's texture is consumed, and
		     * C3FillTextureFrame independently picks 0x54080000 on its
		     * loadType & 0x1000 arm.
		     */
		    wc_cmd_word(cmd, off + 4) != (unit1 ? WC_CG_ROUTING_TWO_UNITS : WC_CG_ROUTING_BROADCAST) ||
		    wc_cmd_word(cmd, off + n - 3) != WC_CG_PACKET_HEADER(2) ||
		    wc_cmd_word(cmd, off + n - 2) != WC_CG_ENVELOPE_CLOSE ||
		    wc_cmd_word(cmd, off + n - 1) != WC_CG_ENVELOPE_CLOSE_TOKEN)
			return -EINVAL;
		if (n == 20) {
			u32 w;

			for (w = 5; w < 15; w++)
				if (wc_cmd_word(cmd, off + w) !=
				    (w == 5 ? WC_CG_LOAD_TEX_STAGE(0, 0xf) :
				     w == 10 ? WC_CG_LOAD_TEX_STAGE(1, 0xf) : 0u))
					return -EINVAL;
			if (wc_cmd_word(cmd, off + 15) != WC_CG_LOAD(0x61, CG_GCR))
				return -EINVAL;
		}
		if (texture) {
			/*
			 * Target mode bases are the exact RHEL3 values.  Bits
			 * [11:8] are the filters and [7:4] the TOP LEVEL, both
			 * variable, so both come out of the comparison and are
			 * checked on their own terms; bits [3:0] are the BASE
			 * level, which stays in `top` because this ABI only ever
			 * binds base level 0 and the case values have it clear.
			 *
			 *   dwTargetModeWord = base | last << 4 | minFilter | magFilter
			 *   (__CGValidateTexture@001005f8)
			 *
			 * Note the cube base: 0x10001050 already carries last = 5
			 * in bits [7:4], which is exactly the level count that
			 * function assigns a cube map -- its six faces occupy six
			 * level slots.  That is why the nibble is compared against
			 * the address count below rather than required to be zero.
			 */
			/*
			 * ABI 1.96: bits [23:15] are the LOD bias, a signed
			 * S4.4 (__CG3ComputeLODBias@000f7082 builds
			 * dwLodBiasControlBits there and __CGValidateTexturing
			 * ORs it into this register beside dwTargetModeWord).
			 * Any value is a bias; none names memory.
			 */
			mode_word = wc_cmd_word(cmd, off + 17);
			last_level = (mode_word >> 4) & 0xfu;
			top = mode_word & ~(WC_CG_TEX_FILTER_LAST_MASK | WC_TEX_MODE_LOD_BIAS_MASK);
			switch (top) {
			case WC_CG_TEX_TARGET_2D:
				texture_target = DRM_WILDCAT_TEX_TARGET_2D;
				texture_vertex_mode = WC_TC_VERTEX_MODE_TARGET_2D;
				map_count = 1;
				break;
			case WC_CG_TEX_TARGET_3D:
				texture_target = DRM_WILDCAT_TEX_TARGET_3D;
				texture_vertex_mode = WC_TC_VERTEX_MODE_TARGET_3D;
				map_count = 1;
				break;
			case WC_CG_TEX_TARGET_CUBE_BASE:
				texture_target = DRM_WILDCAT_TEX_TARGET_2D;
				texture_vertex_mode = WC_TC_VERTEX_MODE_TARGET_CUBE;
				map_count = 6;
				break;
			default:
				return -EINVAL;
			}
			/* Two units are 2D-only: see wc_vertex_mode_stride. */
			if (unit1 && (map_count != 1 ||
				      texture_vertex_mode != WC_TC_VERTEX_MODE_TARGET_2D))
				return -EINVAL;

			/*
			 * How many address words follow, read from the header
			 * rather than assumed.
			 *
			 * The header names one slot per bound map and slot n is
			 * bit `8 << n` (C3FillTextureFrame@00026220 sets
			 * `*hdr |= 8 << lod` for every required level and appends
			 * one address per set bit, ascending).  A 2D texture may
			 * therefore name a MIP CHAIN here: consecutive slots from
			 * 0, one address per level.
			 *
			 * Cube maps keep their captured constant: their six faces
			 * sit four slots apart, so the run is not contiguous and
			 * the addresses are six equal extents rather than a
			 * halving chain.
			 *
			 * With two units (ABI 1.94) each unit's group carries its
			 * own chain: C3FillTextureFrame@00026220 builds one frame
			 * per unit on the multitexture arm (loadMask = 1 << unit),
			 * each with that texture's header and one address per
			 * required level, and __CGLoadTextureFrames@0010218e then
			 * reloads each Cougar's register 0 with its own texture's
			 * dwTargetModeWord.  Unit 1's group therefore starts right
			 * after unit 0's last address.
			 */
			addr_header = 0;
			if (n >= 31)
				addr_header = wc_cmd_word(cmd, off + 23);
			if (map_count == 6) {
				addr_words = 6;
			} else {
				u32 slots;

				if ((addr_header & WC_CG_OPCODE_MASK) !=
					WC_CG_OPCODE(0x62) ||
				    (addr_header & 0x7u))
					return -EINVAL;
				slots = addr_header & WC_CG_TEX_MAP_ADDRESS_MASK;
				addr_words = hweight32(slots);
				if (!addr_words ||
				    addr_words > WC_TEX_MAX_LEVELS ||
				    slots != (((1u << addr_words) - 1u) << 3))
					return -EINVAL;
			}
			if (!unit1 && n != 30 + addr_words)
				return -EINVAL;
			if (unit1) {
				u32 header1, slots1;

				/* route, sampler group, six registers, header */
				unit1_off = 24 + addr_words;
				if (unit1_off + 9 > n)
					return -EINVAL;
				header1 = wc_cmd_word(cmd, off + unit1_off + 8);
				slots1 = header1 & WC_CG_TEX_MAP_ADDRESS_MASK;
				addr_words1 = hweight32(slots1);
				if ((header1 & ~WC_CG_TEX_MAP_ADDRESS_MASK) != WC_CG_OPCODE(0x62) ||
				    !addr_words1 ||
				    addr_words1 > WC_TEX_MAX_LEVELS ||
				    slots1 != (((1u << addr_words1) - 1u) << 3) ||
				    n != 39 + addr_words + addr_words1)
					return -EINVAL;
			}
			/*
			 * The top-level nibble has to agree with the number of
			 * addresses actually supplied, or the sampler would be
			 * told about levels the header never bound.  Cube maps
			 * carry 5 for their six faces; everything else counts
			 * levels from zero.
			 */
			if (last_level != (map_count == 6 ? 5u : addr_words - 1u))
				return -EINVAL;

			/*
			 * Resolve all map addresses while holding the allocator lock.  The
			 * owner check in wc_tex_find prevents sampling another client's
			 * storage; cube faces must be six equal, square 2D allocations.
			 */
			maps_valid = true;
			mutex_lock(&wc->dma_mutex);
			for (i = 0; i < addr_words; i++) {
				const struct wc_tex_alloc *al =
					wc_tex_find_sampled(wc, file,
						    wc_cmd_word(cmd, off + 24 + i));

				if (!al || al->target != texture_target ||
				    (i && !wc3d_tex_format_compatible(al->format,
								      tex_format))) {
					maps_valid = false;
					break;
				}
				if (!i) {
					tex_width = al->width;
					tex_height = al->height;
					tex_depth = al->depth;
					tex_format = al->format;
				} else if (map_count == 6) {
					/* Six cube faces: equal and square. */
					if (al->width != tex_width ||
					    al->height != tex_height ||
					    al->depth != tex_depth) {
						maps_valid = false;
						break;
					}
				} else if (al->width != wc_mip_extent(tex_width, i) ||
					   al->height != wc_mip_extent(tex_height, i) ||
					   al->depth != (texture_vertex_mode ==
							 WC_TC_VERTEX_MODE_TARGET_3D ?
							 wc_mip_extent(tex_depth, i) :
							 tex_depth)) {
					/*
					 * A mip level is exactly half its
					 * predecessor, floored at one.  Checking
					 * it is what stops a chain from naming
					 * unrelated allocations and having the
					 * sampler read them as levels.  A 3D
					 * level halves its depth too (ABI 1.95):
					 * __CGValidateTexture@001005f8's
					 * completeness walk halves all three
					 * extents for every non-cube target.
					 */
					maps_valid = false;
					break;
				}
			}
			wc_dma_unlock(wc);
			if (!maps_valid || !tex_width || !tex_height || !tex_depth ||
			    (texture_vertex_mode != WC_TC_VERTEX_MODE_TARGET_3D && tex_depth != 1) ||
			    (map_count == 6 && tex_width != tex_height))
				return -EINVAL;
			/*
			 * The two five-word 0x6d texture-environment records
			 * come first, exactly as __C3ValidateTexturing emits
			 * them: unit 0's base-format-specific combine equation,
			 * and an unbound unit 1 whose combine equation the vendor
			 * explicitly zeroes.
			 *
			 * Accept only the exact triples produced by the
			 * GL_MODULATE, GL_REPLACE, GL_BLEND, GL_ADD and GL_DECAL
			 * arms for the legacy base formats, or (ABI 1.93) by the
			 * GL_COMBINE arm.  The three words are not independently
			 * interchangeable.
			 */
			combine = wc_cmd_word(cmd, off + 6);
			rgb_operand = wc_cmd_word(cmd, off + 7);
			alpha_operand = wc_cmd_word(cmd, off + 8);
			if (!wc_tex_env_words_valid_unit(combine, rgb_operand,
							 alpha_operand, 0) &&
			    !(READ_ONCE(param_texenv_combine) &&
			      wc_tex_combine_words_valid(combine, rgb_operand,
							 alpha_operand,
							 unit1 ? 2 : 1)))
				return -EINVAL;
			/*
			 * off+9 and off+14 are stage register 3, the PACKED
			 * ENVIRONMENT COLOUR (ABI 1.35).  Any 32-bit value is
			 * legal: it is four clamped bytes that only reach the
			 * combiner, it names no memory and selects no routine,
			 * so there is nothing here to constrain.  Before 1.35
			 * this driver sent a hardcoded zero and the validator
			 * required it; the requirement is what is being lifted,
			 * not a safety property.
			 */
			if (wc_cmd_word(cmd, off + 5) != WC_CG_LOAD_TEX_STAGE(0, 0xf) ||
			    wc_cmd_word(cmd, off + 10) != WC_CG_LOAD_TEX_STAGE(1, 0xf))
				return -EINVAL;
			/*
			 * ABI 1.24.  Unit 1's triple comes from the same vendor
			 * matrix with its two 4-bit source selectors carrying 1
			 * instead of 0, so it reads its own texture; the operand
			 * words carry no unit term.  Without unit 1 the three
			 * words stay zero, which is the teardown the vendor
			 * writes for an unbound unit.
			 */
			if (unit1) {
				if (!wc_tex_env_words_valid_unit(
					    wc_cmd_word(cmd, off + 11),
					    wc_cmd_word(cmd, off + 12),
					    wc_cmd_word(cmd, off + 13), 1) &&
				    !(READ_ONCE(param_texenv_combine) &&
				      wc_tex_combine_words_valid(
					    wc_cmd_word(cmd, off + 11),
					    wc_cmd_word(cmd, off + 12),
					    wc_cmd_word(cmd, off + 13), 2)))
					return -EINVAL;
			} else if (wc_cmd_word(cmd, off + 11) != 0x00000000 ||
				   wc_cmd_word(cmd, off + 12) != 0x00000000 ||
				   wc_cmd_word(cmd, off + 13) != 0x00000000) {
				return -EINVAL;
			}
			/*
			 * off+18 is the 0x62 unit's register 1, `configuration`
			 * in ICDTextureLoad: the ONLY place the sampler learns
			 * the texture's extents.  Zero declares a 1x1 texture,
			 * which samples texel (0,0) for every fragment -- the
			 * long-standing "texcoord never reaches the unit" bug.
			 *   border<<31 | log2(d)<<8 | log2(h)<<4 | log2(w)
			 *              | format | wrap fields at 16/19/22/25
			 * Composed identically by C3RestoreMap@0002699f [8],
			 * C3FillTextureFrame@00026220, and the DRI's
			 * __TCImageCreateTextureMemory@001479f7..00147a20.
			 * The non-wrap fields must be the exact live allocation
			 * extents.  2D/cube expose S/T; native 3D also exposes R.
			 * All four vendor wrap selectors are valid, including border.
			 */
			/* ABI 1.92: and the format bits are the map's own
			 * textureMemoryFormat, the same for every level and
			 * face (checked as the addresses were resolved). */
			configuration = wc_cmd_word(cmd, off + 18);
			if (texture_vertex_mode == WC_TC_VERTEX_MODE_TARGET_3D) {
				if ((configuration & ~WC_CG_TEX_CONFIG_WRAP_3D_MASK) !=
				    wc3d_tex_configuration_format(tex_width,
								  tex_height,
								  tex_depth,
								  tex_format))
					return -EINVAL;
			} else if ((configuration & ~WC_CG_TEX_CONFIG_WRAP_2D_MASK) !=
				   wc3d_tex_configuration_format(tex_width,
								 tex_height, 1,
								 tex_format)) {
				return -EINVAL;
			}

			/*
			 * Two units append a second sampler group -- nine words
			 * and unit 1's addresses -- after unit 0's addresses, so
			 * the shared tail moves from 24 + unit 0's count to there
			 * (35 when both are single-level).
			 */
			tail = unit1 ? unit1_off + 9 + addr_words1 : 24 + addr_words;
			/*
			 * The sampler group's route word.  One unit broadcasts to
			 * both Cougars; two units route each unit's six registers
			 * and its level-0 address to the Cougar with the same
			 * index, because C3TexSetMasks takes allocMask = 1 << unit
			 * on the multitexture arm and __CGLoadTextureFrames sends
			 * unit 0's register 0 behind 0x5c000001 and unit 1's behind
			 * 0x5c000002.
			 */
			if (wc_cmd_word(cmd, off + 15) !=
				    (unit1 ? WC_CG_LOAD_ROUTING_COUGAR(0) : WC_CG_SET_PIPELINE_LOAD_ROUTING(3)) ||
			    wc_cmd_word(cmd, off + 16) != WC_CG_TEX_SAMPLER_GROUP ||
			    !wc_tex_lod_clamp_valid(wc_cmd_word(cmd, off + 19)) ||
			    wc_cmd_word(cmd, off + 20) != 0x00000000 ||
			    wc_cmd_word(cmd, off + 21) != 0x00000000 ||
			    (map_count == 6 && addr_header != WC_CG_TEX_CUBE_ADDR_HEADER) ||
			    wc_cmd_word(cmd, off + tail) != WC_CG_LOAD_ROUTING_ALL ||
			    wc_cmd_word(cmd, off + tail + 1) != WC_CG_LOAD(0x61, CG_GCR))
				return -EINVAL;
			if (unit1) {
				const u32 g = off + unit1_off;
				const u32 mode1 = wc_cmd_word(cmd, g + 2);
				u32 w1 = 0, h1 = 0, f1 = 0, cfg1;

				/*
				 * Unit 1's group: route, sampler group,
				 * dwTargetModeWord (2D; filters [11:8] and the
				 * top level [7:4] free, as unit 0's, the top
				 * level matching its addresses), configuration,
				 * LOD clamp, colour key and misc zero, border,
				 * the address header, one address per level.
				 */
				if (wc_cmd_word(cmd, g) != WC_CG_LOAD_ROUTING_COUGAR(1) ||
				    wc_cmd_word(cmd, g + 1) != WC_CG_TEX_SAMPLER_GROUP ||
				    (mode1 & ~(WC_CG_TEX_FILTER_LAST_MASK | WC_TEX_MODE_LOD_BIAS_MASK)) !=
					    WC_CG_TEX_TARGET_2D ||
				    ((mode1 >> 4) & 0xfu) != addr_words1 - 1u ||
				    !wc_tex_lod_clamp_valid(wc_cmd_word(cmd, g + 4)) ||
				    wc_cmd_word(cmd, g + 5) != 0x00000000 ||
				    wc_cmd_word(cmd, g + 6) != 0x00000000)
					return -EINVAL;
				maps_valid = true;
				mutex_lock(&wc->dma_mutex);
				for (i = 0; i < addr_words1; i++) {
					const struct wc_tex_alloc *al =
						wc_tex_find_sampled(wc, file,
							wc_cmd_word(cmd, g + 9 + i));

					if (!al ||
					    al->target != DRM_WILDCAT_TEX_TARGET_2D ||
					    al->depth != 1 ||
					    (i && (!wc3d_tex_format_compatible(al->format, f1) ||
						   al->width != wc_mip_extent(w1, i) ||
						   al->height != wc_mip_extent(h1, i)))) {
						maps_valid = false;
						break;
					}
					if (!i) {
						w1 = al->width;
						h1 = al->height;
						f1 = al->format;
					}
				}
				wc_dma_unlock(wc);
				cfg1 = wc_cmd_word(cmd, g + 3);
				if (!maps_valid || !w1 || !h1 ||
				    (cfg1 & ~WC_CG_TEX_CONFIG_WRAP_2D_MASK) !=
					    wc3d_tex_configuration_format(w1, h1, 1,
									  f1))
					return -EINVAL;
				texture_units = 2;
			} else {
				texture_units = 1;
			}
			geometry_mode = wc_cmd_word(cmd, off + tail + 2);
		} else if (n == 20) {
			geometry_mode = wc_cmd_word(cmd, off + 16);
		} else {
			if (wc_cmd_word(cmd, off + 5) != WC_CG_LOAD(0x61, CG_GCR))
				return -EINVAL;
			geometry_mode = wc_cmd_word(cmd, off + 6);
		}
		/*
		 * Scissor (bit 0x00100000) is variable here as well: the
		 * geometry mode is ONE hardware register and both this block
		 * and STATE_FRAGMENT write it, so the emitter has to compose
		 * the same value in both or the second write would undo the
		 * first.  The rectangle itself is validated where it is
		 * carried, in the STATE_FRAGMENT triple; a submission that
		 * reached this block always ends up sending that frame too
		 * (wildcat_cs_begin emits the fragment block unconditionally
		 * after the texture one).  The bit on its own cannot escape
		 * the target anyway -- a scissor only ever restricts
		 * rasterisation.
		 */
		/* ABI 1.52: bit 0x40000 is separate specular's Cougar half
		 * (__C3ValidateSystem, textured only).  ABI 1.75: bit 0 is
		 * GL_FLAT (WC_CG_GEOMETRY_MODE_FLAT), free in either form. */
		if ((geometry_mode & ~WC_CG_GEOMETRY_FRAGMENT_MASK) !=
		    (texture ? (WC_CG_GEOMETRY_MODE_BASE | WC_CG_GEOMETRY_MODE_TEXTURING) : WC_CG_GEOMETRY_MODE_BASE) ||
		    ((geometry_mode & WC_CG_GEOMETRY_MODE_SEPARATE_SPECULAR) && !texture))
			return -EINVAL;
		validation->sepspec_geometry = !!(geometry_mode & WC_CG_GEOMETRY_MODE_SEPARATE_SPECULAR);
		validation->texture_bound = texture;
		validation->texture_vertex_mode = texture ? texture_vertex_mode : 0;
		validation->texture_units = texture ? texture_units : 0;
		validation->texcoord_seen = false;
		validation->texgen = false;	/* ABI 1.50: per texture block */
		/*
		 * Do not clear msaa_state_seen here.  The CLOSED RHEL3 producer order
		 * is rasterization/MSCTRL, then texturing, then fragment state; a
		 * texture transition after MSCTRL is therefore part of the same valid
		 * state block.  STATE_TRANSFORM above marks the actual next-block
		 * boundary and already clears the multisample/output witnesses there.
		 */
		break;
	case DRM_WILDCAT_CMD_STATE_TEXCOORD:
		/*
		 * ABI 1.24.  The four register blocks __TC3ValidateTexturing emits
		 * unconditionally once unit 1 is enabled -- `local_30 = 0x80000000`
		 * makes both units' matrix and texgen gates fall through.  A
		 * single-unit stream does not send this: the hardware bisect
		 * proved it is not required under dwTexCoordFunction 0xa0, and 0xa6
		 * is a different selector no bisect covers.
		 *
		 * Only the identity matrix and 0xa8 ("no generation function on
		 * this coordinate, take it from the vertex") are accepted in
		 * the two-unit form.
		 *
		 * ABI 1.50: a 22-word ONE-UNIT form -- the unit-0 matrix and
		 * function-code blocks __TC3ValidateTexturing emits when its
		 * changed-mask gates open (& 0x80300 / & 0x1f300).  The codes
		 * are per-coordinate: S,T from {0xa8, 0xab sphere, 0xac
		 * normal, 0xad reflection}, R from {0xa8, 0xac, 0xad} (GL
		 * refuses sphere on R), Q 0xa8 (GL refuses generating it in
		 * these modes).  All-0xa8 with the identity matrix is the
		 * off-transition restore.
		 */
		/*
		 * ABI 1.80 (FEATURE_LINEAR_TEXGEN) widens the one-unit form to
		 * the rest of __TC3ValidateTexturing's unit-0 blocks, in its
		 * order: the texture matrix with any values (registers 94..109,
		 * row-major), then -- when a coordinate is GL_OBJECT_LINEAR,
		 * code 0xa9 -- the plane block {0x10839000 | n, n floats} with
		 * n = 4 * (highest linear coordinate + 1), rows S, T, R, Q
		 * (registers 114..129), then the codes.  0xa9 is accepted on
		 * any coordinate, Q included (GL allows linear generation
		 * there).  GL_EYE_LINEAR (0xaa) stays refused: an eye plane
		 * is an object plane once the modelview is folded in, which
		 * the client does.  A non-identity matrix is live state like
		 * a code: the vendor's vertex-state mask takes the complex
		 * class for either ((ef & 0x80600) / (ef & 0x1f000)), so the
		 * primitive arm holds it to the texgen contract.
		 */
		if ((n == 22 || n == 27 || n == 31 || n == 35 || n == 39) &&
		    validation->texture_bound &&
		    validation->texture_units == 1) {
			const u32 planes = n == 22 ? 0u : n - 23u;
			const u32 codes = 18u + (planes ? planes + 1u : 0u);
			u32 linear_end = 0;
			bool live = false;

			if (wc_cmd_word(cmd, off) != WC_TC_LOAD_TEXTURE_MATRIX)
				return -EINVAL;
			for (i = 1; i < 17; i++)
				if (wc_cmd_word(cmd, off + i) !=
				    (((i - 1) % 5) ? 0u : WC_F32_ONE))
					live = true;
			if (planes &&
			    wc_cmd_word(cmd, off + 17) !=
			    WC_TC_LOAD_TEXGEN_PLANES(planes))
				return -EINVAL;
			if (wc_cmd_word(cmd, off + codes - 1) !=
			    WC_TC_LOAD_TEXGEN_FUNCTIONS)
				return -EINVAL;
			for (i = 0; i < 4; i++) {
				u32 w = wc_cmd_word(cmd, off + codes + i);

				if (w == WC_TC_TEXGEN_OFF)
					continue;
				live = true;
				if (w == WC_TC_TEXGEN_OBJECT_LINEAR) {
					linear_end = i + 1;
					continue;
				}
				if (i == 3)
					return -EINVAL;
				if (w != WC_TC_TEXGEN_NORMAL_MAP &&
				    w != WC_TC_TEXGEN_REFLECTION_MAP &&
				    !(w == WC_TC_TEXGEN_SPHERE_MAP && i < 2))
					return -EINVAL;
			}
			if (planes != 4u * linear_end)
				return -EINVAL;
			validation->texgen = live;
			break;
		}
		/*
		 * The two-unit form.  ABI 1.91: generation on either unit.
		 * __TC3ValidateTexturing emits each unit's blocks in the order
		 * the one-unit form above takes them -- matrix, the plane block
		 * when a coordinate is GL_OBJECT_LINEAR, the codes -- unit 0's
		 * (registers 94..129) and then unit 1's (130..165), and register
		 * 51 stays 0xa6 whatever is generated.  The matrices stay the
		 * identity (the client folds a two-unit texture matrix into the
		 * coordinates); the codes and planes follow the one-unit rules.
		 * Nothing generated and no planes is the 44-word ABI 1.24 block.
		 */
		if (n < 44 || !validation->texture_bound ||
		    validation->texture_units != 2)
			return -EINVAL;
		{
			static const u32 hdr_matrix[2] = {
				WC_TC_LOAD_TEXTURE_MATRIX,
				WC_TC_LOAD_TEXTURE_MATRIX_UNIT1
			};
			static const u32 hdr_planes[2] = {
				WC_TC_LOAD_TEXGEN_PLANES(0),
				WC_TC_LOAD_TEXGEN_PLANES_UNIT1(0)
			};
			static const u32 hdr_codes[2] = {
				WC_TC_LOAD_TEXGEN_FUNCTIONS,
				WC_TC_LOAD_TEXGEN_FUNCTIONS_UNIT1
			};
			u32 at = off, unit;
			bool live = false;

			for (unit = 0; unit < 2; unit++) {
				u32 linear_end = 0, planes = 0, k, w;

				if (at + 22 > off + n ||
				    wc_cmd_word(cmd, at) != hdr_matrix[unit])
					return -EINVAL;
				for (k = 1; k < 17; k++)
					if (wc_cmd_word(cmd, at + k) !=
					    (((k - 1) % 5) ? 0u : WC_F32_ONE))
						return -EINVAL;
				at += 17;
				w = wc_cmd_word(cmd, at);
				if ((w & ~0xffu) == hdr_planes[unit]) {
					planes = w & 0xffu;
					if (planes != 4 && planes != 8 &&
					    planes != 12 && planes != 16)
						return -EINVAL;
					at += 1 + planes;
				}
				if (at + 5 > off + n ||
				    wc_cmd_word(cmd, at) != hdr_codes[unit])
					return -EINVAL;
				for (k = 0; k < 4; k++) {
					w = wc_cmd_word(cmd, at + 1 + k);
					if (w == WC_TC_TEXGEN_OFF)
						continue;
					live = true;
					if (w == WC_TC_TEXGEN_OBJECT_LINEAR) {
						linear_end = k + 1;
						continue;
					}
					if (k == 3)
						return -EINVAL;
					if (w != WC_TC_TEXGEN_NORMAL_MAP &&
					    w != WC_TC_TEXGEN_REFLECTION_MAP &&
					    !(w == WC_TC_TEXGEN_SPHERE_MAP && k < 2))
						return -EINVAL;
				}
				if (planes != 4u * linear_end)
					return -EINVAL;
				at += 5;
			}
			if (at != off + n)
				return -EINVAL;
			validation->texgen = live;
		}
		validation->texcoord_seen = true;
		break;
	case DRM_WILDCAT_CMD_STATE_DEPTH:
		/*
		 * Exact RHEL3 __CGValidateSystem /
		 * __CGValidateFragmentRegisters depth-only transition:
		 *
		 *   PassThrough open + both-Cougar route
		 *   0x63000080: bit 31 depth write, bits 18:16 function
		 *   0x61000001: Solaris live geometry mode, optionally
		 *               with bit 25 depth test enabled
		 *   PassThrough close
		 *
		 * Alpha reference/function, depth-visibility reset bits and
		 * every other geometry-mode bit remain unavailable to clients.
		 */
		if (n != 12 ||
		    hdr != WC_CG_PACKET_HEADER(8) ||
		    wc_cmd_word(cmd, off + 1) != WC_CG_ENVELOPE_OPEN_TOKEN ||
		    wc_cmd_word(cmd, off + 2) != WC_CG_ENVELOPE_OPEN ||
		    wc_cmd_word(cmd, off + 3) != WC_CG_WAIT ||
		    wc_cmd_word(cmd, off + 4) != wc_cmd_route_word(validation) ||
		    wc_cmd_word(cmd, off + 5) != WC_CG_LOAD(0x63, CG_ADTSTCTRL) ||
		    (wc_cmd_word(cmd, off + 6) & ~WC_CG_ADTST_DEPTH_MASK) ||
		    wc_cmd_word(cmd, off + 7) != WC_CG_LOAD(0x61, CG_GCR) ||
		    (wc_cmd_word(cmd, off + 8) & ~(WC_CG_GEOMETRY_MODE_DEPTH_TEST | WC_CG_GEOMETRY_MODE_SEPARATE_SPECULAR)) !=
		    (validation->texture_bound ? (WC_CG_GEOMETRY_MODE_BASE | WC_CG_GEOMETRY_MODE_TEXTURING) : WC_CG_GEOMETRY_MODE_BASE) ||
		    ((wc_cmd_word(cmd, off + 8) & WC_CG_GEOMETRY_MODE_SEPARATE_SPECULAR) &&
		     !validation->texture_bound) ||
		    wc_cmd_word(cmd, off + 9) != WC_CG_PACKET_HEADER(2) ||
		    wc_cmd_word(cmd, off + 10) != WC_CG_ENVELOPE_CLOSE ||
		    wc_cmd_word(cmd, off + 11) != WC_CG_ENVELOPE_CLOSE_TOKEN)
			return -EINVAL;
		alpha_depth = wc_cmd_word(cmd, off + 6);
		geometry_mode = wc_cmd_word(cmd, off + 8);
		depth_test = geometry_mode & WC_CG_GEOMETRY_MODE_DEPTH_TEST;
		depth_func = (alpha_depth >> 16) & 7;
		if (!depth_test && depth_func)
			return -EINVAL;
		depth_output = depth_test && depth_func != 0 &&
			       ((alpha_depth & WC_CG_ADTST_DEPTH_WRITE) || depth_func != 7);
		wc_cmd_require_vertex_mode(validation,
			WC_TC_VERTEX_MODE_BASE | (depth_output ? WC_TC_VERTEX_MODE_DEPTH_OUTPUT : 0) |
			validation->texture_vertex_mode |
			wc_cmd_unit1_mode_bit(validation));
		break;
	case DRM_WILDCAT_CMD_STATE_FRAGMENT:
		/*
		 * ABI 1.6's combined __CGValidateFragmentRegisters transition.
		 * It extends the proved depth frame with alpha bits[10:0] and,
		 * when enabled, one 0x63000400 blend-control pair.  No blend
		 * colour, logic operation or other fragment register is exposed.
		 *
		 * ABI 1.12 adds the optional scissor triple -- 0x63000018 plus
		 * bank-0x63 registers 3 and 4 -- in its historical ABI position,
		 * after the blend pair and before the geometry mode
		 * (__CGValidateFragmentRegisters@00100fb3;
		 * docs/10-fragment-pipeline.md section 10.11).  The payload
		 * count is 8 + 2*blend + 3*scissor, so the four legacy frame
		 * sizes are distinguishable by n alone.
		 *
		 * ABI 1.20 follows the freshly proved vendor producer order: scissor
		 * first, then alpha/depth, blend, an exact 0x63008000 RGBA byte mask,
		 * and a 0x64000200 framebuffer mode before geometry.  The client may
		 * supply only bit 31 of the latter.  Once the whole typed frame is
		 * validated, this copied command word is replaced with the kernel-owned
		 * target mode plus that alpha/no-alpha bit.
		 */
		/*
		 * ABI 1.29 parses this frame by its REGISTER WORDS rather than by
		 * its length.  Every earlier revision keyed the optional pieces
		 * off n, which worked only while the sizes stayed distinct -- and
		 * the blend colour pair breaks that outright: base+blend+colour
		 * is 16 words, which was destination-alpha's size, and
		 * base+blend+colour+scissor is 19, which was destination-alpha
		 * plus scissor.  Reading the register the client actually wrote
		 * is not a weaker check either: the header word count, the
		 * geometry mode's feature bits and the exact frame length are all
		 * still cross-checked against what was found, below.
		 *
		 * The order is the vendor's, __CGValidateFragmentRegisters:
		 * scissor (destination-alpha form only), alpha/depth 0x63000080,
		 * ABI 1.34's stencil control 0x63000100 + write mask 0x63000200
		 * (001013b7, 0010141e), blend 0x63000400 (00101569), blend
		 * colour 0x63000800 (001016be), ABI 1.34's logic op 0x63004000
		 * (00101786), scissor (legacy position), write mask 0x63008000
		 * (00101831) plus the framebuffer mode.
		 *
		 * Every one of those but the legacy scissor slot is in ascending
		 * register order, which is not a coincidence: the vendor's arms
		 * run in register order and the legacy slot is the ABI-1.12
		 * position that ABI 1.20 moved to the front of the frame.
		 */
		if (n < 12 ||
		    wc_cmd_word(cmd, off + 1) != WC_CG_ENVELOPE_OPEN_TOKEN ||
		    wc_cmd_word(cmd, off + 2) != WC_CG_ENVELOPE_OPEN ||
		    wc_cmd_word(cmd, off + 3) != WC_CG_WAIT ||
		    wc_cmd_word(cmd, off + 4) != wc_cmd_route_word(validation))
			return -EINVAL;
		i = 5;
		/*
		 * ABI 1.31 fog, FIRST in the vendor's producer order: the
		 * 0x1000 dirty branch (fog colour) and then the 0x3e000 branch
		 * (the ramp) both run before the 0x600000 scissor branch and the
		 * 0x3c7 alpha/depth branch in
		 * __CGValidateFragmentRegisters@00100c52.
		 *
		 * The colour is any packed RGB with a zero alpha byte, or the
		 * colour-index form with bit 31 set; there is nothing to
		 * range-check in either.  The RAMP is checked against its proved
		 * invariant instead of waved through: a 10-bit level and a high
		 * half that is exactly the delta to the next entry
		 * (docs/09-geometry-engine.md section 9.15).  Garbage here would
		 * be interpolated straight into every fragment.
		 */
		if (i + 2 <= n && wc_cmd_word(cmd, off + i) == WC_CG_LOAD(0x63, CG_FOGCTRL)) {
			fog = true;
			i += 2;
		}
		if (i + 33 <= n && wc_cmd_word(cmd, off + i) == WC_CG_OPCODE(WC_CG_OP_LOAD_FOG_TABLE)) {
			u32 k;

			/* The ramp only means anything with fog armed, and the
			 * vendor never emits one without the colour. */
			if (!fog)
				return -EINVAL;
			for (k = 0; k < 32; k++) {
				u32 w = wc_cmd_word(cmd, off + i + 1 + k);

				if ((w & 0xffff) > 0x3ff)
					return -EINVAL;
				if (k < 31 &&
				    (w >> 16) != (((w & 0xffff) -
					(wc_cmd_word(cmd, off + i + 2 + k) &
					 0xffff)) & 0xffff))
					return -EINVAL;
			}
			fog_ramp = true;
			i += 33;
		}
		/*
		 * A leading scissor triple is the ABI 1.20 destination-alpha
		 * producer order and appears in no other form, so it is what
		 * tells the two scissor positions apart.
		 */
		scissor_leading = i + 3 <= n &&
				  wc_cmd_word(cmd, off + i) == WC_CG_LOAD_RANGE(0x63, CG_SCISSORLOW, CG_SCISSORHIGH);
		if (scissor_leading) {
			u32 lo = wc_cmd_word(cmd, off + i + 1);
			u32 hi = wc_cmd_word(cmd, off + i + 2);

			if (!wc_scissor_words_valid(target, lo, hi))
				return -EINVAL;
			scissor = true;
			i += 3;
		}
		if (i + 2 > n || wc_cmd_word(cmd, off + i) != WC_CG_LOAD(0x63, CG_ADTSTCTRL))
			return -EINVAL;
		alpha_depth = wc_cmd_word(cmd, off + i + 1);
		if (alpha_depth & ~WC_CG_ADTST_VALID_MASK)
			return -EINVAL;
		i += 2;
		/*
		 * ABI 1.34 stencil, in the vendor's own position: the 0x05800000
		 * arm runs between the alpha/depth arm and the blend arm, which
		 * is also ascending register order.  Both registers travel
		 * together -- CG_STENCTRL selects the test and the operations,
		 * CG_STEN the write-enable mask -- because a control word with no
		 * mask would leave the planes protected by whatever the last
		 * clear set, and a mask with no control word would run the
		 * previous frame's comparison.
		 */
		if (i + 4 <= n &&
		    wc_cmd_word(cmd, off + i) == WC_CG_LOAD(0x63, CG_STENCTRL)) {
			stencil_control = wc_cmd_word(cmd, off + i + 1);
			if (!wc_stencil_control_valid(stencil_control) ||
			    wc_cmd_word(cmd, off + i + 2) !=
				    WC_CG_LOAD(0x63, CG_STEN))
				return -EINVAL;
			/*
			 * A DRAW may set only the write-enable mask, bits 15:8.
			 * Bits 7:0 are the clear/fill VALUE and belong to the
			 * clear producer alone (CGClear@00011d6a); letting a
			 * draw write them would leave a value latched for the
			 * next clear that omitted one.  The vendor's fragment
			 * arm sets nothing else either.
			 */
			if (wc_cmd_word(cmd, off + i + 3) & ~WC_CG_STENCIL_WRITE_MASK)
				return -EINVAL;
			stencil = true;
			i += 4;
		}
		if (i + 2 <= n && wc_cmd_word(cmd, off + i) == WC_CG_LOAD(0x63, CG_BLNDCTRL)) {
			blend = true;
			blend_control = wc_cmd_word(cmd, off + i + 1);
			if (!wc_blend_control_valid(blend_control,
						    &needs_blend_color))
				return -EINVAL;
			i += 2;
		}
		if (i + 2 <= n && wc_cmd_word(cmd, off + i) == WC_CG_LOAD(0x63, CG_BLNDCNSTCLR)) {
			/*
			 * Any 32-bit value is a legal packed RGBA8 blend colour,
			 * so there is nothing to range-check here.  What IS
			 * checked is that it is present exactly when a factor
			 * selector reads it: an unused blend colour would be
			 * harmless but is not something the producer emits, and
			 * a missing one would leave the hardware blending
			 * against whatever the register held last.
			 */
			blend_color_present = true;
			i += 2;
		}
		if (needs_blend_color != blend_color_present)
			return -EINVAL;
		/*
		 * ABI 1.34 logic op.  0x20be follows the blend colour's 0x20bb,
		 * matching both the vendor's code order and ascending register
		 * order, and sits before the out-of-order legacy scissor slot.
		 *
		 * The word must be one ROP code duplicated into bits 19:16 and
		 * 23:20 -- that is all the producer ever writes, and the low byte
		 * it preserves belongs to the clear path's "packed colour" flag
		 * (see DRM_WILDCAT_FEATURE_LOGICOP).  All 16 codes are legal;
		 * COPY (3) in both fields is the disabled value, which is why a
		 * frame turning logic op off is indistinguishable from one that
		 * never had it -- and correctly so, since they render alike.
		 */
		if (i + 2 <= n &&
		    wc_cmd_word(cmd, off + i) == WC_CG_LOAD(0x63, CG_DLCTRL)) {
			u32 code;

			logicop_control = wc_cmd_word(cmd, off + i + 1);
			if (logicop_control & ~WC_CG_DLCTRL_ROP_MASK)
				return -EINVAL;
			code = (logicop_control >> 16) & 0xf;
			if (logicop_control != (code << 16 | code << 20))
				return -EINVAL;
			logicop_present = true;
			i += 2;
		}
		/*
		 * Logic op and blending are mutually exclusive.  The vendor's
		 * blend arm is `if (!blend || logicop) geometry &= 0xf3ffffff`,
		 * so it emits no blend word at all while logic op is on, and GL
		 * requires the same precedence.  A frame carrying both is a
		 * combination no producer makes and whose hardware behaviour is
		 * therefore unproved: refuse it rather than let the engine pick.
		 */
		if (blend && logicop_present && logicop_control != WC_ROP_COPY)
			return -EINVAL;
		if (!scissor_leading && i + 3 <= n &&
		    wc_cmd_word(cmd, off + i) == WC_CG_LOAD_RANGE(0x63, CG_SCISSORLOW, CG_SCISSORHIGH)) {
			u32 lo = wc_cmd_word(cmd, off + i + 1);
			u32 hi = wc_cmd_word(cmd, off + i + 2);

			/*
			 * Both words are INCLUSIVE device-space corners with y
			 * in the high half.  An inverted rectangle, or one
			 * reaching past the bound target, would arm the
			 * hardware with a region the target does not cover.
			 */
			if (!wc_scissor_words_valid(target, lo, hi))
				return -EINVAL;
			scissor = true;
			i += 3;
		}
		if (i + 4 <= n && wc_cmd_word(cmd, off + i) == WC_CG_LOAD(0x63, CG_IMGWRTMASK)) {
			destination_alpha = true;
			if (!READ_ONCE(param_alpha_buffer))
				return -EINVAL;
			color_write_mask = wc_cmd_word(cmd, off + i + 1);
			if (!wc_rgba_byte_mask_valid(color_write_mask) ||
			    wc_cmd_word(cmd, off + i + 2) != WC_CG_LOAD(0x64, CG_PLSCTRL))
				return -EINVAL;
			framebuffer_mode = wc_cmd_word(cmd, off + i + 3);
			if (framebuffer_mode != 0 &&
			    framebuffer_mode != WC3D_FRAMEBUFFER_MODE_NO_ALPHA)
				return -EINVAL;
			alpha_buffer = framebuffer_mode == 0;
			if (!alpha_buffer &&
			    (color_write_mask & WC_RGBA8_A_MASK) != WC_RGBA8_A_MASK)
				return -EINVAL;
			wc_cmd_set_word(cmd, off + i + 3,
				(target->color_mode &
				 ~WC3D_FRAMEBUFFER_MODE_NO_ALPHA) |
				 framebuffer_mode);
			i += 4;
		}
		/*
		 * Close the frame EXACTLY.  This is what replaces the old length
		 * whitelist: the tail must start here, the header's payload count
		 * must equal the pieces that were found, and there must be no
		 * word left over.  A frame carrying an optional register the
		 * parser skipped, or one word of padding, fails here.
		 */
		if (i + 5 != n ||
		    hdr != WC_CG_PACKET_HEADER(8) + (blend ? 2u : 0u) +
			   (blend_color_present ? 2u : 0u) +
			   (scissor ? 3u : 0u) +
			   (destination_alpha ? 4u : 0u) +
			   (fog ? 2u : 0u) + (fog_ramp ? 33u : 0u) +
			   (stencil ? 4u : 0u) +
			   (logicop_present ? 2u : 0u) ||
		    (scissor_leading && !destination_alpha) ||
		    wc_cmd_word(cmd, off + i) != WC_CG_LOAD(0x61, CG_GCR) ||
		    wc_cmd_word(cmd, off + i + 2) != WC_CG_PACKET_HEADER(2) ||
		    wc_cmd_word(cmd, off + i + 3) != WC_CG_ENVELOPE_CLOSE ||
		    wc_cmd_word(cmd, off + i + 4) != WC_CG_ENVELOPE_CLOSE_TOKEN)
			return -EINVAL;
		geometry_mode = wc_cmd_word(cmd, off + i + 1);
		/*
		 * ABI 1.34 opens bit 24 (0x01000000), the stencil-test enable.
		 * Bit 28, GL_DITHER, stays CLOSED: its vendor producer is dead
		 * code (bClearRequestFlag4 has one writer, a store of 0), so the
		 * bit is unproven and a client must not be able to set it.
		 * ABI 1.75 opens bit 0, GL_FLAT (WC_CG_GEOMETRY_MODE_FLAT).
		 */
		if ((geometry_mode & ~WC_CG_GEOMETRY_FRAGMENT_STENCIL_FOG_MASK) !=
		    (validation->texture_bound ? (WC_CG_GEOMETRY_MODE_BASE | WC_CG_GEOMETRY_MODE_TEXTURING) : WC_CG_GEOMETRY_MODE_BASE) ||
		    ((geometry_mode & WC_CG_GEOMETRY_MODE_SEPARATE_SPECULAR) &&
		     !validation->texture_bound) ||
		    (geometry_mode & WC_CG_GEOMETRY_MODE_BLEND) !=
		    (blend ? WC_CG_GEOMETRY_MODE_BLEND : 0) ||
		    (geometry_mode & WC_CG_GEOMETRY_MODE_SCISSOR) !=
		    (scissor ? WC_CG_GEOMETRY_MODE_SCISSOR : 0) ||
		    /*
		     * The enable and the registers must agree in both
		     * directions: the bit without them runs the previous frame's
		     * comparison against the previous frame's mask, and them
		     * without the bit is dead words.
		     */
		    (geometry_mode & WC_CG_GEOMETRY_MODE_STENCIL) !=
		    (stencil ? WC_CG_GEOMETRY_MODE_STENCIL : 0) ||
		    /*
		     * ABI 1.31: bit 19 is the fog enable, and it must agree with
		     * the registers actually present in this frame.  Fog without
		     * a colour would blend towards whatever the register held
		     * last; a colour without the bit would be dead state.
		     */
		    (geometry_mode & WC_CG_GEOMETRY_MODE_FOG) != (fog ? WC_CG_GEOMETRY_MODE_FOG : 0) ||
		    /*
		     * ABI 1.37 closed textured fog for the pre-lit single-unit 2D
		     * state; ABI 1.41 adds the 3D and cube targets.  The vendor's
		     * fog arms in __TC3ValidateFunctions@00139acc are
		     * target-independent for one unit: the target only sets the
		     * vertex-mode field (0x60000/0x70000/0x30000) exactly as it
		     * does unfogged, the exec ids and packed selector already carry
		     * the "texture or fog" bit, and the output function is 0xbf
		     * (pinned below).  ABI 1.53 opens TWO units: the vendor's
		     * target rewrite to 0x70000 was measured to change nothing
		     * (tests/wc3dfog twounit -- 0x60000|0x20 and 0x70000|0x20
		     * draw identically), and what a fogged two-unit draw needs
		     * is register 50 = 0x88, required at the primitive.
		     */
		    (fog && validation->texture_bound &&
		     ((validation->texture_units != 1u &&
		       validation->texture_units != 2u) ||
		      (validation->texture_vertex_mode != WC_TC_VERTEX_MODE_TARGET_2D &&
		       validation->texture_vertex_mode != WC_TC_VERTEX_MODE_TARGET_3D &&
		       validation->texture_vertex_mode != WC_TC_VERTEX_MODE_TARGET_CUBE))))
			return -EINVAL;
		if (validation->msaa_visual && stencil)
			return -EOPNOTSUPP;
		validation->fog = fog;

		depth_test = geometry_mode & WC_CG_GEOMETRY_MODE_DEPTH_TEST;
		if (validation->color_only && (depth_test || stencil))
			return -EACCES;
		alpha_test = geometry_mode & WC_CG_GEOMETRY_MODE_ALPHA_TEST;
		depth_func = (alpha_depth >> 16) & 7;
		alpha_func = (alpha_depth >> 8) & 7;
		if ((!depth_test && depth_func) ||
		    (!alpha_test && (alpha_depth & WC_CG_ADTST_ALPHA_MASK)) ||
		    (alpha_test && alpha_func == 7))
			return -EINVAL;

		depth_output = depth_test && depth_func != 0 &&
			       ((alpha_depth & WC_CG_ADTST_DEPTH_WRITE) || depth_func != 7);
		base_alpha_output = blend || (alpha_test && alpha_func != 0) ||
			(destination_alpha && alpha_buffer &&
			 (color_write_mask & WC_RGBA8_A_MASK));
		validation->fragment_state_seen = true;
		validation->fragment_base_alpha_output = base_alpha_output;
		/*
		 * __C3ValidateSystem emits the multisample frame before fragment
		 * state.  Use that exact producer order to couple A2C to RGBA
		 * output; alpha-to-one alone replaces alpha and does not consume it.
		 */
		alpha_output = base_alpha_output ||
			(validation->msaa_visual &&
			 validation->multisample_enabled &&
			 (validation->msctrl & BIT(26)));
		wc_cmd_require_vertex_mode(validation,
			WC_TC_VERTEX_MODE_BASE |
			(depth_output ? WC_TC_VERTEX_MODE_DEPTH_OUTPUT : 0) |
			(alpha_output ? WC_TC_VERTEX_MODE_ALPHA_OUTPUT : 0) |
			(fog ? WC_TC_VERTEX_MODE_FOG : 0) |
			validation->texture_vertex_mode |
			wc_cmd_unit1_mode_bit(validation));
		break;
	case DRM_WILDCAT_CMD_STATE_POLYOFFSET:
		/*
		 * ABI 1.10.  The Cougar polygon-offset registers from
		 * __C3ValidateRasterizationRegisters
		 * (docs/10-fragment-pipeline.md section 10.13), PassThrough-
		 * bracketed with routing exactly like STATE_FRAGMENT --
		 * a naked Cougar load under geometry microcode stalls the
		 * FIFO.  Register 7's raster-mode word is restricted to the
		 * armed bit alone (smooth and stipple are not exposed);
		 * registers 13/14 carry pure parameters (raw float factor,
		 * signed units).  The armed form is 13 words, the disarm
		 * form 10.  The offset's Tomcat selector records travel as
		 * ordinary STATE_RASTER / STATE_CLIPCULL entries.
		 */
		if (n != 13 && n != 10)
			return -EINVAL;
		if (hdr != (n == 13 ? WC_CG_PACKET_HEADER(9) : WC_CG_PACKET_HEADER(6)) ||
		    wc_cmd_word(cmd, off + 1) != WC_CG_ENVELOPE_OPEN_TOKEN ||
		    wc_cmd_word(cmd, off + 2) != WC_CG_ENVELOPE_OPEN ||
		    wc_cmd_word(cmd, off + 3) != WC_CG_WAIT ||
		    wc_cmd_word(cmd, off + 4) != wc_cmd_route_word(validation) ||
		    wc_cmd_word(cmd, off + 5) != WC_CG_LOAD(0x61, CG_PLYGNCTRL) ||
		    wc_cmd_word(cmd, off + n - 3) != WC_CG_PACKET_HEADER(2) ||
		    wc_cmd_word(cmd, off + n - 2) != WC_CG_ENVELOPE_CLOSE ||
		    wc_cmd_word(cmd, off + n - 1) != WC_CG_ENVELOPE_CLOSE_TOKEN)
			return -EINVAL;
		top = wc_cmd_word(cmd, off + 6);
		if (top != 0 && top != WC_CG_PLYGNCTRL_POLYGON_OFFSET)
			return -EINVAL;
		if (n == 13 && wc_cmd_word(cmd, off + 7) != WC_CG_LOAD_RANGE(0x61, CG_DEPTHFACTOR, CG_208E))
			return -EINVAL;
		break;
	case DRM_WILDCAT_CMD_STATE_POLYSTIPPLE:
		if (n > 10)
			validation->poly_stipple = true;
		/*
		 * ABI 1.33.  The polygon stipple, framed exactly like
		 * STATE_POLYOFFSET above because it is the same producer and the
		 * same register: __C3ValidateRasterizationRegisters@001032c4
		 * composes register 7 and emits {0x61000080, mode}, then
		 * {0x67000000, 32 words} when the mask is live.  43 words with a
		 * mask, 10 without.
		 *
		 * The mode word is restricted to the fields this ABI drives:
		 * the stipple field 0x400ffc00 (bit 30 enable, 5-bit X and Y
		 * index masks, both 31), polygon offset's armed bit, and the
		 * paired polygon-smooth bits 0x90000000.  These fields share the
		 * register and must survive each other's writes.  The
		 * live form must carry the stipple field and the disable form
		 * must not -- a frame that carries a mask the enable bit does
		 * not arm is dead state, and one that arms the unit with no mask
		 * would stipple through whatever the port held last.
		 *
		 * The 32 mask words are unconstrained: any pattern is a legal
		 * pattern, including the all-ones the bootstrap ships.
		 */
		if (n != 43 && n != 10)
			return -EINVAL;
		if (hdr != (n == 43 ? WC_CG_PACKET_HEADER(39) : WC_CG_PACKET_HEADER(6)) ||
		    wc_cmd_word(cmd, off + 1) != WC_CG_ENVELOPE_OPEN_TOKEN ||
		    wc_cmd_word(cmd, off + 2) != WC_CG_ENVELOPE_OPEN ||
		    wc_cmd_word(cmd, off + 3) != WC_CG_WAIT ||
		    wc_cmd_word(cmd, off + 4) != wc_cmd_route_word(validation) ||
		    wc_cmd_word(cmd, off + 5) != WC_CG_LOAD(0x61, CG_PLYGNCTRL) ||
		    wc_cmd_word(cmd, off + n - 3) != WC_CG_PACKET_HEADER(2) ||
		    wc_cmd_word(cmd, off + n - 2) != WC_CG_ENVELOPE_CLOSE ||
		    wc_cmd_word(cmd, off + n - 1) != WC_CG_ENVELOPE_CLOSE_TOKEN)
			return -EINVAL;
		top = wc_cmd_word(cmd, off + 6);
		if ((top & WC_CG_PLYGNCTRL_POLYGON_SMOOTH) != 0 &&
		    (top & WC_CG_PLYGNCTRL_POLYGON_SMOOTH) !=
		    WC_CG_PLYGNCTRL_POLYGON_SMOOTH)
			return -EINVAL;
		if ((top & ~(WC_CG_PLYGNCTRL_POLYGON_OFFSET |
			    WC_CG_PLYGNCTRL_POLYGON_SMOOTH)) !=
		    (n == 43 ? (WC_CG_PLYGNCTRL_STIPPLE_ENABLE |
				WC_CG_PLYGNCTRL_STIPPLE_XMASK(32) |
				WC_CG_PLYGNCTRL_STIPPLE_YMASK(32)) : 0u))
			return -EINVAL;
		if (n == 43 &&
		    wc_cmd_word(cmd, off + 7) !=
		    (WC_CG_OP_LOAD_POLYGON_STIPPLE << 24))
			return -EINVAL;
		break;
	case DRM_WILDCAT_CMD_STATE_CLIPPLANES:		/* ABI 1.42 */
		if (hdr != WC_TC_LOAD_CLIP_PLANES || n != 25)
			return -EINVAL;
		validation->clip_planes_seen = true;
		break;
	case DRM_WILDCAT_CMD_STATE_MULTISAMPLE: {
		u32 variable = BIT(1) | GENMASK(26, 16) | BIT(30);
		u32 msctrl;

		/* Exact RHEL3 __C3ValidateRasterizationRegisters frame.  The
		 * dither table is fixed zero for this RGBA8 ABI and the control word
		 * may vary only in the closed GL multisample state fields. */
		if (!validation->msaa_visual || n != WC3D_MSAA_STATE_WORDS ||
		    hdr != WC_CG_PACKET_HEADER(39) ||
		    wc_cmd_word(cmd, off + 1) != WC_CG_ENVELOPE_OPEN_TOKEN ||
		    wc_cmd_word(cmd, off + 2) != WC_CG_ENVELOPE_OPEN ||
		    wc_cmd_word(cmd, off + 3) != WC_CG_WAIT ||
		    wc_cmd_word(cmd, off + 4) != wc_cmd_route_word(validation) ||
		    wc_cmd_word(cmd, off + 5) != WC_CG_LOAD(0x63, CG_MSCTRL) ||
		    wc_cmd_word(cmd, off + 7) != 0x6c000000 ||
		    wc_cmd_word(cmd, off + 40) != WC_CG_PACKET_HEADER(2) ||
		    wc_cmd_word(cmd, off + 41) != WC_CG_ENVELOPE_CLOSE ||
		    wc_cmd_word(cmd, off + 42) != WC_CG_ENVELOPE_CLOSE_TOKEN)
			return -EINVAL;
		msctrl = wc_cmd_word(cmd, off + 6);
		if ((msctrl & ~variable) !=
		    wc3d_msaa_mode_disabled(validation->msaa_samples))
			return -EINVAL;
		for (i = 0; i < WC3D_MSAA_DITHER_WORDS; i++)
			if (wc_cmd_word(cmd, off + 8 + i))
				return -EINVAL;
		validation->msctrl = msctrl;
		validation->multisample_enabled = msctrl & BIT(1);
		validation->msaa_state_seen = true;
		break;
	}
	case DRM_WILDCAT_CMD_STATE_PRIM_RASTER:
		/*
		 * ABI 1.19: exactly the common-C3 point or line transition from
		 * __C3ValidateSystem/__C3ValidateRasterizationRegisters.  Lines also
		 * carry the persistent Tomcat line-mode default copied by
		 * __TCResetRequestBuffer: mask bit 6 of 0x610460ff is the isolated
		 * 0x61000040 record.  Its value is the proved DDX default zero for
		 * ordinary lines and the proved preference-1 value 0x8991 for smooth
		 * lines.  The variable Cougar words stay inside the producer's
		 * PassThrough and both-Cougar routing envelope;
		 * polygon-offset bits are deliberately excluded from this bounded
		 * primitive ABI.
		 */
		if ((n != 10 && n != 13) ||
		    hdr != (n == 10 ? WC_CG_PACKET_HEADER(6) : WC_CG_PACKET_HEADER(9)) ||
		    wc_cmd_word(cmd, off + 1) != WC_CG_ENVELOPE_OPEN_TOKEN ||
		    wc_cmd_word(cmd, off + 2) != WC_CG_ENVELOPE_OPEN ||
		    wc_cmd_word(cmd, off + 3) != WC_CG_WAIT ||
		    /*
		     * Broadcast, always.  This block precedes the STATE_TEXTURE
		     * that establishes the units, so whatever route it leaves is
		     * overwritten before any primitive runs -- and two units are
		     * triangle-list only, while this block exists only for points
		     * and lines.
		     */
		    wc_cmd_word(cmd, off + 4) != WC_CG_ROUTING_BROADCAST ||
		    wc_cmd_word(cmd, off + n - 3) != WC_CG_PACKET_HEADER(2) ||
		    wc_cmd_word(cmd, off + n - 2) != WC_CG_ENVELOPE_CLOSE ||
		    wc_cmd_word(cmd, off + n - 1) != WC_CG_ENVELOPE_CLOSE_TOKEN)
			return -EINVAL;
		if (n == 10) {
			if (wc_cmd_word(cmd, off + 5) != WC_CG_LOAD(0x61, CG_PTCTRL) ||
			    wc_cmd_word(cmd, off + 6) > 0xff)
				return -EINVAL;
			validation->point_raster_mode = wc_cmd_word(cmd, off + 6);
			validation->point_raster_seen = true;
		} else {
			u32 mode = wc_cmd_word(cmd, off + 6);

			quality = wc_cmd_word(cmd, off + 9);
			if (wc_cmd_word(cmd, off + 5) != WC_CG_LOAD_RANGE(0x61, CG_LNCTRL, CG_LNSTPAT) ||
			    wc_cmd_word(cmd, off + 7) > 0xffff ||
			    wc_cmd_word(cmd, off + 8) != WC_CG_LOAD(0x61, CG_LNSMTHFILTER) ||
			    /*
			     * Both values are the vendor's own.  Zero is the
			     * DDX default (WCPreInit@00018f23 initialises
			     * SysConfig.AALineQuality to it) and 0x8991 is what
			     * an xorg.conf AALineQuality option selects
			     * (WCRendInitializeContext@0004ef2e), so a smooth
			     * line may carry either.  An ordinary line carries
			     * zero and nothing else.
			     */
			    (quality != 0 &&
			     !((mode & WC_CG_LINE_SMOOTH) && quality == WC_CG_LINE_FILTER_AA_QUALITY)))
				return -EINVAL;
			/*
			 * line_aa_quality=1 forces the xorg.conf high-quality
			 * mode onto a smooth line whatever the client sent.  It
			 * exists to reproduce the comparison in
			 * docs/10-fragment-pipeline.md section 10.14: the two
			 * modes distribute one line's worth of coverage
			 * differently -- 0.19/0.62/0.19 against 1.00 on the
			 * centre row -- and neither takes a width.  A knob, not
			 * a policy.
			 */
			if ((mode & WC_CG_LINE_SMOOTH) &&
			    READ_ONCE(param_line_aa_quality))
				wc_cmd_set_word(cmd, off + 9, WC_CG_LINE_FILTER_AA_QUALITY);
			if (mode & WC_CG_LINE_STIPPLE_ENABLE) {
				if ((mode & WC_CG_LINE_STIPPLE) != WC_CG_LINE_STIPPLE ||
				    (mode & ~WC_CG_LINE_VALID_MASK) ||
				    ((mode >> 13) & 0xffu) > 0xfeu ||
				    ((mode & WC_CG_LINE_SMOOTH) && (mode & 0xffu)))
					return -EINVAL;
			} else if (mode > 0xffu && mode != WC_CG_LINE_SMOOTH) {
				return -EINVAL;
			}
			validation->line_raster_seen = true;
			validation->line_quality_seen = true;
		}
		break;
	case DRM_WILDCAT_CMD_PRIM_TRIANGLES:
	case DRM_WILDCAT_CMD_PRIM_POINTS:
	case DRM_WILDCAT_CMD_PRIM_LINES:		/* begin + verts + 0x61c00000 */
	case DRM_WILDCAT_CMD_PRIM_QUADS:	/* ABI 1.51: same framing, the */
	case DRM_WILDCAT_CMD_PRIM_QUAD_STRIP:	/* vendor's own begin header */
	case DRM_WILDCAT_CMD_PRIM_POLYGON:	/* per class (00233a1c) */
	case DRM_WILDCAT_CMD_PRIM_TRIANGLE_STRIP:	/* ABI 1.108, the same */
	case DRM_WILDCAT_CMD_PRIM_TRIANGLE_FAN:	/* table's entries 5, 6 */
	case DRM_WILDCAT_CMD_PRIM_LINE_STRIP:	/* ABI 1.109: entries 3 */
	case DRM_WILDCAT_CMD_PRIM_LINE_LOOP:	/* and 2 */
	case DRM_WILDCAT_CMD_PRIM_POLYGON_EDGE:	/* ABI 1.110, see below */
		/*
		 * ABI 1.110: the edge-flagged polygon is GL_POLYGON's per-attribute
		 * stream (wc_cmd_parse_polygon_edge).  Once its framing is checked
		 * it IS a polygon to every rule below: the begin word is rebuilt
		 * from what the stream carries -- the routine of its position
		 * words, the colour width, the count -- and the class is read as
		 * DRM_WILDCAT_CMD_PRIM_POLYGON.  The extra limits are at the end.
		 */
		edge_polygon = e->type == DRM_WILDCAT_CMD_PRIM_POLYGON_EDGE;
		ptype = edge_polygon ? DRM_WILDCAT_CMD_PRIM_POLYGON : e->type;
		if (n < 3 ||
		    hdr != (ptype == DRM_WILDCAT_CMD_PRIM_TRIANGLES ? WC_TC_BEGIN_TRIANGLES :
			   ptype == DRM_WILDCAT_CMD_PRIM_POINTS ? WC_TC_BEGIN_POINTS :
			   ptype == DRM_WILDCAT_CMD_PRIM_QUADS ? WC_TC_BEGIN_QUADS :
			   ptype == DRM_WILDCAT_CMD_PRIM_QUAD_STRIP ? WC_TC_BEGIN_QUAD_STRIP :
			   ptype == DRM_WILDCAT_CMD_PRIM_POLYGON ? WC_TC_BEGIN_POLYGON :
			   ptype == DRM_WILDCAT_CMD_PRIM_TRIANGLE_STRIP ?
				WC_TC_BEGIN_TRIANGLE_STRIP :
			   ptype == DRM_WILDCAT_CMD_PRIM_TRIANGLE_FAN ?
				WC_TC_BEGIN_TRIANGLE_FAN :
			   ptype == DRM_WILDCAT_CMD_PRIM_LINE_STRIP ?
				WC_TC_BEGIN_LINE_STRIP :
			   ptype == DRM_WILDCAT_CMD_PRIM_LINE_LOOP ?
				WC_TC_BEGIN_LINE_LOOP :
			   WC_TC_BEGIN_LINES) ||
		    (!edge_polygon &&
		     wc_cmd_word(cmd, off + n - 1) != WC_TC_PRIMITIVE_TERMINATOR))
			return -EINVAL;
		if (edge_polygon) {
			if (wc_cmd_parse_polygon_edge(cmd, off, n, &count, &exec_fn,
						      &edge_rgba))
				return -EINVAL;
			begin = (exec_fn << 22) |
				(edge_rgba ? WC_TC_IVA_RGBA_XYZ : WC_TC_IVA_XYZ) | count;
		} else {
			begin = wc_cmd_word(cmd, off + 1);
		}
		count = begin & WC_TC_BEGIN_COUNT_MASK;
		top = begin & ~WC_TC_BEGIN_COUNT_MASK;
		/*
		 * (exec & 0x8ffffbfe) | IVA, with the count in bits[8:0].  The IVA
		 * word's texcoord field is bits[17:15] (2 components = 0x10000,
		 * 3 components = 0x18000) and its colour field bits[14:12]
		 * (RGB 0x3000, RGBA 0x4000).  The vertex execution function is
		 * bits[27:22]; split it off so the IVA can be checked on its own.
		 */
		exec_fn = (begin >> 22) & 0x3f;
		switch (top & ~WC_TC_VERTEX_EXEC_FUNCTION_MASK) {
		case WC_TC_IVA_XYZ:
			stride = 6;	/* RGB3  + XYZ3 */
			texcoords = 0;
			break;
		case WC_TC_IVA_RGBA_XYZ:
			stride = 7;	/* RGBA4 + XYZ3 */
			texcoords = 0;
			break;
		case WC_TC_IVA_ST_XYZ:
			stride = 8;	/* ST2 + RGB3  + XYZ3 */
			texcoords = 2;
			break;
		case WC_TC_IVA_ST_RGBA_XYZ:
			stride = 9;	/* ST2 + RGBA4 + XYZ3 */
			texcoords = 2;
			break;
		case WC_TC_IVA_STR_XYZ:
			stride = 9;	/* STR3 + RGB3  + XYZ3 */
			texcoords = 3;
			break;
		case WC_TC_IVA_STR_RGBA_XYZ:
			stride = 10;	/* STR3 + RGBA4 + XYZ3 */
			texcoords = 3;
			break;
		/*
		 * ABI 1.24, and the one hypothesis in this ABI: four coordinate
		 * floats for two units.  The code 0x20000 is a proven, decoded part
		 * of the header format, but that the hardware then splits it 2+2
		 * across the units is under test -- see
		 * docs/11-textures.md section 11.11
		 * section 9.  Accepted only with both units bound.
		 */
		case WC_TC_IVA_ST2_XYZ:
			stride = 10;	/* S0T0S1T1 + RGB3  + XYZ3 */
			texcoords = 4;
			break;
		case WC_TC_IVA_ST2_RGBA_XYZ:
			stride = 11;	/* S0T0S1T1 + RGBA4 + XYZ3 */
			texcoords = 4;
			break;
		/*
		 * ABI 1.44: bit 11 is the NORMAL, three floats between the
		 * colour and the position (__TCCheckForIVAModeTransition
		 * @001b71ac lays a packed vertex out texcoord, colour, normal,
		 * position).  Only a lit triangle list may carry it.
		 */
		case (WC_TC_IVA_XYZ | WC_TC_IVA_NORMAL):
			stride = 9;	/* RGB3  + N3 + XYZ3 */
			texcoords = 0;
			has_normal = true;
			break;
		case (WC_TC_IVA_RGBA_XYZ | WC_TC_IVA_NORMAL):
			stride = 10;	/* RGBA4 + N3 + XYZ3 */
			texcoords = 0;
			has_normal = true;
			break;
		case (WC_TC_IVA_ST_XYZ | WC_TC_IVA_NORMAL):
			stride = 11;	/* ST2 + RGB3  + N3 + XYZ3 */
			texcoords = 2;
			has_normal = true;
			break;
		case (WC_TC_IVA_ST_RGBA_XYZ | WC_TC_IVA_NORMAL):
			stride = 12;	/* ST2 + RGBA4 + N3 + XYZ3 */
			texcoords = 2;
			has_normal = true;
			break;
		/*
		 * ABI 1.48: the complex lit layout, STR3 + colour + N3 + XYZ3.
		 * The three texcoord words are what routine 0x20 requires in
		 * the vertex (dummies untextured, (s,t,0) for one 2D unit).
		 */
		case (WC_TC_IVA_STR_XYZ | WC_TC_IVA_NORMAL):
			stride = 12;	/* STR3 + RGB3  + N3 + XYZ3 */
			texcoords = 3;
			has_normal = true;
			break;
		case (WC_TC_IVA_STR_RGBA_XYZ | WC_TC_IVA_NORMAL):
			stride = 13;	/* STR3 + RGBA4 + N3 + XYZ3 */
			texcoords = 3;
			has_normal = true;
			break;
		/*
		 * ABI 1.72: packed vertices -- the colour as one RGBA8 word,
		 * the position as xy or xyz (wildcat_cougar_regs.h,
		 * WC_TC_IVA_COLOR_PACKED).  Checked against the vertex mode
		 * below by the colour they stand for, not by their words.
		 */
		case WC_TC_IVA_C_XY:
			stride = 3;	/* RGBA8 + XY2 */
			texcoords = 0;
			packed = true;
			break;
		case WC_TC_IVA_C_XYZ:
			stride = 4;	/* RGBA8 + XYZ3 */
			texcoords = 0;
			packed = true;
			break;
		case WC_TC_IVA_ST_C_XY:
			stride = 5;	/* ST2 + RGBA8 + XY2 */
			texcoords = 2;
			packed = true;
			break;
		/* ABI 1.115: V4f/C4ub[/T2f], vendor 001fec2a. */
		case WC_TC_IVA_C_XYZW:
		case WC_TC_IVA_ST_C_XYZW:
			if (ptype != DRM_WILDCAT_CMD_PRIM_TRIANGLES ||
			    validation->fog || validation->texgen ||
			    validation->clip_mode == 0xe4u ||
			    validation->polygon_front != 0x2u ||
			    validation->polygon_back != 0x2u)
				return -EINVAL;
			texcoords = (top & ~WC_TC_VERTEX_EXEC_FUNCTION_MASK) ==
				WC_TC_IVA_ST_C_XYZW ? 2u : 0u;
			stride = texcoords + 5u;
			packed = true;
			break;
		case WC_TC_IVA_ST_C_XYZ:
			stride = 6;	/* ST2 + RGBA8 + XYZ3 */
			texcoords = 2;
			packed = true;
			break;
		default:
			return -EINVAL;
		}
		/*
		 * The vendor emits these from its GL_UNSIGNED_BYTE array paths
		 * for plain triangle lists; accept them in that envelope only:
		 * the ordinary triangle routines (no lighting, user clip,
		 * n-gon, 3D/cube or per-face class), at most one unit, no
		 * multisampling, and only while the module serves them.  The
		 * user-clip routine in particular clips the raw vertex.
		 */
		if (packed &&
		    (!READ_ONCE(param_packed_vertex) ||
		     ptype != DRM_WILDCAT_CMD_PRIM_TRIANGLES ||
		     (exec_fn != WC_TC_EXEC_TRI && exec_fn != WC_TC_EXEC_CULL &&
		      exec_fn != WC_TC_EXEC_CULL_TEX) ||
		     validation->texture_units == 2 ||
		     (validation->msaa_visual && validation->multisample_enabled)))
			return -EINVAL;
		lit = validation->light_function_seen &&
		      (validation->light_function == 0x81u ||
		       validation->light_function == 0x82u ||
		       validation->light_function == 0x83u ||
		       validation->light_function == 0x85u);
		/*
		 * ABI 1.53: fog with two units runs the complex routine, which
		 * fogs at a constant unless register 50 carries its fog
		 * function -- so the light function must have been SENT (the
		 * one-unit leniency for pre-1.41 clients does not extend here)
		 * and the pin below then holds it to 0x88.
		 */
		if (validation->fog && validation->texture_units == 2 &&
		    (!validation->light_function_seen || lit))
			return -EINVAL;
		/*
		 * ABI 1.52: GL_SEPARATE_SPECULAR_COLOR is four words or none.
		 * The stage word alone changes nothing, the Tomcat pair alone
		 * loses the specular (wc3dspec rungs B and C), so a subset is
		 * a wrong picture and is refused; the whole set is admitted
		 * only inside the measured envelope -- lit, one 2D unit, FILL
		 * faces, the smooth clip-output row, no fog, multisampling,
		 * user clip or two-sided lighting.
		 */
		if (validation->sepspec_vmode || validation->sepspec_geometry ||
		    validation->sepspec_stage ||
		    (validation->clip_output_seen &&
		     (validation->clip_output_front == 0x94u ||
		      validation->clip_output_back == 0x94u))) {
			if (!validation->sepspec_vmode ||
			    !validation->sepspec_geometry ||
			    !validation->sepspec_stage ||
			    !lit || !validation->texture_bound ||
			    validation->texture_units != 1 ||
			    validation->texture_vertex_mode != WC_TC_VERTEX_MODE_TARGET_2D ||
			    validation->fog ||
			    (validation->msaa_visual &&
			     validation->multisample_enabled) ||
			    validation->clip_mode == 0xe4u ||
			    validation->polygon_front != 0x2u ||
			    validation->polygon_back != 0x2u ||
			    validation->lights_two_sided ||
			    !validation->clip_output_seen ||
			    validation->clip_output_front != 0x94u ||
			    validation->clip_output_back != 0x94u)
				return -EINVAL;
		}
		/*
		 * ABI 1.50: texgen is triangles-only (the point/line exec
		 * tables were never measured with it), needs the real
		 * modelview (the engine's eye vector) and normal matrix, and
		 * combines with nothing unmeasured: no lighting, fog,
		 * clipping, multisampling or a second unit.  The non-linear
		 * codes consume the vertex NORMAL, so the has_normal pairing
		 * extends to unlit texgen draws; ABI 1.80's object-linear
		 * codes and live texture matrix ride the same layout and
		 * leave the normal words unread.
		 */
		/* ABI 1.77: lighting beside texgen, on the complex routine
		 * with directional lights (the lit arm below).  ABI 1.81:
		 * fog beside unlit texgen -- the complex routine fogs only
		 * through register 50, so the light function must have been
		 * sent (the pin below then holds it to 0x88); the fog frame's
		 * modelview is the matrix texgen's eye vector reads. */
		/* ABI 1.84: a filled quad list or quad strip runs the
		 * triangles' routine (__TC3FillVertexExecAddressTable gives
		 * quads the triangles' word), lit ones included; ABI 1.85:
		 * texgen ones too. */
		filled_quads = (ptype == DRM_WILDCAT_CMD_PRIM_QUADS ||
				ptype == DRM_WILDCAT_CMD_PRIM_QUAD_STRIP) &&
			       validation->polygon_front == 0x2u &&
			       validation->polygon_back == 0x2u;
		if (validation->texgen &&
		    ((ptype != DRM_WILDCAT_CMD_PRIM_TRIANGLES &&
		      !filled_quads) ||
		     (validation->fog &&
		      (lit || !validation->light_function_seen)) ||
		     /* ABI 1.83: user clip planes beside unlit texgen --
		      * routine 0x24 displacing texgen's own routines */
		     (validation->clip_mode == 0xe4u && lit) ||
		     /* ABI 1.82: multisampling beside unlit texgen (the
		      * routine is the msaa one, 0x21) */
		     (validation->msaa_visual &&
		      validation->multisample_enabled && lit) ||
		     validation->texture_units != 1 ||
		     !validation->modelview || !validation->normal_matrix))
			return -EINVAL;
		if (has_normal != (((lit || validation->texgen) &&
				    filled_quads) ||
				   ((lit || validation->texgen) &&
				    ptype == DRM_WILDCAT_CMD_PRIM_TRIANGLES)))
			return -EINVAL;
		/*
		 * ABI 1.51: the n-gon classes are held to the glwcpoly-measured
		 * state family -- unlit, no texgen, untextured or one ordinary
		 * 2D unit, no multisampling or user clipping.  ABI 1.89: the
		 * two faces may differ (glwcpoly quadtwosided/polytwosided).
		 */
		if ((ptype == DRM_WILDCAT_CMD_PRIM_QUADS ||
		     ptype == DRM_WILDCAT_CMD_PRIM_QUAD_STRIP ||
		     ptype == DRM_WILDCAT_CMD_PRIM_POLYGON) &&
		    ((lit && !filled_quads) ||
		     (validation->texgen && !filled_quads) ||
		     /* ABI 1.88: routine 0x24 displacing the quads' id, which
		      * is the triangles' (the clip block checks the field) */
		     (validation->clip_mode == 0xe4u && !filled_quads) ||
		     /* ABI 1.87: filled quads take the msaa routine like
		      * triangles */
		     (validation->msaa_visual &&
		      validation->multisample_enabled && !filled_quads) ||
		     validation->texture_units == 2 ||
		     /* ABI 1.86: a 3D/cube target beside filled quads (the
		      * triangles' STR routine 0x20 / 0x22) */
		     (validation->texture_bound &&
		      validation->texture_vertex_mode != WC_TC_VERTEX_MODE_TARGET_2D &&
		      !filled_quads)))
			return -EINVAL;
		/*
		 * ABI 1.108: strips and fans run the triangles' routine
		 * (__TC3FillVertexExecAddressTable@001399ba), but only the
		 * state family the hardware step measured is admitted: filled
		 * faces, unlit, no texgen, user clipping or multisampling,
		 * untextured or one 2D unit.  The routing chain below then
		 * holds the routine to the triangles' own.
		 */
		strip_fan = ptype == DRM_WILDCAT_CMD_PRIM_TRIANGLE_STRIP ||
			    ptype == DRM_WILDCAT_CMD_PRIM_TRIANGLE_FAN;
		if (strip_fan &&
		    (validation->polygon_front != 0x2u ||
		     validation->polygon_back != 0x2u ||
		     lit || validation->texgen || has_normal ||
		     validation->clip_mode == 0xe4u ||
		     (validation->msaa_visual &&
		      validation->multisample_enabled) ||
		     validation->texture_units == 2 ||
		     (validation->texture_bound &&
		      validation->texture_vertex_mode != WC_TC_VERTEX_MODE_TARGET_2D)))
			return -EINVAL;
		/* The non-FILL polygon's routine 0x25 is the whole-submission
		 * table image, decided inside wc_cmd_validate_msaa_primitive
		 * exactly like the clip routine 0x24.  Explicit LINE/POINT
		 * witnesses only.  ABI 1.89: either face -- the vendor's
		 * polygon slot takes 0x25 unless both faces are FILL. */
		validation->ngon_polygon_25 =
			ptype == DRM_WILDCAT_CMD_PRIM_POLYGON &&
			(validation->polygon_front == WC_TC_VERTEX_MODE_LINE ||
			 validation->polygon_front == WC_TC_VERTEX_MODE_POINT ||
			 validation->polygon_back == WC_TC_VERTEX_MODE_LINE ||
			 validation->polygon_back == WC_TC_VERTEX_MODE_POINT);
		validation->lit = lit;
		validation->lit_exec = exec_fn;
		if (wc_cmd_validate_msaa_primitive(validation, &msaa_exec))
			return -EINVAL;
		/*
		 * ABI 1.16.  The vendor picks the vertex execution function from
		 * __TC3VertexFunctionTable[vertexStateMask] and puts it in this
		 * word (__TC3FillVertexExecAddressTable@001399ba feeding
		 * aSegmentIds[mode + 0xc], read back by every __TCDrawArrays*
		 * emitter).  For the unlit, un-fogged state this driver produces,
		 * the mask is only (texture ? 4 : 0) | (cull ? 8 : 0), so the
		 * ordinary table subset is:
		 *
		 *   mask 0 or 4  -> 0x10   no culling, either vertex layout
		 *   mask 8       -> 0x1a   culling, untextured
		 *   mask 0xc     -> 0x1b   culling, textured
		 *
		 * A 3D/cube target also sets mask bit 0x80, selecting 0x20 for
		 * mask 0x84 or 0x22 for mask 0x8c.  The associated packed-vertex
		 * selector is table[mask | 0x40] = 0x21.
		 *
		 * Enforcing the pairing keeps the conformance results exactly what the
		 * vendor can produce.  Culling itself is configured by the ordinary
		 * 0x1c012801 / 0x1c811003 / 0x1c014001 packets, which the CLIPCULL
		 * and RASTER classes above already carry.
		 */
		/* ABI 1.78: raster output 0xb5 and clip output 0x9c belong to
		 * the smooth POINT face alone (its other words are checked in
		 * the polygon-mode arm below). */
		if ((validation->raster_output_front ==
		     WC_TC_RASTER_OUTPUT_FN_SMOOTH_POINT_FACE ||
		     validation->raster_output_back ==
		     WC_TC_RASTER_OUTPUT_FN_SMOOTH_POINT_FACE ||
		     validation->clip_output_front ==
		     WC_TC_CLIP_OUTPUT_FN_SMOOTH_POINT_FACE) &&
		    (ptype == DRM_WILDCAT_CMD_PRIM_POINTS ||
		     ptype == DRM_WILDCAT_CMD_PRIM_LINES ||
		     ptype == DRM_WILDCAT_CMD_PRIM_LINE_STRIP ||
		     ptype == DRM_WILDCAT_CMD_PRIM_LINE_LOOP ||
		     (validation->polygon_front != WC_TC_VERTEX_MODE_POINT &&
		      validation->polygon_back != WC_TC_VERTEX_MODE_POINT)))
			return -EINVAL;
		if (ptype == DRM_WILDCAT_CMD_PRIM_TRIANGLES ||
		    ptype == DRM_WILDCAT_CMD_PRIM_QUADS ||
		    ptype == DRM_WILDCAT_CMD_PRIM_QUAD_STRIP ||
		    ptype == DRM_WILDCAT_CMD_PRIM_POLYGON ||
		    strip_fan) {
			u32 tri_fn = exec_fn;

			/*
			 * ABI 1.51: __TC3FillVertexExecAddressTable assigns
			 * quads and quad strips THE SAME execution word as
			 * triangles in every state, and the polygon slot too
			 * while both faces are FILL, so the whole triangle
			 * routing chain below applies verbatim.  The one
			 * exception is the non-FILL polygon: routine 0x25.
			 */
			if (validation->ngon_polygon_25) {
				if (tri_fn != WC_TC_EXEC_POLYGON)
					return -EINVAL;
				goto ngon_count;
			}
			/*
			 * ABI 1.42: a clipped draw runs routine 0x24 and carries
			 * the ids it displaced in register 41; those must be the
			 * ids this state would otherwise select, which is exactly
			 * the chain below -- so run it on the triangle field.
			 * Points and lines take the non-smooth table entries
			 * (table[mask & 0xc7]): 0x20 beside a three-coordinate or
			 * two-unit layout, 0x10 otherwise.
			 */
			if (validation->clip_mode == 0xe4u) {
				u32 packed = validation->packed_clip_ids;
				/* ABI 1.83: texgen's complex bit puts points and
				 * lines on table[0x80..0x87] = 0x20 too. */
				u32 pl = (validation->texture_units == 2 ||
					  validation->texgen ||
					  validation->texture_vertex_mode ==
						  WC_TC_VERTEX_MODE_TARGET_3D ||
					  validation->texture_vertex_mode ==
						  WC_TC_VERTEX_MODE_TARGET_CUBE) ? WC_TC_EXEC_STR : WC_TC_EXEC_TRI;

				if (exec_fn != 0x24u ||
				    (packed & 0x3fu) != pl ||
				    ((packed >> 6) & 0x3fu) != pl ||
				    ((packed >> 18) & 0x3fu) !=
					    ((packed >> 12) & 0x3fu) ||
				    ((packed >> 24) & 0x3fu) !=
					    ((packed >> 12) & 0x3fu) ||
				    (packed & 0xc0000000u))
					return -EINVAL;
				tri_fn = (packed >> 12) & 0x3fu;
			}
			if (lit) {
				/*
				 * ABI 1.44's simple form and ABI 1.48's complex
				 * form.  __TC3ValidateFunctions@00139acc moves
				 * `dwActiveLightCount != 1` (and, through
				 * __CGValidateLighting's flags, positional and
				 * attenuated lights) to the complex class, whose
				 * routine 0x20 reads the whole table; the light
				 * function is DERIVED from the table the stream
				 * loaded (0x85 attenuated, 0x83 positional,
				 * 0x81 plain) so a mismatched function word can
				 * never mis-light.  Culling's 0x22 was never
				 * run: a culled complex draw is refused.  The
				 * states neither ABI measured stay refused: a
				 * second unit, a 3D/cube target, multisampling
				 * and user clipping.
				 *
				 * ABI 1.74: fog beside lighting.  The light
				 * function is unchanged (the vendor table's fog
				 * half repeats the lit bytes), the fog frame and
				 * the modelview ride beside the lit block, and
				 * the simple rows follow the vendor's "texture OR
				 * fog" mask bit: an untextured fogged lit draw
				 * runs the textured lit routine 0x13 / 0x1d
				 * (docs/09-geometry-engine.md section 9.3.1).
				 * The complex rows do not move.
				 */
				u32 want_fn = (validation->lights_attenuated ||
					       validation->lights_spot ||
					       validation->lights_local_viewer) ?
					0x85u : validation->lights_positional ?
					0x83u : 0x81u;
				bool complex_form =
					validation->light_count != 1 ||
					want_fn != 0x81u ||
					/* ABI 1.48: the two-sided class. */
					validation->lights_two_sided ||
					/* texgen sets vertex-state mask bit 0x80 */
					validation->texgen;
				bool lit_tex_row = validation->texture_bound ||
						   validation->fog;

				/*
				 * ABI 1.77: lighting beside texgen.  Directional
				 * lights only, on either row: 0x81 with the
				 * lights and normals in one space the client
				 * chose, or the vendor's own 0x82 (eye space,
				 * the raw normal through the normal matrix the
				 * texgen block loads) -- __C3ValidateSystem
				 * @00102964 sets the eye-space flag whenever a
				 * texgen coordinate consumes the normal.  Both
				 * measured exact (glwctexgen litsphere).
				 */
				if (validation->texgen && want_fn == 0x81u &&
				    validation->light_function == 0x82u)
					want_fn = 0x82u;
				else if (!validation->texgen &&
					 validation->light_function == 0x82u)
					return -EINVAL;
				if (validation->texgen &&
				    want_fn != 0x81u && want_fn != 0x82u)
					return -EINVAL;

				if (!has_normal ||
				    validation->clip_mode == 0xe4u ||
				    (validation->msaa_visual &&
				     validation->multisample_enabled) ||
				    validation->texture_units == 2 ||
				    (validation->texture_bound &&
				     validation->texture_vertex_mode != WC_TC_VERTEX_MODE_TARGET_2D) ||
				    !validation->lights_loaded ||
				    validation->lights_loaded != validation->light_count ||
				    validation->light_function != want_fn ||
				    !validation->model_ambient_seen ||
				    !validation->scene_ambient_seen ||
				    !validation->material_seen)
					return -EINVAL;
				if (complex_form ?
				    /* 0x22 is the culled twin: it culls via
				     * registers 38/39's discard codes, which the
				     * client emits beside it
				     * (docs/09-geometry-engine.md section 9.11); a
				     * two-sided draw needs the facing test the
				     * cull-class routines carry. */
				    (((validation->lights_two_sided ?
				       tri_fn != WC_TC_EXEC_STR_CULL :
				       tri_fn != WC_TC_EXEC_STR && tri_fn != WC_TC_EXEC_STR_CULL)) ||
				     texcoords != 3u) :
				    (lit_tex_row ?
				     (validation->lights_two_sided ?
				      tri_fn != WC_TC_EXEC_LIT_CULL_TEX :
				      tri_fn != WC_TC_EXEC_LIT_TEX && tri_fn != WC_TC_EXEC_LIT_CULL_TEX) :
				     (validation->lights_two_sided ?
				      tri_fn != WC_TC_EXEC_LIT_CULL :
				      tri_fn != WC_TC_EXEC_LIT && tri_fn != WC_TC_EXEC_LIT_CULL)))
					return -EINVAL;
			} else if (validation->msaa_visual &&
			    validation->multisample_enabled) {
				if (tri_fn != msaa_exec)
					return -EINVAL;
			} else if (validation->texture_units == 2) {
				/*
				 * Two units set vertex-state mask bit 0x80 through
				 * `(ef & 0x300) && (ef & 0x80600)`, the same bit a
				 * 3D/cube target sets -- so
				 * __TC3VertexFunctionTable[0x84] = 0x20 selects the
				 * SAME microcode routine the STR path already
				 * proves on hardware, and [0x8c] = 0x22 with cull.
				 */
				if (tri_fn != WC_TC_EXEC_STR && tri_fn != WC_TC_EXEC_STR_CULL)
					return -EINVAL;
			} else if (validation->texture_vertex_mode == WC_TC_VERTEX_MODE_TARGET_3D ||
			    validation->texture_vertex_mode == WC_TC_VERTEX_MODE_TARGET_CUBE) {
				if (tri_fn != WC_TC_EXEC_STR && tri_fn != WC_TC_EXEC_STR_CULL)
					return -EINVAL;
			} else if (validation->texture_vertex_mode == WC_TC_VERTEX_MODE_TARGET_2D) {
				/*
				 * ABI 1.50: one 2D unit with texgen sets
				 * vertex-state mask bit 0x80 exactly as a
				 * 3D/cube target does (`(ef & 0x300) == 0x100
				 * && (ef & 0x1f000)`), so the routine class
				 * moves to 0x20/0x22 -- 0x22 culls only
				 * through the register-122 discard pair the
				 * client emits beside it.
				 */
				if (validation->texgen ?
				    (tri_fn != WC_TC_EXEC_STR && tri_fn != WC_TC_EXEC_STR_CULL) :
				    (tri_fn != WC_TC_EXEC_TRI && tri_fn != WC_TC_EXEC_CULL_TEX))
					return -EINVAL;
			} else if (tri_fn != WC_TC_EXEC_TRI &&
				   tri_fn != (validation->fog ? WC_TC_EXEC_CULL_TEX :
							       0x1au)) {
				/*
				 * ABI 1.31.  Untextured: table[0] = table[4] =
				 * 0x10 without culling, so fog does not move the
				 * routine there; with culling table[8] = 0x1a
				 * but table[0xc] = 0x1b, because the mask bit is
				 * texture OR fog.
				 */
				return -EINVAL;
			}
ngon_count:
			/* ABI 1.51: each class's own vertex quantum inside the
			 * 9-bit count field. */
			if (ptype == DRM_WILDCAT_CMD_PRIM_QUADS ?
			    (!count || count % 4 || count > 508) :
			    ptype == DRM_WILDCAT_CMD_PRIM_QUAD_STRIP ?
			    (count < 4 || count % 2 || count > 510) :
			    (ptype == DRM_WILDCAT_CMD_PRIM_POLYGON ||
			     strip_fan) ?
			    (count < 3 || count > 511) :
			    (!count || count % 3 || count > 510))
				return -EINVAL;
			/*
			 * ABI 1.43 polygon mode.  A LINE face draws the triangle's
			 * edges with the Cougar line registers and a POINT face its
			 * vertices at the Tomcat point diameter, so the state those
			 * registers come from must be in the stream (the vendor
			 * keeps it current for every draw; this client sends it
			 * only when needed).  Differing faces run the culling
			 * routine class (__TC3VertexFunctionTable rows 0x20..0x3f)
			 * and are held to the states glwcpoly measured: one 2D unit
			 * at most, no multisampling, no user clipping.  Point
			 * smoothing under a POINT face moves the raster output to
			 * 0xb5 (ABI 1.78, below); 0xb6 is smooth GL_POINTS'.
			 */
			if (validation->polygon_front != 0x2u ||
			    validation->polygon_back != 0x2u) {
				bool line = validation->polygon_front == WC_TC_VERTEX_MODE_LINE ||
					    validation->polygon_back == WC_TC_VERTEX_MODE_LINE;
				bool point = validation->polygon_front == WC_TC_VERTEX_MODE_POINT ||
					     validation->polygon_back == WC_TC_VERTEX_MODE_POINT;

				if ((validation->msaa_visual &&
				     validation->multisample_enabled) ||
				    validation->clip_mode == 0xe4u)
					return -EINVAL;
				if (line && (!validation->line_raster_seen ||
					     !validation->line_quality_seen))
					return -EINVAL;
				if (point && (!validation->point_raster_seen ||
					      !validation->point_tomcat_seen ||
					      validation->point_tomcat_mode != WC_TC_POINT_MODE_NON_SMOOTH ||
					      !validation->raster_output_seen ||
					      validation->raster_output_front == WC_TC_RASTER_OUTPUT_FN_SMOOTH_POINTS ||
					      validation->raster_output_back == WC_TC_RASTER_OUTPUT_FN_SMOOTH_POINTS ||
					      !wc_positive_float_le(
						      validation->point_diameter,
						      WC_F32_128)))
					return -EINVAL;
				/*
				 * ABI 1.78: point smoothing under the POINT
				 * face (__TC3ValidateFunctions@00139acc) --
				 * raster output 0xb5 in both words, clip output
				 * word 1 0x9c, the Cougar smooth point mode (0),
				 * the smooth diameter cap and the cull-class
				 * routine (vertex-state mask bit 0x40, rows
				 * 0x40..0x47): all together or none.
				 */
				if (point &&
				    (validation->raster_output_front ==
				     WC_TC_RASTER_OUTPUT_FN_SMOOTH_POINT_FACE ||
				     validation->raster_output_back ==
				     WC_TC_RASTER_OUTPUT_FN_SMOOTH_POINT_FACE ||
				     validation->clip_output_front ==
				     WC_TC_CLIP_OUTPUT_FN_SMOOTH_POINT_FACE) &&
				    (validation->raster_output_front !=
				     WC_TC_RASTER_OUTPUT_FN_SMOOTH_POINT_FACE ||
				     validation->raster_output_back !=
				     WC_TC_RASTER_OUTPUT_FN_SMOOTH_POINT_FACE ||
				     validation->clip_output_front !=
				     WC_TC_CLIP_OUTPUT_FN_SMOOTH_POINT_FACE ||
				     validation->point_raster_mode != 0 ||
				     (tri_fn != WC_TC_EXEC_CULL &&
				      tri_fn != WC_TC_EXEC_CULL_TEX) ||
				     !wc_positive_float_le(
					     validation->point_diameter,
					     WC_F32_ONE_POINT_FIVE)))
					return -EINVAL;
				if (validation->polygon_front !=
				    validation->polygon_back &&
				    (validation->texture_units == 2 ||
				     validation->texture_vertex_mode == WC_TC_VERTEX_MODE_TARGET_3D ||
				     validation->texture_vertex_mode == WC_TC_VERTEX_MODE_TARGET_CUBE ||
				     tri_fn == WC_TC_EXEC_TRI || tri_fn == WC_TC_EXEC_STR))
					return -EINVAL;
			}
		} else if (validation->clip_mode == 0xe4u) {
			/* ABI 1.42 clips triangles only. */
			return -EINVAL;
		} else if (ptype == DRM_WILDCAT_CMD_PRIM_POINTS) {
			u32 plain_exec = texcoords == 3 ? 0x20 : 0x10;
			u32 smooth_exec = texcoords == 3 ? WC_TC_EXEC_STR_PACKED :
				(validation->texture_bound ? WC_TC_EXEC_CULL_TEX : WC_TC_EXEC_CULL);

			if (!validation->point_raster_seen ||
			    !validation->point_tomcat_seen ||
			    validation->point_tomcat_mode != WC_TC_POINT_MODE_NON_SMOOTH ||
			    !count || count > 511)
				return -EINVAL;
			if (validation->msaa_visual &&
			    validation->multisample_enabled) {
				if (exec_fn != msaa_exec ||
				    !wc_positive_float_le(validation->point_diameter,
							  WC_F32_128))
					return -EINVAL;
			} else if (exec_fn == plain_exec) {
				if (!validation->raster_output_seen)
					return -EINVAL;
				if (!wc_positive_float_le(validation->point_diameter,
							  WC_F32_128) ||
				    validation->raster_output_front != WC_TC_RASTER_OUTPUT_FN ||
				    validation->raster_output_back != WC_TC_RASTER_OUTPUT_FN)
					return -EINVAL;
			} else {
				if (!validation->raster_output_seen)
					return -EINVAL;
				if (exec_fn != smooth_exec ||
				    validation->point_raster_mode != 0 ||
				    !wc_positive_float_le(validation->point_diameter,
							  WC_F32_ONE_POINT_FIVE) ||
				    validation->raster_output_front != WC_TC_RASTER_OUTPUT_FN_SMOOTH_POINTS ||
				    validation->raster_output_back != WC_TC_RASTER_OUTPUT_FN_SMOOTH_POINTS)
					return -EINVAL;
			}
		} else {
			u32 expected = texcoords == 3 ? 0x20 : 0x10;
			/*
			 * ABI 1.109: a line strip or loop runs the lines'
			 * routine (__TC3FillVertexExecAddressTable@001399ba
			 * gives the three line slots one word), 2..511
			 * vertices.  Held to what wc3dline measured: unlit
			 * and single-sampled.
			 */
			const bool strip_loop =
				ptype == DRM_WILDCAT_CMD_PRIM_LINE_STRIP ||
				ptype == DRM_WILDCAT_CMD_PRIM_LINE_LOOP;

			if (!validation->line_raster_seen ||
			    !validation->line_quality_seen ||
			    exec_fn != ((validation->msaa_visual &&
					 validation->multisample_enabled) ?
					msaa_exec : expected) ||
			    (strip_loop ?
			     (count < 2 || count > 511 || lit ||
			      (validation->msaa_visual &&
			       validation->multisample_enabled)) :
			     (!count || count % 2 || count > 510)))
				return -EINVAL;
		}
		if (validation->texture_bound) {
			u32 expected_texcoords =
				validation->texture_units == 2 ? 4 :
				validation->texture_vertex_mode == WC_TC_VERTEX_MODE_TARGET_2D ? 2 : 3;

			if (texcoords != expected_texcoords &&
			    /* ABI 1.48: one 2D unit rides the complex STR
			     * layout with a dummy r beside the normal (the
			     * triangles arm pins routine 0x20 to it).
			     * ABI 1.50: the unlit texgen form is the same
			     * layout -- generated words are dummies. */
			    !((lit || validation->texgen) && has_normal &&
			      texcoords == 3u && expected_texcoords == 2u) &&
			    /*
			     * ABI 1.79: one 2D unit may carry the projective
			     * (s, t, r, q) of the four-coordinate layout, on
			     * the ordinary routine and selector -- the vendor's
			     * glTexCoord4 vertex (__TCCheckForIVAModeTransition
			     * @001b71ac sets the four-component texcoord field
			     * and leaves the routine to the state).  The
			     * rasterizer divides by q per fragment (wc3dmultitex
			     * qvary1).  Unlit, unfogged triangle lists only.
			     */
			    !(texcoords == 4u && expected_texcoords == 2u &&
			      !lit && !validation->texgen && !has_normal &&
			      !validation->fog &&
			      validation->clip_mode != 0xe4u &&
			      !(validation->msaa_visual &&
				validation->multisample_enabled) &&
			      ptype == DRM_WILDCAT_CMD_PRIM_TRIANGLES))
				return -EINVAL;
			/*
			 * ABI 1.24: two units also require the four register
			 * blocks the vendor makes unconditional in that state, and
			 * only a triangle list may carry the four-coordinate
			 * layout -- the point and line exec tables were derived
			 * for one and three coordinates only.
			 */
			if (validation->texture_units == 2 &&
			    (!validation->texcoord_seen ||
			     ptype != DRM_WILDCAT_CMD_PRIM_TRIANGLES))
				return -EINVAL;
		} else if (texcoords) {
			/* ABI 1.48: the untextured complex layout carries
			 * three dummy texcoord words. */
			if (!(lit && has_normal && texcoords == 3u))
				return -EINVAL;
		}
		/*
		 * ABI 1.31.  This check used to read 0x1b as "textured", which
		 * was true only while fog did not exist: the vertex-state mask
		 * bit that selects __TC3VertexFunctionTable[mask | 0x40] = 0x1b
		 * is `(ef & 0x300) || bFogEnabled` -- texture OR FOG.  An
		 * untextured fogged draw legitimately asks for 0x1b.
		 */
		if (!(validation->msaa_visual &&
		      validation->multisample_enabled) &&
		    validation->vertex_selector !=
		    /* ABI 1.48: the lit selector keys on the TEXTURE, not the
		     * texcoord count -- the complex layout carries texcoord
		     * words even untextured.  ABI 1.74: or on FOG, the same
		     * "texture OR fog" mask bit (table[0x46] = 0x1d). */
		    (lit ? ((validation->texture_bound || validation->fog) ?
			    0x1du : 0x1cu) :
		     texcoords >= 3 ? 0x21 :
		     (texcoords || validation->fog) ? WC_TC_EXEC_CULL_TEX : WC_TC_EXEC_CULL) &&
		    /* ABI 1.79: the one-unit projective layout keeps 0x1b */
		    !(texcoords == 4u && validation->texture_units == 1 &&
		      validation->vertex_selector == WC_TC_EXEC_CULL_TEX))
			return -EINVAL;
		/*
		 * Register 45 is the vertex-output selector.  Every state block starts
		 * at 0xbc; the texture producer changes it to 0xbe, and the fog
		 * producer that follows changes it to 0xbd/0xbf.  Pinning the last
		 * value here prevents an arbitrary CLIPCULL payload from reaching
		 * Tomcat and makes the textured-fog proof part of validation.
		 */
		if (validation->vertex_output !=
		    ((validation->fog || lit) ?
		     (validation->texture_bound ? 0xbfu : 0xbdu) :
		     (validation->texture_bound ? 0xbeu : 0xbcu)))
			return -EINVAL;
		/*
		 * ABI 1.41: register 50 follows fog exactly (0x88 with, 0 without)
		 * when the client sent it.  A client that did not is a pre-1.41
		 * emitter, which may fog only through routine 0x10 -- the one
		 * routine that ignores the register.  Register 50 is sticky and
		 * nothing else loads it, so every other routine reads whatever is
		 * left there: the complex routine beside a 3D/cube target fogs at
		 * a constant, and a culling routine -- 0x1a, 0x1b, 0x22, textured
		 * or not -- HANGS the engine before the first triangle is
		 * rasterised.  The same streams with register 50 = 0x88 draw,
		 * fogged and culled (docs/09-geometry-engine.md section 9.13.2;
		 * tests/probe/wc3dfogcull.c).
		 */
		if (validation->light_function_seen ?
		    (!lit && validation->light_function !=
			    (validation->fog ? 0x88u : 0u)) :
		    (validation->fog && exec_fn != WC_TC_EXEC_TRI))
			return -EINVAL;

		/*
		 * ABI 1.110: the edge-flagged polygon is held to the state its
		 * hardware step measured (tests/probe/wc3dedge.c): a non-FILL face
		 * on routine 0x25 -- ngon_polygon_25, and the routing chain above
		 * held the routine to it -- untextured, unlit, unfogged, no
		 * texgen, and the colour width the vertex mode outputs.  Its
		 * length was fixed by its own parse.
		 */
		if (edge_polygon) {
			if (!validation->ngon_polygon_25 ||
			    validation->texture_bound || texcoords || has_normal ||
			    lit || validation->texgen || validation->fog ||
			    stride != validation->vertex_stride)
				return -EINVAL;
			break;
		}
		/*
		 * ABI 1.72: a packed colour stands for the three or four floats
		 * the vertex mode outputs, and an xy position for xyz.
		 */
		if (packed && n == 3 + count * stride &&
		    validation->vertex_stride ==
		    texcoords + 6u + ((validation->vertex_mode &
				       WC_TC_VERTEX_MODE_ALPHA_OUTPUT) ? 1u : 0u))
			break;
		if (packed ||
		    n != 3 + count * stride ||
		    (stride != validation->vertex_stride +
			       (has_normal ? 3u : 0u) &&
		     /* ABI 1.48: the complex layout carries the texcoord
		      * words beside the normal (one dummy r textured, all
		      * three untextured).  ABI 1.50: unlit texgen is the
		      * same textured form. */
		     !((lit || validation->texgen) && has_normal &&
		       texcoords == 3u &&
		       stride == validation->vertex_stride +
				 (validation->texture_bound ? 4u : 6u)) &&
		     /* ABI 1.79: q and r beside a 2D unit's (s, t) */
		     !(texcoords == 4u && validation->texture_units == 1 &&
		       stride == validation->vertex_stride + 2u)))
			return -EINVAL;
		break;
	case DRM_WILDCAT_CMD_PRIM_TRIANGLES_ATTR:
	case DRM_WILDCAT_CMD_PRIM_QUADS_ATTR:		/* ABI 1.90 */
	case DRM_WILDCAT_CMD_PRIM_QUAD_STRIP_ATTR: {
		/*
		 * ABI 1.25.  A triangle list built from per-attribute commands,
		 * the only stream that carries two texture coordinate sets --
		 * the packed vertex's four-component code is one projective
		 * (s,t,r,q) and unit 1 gets nothing from it
		 * (docs/11-textures.md section 11.11).
		 *
		 * Transcribed from __TCDrawArraysGeneric@0016e992, in its order:
		 *
		 *   0x6201433a                    begin, one word
		 *   0x30002002 s0 t0              unit 0 coordinate
		 *   0x3000f002 s1 t1              unit 1 coordinate
		 *   0x30004003 r g b              colour, or 0x30004004 + a
		 *   0x78000401 x y z              position; bits [27:22] are
		 *                                 execution routine 0x20, bit 10
		 *                                 is XYZ3 and bit 0 the count of
		 *                                 one, so the literal pins all
		 *                                 three
		 *   0x61c00000                    end
		 *
		 * Every command word is pinned, so nothing but coordinates,
		 * colours and positions can travel here.  There is no total
		 * vertex count in the stream and the vendor's producer supplies
		 * none; the count is derived from the word span and must still
		 * be a multiple of three.
		 *
		 * ABI 1.90: the same producer frames quads and quad strips with
		 * __TCBeginHeaders[mode] and the position word it reads per mode
		 * (aSegmentIds[mode + 0xc]), which for a quad is the triangles'
		 * word -- so the classes differ only in the header and the
		 * count, and are held to filled faces without user clipping or
		 * multisampling (glwcquads' two-unit scene).
		 */
		const bool attr_quads = e->type == DRM_WILDCAT_CMD_PRIM_QUADS_ATTR;
		const bool attr_strip =
			e->type == DRM_WILDCAT_CMD_PRIM_QUAD_STRIP_ATTR;
		/*
		 * ABI 1.91: texgen beside the second unit.  The producer emits
		 * {0x30001003, nx, ny, nz} FIRST in every vertex when the normal
		 * array is live (__TCDrawArraysGeneric@0016e992, before the
		 * coordinates); the generating modes read it, so a texgen
		 * stream carries it and any other stream must not.
		 */
		const u32 nrm = wc_cmd_word(cmd, off + 1) == WC_TC_ATTRIBUTE_NORMAL ? 4u : 0u;
		u32 vstride, nverts, color_n, v, attr_exec_fn = 0;

		if (n < 2 + 14 ||
		    hdr != (attr_quads ? WC_TC_BEGIN_QUADS :
			    attr_strip ? WC_TC_BEGIN_QUAD_STRIP :
			    WC_TC_BEGIN_TRIANGLES) ||
		    wc_cmd_word(cmd, off + n - 1) != WC_TC_PRIMITIVE_TERMINATOR)
			return -EINVAL;
		if ((attr_quads || attr_strip) &&
		    (validation->clip_mode == 0xe4u ||
		     (validation->msaa_visual &&
		      validation->multisample_enabled) ||
		     validation->polygon_front != 0x2u ||
		     validation->polygon_back != 0x2u))
			return -EINVAL;
		if ((nrm != 0) != validation->texgen ||
		    (validation->texgen &&
		     (!validation->modelview || !validation->normal_matrix ||
		      validation->fog || validation->clip_mode == 0xe4u ||
		      (validation->msaa_visual &&
		       validation->multisample_enabled))))
			return -EINVAL;
		switch (wc_cmd_word(cmd, off + 7 + nrm)) {
		case WC_TC_ATTRIBUTE_RGB:
			vstride = 14;
			break;
		case WC_TC_ATTRIBUTE_RGBA:
			vstride = 15;
			break;
		default:
			return -EINVAL;
		}
		color_n = vstride - 11;
		vstride += nrm;
		if ((n - 2) % vstride)
			return -EINVAL;
		nverts = (n - 2) / vstride;
		if (attr_quads ? (!nverts || nverts % 4 || nverts > 508) :
		    attr_strip ? (nverts < 4 || nverts % 2 || nverts > 510) :
		    (!nverts || nverts % 3 || nverts > 510))
			return -EINVAL;
		if (wc_cmd_validate_msaa_primitive(validation, &msaa_exec))
			return -EINVAL;
		/*
		 * The state this stream requires: both units bound, their
		 * register blocks sent, the packed-vertex selector the two-unit
		 * mask selects, and a vertex mode whose alpha bit agrees with
		 * the colour command -- wc_vertex_mode_stride's two-unit 2D
		 * answer is exactly four coordinate floats plus the colour plus
		 * the position.
		 */
		if (validation->texture_units != 2 ||
		    !validation->texture_bound ||
		    !validation->texcoord_seen ||
		    validation->vertex_selector != WC_TC_EXEC_STR_PACKED ||
		    /* ABI 1.53: fog moves the vertex output to 0xbf and needs
		     * register 50 = 0x88, the complex routine's fog function
		     * (unfogged, the register must read 0 if sent). */
		    validation->vertex_output != (validation->fog ? 0xbfu : 0xbeu) ||
		    (validation->light_function_seen ?
		     validation->light_function != (validation->fog ? 0x88u : 0u) :
		     validation->fog) ||
		    validation->vertex_stride != vstride - 4 - nrm)
			return -EINVAL;
		/*
		 * ABI 1.27: the position word's execution-routine field, bits
		 * [27:22], is the ONE part of this word the client may choose.
		 * Every other bit is pinned -- bit 10 is XYZ3 and bit 0 the
		 * per-command vertex count of one -- so the mask below admits the
		 * routine and nothing else.
		 *
		 * Two routines are reachable: __TC3VertexFunctionTable[0x84] =
		 * 0x20 without culling and [0x8c] = 0x22 with it, the two-unit
		 * mask bit 0x80 being set by `(ef & 0x300) && (ef & 0x80600)` and
		 * the cull bit 8 by bCullFaceEnabled in
		 * __TC3ValidateFunctions@00139acc.  The per-attribute producer
		 * __TCDrawArraysGeneric@0016e992 takes the word from
		 * aSegmentIds[mode + 0xc], which the WCGLContext layout makes
		 * identical to activeVertexExecAddresses[mode] -- so the vendor's
		 * own two-unit stream carries whichever of the two the state
		 * selected.  The packed arm above accepts exactly this pair.
		 *
		 * All vertices of one primitive must agree: the vendor writes the
		 * same word every vertex, having read it once per draw.
		 */
		for (v = 0; v < nverts; v++) {
			u32 g = off + 1 + v * vstride + nrm;
			u32 pos = wc_cmd_word(cmd, g + 7 + color_n);
			u32 pos_fn = (pos >> 22) & 0x3f;

			if ((nrm && wc_cmd_word(cmd, g - 4) != WC_TC_ATTRIBUTE_NORMAL) ||
			    wc_cmd_word(cmd, g) != WC_TC_ATTRIBUTE_TEXCOORD0 ||
			    wc_cmd_word(cmd, g + 3) != WC_TC_ATTRIBUTE_TEXCOORD1 ||
			    wc_cmd_word(cmd, g + 6) !=
				    (color_n == 4 ? WC_TC_ATTRIBUTE_RGBA : WC_TC_ATTRIBUTE_RGB) ||
			    (pos & ~WC_TC_VERTEX_EXEC_FUNCTION_MASK) != WC_TC_VERTEX_EXEC_TEMPLATE ||
			    (validation->clip_mode == 0xe4u ?
			     /* ABI 1.42: routine 0x24, displaced ids 0x20/0x22 */
			     (pos_fn != 0x24u ||
			      (validation->packed_clip_ids & 0x3fu) != 0x20u ||
			      ((validation->packed_clip_ids >> 6) & 0x3fu) != 0x20u ||
			      (((validation->packed_clip_ids >> 12) & 0x3fu) != 0x20u &&
			       ((validation->packed_clip_ids >> 12) & 0x3fu) != 0x22u) ||
			      ((validation->packed_clip_ids >> 18) & 0x3fu) !=
				      ((validation->packed_clip_ids >> 12) & 0x3fu) ||
			      ((validation->packed_clip_ids >> 24) & 0x3fu) !=
				      ((validation->packed_clip_ids >> 12) & 0x3fu)) :
			     ((validation->msaa_visual &&
			       validation->multisample_enabled) ?
			      pos_fn != msaa_exec :
			      (pos_fn != WC_TC_EXEC_STR && pos_fn != WC_TC_EXEC_STR_CULL))))
				return -EINVAL;
			if (v == 0)
				attr_exec_fn = pos_fn;
			else if (pos_fn != attr_exec_fn)
				return -EINVAL;
		}
		break;
	}
	case DRM_WILDCAT_CMD_STATE_LIGHTS: {
		/*
		 * ABI 1.44.  __TC3ValidateLightParameters@0013843c: a state-frame
		 * load of registers 192.., 22 words a light, the count rounded up
		 * to even with the padding light zeroed.  The fixed words of the
		 * object-space directional form are pinned; the direction, half
		 * vector and colours are the client's.
		 */
		u32 lights, l, w;

		validation->lights_positional = false;
		validation->lights_attenuated = false;
		validation->lights_spot = false;
		if (n < 23 || hdr != (WC_TC_LOAD_LIGHTS(0) | (n - 1)) || (n - 1) % 22 ||
		    ((n - 1) / 22) & 1)
			return -EINVAL;
		lights = (n - 1) / 22;
		/* ABI 1.76: up to 32 lights, 704 words (the vendor's maximum). */
		if (lights > 32)
			return -EINVAL;
		for (l = 0; l < lights; l++) {
			u32 base = off + 1 + l * 22;
			bool pad = false;

			for (w = 0; w < 22 && !pad; w++)
				if (wc_cmd_word(cmd, base + w))
					break;
			pad = w == 22;
			if (pad) {
				/* Only the last, even-padding light may be all zero. */
				if (l != lights - 1)
					return -EINVAL;
				lights--;
				break;
			}
			/*
			 * ABI 1.48: the w word marks a positional light
			 * (-1.0, __TC3ValidateLightParameters's form) and
			 * words 19..21 carry live attenuation (its
			 * dwFlags-bit-2 form).  Both are tracked; the
			 * primitive arm derives the light function this
			 * table demands from them.
			 */
			w = wc_cmd_word(cmd, base + 3);
			if ((w != 0 && w != WC_F32_NEG_ONE) ||
			    wc_cmd_word(cmd, base + 15) != 0)
				return -EINVAL;
			if (w == WC_F32_NEG_ONE)
				validation->lights_positional = true;
			/*
			 * ABI 1.48 spot form: a live exponent (word 7) or a
			 * real cos cutoff (word 11; -2.0 marks no spot)
			 * selects the 0x85 row exactly as attenuation does.
			 */
			if (wc_cmd_word(cmd, base + 7) != 0 ||
			    wc_cmd_word(cmd, base + 11) != WC_F32_NEG_TWO)
				validation->lights_spot = true;
			if (wc_cmd_word(cmd, base + 19) != WC_F32_ONE ||
			    wc_cmd_word(cmd, base + 20) != 0 ||
			    wc_cmd_word(cmd, base + 21) != 0)
				validation->lights_attenuated = true;
		}
		if (!lights)
			return -EINVAL;
		validation->lights_loaded = lights;
		break;
	}
	case DRM_WILDCAT_CMD_STATE_LIGHTSTAGE:
		/* ABI 1.44: the Cougar lighting stage, see wildcat_drm.h. */
		if (n != 13 ||
		    hdr != WC_CG_PACKET_HEADER(9) ||
		    wc_cmd_word(cmd, off + 1) != WC_CG_ENVELOPE_OPEN_TOKEN ||
		    wc_cmd_word(cmd, off + 2) != WC_CG_ENVELOPE_OPEN ||
		    wc_cmd_word(cmd, off + 3) != WC_CG_WAIT ||
		    wc_cmd_word(cmd, off + 4) != wc_cmd_route_word(validation) ||
		    wc_cmd_word(cmd, off + 5) != WC_CG_LOAD_TEX_STAGE(2, 0xf) ||
		    (wc_cmd_word(cmd, off + 6) != WC_CG_LIGHT_STAGE &&
		     /* ABI 1.52: bit 31 is separate specular's stage half. */
		     wc_cmd_word(cmd, off + 6) != WC_CG_LIGHT_STAGE_SPECULAR) ||
		    wc_cmd_word(cmd, off + 7) != WC_CG_TEXOP_ADD ||
		    wc_cmd_word(cmd, off + 8) != WC_CG_TEXOP_SOURCE0 ||
		    wc_cmd_word(cmd, off + 9) != 0 ||
		    wc_cmd_word(cmd, off + 10) != WC_CG_PACKET_HEADER(2) ||
		    wc_cmd_word(cmd, off + 11) != WC_CG_ENVELOPE_CLOSE ||
		    wc_cmd_word(cmd, off + 12) != WC_CG_ENVELOPE_CLOSE_TOKEN)
			return -EINVAL;
		validation->sepspec_stage =
			wc_cmd_word(cmd, off + 6) == WC_CG_LIGHT_STAGE_SPECULAR;
		break;
	case DRM_WILDCAT_CMD_STATE_NORMALMATRIX:
		/* ABI 1.44: registers 84..92, nine floats, any values. */
		if (hdr != WC_TC_LOAD_NORMAL_MATRIX || n != 10)
			return -EINVAL;
		/* ABI 1.50: a texgen primitive requires this witness -- the
		 * accepted codes all transform the normal through it. */
		validation->normal_matrix = true;
		break;
	case DRM_WILDCAT_CMD_STATE_MATERIAL: {
		/*
		 * ABI 1.44.  __TCColorMaterial@002211f4's control word and the
		 * five GL_FRONT_AND_BACK current-attribute commands of
		 * __TCMaterialCmds@00233180 column 2: ambient (id 5, 3 floats),
		 * diffuse (6, 4), specular (7, 3), emission (8, 3), shininess
		 * (9, 1).  The ids are the ones GL_SPECULAR (0x1202) and
		 * GL_EMISSION (0x1600) select in __glMaterialfv_Current@000830ef
		 * and in Solaris' ogl_ifb_eval_materialfv, and the hardware
		 * confirmed them (docs/09-geometry-engine.md section 9.12: id 7 is scaled by the light's
		 * specular and (N.H)^shininess, id 8 is added as it is).
		 */
		u32 mask, m;
		static const u32 modes[] = { 0x01, 0x04, 0x05, 0x10, 0x40 };
		bool ok = false;

		if ((wc_cmd_word(cmd, off) & ~0xffu) != WC_TC_COLOR_MATERIAL ||
		    wc_cmd_word(cmd, off + 1) != 0)
			return -EINVAL;
		if (n == 21) {
			if (wc_cmd_word(cmd, off + 2) != WC_TC_MATERIAL_BOTH_AMBIENT ||
			    wc_cmd_word(cmd, off + 6) != WC_TC_MATERIAL_BOTH_DIFFUSE ||
			    wc_cmd_word(cmd, off + 11) != WC_TC_MATERIAL_BOTH_SPECULAR ||
			    wc_cmd_word(cmd, off + 15) != WC_TC_MATERIAL_BOTH_EMISSION ||
			    wc_cmd_word(cmd, off + 19) != WC_TC_MATERIAL_BOTH_SHININESS)
				return -EINVAL;
		} else if (n == 40) {
			/* ABI 1.48 two-sided: the both-faces set then the BACK
			 * overrides (__TCSetCurrentInVertex's nibble-4 ids). */
			if (wc_cmd_word(cmd, off + 2) != WC_TC_MATERIAL_BOTH_AMBIENT ||
			    wc_cmd_word(cmd, off + 6) != WC_TC_MATERIAL_BOTH_DIFFUSE ||
			    wc_cmd_word(cmd, off + 11) != WC_TC_MATERIAL_BOTH_SPECULAR ||
			    wc_cmd_word(cmd, off + 15) != WC_TC_MATERIAL_BOTH_EMISSION ||
			    wc_cmd_word(cmd, off + 19) != WC_TC_MATERIAL_BOTH_SHININESS ||
			    wc_cmd_word(cmd, off + 21) != WC_TC_MATERIAL_BACK_AMBIENT ||
			    wc_cmd_word(cmd, off + 25) != WC_TC_MATERIAL_BACK_DIFFUSE ||
			    wc_cmd_word(cmd, off + 30) != WC_TC_MATERIAL_BACK_SPECULAR ||
			    wc_cmd_word(cmd, off + 34) != WC_TC_MATERIAL_BACK_EMISSION ||
			    wc_cmd_word(cmd, off + 38) != WC_TC_MATERIAL_BACK_SHININESS)
				return -EINVAL;
		} else
			return -EINVAL;
		mask = wc_cmd_word(cmd, off) & 0xffu;
		if (!mask)
			ok = true;
		for (m = 0; m < ARRAY_SIZE(modes) && !ok; m++)
			ok = mask == modes[m] || mask == modes[m] << 1 ||
			     mask == (modes[m] | modes[m] << 1);
		if (!ok)
			return -EINVAL;
		validation->material_seen = true;
		break;
	}
	case DRM_WILDCAT_CMD_FLUSH_TRAILER:		/* 7-word PassThrough trailer */
		if (n != ARRAY_SIZE(wc_flush_trailer))
			return -EINVAL;
		for (i = 0; i < ARRAY_SIZE(wc_flush_trailer); i++)
			if (wc_cmd_word(cmd, off + i) != wc_flush_trailer[i])
				return -EINVAL;
		break;
	default:
		return -EINVAL;
	}
	validation->cursor = off + n;
	return 0;
}

static int wildcat_submit_draw(struct wildcat_device *wc, struct drm_file *file,
			       struct drm_wildcat_submit *a, u64 *seq)
{
	struct drm_wildcat_cmd_entry *entries;
	struct wc_cmd_validation validation = {};
	struct wc3d_target target;
	u64 target_generation;
	u32 words = a->command_words, i;
	u32 *cmd;
	int ret;

	mutex_lock(&wc->dma_mutex);
	/* The caller's own destination, not whichever is programmed right now:
	 * another file may hold the engine between here and wc_3d_submit(),
	 * which re-selects under the same generation. */
	if (file->minor->type == DRM_MINOR_RENDER && !wc_render_target_bound(wc, file)) {
		wc_dma_unlock(wc);
		return -EBUSY;
	}
	target = wc_3d_target_for_locked(wc, file);
	if (a->flags & DRM_WILDCAT_SUBMIT_X11_FRONT)
		target = wc->context3d.display_target;
	target_generation = wc_3d_target_generation_locked(wc, file);
	validation.color_only = wc_3d_target_color_only_locked(wc, file);
	validation.msaa_visual =
		wc->context3d.msaa_active && wc->context3d.msaa_owner == file;
	validation.msaa_samples = validation.msaa_visual ?
		wc->context3d.msaa_layout.samples : 0;
	wc_dma_unlock(wc);

	if (a->clear_color)
		return -EINVAL;
	if (!words || words > WC_SUBMIT_MAX_WORDS)
		return -EINVAL;
	if (!a->commands || (a->commands & 3))	/* the stream is 32-bit words */
		return -EINVAL;
	if (!a->entries ||
	    !a->num_entries || a->num_entries > DRM_WILDCAT_SUBMIT_MAX_ENTRIES)
		return -EINVAL;

	/*
	 * kvmalloc for the entry table only.  ABI 1.23 raised the ceiling to
	 * 1024 entries (16 KiB) and the count is client-controlled, so a
	 * vmalloc fallback is the right robustness trade there.
	 *
	 * It is emphatically NOT the right trade for the command copy below.
	 * That was briefly kvmalloc'd too, and a 4000-triangle single-draw
	 * frame went from 3.65 to 19.7 ms -- 5.4x -- because kvmalloc asks
	 * kmalloc with __GFP_NORETRY first and drops to vmalloc on the
	 * slightest resistance, and a ~96 KiB vmalloc per submission costs
	 * page-table setup and a TLB flush on sparc64 every time.  The command
	 * copy stays kmalloc, which is what it always was.
	 */
	entries = kvmalloc_array(a->num_entries, sizeof(*entries), GFP_KERNEL);
	if (!entries)
		return -ENOMEM;
	if (copy_from_user(entries, u64_to_user_ptr(a->entries),
			   (size_t)a->num_entries * sizeof(*entries))) {
		ret = -EFAULT;
		goto free_entries;
	}

	cmd = kmalloc((size_t)words * 4, GFP_KERNEL);
	if (!cmd) {
		ret = -ENOMEM;
		goto free_entries;
	}

	/*
	 * Read the stream from the client's own memory.  See the commentary on
	 * struct drm_wildcat_submit: this used to arrive as a GEM handle read
	 * through drm_gem_vmap, which on sparc64 is a second D-cache colour for
	 * the same pages and intermittently returned a stale word.  The client's
	 * address cannot be stale -- it is the alias whose stores we want -- and
	 * this needs no cache maintenance at all.
	 */
	if (copy_from_user(cmd, u64_to_user_ptr(a->commands),
			   (size_t)words * 4)) {
		ret = -EFAULT;
		goto free_cmd;
	}

	for (i = 0; i < a->num_entries; i++) {
		ret = wc_check_cmd_entry(&entries[i], cmd, words,
					 &target, wc, file,
					 &validation);
		if (ret) {
			u32 dbg_off = entries[i].offset_words;

			wc->draw_reject_entry++;
			wc->draw_reject_last_index = i;
			wc->draw_reject_last_type = entries[i].type;
			wc->draw_reject_last_hdr = dbg_off < words ?
				le32_to_cpu(*(const __le32 *)&cmd[dbg_off]) : 0;
			wc->draw_reject_last_ret = ret;
			/*
			 * Name the packet that was refused.  Without this the
			 * ioctl just returns -EINVAL and the client can only
			 * report "Invalid argument" for any of the ~90 checks
			 * in wc_check_cmd_entry(), which is not enough to tell
			 * a malformed stream from a client that merely
			 * disagrees with the current target.  The target is
			 * printed for that second case: a client holding a
			 * stale scanout size builds a viewport whose extent
			 * cannot match target->window_extent, and every draw
			 * is then rejected here.  _once, so a client that
			 * fails every draw cannot flood the log.
			 */
			drm_warn_once(&wc->drm,
				      "DRAW rejected: entry %u/%u type %u flags %#x offset %u words %u hdr %#08x (%d); target valid %u %ux%u extent %#08x\n",
				      i, a->num_entries, entries[i].type,
				      entries[i].flags, dbg_off,
				      entries[i].words,
				      dbg_off < words ?
				      le32_to_cpu(*(const __le32 *)&cmd[dbg_off]) : 0,
				      ret,
				      target.valid, target.width, target.height,
				      target.window_extent);
			goto free_cmd;
		}
	}
	if (validation.cursor != words ||
	    validation.expected_vertex_mode ||
	    entries[a->num_entries - 1].type != DRM_WILDCAT_CMD_FLUSH_TRAILER) {
		/* Entries tile the stream, and every DRAW ends at the proved
		 * Solaris/RHEL fragment flush/idle boundary. */
		wc->draw_reject_tail++;
		wc->draw_reject_last_index = a->num_entries;
		wc->draw_reject_last_type = validation.expected_vertex_mode ? 0xee : 0xcc;
		wc->draw_reject_last_hdr = validation.cursor;
		wc->draw_reject_last_ret = -EINVAL;
		ret = -EINVAL;
		goto free_cmd;
	}

	/* wc_3d_submit() authorizes the file and retires an armed fast-clear tag
	 * under one lock before queuing the draw.  See
	 * docs/12-buffers-and-presentation.md sections 12.4.6 and 12.10.5. */
	ret = wc_3d_submit(wc, file, cmd, words, target_generation,
			   validation.msaa_visual,
			   validation.required_execute_function ?: WC_TC_EXEC_TRI,
			   validation.msctrl,
			   a->flags & DRM_WILDCAT_SUBMIT_X11_FRONT, seq);
	if (ret) {
		wc->draw_reject_build++;
		wc->draw_reject_last_index = 0xffff;
		wc->draw_reject_last_type = 0xbb;
		wc->draw_reject_last_hdr = validation.required_execute_function;
		wc->draw_reject_last_ret = ret;
	}

free_cmd:
	kfree(cmd);
free_entries:
	kvfree(entries);
	return ret;
}

static int wildcat_submit_ioctl(struct drm_device *dev, void *data,
				struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_submit *a = data;
	/* The whole handler, from its first line: the client measured 100 ms in
	 * this ioctl for a SWAP whose body times at 41 us, so the question is
	 * whether the gap is inside the handler at all. */
	ktime_t entry = ktime_get();
	u64 seq = 0;
	bool hidden_file;
	int ret;

	if (a->size != sizeof(*a))
		return -EINVAL;
	if (a->flags && a->op != DRM_WILDCAT_SUBMIT_DOUBLE_BUFFER) {
		if (a->op != DRM_WILDCAT_SUBMIT_DRAW ||
		    a->flags != DRM_WILDCAT_SUBMIT_X11_FRONT)
			return -EINVAL;
		if (!drm_is_current_master(file))
			return -EACCES;
	}
	if (!wc->truecolor || !wc->width || !wc->height)
		return -EOPNOTSUPP;	/* no established IMAGE0 surface */
	if (READ_ONCE(wc->context3d.msaa_active) &&
	    READ_ONCE(wc->context3d.msaa_owner) != file)
		return -EBUSY;
	/*
	 * ABI 1.58/1.63.  A render node may DRAW, FINISH and FRAME; the rest of this
	 * ioctl is not safe to hand it, and the reasons are specific:
	 *
	 *   CLEAR falls through to wc_2d_op() when the context is not
	 *     double buffered -- which is always, for an explicit target --
	 *     and that path has no ownership gate at all: it would clear the
	 *     whole screen.  A render client clears with
	 *     DRM_IOCTL_WILDCAT_CLEAR, which is gated.
	 *   DOUBLE_BUFFER changes scanout buffering, which is device-global.
	 *   SWAP can select the displayed IMAGE, i.e. present.
	 *
	 * DRAW needs no special case here because wc_3d_submit() already
	 * runs wc_3d_display_write_allowed_locked(), and FINISH has no
	 * destination -- it drains and publishes a sequence.
	 */
	if (file->minor && file->minor->type == DRM_MINOR_RENDER &&
	    a->op != DRM_WILDCAT_SUBMIT_DRAW &&
	    a->op != DRM_WILDCAT_SUBMIT_FINISH &&
	    a->op != DRM_WILDCAT_SUBMIT_FRAME)
		return -EACCES;

	switch (a->op) {
	case DRM_WILDCAT_SUBMIT_DRAW:
		ret = wildcat_submit_draw(wc, file, a, &seq);
		break;
	case DRM_WILDCAT_SUBMIT_CLEAR:
		if (a->commands || a->command_words ||
		    a->num_entries || a->entries)
			return -EINVAL;
		if (READ_ONCE(((struct wildcat_file *)file->driver_priv)->x11_suspended))
			return -EACCES;
		if (READ_ONCE(wc->context3d.double_buffered))
			ret = wc_3d_clear(wc, file, WC3D_CLEAR_COLOR,
					  wc_xrgb_to_rlow(WC_RGBA8_A_MASK |
							 a->clear_color), 0,
					  U32_MAX, false, 0, &seq);
		else
			ret = wc_2d_op(wc, file, false, 0, 0,
				       wc->width, wc->height, 0, 0,
				       wc_xrgb_to_rlow(a->clear_color), &seq);
		break;
	case DRM_WILDCAT_SUBMIT_DOUBLE_BUFFER: {
		struct wildcat_file *priv = file->driver_priv;
		bool enable = a->flags & DRM_WILDCAT_DOUBLE_BUFFER_ENABLE;
		bool hidden = a->flags & DRM_WILDCAT_DOUBLE_BUFFER_HIDDEN;
		bool claimed = false;
		bool released = false;
		bool revoked_during_enable = false;
		bool contended = false;
		bool was_hidden;

		if (a->flags & ~(DRM_WILDCAT_DOUBLE_BUFFER_ENABLE |
				 DRM_WILDCAT_DOUBLE_BUFFER_HIDDEN))
			return -EINVAL;
		if (hidden && !enable)
			return -EINVAL;
		if (a->commands || a->command_words ||
		    a->num_entries || a->entries || a->clear_color)
			return -EINVAL;
		/* Fullscreen exit is an ownership boundary even if userspace omitted
		 * the explicit REVOKE (crash/error paths). */
		if (!enable)
			wc_scanout_lease_drop_file(wc, file);
		mutex_lock(&wc->dma_mutex);
		if (priv->x11_suspended) {
			if (!enable)
				wc_3d_hidden_draw_remove(wc, file);
			wc_dma_unlock(wc);
			return enable ? -EACCES : 0;
		}
		if ((wc->context3d.msaa_active &&
		     wc->context3d.msaa_owner != file) ||
		    (wc->context3d.accum_owner &&
		     wc->context3d.accum_owner != file)) {
			wc_dma_unlock(wc);
			return -EBUSY;
		}
		was_hidden = wc_3d_hidden_draw_has(wc, file);
		if (enable && !hidden && priv->x11_client && !priv->x11_granted) {
			wc_dma_unlock(wc);
			return -EACCES;
		}
		/*
		 * ABI 1.55 hidden draw: no ownership, any number of holders.
		 * The request only records the file; the hardware change is
		 * whatever wc_3d_settle_buffering() finds necessary.
		 */
		if (hidden) {
			if (wc->context3d.double_buffer_owner &&
			    wc->context3d.double_buffer_owner != file) {
				wc_dma_unlock(wc);
				return -EBUSY;
			}
			if (was_hidden) {
				wc_dma_unlock(wc);
				return 0;
			}
			/* Decide before joining: another member already draws
			 * into the band, so this file cannot share it. */
			contended = wc->context3d.hidden_draw_count != 0;
			ret = wc_3d_hidden_draw_add(wc, file);
			if (!ret && wc->context3d.double_buffer_owner == file) {
				wc->context3d.double_buffer_owner = NULL;
				released = true;
			}
			wc_dma_unlock(wc);
			if (ret)
				return ret;
			ret = wc_3d_settle_buffering(wc);
			if (ret) {
				mutex_lock(&wc->dma_mutex);
				wc_3d_hidden_draw_remove(wc, file);
				wc_dma_unlock(wc);
			}
			if (!ret && released)
				wildcat_restore_scanout(wc);
			if (!ret && contended)
				a->flags |= DRM_WILDCAT_DOUBLE_BUFFER_CONTENDED;
			break;
		}
		if (!enable && was_hidden) {
			/* A hidden file releasing: never touches an owner. */
			wc_3d_hidden_draw_remove(wc, file);
			if (wc->context3d.accum_owner == file) {
				wc->context3d.accum_owner = NULL;
				wc->context3d.accum_cookie = 0;
			}
			wc_dma_unlock(wc);
			ret = wc_3d_settle_buffering(wc);
			break;
		}
		/*
		 * One owner at a time, exactly like the texture slot: two
		 * clients disagreeing about buffering would each see the
		 * other's frames.
		 */
		if (wc->context3d.double_buffer_owner &&
		    wc->context3d.double_buffer_owner != file) {
			wc_dma_unlock(wc);
			return -EBUSY;
		}
		if (enable && wc->context3d.hidden_draw_count >
		    (was_hidden ? 1 : 0)) {
			wc_dma_unlock(wc);
			return -EBUSY;
		}
		/* A hidden file becoming the owner (window grown to the screen). */
		if (enable && was_hidden)
			wc_3d_hidden_draw_remove(wc, file);
		/* Claim before dropping the mutex for the ordered hardware change.
		 * Claiming afterwards let two files both observe NULL and race an
		 * idempotent enable, with the last one silently stealing ownership. */
		if (enable && !wc->context3d.double_buffer_owner) {
			wc->context3d.double_buffer_owner = file;
			claimed = true;
		}
		wc_dma_unlock(wc);
		/* An owner's disable must not strand hidden files single-
		 * buffered: settle against what remains rather than force it. */
		if (enable)
			ret = wc_3d_set_double_buffer(wc, true);
		else {
			mutex_lock(&wc->dma_mutex);
			if (wc->context3d.double_buffer_owner == file) {
				wc->context3d.double_buffer_owner = NULL;
				released = true;
			}
			wc_dma_unlock(wc);
			ret = wc_3d_settle_buffering(wc);
		}
		mutex_lock(&wc->dma_mutex);
		if (!ret && enable && wc->context3d.double_buffer_owner != file) {
			/* The X master revoked the claim while the hardware
			 * transition ran unlocked. Do not reinstate it. */
			revoked_during_enable = true;
			ret = -EACCES;
		}
		if (!ret) {
			/*
			 * A buffering-policy change selects a different colour image;
			 * Mesa's framebuffer bind invalidates the matching mirror.
			 */
			if (wc->context3d.accum_owner == file) {
				wc->context3d.accum_owner = NULL;
				wc->context3d.accum_cookie = 0;
			}
		} else if (claimed && wc->context3d.double_buffer_owner == file) {
			wc->context3d.double_buffer_owner = NULL;
		}
		wc_dma_unlock(wc);
		if (revoked_during_enable && !wc_3d_settle_buffering(wc))
			wildcat_restore_scanout(wc);
		if (!ret && released)
			wildcat_restore_scanout(wc);
		break;
	}
	case DRM_WILDCAT_SUBMIT_SWAP:
		if (a->commands || a->command_words ||
		    a->num_entries || a->entries || a->clear_color)
			return -EINVAL;
		/*
		 * ABI 1.55: a hidden-draw file never presents.  Its SWAP is the
		 * render-finished boundary only; selecting IMAGE1 for display
		 * would put its band on the glass and hide X's IMAGE0.
		 */
		mutex_lock(&wc->dma_mutex);
		hidden_file = wc_3d_hidden_draw_has(wc, file);
		wc_dma_unlock(wc);
		if (READ_ONCE(wc->context3d.double_buffered) && !hidden_file) {
			ret = wc_3d_swap(wc, file, &seq);
			break;
		}
		if (!wc->context3d.target.explicit_base) {
			/*
			 * A display target renders straight into the scanned-out
			 * buffer, so there is nothing to copy or flip: once the
			 * fragment pipeline has drained, the image is on screen.
			 * SWAP is therefore exactly the render-finished boundary.
			 */
			ret = wc_3d_render_finish(wc, file, &seq);
			break;
		}
		/*
		 * A private pbuffer target is not presented by this milestone.
		 * Snapshot the latest assigned sequence under the producer mutex;
		 * WAIT supplies the asynchronous DMA-consumption barrier.
		 */
		mutex_lock(&wc->dma_mutex);
		if (READ_ONCE(wc->dma_stopping))
			ret = -ENODEV;
		else if (wc_engine_is_wedged(wc))
			ret = -EIO;
		else {
			seq = wc->submit_seq_next;
			ret = 0;
		}
		wc_dma_unlock(wc);
		break;
	case DRM_WILDCAT_SUBMIT_FINISH:
		/*
		 * Drain the fragment pipeline for everything submitted so far and
		 * publish the render-finished point.  The returned sequence is what
		 * WAIT | DRM_WILDCAT_WAIT_RENDER must be given.
		 */
		if (a->commands || a->command_words ||
		    a->num_entries || a->entries || a->clear_color)
			return -EINVAL;
		ret = wc_3d_render_finish(wc, file, &seq);
		break;
	case DRM_WILDCAT_SUBMIT_FRAME:
		/*
		 * FINISH is a generic GL synchronization primitive and is also used
		 * while uploading resources.  Only FRAME means that the producer has
		 * reached its window-system swap boundary and that a scanout lease may
		 * stop further rendering until the compositor presents this image.
		 */
		if (!file->minor || file->minor->type != DRM_MINOR_RENDER)
			return -EACCES;
		if (a->commands || a->command_words ||
		    a->num_entries || a->entries || a->clear_color)
			return -EINVAL;
		ret = wc_3d_frame_finish(wc, file, &seq);
		break;
	default:
		return -EINVAL;
	}
	if (a->op == DRM_WILDCAT_SUBMIT_SWAP) {
		wc->swap_handler_count++;
		wc->swap_handler_ns += ktime_to_ns(ktime_sub(ktime_get(), entry));
	}
	if (ret)
		return ret;
	a->out_sequence = seq;
	return 0;
}

static u32 wc_depth_unorm_to_native(u32 depth)
{
	/*
	 * RHEL3 initializes both dwDepthMaxValue and dDepthScale to
	 * 0xffffff00, independent of the requested visual depth size.
	 * Round a UAPI UNORM32 value to that exact native range without FP.
	 */
	return div_u64((u64)depth * (unsigned long long)WC_CG_DEPTH_MAX_VALUE + 0x7fffffffULL,
		       U32_MAX);
}

static int wildcat_clear_ioctl(struct drm_device *dev, void *data,
			       struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_clear *a = data;
	u32 valid = DRM_WILDCAT_CLEAR_COLOR | DRM_WILDCAT_CLEAR_DEPTH |
		    DRM_WILDCAT_CLEAR_STENCIL;
	u32 valid_flags = DRM_WILDCAT_CLEAR_COLOR_MASK_VALID |
			  DRM_WILDCAT_CLEAR_ALPHA_BUFFER;
	u32 color = 0;
	u32 color_mask = 0;
	u32 depth = 0;
	u32 stencil_word = 0;
	bool alpha_buffer = false;
	u64 seq = 0;
	int ret;

	if (READ_ONCE(wc->context3d.msaa_active) &&
	    READ_ONCE(wc->context3d.msaa_owner) != file)
		return -EBUSY;
	/*
	 * ABI 1.34 grew the struct by two words.  A pre-1.34 caller passes the
	 * old size and DRM zero-fills the tail, so its `stencil`/`stencil_mask`
	 * read as 0 and the checks below hold with no special case beyond
	 * accepting the size.
	 */
	if ((a->size != sizeof(*a) &&
	     a->size != DRM_WILDCAT_CLEAR_SIZE_ABI_1_33) ||
	    (a->flags & ~valid_flags) ||
	    !a->buffers || (a->buffers & ~valid))
		return -EINVAL;
	if ((a->flags || a->color_mask) && !READ_ONCE(param_alpha_buffer))
		return -EINVAL;
	if (!(a->flags & DRM_WILDCAT_CLEAR_COLOR_MASK_VALID) && a->color_mask)
		return -EINVAL;
	if (!(a->buffers & DRM_WILDCAT_CLEAR_COLOR) &&
	    (a->color || a->color_mask || a->flags))
		return -EINVAL;
	if (!(a->buffers & DRM_WILDCAT_CLEAR_DEPTH) && a->depth)
		return -EINVAL;
	/*
	 * The stencil planes are 8 bits (the modeset allocates one byte per
	 * pixel at CG_STENBUFBASE), and CG_STEN holds the value in bits 7:0 and
	 * the write-enable mask in 15:8.  A zero mask writes nothing, which is
	 * a clear request that does not clear -- refuse it rather than issue a
	 * DMA that cannot have an effect.
	 */
	if (a->buffers & DRM_WILDCAT_CLEAR_STENCIL) {
		if (a->stencil > 0xff || a->stencil_mask > 0xff ||
		    !a->stencil_mask)
			return -EINVAL;
		stencil_word = a->stencil | (a->stencil_mask << 8);
	} else if (a->stencil || a->stencil_mask) {
		return -EINVAL;
	}
	if (!wc->truecolor || !wc->width || !wc->height)
		return -EOPNOTSUPP;

	if (a->buffers & DRM_WILDCAT_CLEAR_COLOR) {
		alpha_buffer = a->flags & DRM_WILDCAT_CLEAR_ALPHA_BUFFER;
		color_mask = a->flags & DRM_WILDCAT_CLEAR_COLOR_MASK_VALID ?
			     a->color_mask : U32_MAX;
		if (!wc_rgba_byte_mask_valid(color_mask))
			return -EINVAL;
		color = a->color;
		if (!alpha_buffer) {
			color |= WC_RGBA8_A_MASK;
			color_mask |= WC_RGBA8_A_MASK;
		}
		color = wc_xrgb_to_rlow(color);
		color_mask = wc_xrgb_to_rlow(color_mask);
	}
	if (a->buffers & DRM_WILDCAT_CLEAR_DEPTH)
		depth = wc_depth_unorm_to_native(a->depth);
	ret = wc_3d_clear(wc, file, a->buffers, color, depth, color_mask,
			  alpha_buffer, stencil_word, &seq);
	if (ret)
		return ret;
	a->out_sequence = seq;
	return 0;
}

static int wildcat_accum_ioctl(struct drm_device *dev, void *data,
			       struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_accum *a = data;
	s32 clear[4] = {
		a->clear_red, a->clear_green, a->clear_blue, a->clear_alpha,
	};
	u32 color_mask = 0;
	bool alpha_buffer;
	u64 seq = 0;
	int i, ret;

	if (a->size != sizeof(*a) || !a->context_cookie ||
	    (a->flags & ~(DRM_WILDCAT_ACCUM_ALPHA_BUFFER |
			 DRM_WILDCAT_ACCUM_RELEASE)) ||
	    a->op > DRM_WILDCAT_ACCUM_ADD)
		return -EINVAL;
	if (a->flags & DRM_WILDCAT_ACCUM_RELEASE) {
		if (a->flags != DRM_WILDCAT_ACCUM_RELEASE || a->op || a->x ||
		    a->y || a->width || a->height || a->factor_bits ||
		    a->clear_red || a->clear_green || a->clear_blue ||
		    a->clear_alpha || a->color_mask || a->out_sequence)
			return -EINVAL;
		wc_3d_accum_release(wc, file, a->context_cookie);
		return 0;
	}
	if (!a->width || !a->height || a->out_sequence)
		return -EINVAL;
	alpha_buffer = a->flags & DRM_WILDCAT_ACCUM_ALPHA_BUFFER;
	if (alpha_buffer && !READ_ONCE(param_alpha_buffer))
		return -EINVAL;
	if (!wc->truecolor)
		return -EOPNOTSUPP;

	if (a->op == DRM_WILDCAT_ACCUM_CLEAR) {
		if (a->factor_bits || a->color_mask)
			return -EINVAL;
		for (i = 0; i < ARRAY_SIZE(clear); i++)
			if (clear[i] < -32767 || clear[i] > 32767)
				return -EINVAL;
	} else {
		for (i = 0; i < ARRAY_SIZE(clear); i++)
			if (clear[i])
				return -EINVAL;
		if (a->op == DRM_WILDCAT_ACCUM_RETURN) {
			if (!wc_rgba_byte_mask_valid(a->color_mask))
				return -EINVAL;
			color_mask = a->color_mask;
			if (!alpha_buffer)
				color_mask |= WC_RGBA8_A_MASK;
			color_mask = wc_xrgb_to_rlow(color_mask);
		} else if (a->color_mask) {
			return -EINVAL;
		}
	}

	ret = wc_3d_accum(wc, file, a->context_cookie, a->op,
			  a->factor_bits, clear, color_mask, alpha_buffer, a->x, a->y,
			  a->width, a->height, &seq);
	if (ret)
		return ret;
	a->out_sequence = seq;
	return 0;
}

/* ---- texture memory: the block allocator (ABI 1.15) ---------------------- */
/*
 * The vendor allocator's degenerate, level-0-only case.  Every rule here has a
 * citation in docs/11-textures.md section 11.3:
 *
 *  - one block is 2048 bytes and `address` counts 4-byte units, so a block is
 *    WC_TEX_BLOCK_ADDRS address units (section 1);
 *  - the pool starts as one extent {address 0, size >> 11}, exactly what
 *    C3InitTextureMachine@00025aa8 seeds each Cougar's free list with;
 *  - splitting is at plain block granularity from either end, so best fit needs
 *    no alignment beyond the block;
 *  - freeing coalesces against both neighbours (CGTexReturnToFreeList@000258ac).
 *
 * Best fit rather than first fit for the same reason the vendor scans for the
 * smallest sufficient block: a texture working set is a mix of sizes, and first
 * fit chops the large extents that the large textures need.
 *
 * Caller holds dma_mutex throughout -- the same lock the upload path takes, so
 * an allocation cannot be freed underneath a transfer.
 */
static bool wc_tex_pool_ready(const struct wildcat_device *wc)
{
	return wc->tex.total_blocks != 0;
}

/*
 * How much texture memory each Cougar has, from the board strap.
 *
 * PER COUGAR, not per board.  C3InitTextureMachine@00025aa8 seeds EVERY Cougar's
 * free list with the whole `dwTextureMemorySize >> 11` and nothing anywhere
 * divides by numCougars, so the value the DDX derives is one Cougar's private
 * texture memory.  On this two-Cougar board that reads 128 MB, and the XVR-1200
 * is specified with 256 MB of texture memory
 * (docs.oracle.com/cd/E19125-01/xvr1200.acc/816-7386-12 chapter 1) -- 2 x 128 MB,
 * which is what confirms the reading.  The same document's 128 MB frame buffer
 * matches the VRAM strap at 0x32d0 independently.
 *
 * The extra 128 MB is NOT reachable as extra capacity here, and that is a
 * property of the allocation mode rather than a limitation we chose: in
 * allocMode 0 the layout is MIRRORED -- one allocation is tracked on Cougar 0
 * and the texels are broadcast to both Cougars at the SAME address
 * (allocMask 1 / loadMask 3, docs/11-textures.md section 11.2.2), and
 * both Cougars rasterise. Using the two halves as one 256 MB space is the
 * vendor's local/split mode, which C3SwitchTextureAllocMode@00026424 reaches and
 * this driver deliberately does not (docs/11-textures.md section 11.3).
 *
 * Transcribed from WCDetermineWildcat4Configuration@00010d59, which reads the
 * config header at BAR1+0x32a0 and switches on `(byte[0x40] >> 2) & 0xf`.  The
 * gaps and the two-codes-one-size pairs are the vendor's, verbatim; an
 * unrecognised nibble makes the DDX fail its probe outright, and we treat it as
 * "no pool" for the same reason -- guessing here would hand out addresses past
 * the end of real memory.  See docs/11-textures.md section 11.3.
 */
static u32 wc_texmem_from_strap(u8 strap)
{
	switch ((strap >> 2) & 0xf) {
	case 0x4:		return SZ_16M;	/*  16 MB */
	case 0x8:		return SZ_32M;	/*  32 MB */
	case 0x9: case 0xc:	return SZ_64M;	/*  64 MB */
	case 0xa: case 0xd:	return SZ_128M;	/* 128 MB */
	case 0xe:		return SZ_256M;	/* 256 MB */
	default:		return 0;
	}
}

/*
 * Use both texture banks by default.  Keep the old knob as a recovery switch:
 * zero restricts the pool to bank 0, while one exposes both 64 MiB banks of an
 * XVR-1200 Cougar.
 *
 * Solaris jfb's ifb_ioctl_tex_alloc@0010b390 is the authoritative XVR producer:
 * it allocates from two independent resource maps and stores
 *
 *     bank-local dword offset | (bank << 31)
 *
 * in the texture header.  ifb_ioctl_tex_free@0010bbb0 extracts bit 31, masks it
 * off, and returns that local offset to the selected map.  The old experimental
 * path retained the linear half-span bit in the low 31 bits; that malformed
 * bank-1 address explains why high-address upload/readback worked while sampling
 * failed.  See docs/06-dma-and-memory.md section 6.11.
 */
int param_tex_upper_half = 1;
module_param_named(tex_upper_half, param_tex_upper_half, int, 0444);
MODULE_PARM_DESC(tex_upper_half, "Use both texture banks (default 1); 0 restricts allocations to bank 0");

/*
 * Allocate from the TOP of the pool instead of the bottom.  Diagnostic: with
 * tex_upper_half=1 it puts even the first texture in bank 1, so an ordinary
 * sampled draw reads through a bit-31 address.  Nothing else needs it --
 * packing low is the right default because it keeps large extents contiguous.
 */
int param_tex_alloc_high;
module_param_named(tex_alloc_high, param_tex_alloc_high, int, 0644);
/* ABI 1.54 bank alternation for mip levels; 0 = pack low as before (A/B). */
int param_tex_level_bank = 1;
module_param_named(tex_level_bank, param_tex_level_bank, int, 0644);
/* 0 = a map never crosses the texture bank boundary (default); 1 = the old
 * boundary-blind best fit, for an A/B (docs/11-textures.md section 11.3.3). */
int param_tex_allow_straddle;
module_param_named(tex_allow_straddle, param_tex_allow_straddle, int, 0644);
MODULE_PARM_DESC(tex_allow_straddle, "0=never place a texture across the bank boundary (default), 1=the old boundary-blind fit (A/B only)");
MODULE_PARM_DESC(tex_level_bank, "1=consecutive mip levels alternate texture banks (default, ABI 1.54), 0=pack low");
MODULE_PARM_DESC(tex_alloc_high, "1=carve allocations from the top of texture memory (diagnostic: forces bank-1 addresses), 0=pack low (default)");

/*
 * How much of it the allocator will use.
 *
 * Both banks are enabled by default now that Solaris jfb closes the bit-31
 * producer/consumer chain.  tex_upper_half=0 remains an explicit recovery mode.
 * A strap this driver does not recognise falls back to the smallest size the
 * vendor DDX can report (or half of it in recovery mode).
 */
static u32 wc_texmem_usable(const struct wildcat_device *wc)
{
	u32 fitted = wc->tex_mem_bytes ? wc->tex_mem_bytes :
					 WC_TEX_POOL_BYTES_MIN;

	return READ_ONCE(param_tex_upper_half) ? fitted : fitted / 2;
}

/* Convert the allocator's linear dword address into jfb's hardware encoding. */
static u32 wc_tex_encode_address(const struct wildcat_device *wc, u32 logical)
{
	if (wc->tex_wrap_bit && logical >= wc->tex_wrap_bit)
		return WC_TEX_ADDRESS_BANK1 | (logical - wc->tex_wrap_bit);
	return logical;
}

/* Recover the linear allocator address and reject non-canonical bank offsets. */
static bool wc_tex_decode_address(const struct wildcat_device *wc, u32 address,
				  u32 *logical)
{
	u32 local = address & WC_TEX_ADDRESS_LOCAL_MASK;

	if (!wc->tex_wrap_bit) {
		if (address & WC_TEX_ADDRESS_BANK1)
			return false;
		*logical = local;
		return true;
	}
	if (local >= wc->tex_wrap_bit)
		return false;
	*logical = local + ((address & WC_TEX_ADDRESS_BANK1) ? wc->tex_wrap_bit : 0);
	return true;
}

static void wc_tex_pool_init(struct wildcat_device *wc, u32 usable_bytes)
{
	struct wc_tex_extent *e;

	INIT_LIST_HEAD(&wc->tex.allocs);
	INIT_LIST_HEAD(&wc->tex.free);
	wc->tex.total_blocks = 0;
	wc->tex.free_blocks = 0;
	wc->tex.num_allocs = 0;
	wc->tex.peak_used_blocks = 0;
	if (usable_bytes < (1u << WC_TEX_BLOCK_BYTES_LOG2))
		return;
	e = kzalloc(sizeof(*e), GFP_KERNEL);
	if (!e)
		return;
	e->address = 0;
	e->blocks = usable_bytes >> WC_TEX_BLOCK_BYTES_LOG2;
	wc->tex.pby_block = kvcalloc(e->blocks, sizeof(*wc->tex.pby_block),
				     GFP_KERNEL);
	if (!wc->tex.pby_block) {
		kfree(e);
		return;			/* total_blocks stays 0: no pool */
	}
	list_add(&e->link, &wc->tex.free);
	wc->tex.total_blocks = e->blocks;
	wc->tex.free_blocks = e->blocks;
}

static void wc_tex_pool_fini(struct wildcat_device *wc)
{
	struct wc_tex_extent *e, *et;
	struct wc_tex_alloc *al, *alt;

	/* Against the snapshot reaper, which runs under dma_mutex. */
	mutex_lock(&wc->dma_mutex);
	list_for_each_entry_safe(al, alt, &wc->tex.allocs, link) {
		wc_snapshot_unlink(wc, al);
		list_del(&al->link);
		kfree(al);
	}
	list_for_each_entry_safe(e, et, &wc->tex.free, link) {
		list_del(&e->link);
		kfree(e);
	}
	kvfree(wc->tex.pby_block);
	wc->tex.pby_block = NULL;
	wc->tex.total_blocks = 0;
	wc->tex.free_blocks = 0;
	wc->tex.num_allocs = 0;
	wc->tex.orphans = 0;
	wc_dma_unlock(wc);
	/* No link is left, so nothing can schedule the reaper again. */
	cancel_work_sync(&wc->snapshot_reap_work);
}

/*
 * Standard DRM memory accounting.  Texture RAM is the card's allocatable VRAM
 * pool; framebuffer storage is fixed-function scanout storage and is not handed
 * to GEM clients.  Match amdgpu's established byte-valued sysfs ABI so desktop
 * monitors do not need to parse Wildcat's detailed debugfs report.
 *
 * These attributes live on the PCI device.  /sys/class/drm/cardN/device is a
 * symlink to it, yielding the conventional paths:
 *
 *   mem_info_vram_total
 *   mem_info_vram_used
 */
static ssize_t mem_info_vram_total_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	struct drm_device *drm = dev_get_drvdata(dev);
	struct wildcat_device *wc;
	u64 bytes;

	if (!drm)
		return -ENODEV;
	wc = to_wildcat(drm);
	mutex_lock(&wc->dma_mutex);
	bytes = (u64)wc->tex.total_blocks << WC_TEX_BLOCK_BYTES_LOG2;
	wc_dma_unlock(wc);
	return sysfs_emit(buf, "%llu\n", bytes);
}

static ssize_t mem_info_vram_used_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	struct drm_device *drm = dev_get_drvdata(dev);
	struct wildcat_device *wc;
	u64 bytes;

	if (!drm)
		return -ENODEV;
	wc = to_wildcat(drm);
	mutex_lock(&wc->dma_mutex);
	bytes = (u64)(wc->tex.total_blocks - wc->tex.free_blocks) <<
		WC_TEX_BLOCK_BYTES_LOG2;
	wc_dma_unlock(wc);
	return sysfs_emit(buf, "%llu\n", bytes);
}

static DEVICE_ATTR_RO(mem_info_vram_total);
static DEVICE_ATTR_RO(mem_info_vram_used);

static struct attribute *wc_mem_info_attrs[] = {
	&dev_attr_mem_info_vram_total.attr,
	&dev_attr_mem_info_vram_used.attr,
	NULL,
};

static const struct attribute_group wc_mem_info_group = {
	.attrs = wc_mem_info_attrs,
};

static void wc_mem_info_unregister(struct pci_dev *pdev,
				   struct wildcat_device *wc)
{
	if (!wc->mem_info_sysfs)
		return;
	sysfs_remove_group(&pdev->dev.kobj, &wc_mem_info_group);
	wc->mem_info_sysfs = false;
}

/*
 * Best fit; on a tie the lowest address, so the pool stays packed low.
 *
 * tex_alloc_high inverts both: the highest-address extent wins a tie and the
 * allocation is carved off its TOP.  It remains useful for forcing bank-1 test
 * coverage; ordinary allocation packs bank 0 before bank 1.
 */
/*
 * Carve `blocks` from the part of the free list that lies in texture bank
 * `bank`, best fit, never crossing the bank boundary.  The two banks are
 * separately addressed -- bank 1 is bit 31 plus an offset that restarts at 0
 * (wc_tex_encode_address) -- so a map that starts in bank 0 and runs past its
 * end has no valid encoding for its tail.
 */
static int wc_tex_pool_take_in_bank(struct wildcat_device *wc, u32 blocks,
				    int bank, u32 *out_addr)
{
	const u32 need = blocks * WC_TEX_BLOCK_ADDRS;
	struct wc_tex_extent *e, *best = NULL, *right = NULL;
	u32 best_len = 0, best_start = 0, lo, hi, start, end;

	list_for_each_entry(e, &wc->tex.free, link) {
		u32 elo = e->address;
		u32 ehi = e->address + e->blocks * WC_TEX_BLOCK_ADDRS;
		u32 wlo = bank ? max(elo, wc->tex_wrap_bit) : elo;
		u32 whi = bank ? ehi : min(ehi, wc->tex_wrap_bit);

		if (whi <= wlo || whi - wlo < need)
			continue;
		if (!best || whi - wlo < best_len) {
			best = e;
			best_len = whi - wlo;
			best_start = wlo;
		}
	}
	if (!best)
		return -ENOSPC;

	lo = best->address;
	hi = lo + best->blocks * WC_TEX_BLOCK_ADDRS;
	start = best_start;
	end = start + need;
	if (start != lo && end != hi) {
		right = kzalloc(sizeof(*right), GFP_KERNEL);
		if (!right)
			return -ENOMEM;
		right->address = end;
		right->blocks = (hi - end) / WC_TEX_BLOCK_ADDRS;
	}
	if (start == lo && end == hi) {
		list_del(&best->link);
		kfree(best);
	} else if (start == lo) {
		best->address = end;
		best->blocks -= blocks;
	} else if (end == hi) {
		best->blocks -= blocks;
	} else {
		best->blocks = (start - lo) / WC_TEX_BLOCK_ADDRS;
		list_add(&right->link, &best->link);
	}
	*out_addr = start;
	return 0;
}

/* The block the plain best fit below would pick, or NULL: read-only. */
static struct wc_tex_extent *wc_tex_pool_plain_fit(struct wildcat_device *wc,
						   u32 blocks)
{
	struct wc_tex_extent *e, *best = NULL;

	list_for_each_entry(e, &wc->tex.free, link)
		if (e->blocks >= blocks &&
		    (!best || (param_tex_alloc_high ? e->blocks <= best->blocks
						    : e->blocks < best->blocks)))
			best = e;
	return best;
}

static void wc_tex_pool_note_used(struct wildcat_device *wc, u32 blocks)
{
	wc->tex.free_blocks -= blocks;
	if (wc->tex.total_blocks - wc->tex.free_blocks > wc->tex.peak_used_blocks)
		wc->tex.peak_used_blocks =
			wc->tex.total_blocks - wc->tex.free_blocks;
}

static int wc_tex_pool_take(struct wildcat_device *wc, u32 blocks,
			    int prefer_bank, u32 *out_addr)
{
	struct wc_tex_extent *best;
	int ret;

	if (!blocks || blocks > wc->tex.free_blocks)
		return -ENOSPC;
	/*
	 * ABI 1.54: a mip level asks for bank (level & 1), so consecutive
	 * levels alternate banks and a trilinear fetch reads its two levels
	 * from two banks -- the vendor's own placement rule
	 * (C3TexAllocateBlock@00027094 prefers a block whose masked address
	 * differs from the previous level's).  Best fit within the preferred
	 * bank; then within the other one.
	 *
	 * Never the plain fit below with two banks.  It ignores the boundary,
	 * so once bank 0 is full of level-0 maps it can hand a large map -- an
	 * 8 MiB 2048x1024 snapshot -- an extent running from the end of bank 0
	 * into bank 1: a map whose tail has no address (docs/11-textures.md
	 * section 11.2.4).  tex_allow_straddle=1 restores the old fit for an A/B.
	 */
	if (wc->tex_wrap_bit && !param_tex_alloc_high &&
	    !READ_ONCE(param_tex_allow_straddle)) {
		int first = prefer_bank >= 0 ? prefer_bank : 0;

		ret = wc_tex_pool_take_in_bank(wc, blocks, first, out_addr);
		if (!ret) {
			if (prefer_bank >= 0)
				wc->tex.bank_placed++;
			wc_tex_pool_note_used(wc, blocks);
			return 0;
		}
		if (ret != -ENOSPC)
			return ret;
		best = wc_tex_pool_plain_fit(wc, blocks);
		if (best && best->address < wc->tex_wrap_bit &&
		    best->address + blocks * WC_TEX_BLOCK_ADDRS > wc->tex_wrap_bit) {
			/* Ordinary placement, not a fault: a full pool does it
			 * (Piglit's texsubimage fills both banks).  Counted in
			 * wildcat_state; a log line would read as a warning. */
			wc->tex.straddles_avoided++;
			pr_debug("wildcat_kms: a %u-block texture would have straddled the bank boundary at %#x (extent %#x+%u blocks); placing it in bank %d\n",
				 blocks, wc->tex_wrap_bit, best->address,
				 best->blocks, !first);
		}
		ret = wc_tex_pool_take_in_bank(wc, blocks, !first, out_addr);
		if (!ret) {
			wc_tex_pool_note_used(wc, blocks);
			return 0;
		}
		return ret;
	}

	best = wc_tex_pool_plain_fit(wc, blocks);
	if (!best)
		return -ENOSPC;
	if (wc->tex_wrap_bit && best->address < wc->tex_wrap_bit &&
	    best->address + blocks * WC_TEX_BLOCK_ADDRS > wc->tex_wrap_bit) {
		wc->tex.straddles_allowed++;
		pr_err_ratelimited("wildcat_kms: tex_allow_straddle: a %u-block texture STRADDLES the bank boundary at %#x (extent %#x+%u blocks)\n",
				   blocks, wc->tex_wrap_bit, best->address, best->blocks);
	}

	if (param_tex_alloc_high) {
		*out_addr = best->address +
			    (best->blocks - blocks) * WC_TEX_BLOCK_ADDRS;
		best->blocks -= blocks;
		if (!best->blocks) {
			list_del(&best->link);
			kfree(best);
		}
	} else {
		*out_addr = best->address;
		if (best->blocks == blocks) {
			list_del(&best->link);
			kfree(best);
		} else {
			best->address += blocks * WC_TEX_BLOCK_ADDRS;
			best->blocks -= blocks;
		}
	}
	wc_tex_pool_note_used(wc, blocks);
	return 0;
}

/* Return an extent, merging with the neighbour below and/or above.  The list is
 * kept in address order, which is what makes both merges a single compare. */
static void wc_tex_pool_give(struct wildcat_device *wc, u32 address, u32 blocks)
{
	struct wc_tex_extent *e, *prev = NULL, *next = NULL, *fresh;

	list_for_each_entry(e, &wc->tex.free, link) {
		if (e->address < address)
			prev = e;
		else {
			next = e;
			break;
		}
	}
	wc->tex.free_blocks += blocks;

	if (prev && prev->address + prev->blocks * WC_TEX_BLOCK_ADDRS == address) {
		prev->blocks += blocks;
		if (next &&
		    prev->address + prev->blocks * WC_TEX_BLOCK_ADDRS ==
		    next->address) {
			prev->blocks += next->blocks;
			list_del(&next->link);
			kfree(next);
		}
		return;
	}
	if (next && address + blocks * WC_TEX_BLOCK_ADDRS == next->address) {
		next->address = address;
		next->blocks += blocks;
		return;
	}
	fresh = kzalloc(sizeof(*fresh), GFP_KERNEL);
	if (!fresh) {
		/* Leaking the extent loses pool space but keeps every invariant:
		 * free_blocks is corrected back so it never overstates what the
		 * list can actually satisfy. */
		wc->tex.free_blocks -= blocks;
		drm_warn(&wc->drm,
			 "texture pool: dropping %u freed blocks (no memory)\n",
			 blocks);
		return;
	}
	fresh->address = address;
	fresh->blocks = blocks;
	if (next)
		list_add_tail(&fresh->link, &next->link);
	else
		list_add_tail(&fresh->link, &wc->tex.free);
}

/*
 * Resolve an allocation by the address the client named.
 *
 * O(1): every address the allocator hands out is blocks * WC_TEX_BLOCK_ADDRS
 * from the base, so the block index IS the array index.  A misaligned or
 * out-of-range address simply finds nothing, which is the same answer an
 * unknown address gets.  `file` is the ownership requirement the validator
 * relies on; pass NULL to look up regardless of owner.  Caller holds
 * dma_mutex.
 */
struct wc_tex_alloc *wc_tex_find(struct wildcat_device *wc,
				 struct drm_file *file, u32 address)
{
	struct wc_tex_alloc *al;
	u32 block, logical;

	if (!wc->tex.pby_block)
		return NULL;
	if (!wc_tex_decode_address(wc, address, &logical) ||
	    logical % WC_TEX_BLOCK_ADDRS)
		return NULL;
	block = logical / WC_TEX_BLOCK_ADDRS;
	if (block >= wc->tex.total_blocks)
		return NULL;
	al = wc->tex.pby_block[block];
	if (!al || al->address != address || (file && al->owner != file))
		return NULL;
	return al;
}

/*
 * A texture `file` may SAMPLE: its own, or a snapshot it was granted (ABI
 * 1.66).  Only the DRAW validator asks this; every other operation -- upload,
 * readback, free, a copy destination -- stays owner-only.  Caller holds
 * dma_mutex.
 */
static struct wc_tex_alloc *wc_tex_find_sampled(struct wildcat_device *wc,
						struct drm_file *file,
						u32 address)
{
	struct wc_tex_alloc *al = wc_tex_find(wc, NULL, address);
	unsigned int i;

	if (!al || al->owner == file)
		return al;
	for (i = 0; i < ARRAY_SIZE(al->grants); i++)
		if (al->grants[i] == file)
			return al;
	return NULL;
}

/*
 * Cut a texture from the buffer it is the snapshot of, before it is freed or
 * attached elsewhere.  Its grants go with the association.  Caller holds
 * dma_mutex.
 */
static void wc_snapshot_unlink(struct wildcat_device *wc,
			       struct wc_tex_alloc *al)
{
	spin_lock(&wc->snapshot_lock);
	if (al->snapshot_obj && wc_gem_snapshot(al->snapshot_obj) == al)
		wc_gem_set_snapshot(al->snapshot_obj, NULL);
	al->snapshot_obj = NULL;
	spin_unlock(&wc->snapshot_lock);
	memset(al->grants, 0, sizeof(al->grants));
}

/* Return an allocation's blocks to the pool.  Caller holds dma_mutex and has
 * cut it from any buffer. */
static void wc_tex_alloc_destroy_locked(struct wildcat_device *wc,
					struct wc_tex_alloc *al)
{
	list_del(&al->link);
	wc->tex.pby_block[al->logical_address / WC_TEX_BLOCK_ADDRS] = NULL;
	wc->tex.num_allocs--;
	wc_tex_pool_give(wc, al->logical_address, al->blocks);
	kfree(al);
}

/*
 * The owner lets go of a texture (TEX_FREE or close).  A snapshot whose buffer
 * is alive is orphaned instead of freed: another file may hold the buffer and
 * sample it, and the owner's TEX_FREE must not pull a frame out from under a
 * compositor that has not yet received the next one.  The link is tested under
 * snapshot_lock, against the free hook: either the object is already gone and
 * the texture is freed here, or the hook has not run and will schedule the
 * reaper when it does.  Caller holds dma_mutex.
 */
static void wc_tex_release_locked(struct wildcat_device *wc,
				  struct wc_tex_alloc *al)
{
	bool orphan;

	spin_lock(&wc->snapshot_lock);
	orphan = al->snapshot_obj != NULL;
	if (orphan)
		al->owner = NULL;
	spin_unlock(&wc->snapshot_lock);
	if (orphan) {
		wc->tex.orphans++;
		return;
	}
	memset(al->grants, 0, sizeof(al->grants));
	wc_tex_alloc_destroy_locked(wc, al);
}

/* Free every orphan whose buffer is gone.  Caller holds dma_mutex. */
static void wc_snapshot_reap_locked(struct wildcat_device *wc)
{
	struct wc_tex_alloc *al, *tmp;
	bool dead;

	list_for_each_entry_safe(al, tmp, &wc->tex.allocs, link) {
		if (al->owner)
			continue;
		spin_lock(&wc->snapshot_lock);
		dead = !al->snapshot_obj;
		spin_unlock(&wc->snapshot_lock);
		/* An orphan has no owner to ATTACH it again, so dead stays dead. */
		if (!dead)
			continue;
		wc->tex.orphans--;
		wc_tex_alloc_destroy_locked(wc, al);
	}
}

void wc_snapshot_reap_worker(struct work_struct *work)
{
	struct wildcat_device *wc = container_of(work, struct wildcat_device,
						 snapshot_reap_work);

	mutex_lock(&wc->dma_mutex);
	if (wc->tex.pby_block)
		wc_snapshot_reap_locked(wc);
	wc_dma_unlock(wc);
	wc_recovery_queue(wc);
}

/*
 * The GEM free hook's half.  It may run with dma_mutex held, so it takes only
 * snapshot_lock and leaves the texture itself to its owner, or to the reaper
 * when it has none.  The reaper is scheduled under the lock, so teardown, which
 * cuts every link under it first, can cancel the last one that will ever be.
 */
void wc_snapshot_gem_free(struct wildcat_device *wc, struct drm_gem_object *obj)
{
	struct wc_tex_alloc *al;

	spin_lock(&wc->snapshot_lock);
	al = wc_gem_snapshot(obj);
	if (al) {
		al->snapshot_obj = NULL;
		wc_gem_set_snapshot(obj, NULL);
		schedule_work(&wc->snapshot_reap_work);
	}
	spin_unlock(&wc->snapshot_lock);
}

/* A closing file's sampling grants.  Caller holds dma_mutex. */
static void wc_snapshot_release_grants(struct wildcat_device *wc,
				       struct drm_file *file)
{
	struct wc_tex_alloc *al;
	unsigned int i;

	list_for_each_entry(al, &wc->tex.allocs, link)
		for (i = 0; i < ARRAY_SIZE(al->grants); i++)
			if (al->grants[i] == file)
				al->grants[i] = NULL;
}

/* Release every allocation a closing file still owns. */
static void wc_tex_release_file(struct wildcat_device *wc, struct drm_file *file)
{
	struct wc_tex_alloc *al, *tmp;

	list_for_each_entry_safe(al, tmp, &wc->tex.allocs, link)
		if (al->owner == file)
			wc_tex_release_locked(wc, al);
}

/*
 * ABI 1.66: the owner's upload is a frame for the buffer the texture is the
 * snapshot of, if any; an ATTACH to another buffer clears it again.
 */
static void wc_tex_mark_filled(struct wildcat_device *wc,
			       struct drm_file *file, u32 address)
{
	struct wc_tex_alloc *al;

	mutex_lock(&wc->dma_mutex);
	al = wc_tex_find(wc, file, address);
	if (al) {
		al->snapshot_filled = true;
		al->snapshot_width = al->snapshot_height = 0;
	}
	wc_dma_unlock(wc);
}

/*
 * P3 texture memory: allocate / upload / read back / free.
 *
 * No sampling and no draw-state change here -- this owns addressing, the 0x62
 * register map, the 0x36 upload packet and the host byte order.  Texture memory
 * is a separate address space with no base, so a bad address cannot reach the
 * framebuffer; the extents recorded per allocation are what the CMD_STATE_TEXTURE
 * validator checks the sampler's configuration word against.
 */
static int wildcat_texture_ioctl(struct drm_device *dev, void *data,
				 struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_texture *a = data;
	const struct wc3d_tex_format *f;
	struct wc_tex_alloc *al;
	u64 expect, row_bytes;
	void *buffer;
	u32 blocks, address, logical, map_format;
	int ret;

	/* ABI 1.54: ALLOC carries the mip level (its bank preference); every
	 * other operation addresses a level by its own address, level 0. */
	/* Clients from before the row band, and from before the rectangle,
	 * pass a shorter struct; DRM zeroes the rest, so those fields arrive
	 * as 0. */
	if ((a->size != sizeof(*a) &&
	     a->size != offsetofend(struct drm_wildcat_texture, rows) &&
	     a->size != offsetofend(struct drm_wildcat_texture, depth)) ||
	    (a->level && (a->op != DRM_WILDCAT_TEX_ALLOC || a->level > 12)) ||
	    a->pad0)
		return -EINVAL;
	/*
	 * ABI 1.92: ALLOC's format is the map's storage; UPLOAD and FREE must
	 * name one that stores the same texture memory
	 * (wc3d_tex_format_compatible).  READBACK may name any: the engine
	 * converts from the map's storage to the requested host format, as the
	 * vendor's glGetTexImage does (__TCReadTexels@0016c7e0).
	 */
	f = wc3d_tex_format(a->format);
	if (!f || (a->format != DRM_WILDCAT_TEX_FORMAT_RGBA8 &&
		   !READ_ONCE(param_tex_formats)))
		return -EINVAL;
	if ((a->rows || a->y) &&
	    (a->op != DRM_WILDCAT_TEX_UPLOAD || !a->rows ||
	     a->target != DRM_WILDCAT_TEX_TARGET_2D ||
	     a->y >= a->height || a->rows > a->height - a->y))
		return -EINVAL;
	if (a->cols || a->x || a->stride) {
		if (!READ_ONCE(param_tex_rect))
			return -EOPNOTSUPP;
		if (!a->rows ||
		    (a->cols && (a->x >= a->width ||
				 a->cols > a->width - a->x)) ||
		    (!a->cols && a->x) ||
		    (a->stride && a->stride < (u64)(a->cols ? a->cols : a->width) *
						    f->host_bytes) ||
		    (a->stride && f->host_bytes == 4u && a->stride & 3u))
			return -EINVAL;
	}
	if (!wc3d_tex_is_pot(a->width) || !wc3d_tex_is_pot(a->height) ||
	    a->width > 2048 || a->height > 2048)
		return -EINVAL;
	if ((a->target != DRM_WILDCAT_TEX_TARGET_2D &&
	     a->target != DRM_WILDCAT_TEX_TARGET_3D) ||
	    !wc3d_tex_is_pot(a->depth) || a->depth > 2048 ||
	    (a->target == DRM_WILDCAT_TEX_TARGET_2D && a->depth != 1))
		return -EINVAL;
	if (wc->raw_dma_blocked)
		return -EOPNOTSUPP;

	row_bytes = (u64)(a->cols ? a->cols : a->width) * f->host_bytes;
	expect = row_bytes * (a->rows ? a->rows : a->height) * a->depth;
	/* A strided band spans the gaps between its rows too. */
	if (a->stride)
		expect = (u64)a->stride * (a->rows - 1) + row_bytes;
	blocks = wc3d_tex_format_blocks(a->format, a->target, a->width,
					a->height, a->depth);

	switch (a->op) {
	case DRM_WILDCAT_TEX_ALLOC:
		if (a->data || a->data_size || a->address)
			return -EINVAL;
		al = kzalloc(sizeof(*al), GFP_KERNEL);
		if (!al)
			return -ENOMEM;
		mutex_lock(&wc->dma_mutex);
		if (wc_engine_is_wedged(wc)) {
			wc_dma_unlock(wc);
			kfree(al);
			return -EIO;
		}
		if (!wc_tex_pool_ready(wc)) {
			wc_dma_unlock(wc);
			kfree(al);
			return -EOPNOTSUPP;
		}
		ret = wc_tex_pool_take(wc, blocks,
				       READ_ONCE(param_tex_level_bank) ?
				       (int)(a->level & 1u) : -1,
				       &logical);
		if (ret) {
			wc_dma_unlock(wc);
			kfree(al);
			return ret;
		}
		/* Store and return jfb's canonical bank-select/local-offset word;
		 * keep the linear address separately for the allocator. */
		address = wc_tex_encode_address(wc, logical);
		al->address = address;
		al->logical_address = logical;
		al->blocks = blocks;
		al->target = a->target;
		al->width = a->width;
		al->height = a->height;
		al->depth = a->depth;
		al->format = a->format;
		al->owner = file;
		list_add(&al->link, &wc->tex.allocs);
		wc->tex.pby_block[logical / WC_TEX_BLOCK_ADDRS] = al;
		wc->tex.num_allocs++;
		wc_dma_unlock(wc);
		a->address = address;
		a->blocks = blocks;
		return 0;

	case DRM_WILDCAT_TEX_FREE:
		if (a->data || a->data_size)
			return -EINVAL;
		mutex_lock(&wc->dma_mutex);
		al = wc_tex_find(wc, file, a->address);
		/* The extents must echo the live allocation: FREE returning the
		 * wrong block count would corrupt the pool, and a caller that
		 * cannot name its own texture is confused about which one it
		 * holds. */
		if (!al || al->target != a->target || al->width != a->width ||
		    al->height != a->height || al->depth != a->depth ||
		    !wc3d_tex_format_compatible(al->format, a->format)) {
			wc_dma_unlock(wc);
			return -EINVAL;
		}
		wc_tex_release_locked(wc, al);
		wc_dma_unlock(wc);
		wc_recovery_queue(wc);
		return 0;

	case DRM_WILDCAT_TEX_UPLOAD:
	case DRM_WILDCAT_TEX_READBACK:
		break;
	default:
		return -EINVAL;
	}

	/* Uploads stream large maps; ABI 1.98 readbacks chain DMA receive buffers.
	 * Reject oversized requests before allocating the staging buffer. */
	if (!a->data || a->data_size != expect ||
	    expect > (a->op == DRM_WILDCAT_TEX_UPLOAD ?
		      WC_TEX_MAX_TEXEL_BYTES : WC_TEX_MAX_READBACK_BYTES))
		return -EINVAL;
	mutex_lock(&wc->dma_mutex);
	al = a->op == DRM_WILDCAT_TEX_READBACK ?
		wc_tex_find_sampled(wc, file, a->address) :
		wc_tex_find(wc, file, a->address);
	if (!al || al->target != a->target || al->width != a->width ||
	    al->height != a->height || al->depth != a->depth ||
	    (a->op == DRM_WILDCAT_TEX_UPLOAD &&
	     !wc3d_tex_format_compatible(al->format, a->format))) {
		wc_dma_unlock(wc);
		return -EINVAL;
	}
	map_format = al->format;
	wc_dma_unlock(wc);

	/* Straight from the caller's memory into the ring when it can. */
	if (a->op == DRM_WILDCAT_TEX_UPLOAD) {
		const void __user *user = u64_to_user_ptr(a->data);
		bool handled;

		if (fault_in_readable(user, expect))
			return -EFAULT;
		const struct wc_tex_region region = {
			.x = a->x, .y = a->y, .cols = a->cols, .rows = a->rows,
			.stride = a->stride,
		};

		ret = wc_tex_upload_user(wc, a->target, a->width, a->height,
					 a->depth, a->address, map_format,
					 a->format, &region, user, &handled);
		if (ret)
			return ret;
		if (handled) {
			wc_tex_mark_filled(wc, file, a->address);
			return 0;
		}
		/* The staged path below loads whole packed maps only. */
		if (a->rows || a->stride)
			return -EOPNOTSUPP;
	}

	buffer = kvmalloc(expect, GFP_KERNEL);
	if (!buffer)
		return -ENOMEM;
	if (a->op == DRM_WILDCAT_TEX_UPLOAD &&
	    copy_from_user(buffer, u64_to_user_ptr(a->data), expect)) {
		ret = -EFAULT;
		goto out;
	}
	ret = wc_tex_transfer(wc, a->op == DRM_WILDCAT_TEX_UPLOAD,
			      a->target, a->width, a->height, a->depth,
			      a->address, map_format, a->format, buffer);
	if (ret)
		goto out;
	if (a->op == DRM_WILDCAT_TEX_UPLOAD)
		wc_tex_mark_filled(wc, file, a->address);
	if (a->op == DRM_WILDCAT_TEX_READBACK &&
	    copy_to_user(u64_to_user_ptr(a->data), buffer, expect))
		ret = -EFAULT;
out:
	kvfree(buffer);
	return ret;
}

static int wildcat_mipmap_ioctl(struct drm_device *dev, void *data,
				struct drm_file *file)
{
	struct drm_wildcat_mipmap *a = data;
	u32 i;

	if (a->size != sizeof(*a) || a->levels < 2 ||
	    a->levels > DRM_WILDCAT_MIPMAP_MAX_LEVELS)
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(a->reserved); i++)
		if (a->reserved[i])
			return -EINVAL;
	for (i = a->levels; i < ARRAY_SIZE(a->address); i++)
		if (a->address[i])
			return -EINVAL;
	return wc_3d_generate_mipmap(to_wildcat(dev), file, a->width,
				     a->height, a->levels, a->address);
}

static int wildcat_target_ioctl(struct drm_device *dev, void *data,
				struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_target *a = data;
	bool offscreen;
	int ret;

	if (a->size != sizeof(*a) || a->reserved[0] ||
	    a->reserved[1] || a->reserved[2])
		return -EINVAL;
	if (a->op == DRM_WILDCAT_TARGET_DISPLAY_IMAGE) {
		struct wildcat_file *priv = file->driver_priv;

		/*
		 * ABI 1.112: GL_FRONT or GL_BACK for the exclusive owner's
		 * display draws.  Only recorded: the file's next operation
		 * selects it (wc_3d_select_target_locked), and it applies only
		 * while this file owns exclusive double buffering.
		 */
		if ((a->flags & ~DRM_WILDCAT_TARGET_FRONT) || a->width ||
		    a->height)
			return -EINVAL;
		mutex_lock(&wc->dma_mutex);
		priv->draw_front = a->flags & DRM_WILDCAT_TARGET_FRONT;
		wc_dma_unlock(wc);
		return 0;
	}
	if (a->flags)
		return -EINVAL;
	switch (a->op) {
	case DRM_WILDCAT_TARGET_DISPLAY:
		offscreen = false;
		break;
	case DRM_WILDCAT_TARGET_OFFSCREEN:
		offscreen = true;
		break;
	default:
		return -EINVAL;
	}
	mutex_lock(&wc->render_target_mutex);
	ret = wc_3d_set_target(wc, file, offscreen, a->width, a->height, NULL);
	mutex_unlock(&wc->render_target_mutex);
	return ret;
}

#define WC_RENDER_TARGET_MAX_OBJECTS	64

static struct wc_render_target *
wc_render_target_find_locked(struct wildcat_device *wc, u32 cookie)
{
	struct wc_render_target *target;

	list_for_each_entry(target, &wc->render_targets, link)
		if (target->cookie == cookie)
			return target;
	return NULL;
}

static u32 wc_render_target_cookie_locked(struct wildcat_device *wc)
{
	u32 cookie;

	do {
		cookie = ++wc->render_target_cookie_next;
		if (!cookie)
			cookie = ++wc->render_target_cookie_next;
	} while (wc_render_target_find_locked(wc, cookie));
	return cookie;
}

static int wc_render_target_validate_locked(struct wildcat_device *wc,
					    u32 width, u32 height)
{
	struct pci_dev *pdev = to_pci_dev(wc->drm.dev);
	struct wc3d_target target;
	u64 reservation_end;
	int ret;

	mutex_lock(&wc->dma_mutex);
	if (!wc->context3d.display_target.valid ||
	    !wc->context3d.private_target.valid) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (!width || !height ||
	    width > wc->context3d.display_target.width ||
	    height > wc->context3d.display_target.height) {
		ret = -EINVAL;
		goto out;
	}
	ret = wc3d_plan_target(&target, width, height, width,
				 wc->num_cougars, pci_resource_len(pdev, 0),
				 0);
	if (ret) {
		ret = -EINVAL;
		goto out;
	}
	reservation_end =
		(u64)wc->context3d.private_target.global_byte_offset +
		wc->context3d.private_target.total_bytes;
	ret = wc3d_rebase_target(&target,
				 wc->context3d.private_target.global_byte_offset,
				 reservation_end) ? -ENOSPC : 0;
out:
	wc_dma_unlock(wc);
	return ret;
}

/* Both mutexes held. The caller has retired the target's queued work. */
static void wc_render_node_unbind_locked(struct wildcat_device *wc,
					struct wildcat_file *priv)
{
	struct wc_render_target *old = priv->render_target;

	old->layout.valid = false;
	old->initialized = false;
	old->frame_ready = false;
	old->snapshot_seq = 0;
	old->frame_throttle_seq = 0;
	priv->render_target = NULL;
	priv->render_target_generation++;
	wc->render_target_count--;
	if (!wc->render_target_count)
		wc->render_targets_exclusive = false;
}

static int wc_render_node_bind(struct wildcat_device *wc,
			       struct wc_render_target *target, bool shared)
{
	struct drm_file *file = target->owner;
	struct wildcat_file *priv = file->driver_priv;
	struct wc_render_target *old;
	struct wc3d_target layout;
	int ret = 0;

	mutex_lock(&wc->dma_mutex);
	old = priv->render_target;
	if (!wc->dma_ok || READ_ONCE(wc->dma_stopping)) {
		ret = -ENODEV;
		goto out;
	}
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	if (wc->raw_dma_blocked || wc->ucode_mode != DRM_WILDCAT_UCODE_GEOMETRY) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (wc->context3d.target_owner || wc->context3d.msaa_active ||
	    (wc->scanout_lease.active && wc->scanout_lease.producer == file && old != target) ||
	    (wc->render_target_count > !!old && (!shared || wc->render_targets_exclusive))) {
		ret = -EBUSY;
		goto out;
	}
	if (old == target) {
		wc->render_targets_exclusive = !shared;
		goto out;
	}
	ret = wc_render_target_layout_locked(wc, target, old, &layout);
	if (ret)
		goto out;
	/* Plan first so a failed replacement leaves the old binding usable. */
	ret = wc_3d_release_render_target_locked(wc, old, false);
	if (ret)
		goto out;
	if (old)
		wc_render_node_unbind_locked(wc, priv);
	target->layout = layout;
	priv->render_target = target;
	priv->render_target_generation++;
	wc->render_target_count++;
	wc->render_targets_exclusive = !shared;
out:
	wc_dma_unlock(wc);
	return ret;
}

static int wildcat_render_target_ioctl(struct drm_device *dev, void *data,
				       struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_render_target *a = data;
	struct wc_render_target *target = NULL, *iter;
	struct wildcat_file *priv = file->driver_priv;
	bool render_node = file->minor->type == DRM_MINOR_RENDER;
	/* ABI 1.119: a registered X11 client may ask for an independent extent. */
	bool may_share = render_node || priv->x11_client;
	u32 flags = may_share && a->op == DRM_WILDCAT_RENDER_TARGET_BIND ?
		    DRM_WILDCAT_RENDER_TARGET_SHARED : 0;
	unsigned int count = 0;
	int ret = 0;

	if (a->size != sizeof(*a) || (a->flags & ~flags) || a->copies ||
	    a->reserved[0] || a->reserved[1])
		return -EINVAL;
	if ((a->op == DRM_WILDCAT_RENDER_TARGET_ATTACH_GEM) != !!a->gem_handle)
		return -EINVAL;
	if (a->op == DRM_WILDCAT_RENDER_TARGET_CREATE) {
		if (a->cookie || !a->width || !a->height)
			return -EINVAL;
		target = kzalloc(sizeof(*target), GFP_KERNEL);
		if (!target)
			return -ENOMEM;
	} else if (!a->cookie || a->width || a->height) {
		return -EINVAL;
	}

	mutex_lock(&wc->render_target_mutex);
	switch (a->op) {
	case DRM_WILDCAT_RENDER_TARGET_CREATE:
		list_for_each_entry(iter, &wc->render_targets, link)
			count++;
		if (count >= WC_RENDER_TARGET_MAX_OBJECTS) {
			ret = -ENOSPC;
			break;
		}
		ret = wc_render_target_validate_locked(wc, a->width, a->height);
		if (ret)
			break;
		target->owner = file;
		target->cookie = wc_render_target_cookie_locked(wc);
		target->width = a->width;
		target->height = a->height;
		list_add_tail(&target->link, &wc->render_targets);
		a->cookie = target->cookie;
		target = NULL;
		break;
	case DRM_WILDCAT_RENDER_TARGET_BIND:
		iter = wc_render_target_find_locked(wc, a->cookie);
		if (!iter) {
			ret = -ENOENT;
			break;
		}
		if (iter->owner != file) {
			ret = -EACCES;
			break;
		}
		/* A render node always takes the extent allocator. A registered
		 * X11 client does only when it asks, and then it is bound like
		 * one: unflagged binds keep the legacy single-target meaning. */
		if (render_node ||
		    (a->flags & DRM_WILDCAT_RENDER_TARGET_SHARED)) {
			ret = wc_render_node_bind(wc, iter, a->flags & DRM_WILDCAT_RENDER_TARGET_SHARED);
			break;
		}
		mutex_lock(&wc->dma_mutex);
		if (wc->scanout_lease.active) {
			wc_dma_unlock(wc);
			ret = -EBUSY;
			break;
		}
		iter->frame_ready = false;
		iter->snapshot_seq = 0;
		wc_dma_unlock(wc);
		ret = wc_3d_set_target(wc, file, true, iter->width, iter->height, iter);
		break;
	case DRM_WILDCAT_RENDER_TARGET_UNBIND:
		iter = wc_render_target_find_locked(wc, a->cookie);
		if (!iter) {
			ret = -ENOENT;
			break;
		}
		if (iter->owner != file) {
			ret = -EACCES;
			break;
		}
		if (wc_render_target_bound(wc, file) != iter) {
			ret = -EINVAL;
			break;
		}
		mutex_lock(&wc->dma_mutex);
		if (wc->scanout_lease.active &&
		    wc->scanout_lease.target == iter)
			wc_scanout_lease_drop_locked(wc);
		if (priv->render_target == iter) {
			ret = wc_3d_release_render_target_locked(wc, iter, false);
			if (!ret)
				wc_render_node_unbind_locked(wc, priv);
			wc_dma_unlock(wc);
			break;
		}
		iter->frame_ready = false;
		iter->snapshot_seq = 0;
		wc_dma_unlock(wc);
		ret = wc_3d_set_target(wc, file, false, 0, 0, NULL);
		break;
	case DRM_WILDCAT_RENDER_TARGET_ATTACH_GEM: {
		struct drm_gem_object *obj;

		/*
		 * Name this target by a GEM object so a process holding that
		 * object's PRIME fd can copy out of it (ABI 1.60).  The object's
		 * pages stay untouched and meaningless: the pixels never leave
		 * VRAM, so what is shared is a reference.  The association dies
		 * with the object, which is why there is no detach.
		 */
		iter = wc_render_target_find_locked(wc, a->cookie);
		if (!iter) {
			ret = -ENOENT;
			break;
		}
		if (iter->owner != file) {
			ret = -EACCES;
			break;
		}
		obj = drm_gem_object_lookup(file, a->gem_handle);
		if (!obj) {
			ret = -ENOENT;
			break;
		}
		wc_gem_set_render_target_cookie(obj, a->cookie);
		mutex_lock(&wc->dma_mutex);
		if (iter->attached_obj != obj) {
			struct drm_gem_object *old = iter->attached_obj;

			/* A rotating winsys buffer names the next logical frame.  The
			 * previous FRAME token cannot authorize a copy through this object. */
			iter->frame_ready = false;
			iter->snapshot_seq = 0;
			drm_gem_object_get(obj);
			iter->attached_obj = obj;
			if (old)
				drm_gem_object_put(old);
		}
		/* ABI 1.64: only a scanout lease owns a persistent hardware copy of
		 * every frame.  Opportunistic TEXCOPY does not let the producer stop
		 * staging -- it may lose the race with the producer's next draw. */
		a->copies = wc->scanout_lease.active &&
			    wc->scanout_lease.target == iter;
		wc_dma_unlock(wc);
		drm_gem_object_put(obj);
		break;
	}
	case DRM_WILDCAT_RENDER_TARGET_DESTROY:
		iter = wc_render_target_find_locked(wc, a->cookie);
		if (!iter) {
			ret = -ENOENT;
			break;
		}
		if (iter->owner != file) {
			ret = -EACCES;
			break;
		}
		if (wc_render_target_bound(wc, file) == iter) {
			ret = -EBUSY;
			break;
		}
		if (iter->attached_obj)
			drm_gem_object_put(iter->attached_obj);
		list_del(&iter->link);
		kfree(iter);
		break;
	default:
		ret = -EINVAL;
		break;
	}
	mutex_unlock(&wc->render_target_mutex);
	kfree(target);
	return ret;
}

/*
 * ABI 1.60.  Copy the render target named by an imported GEM handle into one of
 * this file's textures, with the engine.  See the struct's comment in
 * wildcat_drm.h for why this exists rather than a readback and re-upload.
 */
static int wildcat_texcopy_ioctl(struct drm_device *dev, void *data,
				 struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_texcopy *a = data;
	struct drm_file *src_owner = NULL;
	struct drm_gem_object *obj;
	struct wc_render_target *src;
	struct wc_tex_alloc *dst;
	u32 cookie;
	int ret;

	if (a->size != sizeof(*a) ||
	    (a->flags & ~DRM_WILDCAT_TEXCOPY_FROM_TARGET) || a->reserved[0] ||
	    a->reserved[1] || a->reserved[2] || a->reserved[3])
		return -EINVAL;
	/* ABI 1.97: the caller's own target; no object names it. */
	if (a->flags & DRM_WILDCAT_TEXCOPY_FROM_TARGET) {
		if (a->src_gem_handle)
			return -EINVAL;
		return wc_3d_texcopy_target(wc, file, a->dst_address,
					    a->tex_width, a->tex_height,
					    a->src_x, a->src_y, a->dst_x,
					    a->dst_y, a->width, a->height);
	}

	/*
	 * The handle is looked up in the CALLER's table, so possession is the
	 * grant -- the same trust model as a dma-buf, and the reason no
	 * additional permission check on the source is needed.
	 */
	obj = drm_gem_object_lookup(file, a->src_gem_handle);
	if (!obj)
		return -ENOENT;
	mutex_lock(&wc->render_target_mutex);
	cookie = wc_gem_render_target_cookie(obj);
	src = cookie ? wc_render_target_find_locked(wc, cookie) : NULL;
	if (src && src == wc_render_target_bound(wc, src->owner))
		src_owner = src->owner;
	if (!src_owner) {
		mutex_unlock(&wc->render_target_mutex);
		drm_gem_object_put(obj);
		return -ENOENT;
	}

	/*
	 * The destination must be a texture THIS file allocated.  A file can
	 * only ever sample its own (wc_tex_find), so the copy has nowhere else
	 * useful to land and one client can never be handed another's texture.
	 */
	mutex_lock(&wc->dma_mutex);
	dst = wc_tex_find(wc, file, a->dst_address);
	if (!dst) {
		wc_dma_unlock(wc);
		ret = -EACCES;
		goto out_unlock;
	}
	/* The copy writes RGBA8 texels (wildcat_texcopy_probe.h). */
	if (dst->format != DRM_WILDCAT_TEX_FORMAT_RGBA8) {
		wc_dma_unlock(wc);
		ret = -EINVAL;
		goto out_unlock;
	}
	wc_dma_unlock(wc);

	ret = wc_3d_texcopy(wc, file, src_owner, obj, a->dst_address, a->tex_width,
			    a->tex_height, a->src_x, a->src_y, a->dst_x,
			    a->dst_y, a->width, a->height);
	if (!ret) {
		/*
		 * Record it, so the producer can stop staging a CPU-readable
		 * copy of a frame that nobody reads that way.
		 */
		src = wc_render_target_find_locked(wc, cookie);
		if (src && src->copies != U32_MAX)
			src->copies++;
	}
out_unlock:
	mutex_unlock(&wc->render_target_mutex);
	drm_gem_object_put(obj);
	return ret;
}

/*
 * ABI 1.66.  Attach a texture to a window-system buffer as its snapshot, or be
 * granted sampling of a buffer's snapshot.  See struct drm_wildcat_snapshot.
 */
static int wildcat_snapshot_ioctl(struct drm_device *dev, void *data,
				  struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_snapshot *a = data;
	struct drm_gem_object *obj;
	struct wc_tex_alloc *al, *old;
	unsigned int i, slot;
	int ret = 0;

	if (a->size != sizeof(*a) || a->flags || !a->gem_handle ||
	    ((a->width || a->height) && a->op != DRM_WILDCAT_SNAPSHOT_COPY &&
	     a->op != DRM_WILDCAT_SNAPSHOT_COPY_DAMAGE) ||
	    a->grants ||
	    (a->op != DRM_WILDCAT_SNAPSHOT_COPY_DAMAGE &&
	     memchr_inv(a->reserved, 0, sizeof(a->reserved))))
		return -EINVAL;
	switch (a->op) {
	case DRM_WILDCAT_SNAPSHOT_COPY_DAMAGE:
		if (!a->width || !a->height)
			return -EINVAL;
		break;
	case DRM_WILDCAT_SNAPSHOT_ATTACH:
		break;
	case DRM_WILDCAT_SNAPSHOT_BIND_DAMAGE:
	case DRM_WILDCAT_SNAPSHOT_BIND:
	case DRM_WILDCAT_SNAPSHOT_COPY:
	case DRM_WILDCAT_SNAPSHOT_INVALIDATE:
		if (a->tex_address)
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}
	obj = drm_gem_object_lookup(file, a->gem_handle);
	if (!obj)
		return -ENOENT;

	if (a->op == DRM_WILDCAT_SNAPSHOT_COPY ||
	    a->op == DRM_WILDCAT_SNAPSHOT_COPY_DAMAGE) {
		/* Lock order: render_target_mutex -> dma_mutex, as TEXCOPY. */
		mutex_lock(&wc->render_target_mutex);
		ret = wc_3d_snapshot_copy(wc, file, obj, a->width, a->height,
					 &a->grants, a->op == DRM_WILDCAT_SNAPSHOT_COPY_DAMAGE ? a : NULL);
		mutex_unlock(&wc->render_target_mutex);
		drm_gem_object_put(obj);
		return ret;
	}

	mutex_lock(&wc->dma_mutex);
	if (a->op == DRM_WILDCAT_SNAPSHOT_ATTACH) {
		al = wc_tex_find(wc, file, a->tex_address);
		if (!al) {
			ret = -EACCES;
			goto out;
		}
		if (al->target != DRM_WILDCAT_TEX_TARGET_2D || al->depth != 1 ||
		    al->format != DRM_WILDCAT_TEX_FORMAT_RGBA8) {
			ret = -EINVAL;
			goto out;
		}
		spin_lock(&wc->snapshot_lock);
		old = wc_gem_snapshot(obj);
		if (old && old != al)
			old->snapshot_obj = NULL;
		if (al->snapshot_obj && al->snapshot_obj != obj)
			wc_gem_set_snapshot(al->snapshot_obj, NULL);
		spin_unlock(&wc->snapshot_lock);
		/* A grant was to the buffer, not to the texture. */
		if (old && old != al)
			memset(old->grants, 0, sizeof(old->grants));
		if (al->snapshot_obj != obj) {
			memset(al->grants, 0, sizeof(al->grants));
			al->snapshot_filled = false;
		}
		spin_lock(&wc->snapshot_lock);
		al->snapshot_obj = obj;
		wc_gem_set_snapshot(obj, al);
		spin_unlock(&wc->snapshot_lock);
		/* An orphan cut from its buffer has nobody left to free it. */
		if (old && old != al && !old->owner) {
			wc->tex.orphans--;
			wc_tex_alloc_destroy_locked(wc, old);
		}
		goto out;
	}

	spin_lock(&wc->snapshot_lock);
	al = wc_gem_snapshot(obj);
	spin_unlock(&wc->snapshot_lock);
	/* Frees take dma_mutex, which is held: `al` stays valid from here. */
	if (!al) {
		ret = -ENOENT;
		goto out;
	}
	/* A RAM association must not advertise valid contents after device loss.
	 * This check itself never reads the failed hardware. */
	if ((a->op == DRM_WILDCAT_SNAPSHOT_BIND ||
	     a->op == DRM_WILDCAT_SNAPSHOT_BIND_DAMAGE) &&
	    (wc_engine_is_wedged(wc) || READ_ONCE(wc->dma_stopping))) {
		al->snapshot_filled = false;
		ret = -EIO;
		goto out;
	}
	if (a->op == DRM_WILDCAT_SNAPSHOT_INVALIDATE) {
		if (al->owner != file)
			ret = -EACCES;
		else
			al->snapshot_filled = false;
		goto out;
	}
	if (!al->snapshot_filled) {
		ret = -ENODATA;
		goto out;
	}
	if (al->owner != file) {
		slot = ARRAY_SIZE(al->grants);
		for (i = 0; i < ARRAY_SIZE(al->grants); i++) {
			if (al->grants[i] == file)
				break;
			if (!al->grants[i] && slot == ARRAY_SIZE(al->grants))
				slot = i;
		}
		if (i == ARRAY_SIZE(al->grants)) {
			if (slot == ARRAY_SIZE(al->grants)) {
				ret = -ENOSPC;
				goto out;
			}
			al->grants[slot] = file;
		}
	}
	a->tex_address = al->address;
	a->width = al->width;
	a->height = al->height;
	if (a->op == DRM_WILDCAT_SNAPSHOT_BIND_DAMAGE) {
		a->flags = al->snapshot_width ? al->snapshot_serial : 0;
		a->grants = al->snapshot_previous;
		memcpy(a->reserved, al->snapshot_box, sizeof(al->snapshot_box));
	}
out:
	wc_dma_unlock(wc);
	drm_gem_object_put(obj);
	return ret;
}

static int wildcat_present_copy_ioctl(struct drm_device *dev, void *data,
				     struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_present_copy *a = data;
	struct drm_gem_object *obj;
	struct wc_render_target *src;
	u32 cookie;
	int ret;

	if (a->size != sizeof(*a) || a->flags || a->reserved[0] ||
	    a->reserved[1] || a->reserved[2] || !a->width || !a->height)
		return -EINVAL;
	if (!READ_ONCE(param_present_copy))
		return -EOPNOTSUPP;
	obj = drm_gem_object_lookup(file, a->src_gem_handle);
	if (!obj)
		return -ENOENT;
	/* Keep the owner/object alive until DMA finishes. Lock order matches
	 * bind, modeset and close: render_target_mutex -> dma_mutex. */
	mutex_lock(&wc->render_target_mutex);
	cookie = wc_gem_render_target_cookie(obj);
	src = cookie ? wc_render_target_find_locked(wc, cookie) : NULL;
	if (!src) {
		ret = -ENOENT;
	} else if (src != wc_render_target_bound(wc, src->owner)) {
		ret = -ESTALE;
	} else if (src->width != a->width || src->height != a->height) {
		ret = -EINVAL;
	} else {
		ret = wc_3d_present_copy(wc, file, src, obj,
					 a->width, a->height);
		if (!ret && src->copies != U32_MAX)
			src->copies++;
	}
	mutex_unlock(&wc->render_target_mutex);
	drm_gem_object_put(obj);
	return ret;
}

static int wildcat_scanout_lease_ioctl(struct drm_device *dev, void *data,
				       struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_scanout_lease *a = data;
	struct drm_gem_object *obj = NULL;
	int ret;

	if (a->size != sizeof(*a) || a->flags || a->reserved || a->out_sequence)
		return -EINVAL;
	if (!READ_ONCE(param_present_copy))
		return -EOPNOTSUPP;
	switch (a->op) {
	case DRM_WILDCAT_SCANOUT_LEASE_ACQUIRE:
	case DRM_WILDCAT_SCANOUT_LEASE_PRESENT:
		if (!a->src_gem_handle || !a->width || !a->height ||
		    a->format != DRM_WILDCAT_FORMAT_XRGB8888)
			return -EINVAL;
		break;
	case DRM_WILDCAT_SCANOUT_LEASE_REVOKE:
		if (a->width || a->height || a->format)
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}

	if (a->src_gem_handle) {
		obj = drm_gem_object_lookup(file, a->src_gem_handle);
		if (!obj)
			return -ENOENT;
	}
	switch (a->op) {
	case DRM_WILDCAT_SCANOUT_LEASE_ACQUIRE: {
		struct wc_render_target *target;
		u32 cookie;

		/* Only grant creation consults the mutable target registry.  Once
		 * acquired, the lease and the ioctl's GEM reference are the stable
		 * per-frame capability; PRESENT must not serialize with unrelated
		 * target management. */
		mutex_lock(&wc->render_target_mutex);
		cookie = wc_gem_render_target_cookie(obj);
		target = cookie ? wc_render_target_find_locked(wc, cookie) : NULL;
		if (!target)
			ret = -ENOENT;
		else
			ret = wc_scanout_lease_acquire(wc, file, target, obj,
						   a->width, a->height);
		mutex_unlock(&wc->render_target_mutex);
		break;
	}
	case DRM_WILDCAT_SCANOUT_LEASE_PRESENT:
		ret = wc_scanout_lease_present(wc, file, obj,
					       a->width, a->height,
					       &a->out_sequence);
		break;
	case DRM_WILDCAT_SCANOUT_LEASE_REVOKE:
		ret = wc_scanout_lease_revoke(wc, file, obj, &a->out_sequence);
		break;
	default:
		ret = -EINVAL;
		break;
	}
	if (obj)
		drm_gem_object_put(obj);
	return ret;
}

static int wildcat_msaa_ioctl(struct drm_device *dev, void *data,
			      struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_msaa *a = data;

	if (a->size != sizeof(*a) || a->flags || a->reserved ||
	    (a->samples != DRM_WILDCAT_MSAA_SAMPLES_NONE &&
	     a->samples != DRM_WILDCAT_MSAA_SAMPLES_4 &&
	     a->samples != DRM_WILDCAT_MSAA_SAMPLES_8 &&
	     a->samples != DRM_WILDCAT_MSAA_SAMPLES_16))
		return -EINVAL;
	if (a->samples && !wildcat_msaa_capable(wc, a->samples))
		return -EOPNOTSUPP;
	return wc_3d_set_msaa(wc, file, a->samples);
}

/* Master-only diagnostic access to jfb's four framebuffer engine regions per
 * Cougar.  The engine command producer lives in wildcat_dma.c and is a direct
 * port of jfb's fully typed PM save/restore chain; no raw packet reaches
 * userspace. */
static int wildcat_fb_transfer_ioctl(struct drm_device *dev, void *data,
				     struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct pci_dev *pdev = to_pci_dev(dev->dev);
	struct drm_wildcat_fb_transfer *a = data;
	u64 expect, vram_bytes = pci_resource_len(pdev, 0);
	u32 first_word, region_words;
	u32 *buffer;
	int ret;

	(void)file;
	if (a->size != sizeof(*a) || !wc->num_cougars ||
	    vram_bytes <= 0x2000 ||
	    vram_bytes > U32_MAX || (vram_bytes & 0x1fff))
		return -EINVAL;
	/* Hardware proves a 0x400000-word (16 MiB) address period in each of the
	 * four regions on each Cougar.  Start at jfb's first nonzero 8 KiB
	 * allocation address and expose exactly one rotated period: the tail above
	 * 0x400000 reaches the otherwise-skipped physical words at offset zero.
	 * Thus every fitted framebuffer word appears exactly once. */
	first_word = 0x2000u / sizeof(u32);
	if (vram_bytes % (wc->num_cougars * 4u * sizeof(u32)))
		return -EINVAL;
	region_words = (u32)(vram_bytes /
			     (wc->num_cougars * 4u * sizeof(u32)));
	if (a->op == DRM_WILDCAT_FB_QUERY) {
		if (a->cougar || a->region || a->word_offset || a->word_count ||
		    a->data || a->data_size)
			return -EINVAL;
		a->word_offset = first_word;
		a->word_count = region_words;
		a->data_size = vram_bytes;
		return 0;
	}
	if ((a->op != DRM_WILDCAT_FB_UPLOAD &&
	     a->op != DRM_WILDCAT_FB_READBACK) ||
	    a->cougar >= wc->num_cougars || a->region >= 4 ||
	    a->word_offset < first_word ||
	    a->word_offset - first_word >= region_words ||
	    a->word_count > region_words - (a->word_offset - first_word))
		return -EINVAL;
	expect = (u64)a->word_count * sizeof(*buffer);
	if (!a->data || a->data_size != expect)
		return -EINVAL;
	buffer = kvmalloc(expect, GFP_KERNEL);
	if (!buffer)
		return -ENOMEM;
	if (a->op == DRM_WILDCAT_FB_UPLOAD &&
	    copy_from_user(buffer, u64_to_user_ptr(a->data), expect)) {
		ret = -EFAULT;
		goto out;
	}
	ret = wc_fbmem_transfer(wc, a->op == DRM_WILDCAT_FB_UPLOAD,
				a->cougar,
				a->region, a->word_offset, a->word_count,
				buffer);
	if (ret)
		goto out;
	if (a->op == DRM_WILDCAT_FB_READBACK &&
	    copy_to_user(u64_to_user_ptr(a->data), buffer, expect))
		ret = -EFAULT;
out:
	kvfree(buffer);
	return ret;
}

static int wildcat_wait_ioctl(struct drm_device *dev, void *data,
			      struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_wait *a = data;
	unsigned long deadline;
	const u64 *fence;
	ktime_t enter;
	long jt;

	(void)file;
	if (a->size != sizeof(*a) || (a->flags & ~DRM_WILDCAT_WAIT_RENDER))
		return -EINVAL;
	if (a->sequence > READ_ONCE(wc->submit_seq_next))
		return -EINVAL;			/* fence never issued */
	fence = (a->flags & DRM_WILDCAT_WAIT_RENDER) ?
		&wc->submit_seq_render_done : &wc->submit_seq_dma_done;

	jt = a->timeout_ns ?
	     max_t(long, 1,
		   msecs_to_jiffies(min_t(u64,
				div_u64(a->timeout_ns, NSEC_PER_MSEC), 10000))) : 0;
	deadline = jiffies + jt;

	/*
	 * IRQ-first, 10 ms register-poll fallback.  Poll once even for timeout=0,
	 * so a lost final IRQ cannot hide an already-consumed terminal CB.
	 * DRM_WILDCAT_WAIT_RENDER watches the separate render-finished point,
	 * which only DRM_WILDCAT_SUBMIT_FINISH ever advances.
	 */
	wc->wait_count++;
	enter = ktime_get();
	for (;;) {
		unsigned long now;
		long slice;
		unsigned long flags;
		u64 completed, failed;

		wc_ring_poll(wc);
		/* Snapshot completion and reset invalidation together. A reset
		 * between two unlocked reads must not validate an old fence. */
		spin_lock_irqsave(&wc->irq_lock, flags);
		completed = *fence;
		failed = wc->submit_seq_failed;
		spin_unlock_irqrestore(&wc->irq_lock, flags);
		if (a->sequence && a->sequence <= failed)
			return -EIO;
		if (completed >= a->sequence) {
			wc->wait_ns += ktime_to_ns(ktime_sub(ktime_get(), enter));
			return 0;
		}
		if (wc_engine_is_wedged(wc))
			return -EIO;
		if (READ_ONCE(wc->dma_stopping))
			return -ENODEV;
		now = jiffies;
		if (!jt || time_after_eq(now, deadline))
			return -ETIMEDOUT;

		slice = min_t(unsigned long, deadline - now,
			      max_t(unsigned long, 1, msecs_to_jiffies(10)));
		/* Counted: at CONFIG_HZ=100 a 10 ms slice is 10 ms of wall time
		 * whether or not the fence was about to advance, so the sleep
		 * count is what distinguishes a slow engine from a slow wait. */
		wc->wait_sleeps++;
		wait_event_timeout(wc->submit_wq,
				READ_ONCE(*fence) >= a->sequence ||
				READ_ONCE(wc->dma_stopping) ||
				wc_engine_is_wedged(wc), slice);
	}
}

/*
 * Submission is DRM_AUTH, the classic DRI2 permission: an authenticated
 * primary client may submit, a render-node client may not (drm_ioctl_permit()
 * refuses any ioctl without DRM_RENDER_ALLOW to a render client, and render
 * nodes cannot do the KMS/dumb-buffer calls this path needs anyway).  That is
 * what lets a direct-rendering GL client under X submit at all: the X server
 * holds master, so DRM_MASTER would reject every draw with -EACCES.
 *
 * The X server authenticates such a client with drmAuthMagic; note also that
 * DRM core marks any CAP_SYS_ADMIN opener authenticated "for compatibility"
 * (drm_file.c), so a root client is authenticated without that handshake.
 *
 * This does NOT open a raw DMA path: every submitted word still goes through
 * the entry-by-entry validator, and the command BO is looked up in the
 * caller's own GEM handle table.  What it does open is concurrency the driver
 * cannot yet arbitrate -- the 3D context and the texture slot are device
 * global -- so exactly one GL client at a time is safe.  WILDCAT_2D stays
 * DRM_MASTER because only the display owner has any business issuing it.
 */
/*
 * ABI 1.11/1.22/1.36.  Copy a rectangle of the selected render target to host
 * memory.  The display target may use either the ordered colour engine path or
 * its CPU aperture; an ABI 1.36 explicit target is file-owned and necessarily
 * uses the ordered engine path.  Depth/stencil use the device-global store and
 * are permitted for the bound owner after the explicit-target hardware gate.
 */
static int wildcat_readback_ioctl(struct drm_device *dev, void *data,
				  struct drm_file *file)
{
	/*
	 * An engine readback resolves a tag by itself, so this is not for
	 * the readback's own correctness -- it is for the CPU.  A client that
	 * reads back is about to look at this surface, and a raw BAR0 aperture
	 * read does NOT resolve a tag (measured: 2048/2048 pixels differ).
	 *
	 * Safe whether or not anything has drawn: the materialize expands tags
	 * with a zero colour write mask, so drawn geometry is left alone.
	 */
	wc_3d_fastclear_retire(to_wildcat(dev));

	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_readback *a = data;
	const struct wildcat_file *priv = file->driver_priv;
	bool depth = a->flags & DRM_WILDCAT_READBACK_DEPTH;
	bool stencil = a->flags & DRM_WILDCAT_READBACK_STENCIL;
	bool front = a->flags & DRM_WILDCAT_READBACK_FRONT;
	bool back = a->flags & DRM_WILDCAT_READBACK_BACK;
	u32 stride, row_bytes, y, base, image;
	bool engine;
	u32 *row;
	int ret = 0;

	if (a->size != sizeof(*a) ||
	    (a->flags & ~(DRM_WILDCAT_READBACK_DEPTH |
			  DRM_WILDCAT_READBACK_STENCIL |
			  DRM_WILDCAT_READBACK_FRONT |
			  DRM_WILDCAT_READBACK_BACK)) || a->pad0)
		return -EINVAL;
	/* Two buffers, two reads.  The render command selects exactly one. */
	if ((depth && stencil) || (front && back) ||
	    ((front || back) && (depth || stencil)))
		return -EINVAL;
	if (!a->width || !a->height)
		return -EINVAL;
	if (!depth && !stencil && (!wc->truecolor || !wc->fb))
		return -EOPNOTSUPP;

	stride = a->stride ? a->stride : a->width * 4;
	row_bytes = a->width * 4;
	if (stride < row_bytes)
		return -EINVAL;
	if (a->data_size < (u64)stride * a->height || !a->data)
		return -EINVAL;

	mutex_lock(&wc->dma_mutex);
	/*
	 * ABI 1.59.  A render node reads back only an explicit target it bound
	 * itself: the shared target is the screen, and handing its contents to
	 * an unauthenticated client is screen capture.  The owner check below
	 * then covers every file.  Explicit depth/stencil readback additionally
	 * honours the fail-closed diagnostic parameter below.
	 */
	if ((file->minor->type == DRM_MINOR_RENDER && !priv->render_target) ||
	    (priv->x11_suspended && !priv->render_target &&
	     wc->context3d.target_owner != file)) {
		wc_dma_unlock(wc);
		return -EACCES;
	}
	if ((depth || stencil) &&
	    (priv->x11_suspended || wc_3d_target_color_only_locked(wc, file))) {
		wc_dma_unlock(wc);
		return -EACCES;
	}
	wc_engine_lock(wc);
	ret = wc_3d_select_target_locked(wc, file);
	if (ret) {
		wc_dma_unlock(wc);
		return ret;
	}
	if (!wc->context3d.target.valid) {
		wc_dma_unlock(wc);
		return -EOPNOTSUPP;
	}
	/* A front image has meaning only for the fullscreen double-buffer
	 * owner, and so (ABI 1.112) does naming the back while its draws go to
	 * the front.  The selector is relative to the programmed image, so a
	 * competing file cannot name that other image. */
	if ((front || back) && (wc->context3d.target.explicit_base ||
		      (!drm_is_current_master(file) &&
		       (!wc->context3d.double_buffered ||
			wc->context3d.double_buffer_owner != file)))) {
		wc_dma_unlock(wc);
		return -EOPNOTSUPP;
	}
	if (wc->context3d.target.explicit_base &&
	    ((!wc->programmed_render_target && wc->context3d.target_owner != file) ||
	     ((depth || stencil) && !READ_ONCE(param_zs_readback_explicit)))) {
		wc_dma_unlock(wc);
		return -EOPNOTSUPP;
	}
	if (a->x >= wc->context3d.target.width ||
	    a->y >= wc->context3d.target.height ||
	    a->width > wc->context3d.target.width - a->x ||
	    a->height > wc->context3d.target.height - a->y) {
		wc_dma_unlock(wc);
		return -EINVAL;
	}
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		wc_dma_unlock(wc);
		return -EIO;
	}

	engine = !depth && !stencil && READ_ONCE(param_readback_engine) &&
		 a->width <= WC_READBACK_MAX_WIDTH;
	if ((front || back) && !engine) {
		wc_dma_unlock(wc);
		return -EOPNOTSUPP;
	}
	/* The image a read names: FRONT the displayed one, BACK the drawn one
	 * (absolute since ABI 1.112, when draws can go to either), otherwise
	 * whichever the programmed descriptor draws into. */
	image = (wc->context3d.target.color_mode & WC3D_COLOR_MODE_IMAGE1) ? 1 : 0;
	if (front && wc->context3d.double_buffered)
		image = wc->context3d.display_image & 1;
	else if (back && wc->context3d.double_buffered)
		image = wc->context3d.draw_image & 1;
	/* Only colour has a CPU-aperture fallback. ZS always uses the engine
	 * read path and has already passed its owner/diagnostic gate. */
	if (wc->context3d.target.explicit_base && !depth && !stencil && !engine) {
		wc_dma_unlock(wc);
		return -EOPNOTSUPP;
	}
	row = kvmalloc((depth || stencil || engine) ?
			 (size_t)row_bytes * a->height : row_bytes,
			 GFP_KERNEL);
	if (!row) {
		wc_dma_unlock(wc);
		return -ENOMEM;
	}
	if (depth || stencil) {
		ret = depth ?
			wc_depth_readback_locked(wc, a->x, a->y, a->width,
						 a->height, row) :
			wc_stencil_readback_locked(wc, a->x, a->y, a->width,
						   a->height, row);
		if (ret)
			goto out;
		for (y = 0; y < a->height; y++) {
			if (copy_to_user(
				u64_to_user_ptr(a->data + (u64)y * stride),
				row + (size_t)y * a->width, row_bytes)) {
				ret = -EFAULT;
				break;
			}
		}
		goto out;
	}
	/*
	 * readback_engine=1: the vendor's ordered chain instead of the aperture.
	 *
	 * No image is selected here.  The read frame carries
	 * context3d.target.color_mode, whose WC3D_COLOR_MODE_IMAGE1 bit already
	 * tracks the current draw image -- it is set and cleared alongside
	 * draw_image at every SWAP -- so the engine reads whichever IMAGE the 3D
	 * target is drawing into, which is what GL_BACK means.  RHEL3 does the
	 * same thing with the same word: ICDReadPixels (kernel 0001e6e5) passes
	 * the client's dwTcFramebufferMode straight into imm word 4 of the read
	 * frame.
	 */
	if (engine) {
		ret = wc_color_readback_locked(wc, a->x, a->y, a->width,
				       a->height, row, image !=
				       ((wc->context3d.target.color_mode &
					 WC3D_COLOR_MODE_IMAGE1) ? 1u : 0u));
		if (ret)
			goto out;
		for (y = 0; y < a->height; y++) {
			if (copy_to_user(
				u64_to_user_ptr(a->data + (u64)y * stride),
				row + (size_t)y * a->width, row_bytes)) {
				ret = -EFAULT;
				break;
			}
		}
		goto out;
	}
	/*
	 * Read the DRAW image, not IMAGE0.
	 *
	 * glReadPixels on a double-buffered context means GL_BACK, and the back
	 * buffer is whichever physical IMAGE the 3D target is currently drawing
	 * into -- which alternates on every SWAP.  Reading IMAGE0 unconditionally
	 * returned the frame from two swaps ago (or a never-written buffer), which
	 * is what made ioquake3's own `screenshot` come back solid black even for
	 * a frame that was on the glass.  Single-buffered, draw_image is 0 and this
	 * is exactly the old behaviour.
	 */
	base = (wc->context3d.double_buffered && image) ? wc->img1 : wc->img0;
	for (y = 0; y < a->height; y++) {
		size_t row_off = base +
				 (size_t)(a->y + y) * wc->stride_px * 4;
		size_t off = row_off + (size_t)a->x * 4;
		u32 x;

		/*
		 * The aperture holds what the scanout path wrote there:
		 * little-endian words of the red-low permutation, i.e. bytes
		 * R,G,B,X ascending.  Undo both to hand back the canonical
		 * ARGB8888 the rest of this ABI speaks (wc_xrgb_to_rlow is its
		 * own inverse, and preserves bytes 1 and 3).
		 *
		 * The top byte is passed through rather than cleared.  It used
		 * to be masked off as "unused, the hardware leaves it 0xff",
		 * which is true only while the framebuffer is configured
		 * WITHOUT an alpha buffer -- and that is a configuration, not a
		 * hardware limit: the vendor DDX advertised 8-bit alpha visuals
		 * with alphaMask 0xff000000 (WCDescribeVisualConfig@00013cfb),
		 * i.e. this very byte, and the client clears the 0x80000000
		 * "no alpha buffer" bit for them
		 * (WCRendInitializeContext@0004ef2e).  Masking here would throw
		 * the destination alpha away before any caller could see it.
		 * A caller whose GL format carries no alpha substitutes 1.0
		 * itself.  Prime the row at x=0 before a sub-rectangle read: on this
		 * SPARC PCI host an isolated read farther into a freshly rendered row
		 * can return the previous pixel until the row's aperture path has been
		 * opened at its base.  A full-row read naturally does this and is the
		 * hardware control for the focused 1x1 readback test.
		 */
		if (a->x)
			readl(wc->fb + row_off);
		for (x = 0; x < a->width; x++)
			row[x] = wc_xrgb_to_rlow(readl(wc->fb + off + x * 4));
		if (copy_to_user(u64_to_user_ptr(a->data + (u64)y * stride),
				 row, row_bytes)) {
			ret = -EFAULT;
			break;
		}
	}
out:
	kvfree(row);
	wc_dma_unlock(wc);
	return ret;
}

/*
 * ABI 1.45: the native in-framebuffer copy (glCopyPixels' fast arm).  The
 * shape mirrors the readback ioctl: same target checks, same ring drain and
 * the fast-clear rule first -- the copy both READS the colour planes (an engine read
 * resolves a tag by itself, but only for the pixels it reads) and WRITES
 * them (a write under an armed tag destroys the whole tag plane on this
 * silicon), so the tag is materialized before either happens.
 */
static int wildcat_copy_ioctl(struct drm_device *dev, void *data,
			      struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_copy *a = data;
	u32 zx, zy, abs_zx, abs_zy, dst_w, dst_h;
	int ret;

	/* The pre-1.49 struct ends at height; DRM zero-fills the tail. */
	if ((a->size != sizeof(*a) &&
	     a->size != offsetof(struct drm_wildcat_copy, zoom_x)) || a->flags)
		return -EINVAL;
	if (!a->width || !a->height)
		return -EINVAL;
	/*
	 * Signed 12.19 zoom, 0 = the legacy 1.0.  Bound both magnitudes
	 * before computing scaled extents or taking a signed absolute value.
	 */
	zx = a->zoom_x ? a->zoom_x : WC_CG_ZOOM_ONE;
	zy = a->zoom_y ? a->zoom_y : WC_CG_ZOOM_ONE;
	if (!zx || !zy || (s32)zx < -((int)WC_CG_ZOOM_INTEGER_MAX << 19) ||
	    (s32)zy < -((int)WC_CG_ZOOM_INTEGER_MAX << 19) ||
	    (s32)zx > ((int)WC_CG_ZOOM_INTEGER_MAX << 19) || (s32)zy > ((int)WC_CG_ZOOM_INTEGER_MAX << 19))
		return -EINVAL;
	/* Only these negative factors have a full-frame hardware oracle. */
	if (((s32)zx < 0 || (s32)zy < 0) &&
	    (zx != (u32)-WC_CG_ZOOM_TWO ||
	     (zy != WC_CG_ZOOM_ONE && zy != (u32)-WC_CG_ZOOM_TWO)))
		return -EINVAL;
	abs_zx = (s32)zx < 0 ? -(s32)zx : zx;
	abs_zy = (s32)zy < 0 ? -(s32)zy : zy;
	dst_w = (u32)(((u64)a->width * abs_zx + (1u << 19) - 1) >> 19);
	dst_h = (u32)(((u64)a->height * abs_zy + (1u << 19) - 1) >> 19);
	if (!dst_w || !dst_h)
		return -EINVAL;
	mutex_lock(&wc->dma_mutex);
	if (!wc_3d_display_write_allowed_locked(wc, file)) {
		wc_dma_unlock(wc);
		return -EBUSY;
	}
	if (wc->scanout_lease.active &&
	    wc->scanout_lease.producer == file &&
	    wc->scanout_lease.state == WC_SCANOUT_FRAME_READY) {
		wc_dma_unlock(wc);
		return -EBUSY;
	}
	wc_engine_lock(wc);
	ret = wc_3d_select_target_locked(wc, file);
	if (ret) {
		wc_dma_unlock(wc);
		return ret;
	}
	if (!wc->context3d.target.valid) {
		wc_dma_unlock(wc);
		return -EOPNOTSUPP;
	}
	/* Resolve an authorized owner's tag only after ownership is checked. */
	wc_3d_fastclear_retire_locked(wc);
	if (a->src_x >= wc->context3d.target.width ||
	    a->src_y >= wc->context3d.target.height ||
	    a->width > wc->context3d.target.width - a->src_x ||
	    a->height > wc->context3d.target.height - a->src_y ||
	    a->dst_x >= wc->context3d.target.width ||
	    a->dst_y >= wc->context3d.target.height ||
	    dst_w > wc->context3d.target.width - a->dst_x ||
	    dst_h > wc->context3d.target.height - a->dst_y) {
		wc_dma_unlock(wc);
		return -EINVAL;
	}
	/*
	 * The 2x rightward, same-row overlap was measured against a full-frame
	 * snapshot on the Blade.  Every other scaled overlap stays refused.
	 */
	if ((zx != WC_CG_ZOOM_ONE || zy != WC_CG_ZOOM_ONE) &&
	    a->src_x < a->dst_x + dst_w && a->dst_x < a->src_x + a->width &&
	    a->src_y < a->dst_y + dst_h && a->dst_y < a->src_y + a->height) {
		if (zx != WC_CG_ZOOM_TWO || zy != WC_CG_ZOOM_ONE ||
		    a->dst_y != a->src_y || a->dst_x <= a->src_x) {
			wc_dma_unlock(wc);
			return -EINVAL;
		}
	}
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		wc_dma_unlock(wc);
		return -EIO;
	}
	ret = wc_copy_rect_locked(wc, a->src_x, a->src_y, a->dst_x, a->dst_y,
				  a->width, a->height, zx, zy);
	if (!ret)
		wc_3d_note_drawn_locked(wc, file);
	wc_dma_unlock(wc);
	return ret;
}

/*
 * ABI 1.69/1.101.  Write host depth or stencil words into the selected plane:
 * READBACK_DEPTH's inverse, in its encoding and coordinates, and gated like
 * the other writes into a target (COPY): the caller must be allowed to draw
 * into the target it selects, and a render node only into its own.
 */
static int wildcat_zs_write_ioctl(struct drm_device *dev, void *data,
				  struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_zs_write *a = data;
	u32 stride, row_bytes, y;
	u32 *depth;
	int ret;

	if (a->size != sizeof(*a) ||
	    (a->flags != DRM_WILDCAT_ZS_WRITE_DEPTH &&
	     a->flags != DRM_WILDCAT_ZS_WRITE_STENCIL) ||
	    a->pad0)
		return -EINVAL;
	if (!a->width || !a->height || a->width > 0x10000 ||
	    a->height > 0x10000)
		return -EINVAL;
	if (!READ_ONCE(param_zs_write))
		return -EOPNOTSUPP;
	stride = a->stride ? a->stride : a->width * 4;
	row_bytes = a->width * 4;
	if (stride < row_bytes || !a->data ||
	    a->data_size < (u64)stride * (a->height - 1) + row_bytes)
		return -EINVAL;

	depth = kvmalloc_array(a->height, row_bytes, GFP_KERNEL);
	if (!depth)
		return -ENOMEM;
	for (y = 0; y < a->height; y++) {
		if (copy_from_user(depth + (size_t)y * a->width,
				   u64_to_user_ptr(a->data + (u64)y * stride),
				   row_bytes)) {
			kvfree(depth);
			return -EFAULT;
		}
	}

	mutex_lock(&wc->dma_mutex);
	if (wc_3d_target_color_only_locked(wc, file)) {
		ret = -EACCES;
		goto out;
	}
	if (!wc_3d_display_write_allowed_locked(wc, file)) {
		ret = -EBUSY;
		goto out;
	}
	if (wc->scanout_lease.active &&
	    wc->scanout_lease.producer == file &&
	    wc->scanout_lease.state == WC_SCANOUT_FRAME_READY) {
		ret = -EBUSY;
		goto out;
	}
	wc_engine_lock(wc);
	ret = wc_3d_select_target_locked(wc, file);
	if (ret)
		goto out;
	if (!wc->context3d.target.valid ||
	    (wc->context3d.target.explicit_base &&
	     !wc->programmed_render_target &&
	     wc->context3d.target_owner != file)) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	if (a->x >= wc->context3d.target.width ||
	    a->y >= wc->context3d.target.height ||
	    a->width > wc->context3d.target.width - a->x ||
	    a->height > wc->context3d.target.height - a->y) {
		ret = -EINVAL;
		goto out;
	}
	/* An armed depth tag would expand over the written samples later. */
	wc_3d_fastclear_retire_locked(wc);
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	wc_write_gsr(wc, wc->gsr_main);
	if (a->flags == DRM_WILDCAT_ZS_WRITE_STENCIL)
		ret = wc_stencil_write_locked(wc, a->x, a->y, a->width,
					      a->height, depth, a->width);
	else
		ret = wc_zs_write_locked(wc, a->x, a->y, a->width,
					 a->height, depth, a->width);
out:
	wc_dma_unlock(wc);
	kvfree(depth);
	return ret;
}

/* Caller holds dma_mutex; closing/master-loss may no longer run hardware. */
static bool wildcat_x11_drop_locked(struct wildcat_device *wc,
				   struct drm_file *file)
{
	struct wildcat_file *priv, *tmp;
	bool released = false;

	list_for_each_entry_safe(priv, tmp, &wc->x11_clients, x11_link) {
		if (priv->file != file && priv->x11_master != file)
			continue;
		priv->x11_granted = false;
		priv->x11_master = NULL;
		if (wc->context3d.double_buffer_owner == priv->file) {
			wc->context3d.double_buffer_owner = NULL;
			released = true;
		}
		list_del_init(&priv->x11_link);
	}
	return released;
}

static int wildcat_x11_ioctl(struct drm_device *dev, void *data,
			     struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	struct drm_wildcat_x11 *a = data;
	struct wildcat_file *priv = file->driver_priv;
	struct file *client_filp = NULL;
	struct drm_file *client;
	bool released = false;
	bool release_msaa = false;
	bool hidden_changed = false;
	int ret = 0;

	if (a->size != sizeof(*a) || a->flags || a->mode_serial ||
	    a->reserved)
		return -EINVAL;
	if (a->op == DRM_WILDCAT_X11_QUERY) {
		struct drm_gem_object *obj = NULL;

		if (a->client_fd)
			return -EINVAL;
		if ((a->cookie || a->gem_handle) && !drm_is_current_master(file))
			return -EACCES;
		if (a->gem_handle) {
			if (a->cookie)
				return -EINVAL;
			obj = drm_gem_object_lookup(file, a->gem_handle);
			if (!obj)
				return -ENOENT;
		}
		mutex_lock(&wc->dma_mutex);
		if (obj) {
			struct wc_tex_alloc *al;

			spin_lock(&wc->snapshot_lock);
			al = wc_gem_snapshot(obj);
			spin_unlock(&wc->snapshot_lock);
			if (!al || !al->owner) {
				ret = -ENOENT;
				goto query_out;
			}
			priv = al->owner->driver_priv;
		} else if (a->cookie) {
			struct wildcat_file *candidate;

			priv = NULL;
			list_for_each_entry(candidate, &wc->x11_clients, x11_link)
				if (candidate->x11_cookie == a->cookie &&
				    candidate->x11_master == file) {
					priv = candidate;
					break;
				}
			if (!priv) {
				ret = -ENOENT;
				goto query_out;
			}
		}
		if (priv->file != file && priv->x11_master != file) {
			ret = -EACCES;
			goto query_out;
		}
		a->cookie = priv->x11_cookie;
		a->flags = (priv->x11_client ? DRM_WILDCAT_X11_REGISTERED : 0) |
			(priv->x11_granted ? DRM_WILDCAT_X11_GRANTED : 0) |
			(priv->x11_suspended ? DRM_WILDCAT_X11_SUSPENDED : 0) |
			(wc->context3d.double_buffer_owner == priv->file ?
			 DRM_WILDCAT_X11_EXCLUSIVE : 0);
		a->mode_serial = wc->mode_serial;
query_out:
		wc_dma_unlock(wc);
		if (obj)
			drm_gem_object_put(obj);
		return ret;
	}
	if (a->gem_handle)
		return -EINVAL;
	if (!drm_is_current_master(file))
		return -EACCES;
	if (a->op == DRM_WILDCAT_X11_REGISTER) {
		if (a->cookie)
			return -EINVAL;
		client_filp = fget(a->client_fd);
		if (!client_filp)
			return -EBADF;
		if (client_filp->f_op != file->filp->f_op) {
			ret = -EINVAL;
			goto put;
		}
		client = client_filp->private_data;
		if (!client || client == file || client->minor->dev != dev ||
		    client->minor->type != DRM_MINOR_PRIMARY) {
			ret = -EINVAL;
			goto put;
		}
		priv = client->driver_priv;
	} else if ((a->op != DRM_WILDCAT_X11_GRANT &&
		    a->op != DRM_WILDCAT_X11_REVOKE &&
		    a->op != DRM_WILDCAT_X11_SUSPEND &&
		    a->op != DRM_WILDCAT_X11_RESUME) ||
		   a->client_fd || !a->cookie) {
		return -EINVAL;
	}
	mutex_lock(&wc->dma_mutex);
	if (a->op == DRM_WILDCAT_X11_REGISTER) {
		if (priv->x11_client || wc->x11_cookie_next == U32_MAX ||
		    wc->context3d.double_buffer_owner == client) {
			ret = -EBUSY;
			goto unlock;
		}
		priv->x11_client = true;
		priv->x11_master = file;
		priv->x11_cookie = ++wc->x11_cookie_next;
		list_add_tail(&priv->x11_link, &wc->x11_clients);
		a->cookie = priv->x11_cookie;
		goto unlock;
	}
	priv = NULL;
	{
		struct wildcat_file *candidate;

		list_for_each_entry(candidate, &wc->x11_clients, x11_link)
			if (candidate->x11_cookie == a->cookie &&
			    candidate->x11_master == file) {
				priv = candidate;
				break;
			}
	}
	if (!priv) {
		ret = -ENOENT;
		goto unlock;
	}
	if (a->op == DRM_WILDCAT_X11_SUSPEND && !priv->x11_suspended) {
		/* Retain the request so contexts sharing this fd can resume it
		 * without rebuilding their per-file lease bookkeeping. */
		if (priv->hidden_draw) {
			wc->context3d.hidden_draw_count--;
			hidden_changed = true;
		}
		priv->x11_suspended = true;
	}
	if (a->op == DRM_WILDCAT_X11_RESUME) {
		if (!priv->x11_suspended)
			goto unlock;
		if (priv->hidden_draw && wc->context3d.double_buffer_owner) {
			ret = -EBUSY;
			goto unlock;
		}
		if (priv->hidden_draw) {
			wc->context3d.hidden_draw_count++;
			hidden_changed = true;
		}
		priv->x11_suspended = false;
		goto unlock;
	}
	if (a->op == DRM_WILDCAT_X11_GRANT && priv->x11_suspended) {
		ret = -EACCES;
		goto unlock;
	}
	priv->x11_granted = a->op == DRM_WILDCAT_X11_GRANT;
	if (!priv->x11_granted && wc->context3d.msaa_owner == priv->file)
		release_msaa = true;
	if (!priv->x11_granted &&
	    wc->context3d.double_buffer_owner == priv->file) {
		wc->context3d.double_buffer_owner = NULL;
		released = true;
	}
unlock:
	wc_dma_unlock(wc);
	if (release_msaa)
		ret = wc_3d_force_msaa_off(wc);
	if ((released || hidden_changed) && !ret) {
		ret = wc_3d_settle_buffering(wc);
		if (released && !ret)
			wildcat_restore_scanout(wc);
	}
put:
	if (client_filp)
		fput(client_filp);
	return ret;
}

static const struct drm_ioctl_desc wildcat_ioctls[] = {
	DRM_IOCTL_DEF_DRV(WILDCAT_X11, wildcat_x11_ioctl,
			  DRM_AUTH | DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(WILDCAT_GET_INFO, wildcat_get_info_ioctl,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(WILDCAT_GEM_CREATE, wc_gem_create_ioctl,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(WILDCAT_GEM_MMAP_OFFSET, wc_gem_mmap_offset_ioctl,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(WILDCAT_RENDER_TARGET, wildcat_render_target_ioctl,
			  DRM_AUTH | DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(WILDCAT_TEXCOPY, wildcat_texcopy_ioctl,
			  DRM_AUTH | DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(WILDCAT_SNAPSHOT, wildcat_snapshot_ioctl,
			  DRM_AUTH | DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(WILDCAT_PRESENT_COPY, wildcat_present_copy_ioctl,
			  DRM_MASTER),
	DRM_IOCTL_DEF_DRV(WILDCAT_SCANOUT_LEASE, wildcat_scanout_lease_ioctl,
			  DRM_MASTER),
	DRM_IOCTL_DEF_DRV(WILDCAT_2D, wildcat_2d_ioctl, DRM_MASTER),
	DRM_IOCTL_DEF_DRV(WILDCAT_2D_UPLOAD, wildcat_2d_upload_ioctl,
			  DRM_MASTER),
	DRM_IOCTL_DEF_DRV(WILDCAT_SUBMIT, wildcat_submit_ioctl,
			  DRM_AUTH | DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(WILDCAT_WAIT, wildcat_wait_ioctl,
			  DRM_AUTH | DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(WILDCAT_CLEAR, wildcat_clear_ioctl,
			  DRM_AUTH | DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(WILDCAT_TEXTURE, wildcat_texture_ioctl,
			  DRM_AUTH | DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(WILDCAT_MIPMAP, wildcat_mipmap_ioctl,
			  DRM_AUTH | DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(WILDCAT_READBACK, wildcat_readback_ioctl,
			  DRM_AUTH | DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(WILDCAT_COPY, wildcat_copy_ioctl, DRM_AUTH),
	DRM_IOCTL_DEF_DRV(WILDCAT_ZS_WRITE, wildcat_zs_write_ioctl,
			  DRM_AUTH | DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(WILDCAT_FB_TRANSFER, wildcat_fb_transfer_ioctl,
			  DRM_MASTER),
	DRM_IOCTL_DEF_DRV(WILDCAT_TARGET, wildcat_target_ioctl, DRM_AUTH),
	DRM_IOCTL_DEF_DRV(WILDCAT_MSAA, wildcat_msaa_ioctl, DRM_AUTH),
	DRM_IOCTL_DEF_DRV(WILDCAT_ACCUM, wildcat_accum_ioctl, DRM_AUTH),
};

/* Dual-head KMS owns both Cougars. The private engine ABI assumes that they
 * cooperate on one screen, including the ostensibly read-only operations.
 * Reject before copying arguments or entering any handler, on both native
 * and compat fds. Only RAM-backed GEM and topology discovery are independent
 * of that assumption. Unknown future private commands fail closed too.
 */
static bool wildcat_ioctl_single_head(struct file *filp, unsigned int cmd)
{
	struct drm_file *file = filp->private_data;
	unsigned int nr = DRM_IOCTL_NR(cmd);

	if (!to_wildcat(file->minor->dev)->dual_head ||
	    DRM_IOCTL_TYPE(cmd) != DRM_IOCTL_BASE ||
	    nr < DRM_COMMAND_BASE || nr >= DRM_COMMAND_END)
		return false;
	return nr != DRM_COMMAND_BASE + DRM_WILDCAT_GET_INFO &&
	       nr != DRM_COMMAND_BASE + DRM_WILDCAT_GEM_CREATE &&
	       nr != DRM_COMMAND_BASE + DRM_WILDCAT_GEM_MMAP_OFFSET;
}

static long wildcat_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	if (wildcat_ioctl_single_head(filp, cmd))
		return -EOPNOTSUPP;
	return drm_ioctl(filp, cmd, arg);
}

static long wildcat_compat_ioctl(struct file *filp, unsigned int cmd,
				 unsigned long arg)
{
	if (wildcat_ioctl_single_head(filp, cmd))
		return -EOPNOTSUPP;
	return drm_compat_ioctl(filp, cmd, arg);
}

DEFINE_DRM_GEM_FOPS(wildcat_gem_fops);
static struct file_operations wildcat_fops;

static void wc_render_targets_release_file(struct wildcat_device *wc,
					   struct drm_file *file)
{
	struct wc_render_target *target, *tmp;
	struct wildcat_file *priv = file->driver_priv;

	mutex_lock(&wc->render_target_mutex);
	mutex_lock(&wc->dma_mutex);
	if (priv->render_target) {
		wc_3d_release_render_target_locked(wc, priv->render_target, true);
		wc_render_node_unbind_locked(wc, priv);
	}
	if (wc->bound_render_target && wc->bound_render_target->owner == file)
		wc->bound_render_target = NULL;
	wc_dma_unlock(wc);
	list_for_each_entry_safe(target, tmp, &wc->render_targets, link) {
		if (target->owner != file)
			continue;
		if (target->attached_obj)
			drm_gem_object_put(target->attached_obj);
		list_del(&target->link);
		kfree(target);
	}
	mutex_unlock(&wc->render_target_mutex);
}

/*
 * The texture allocator is a single device-wide slot.  A client that exits
 * without TEX_FREE (crash, assert, ^C mid-probe) would leave it live and
 * every later TEX_ALLOC -EBUSY until module unload, so the slot is tied to
 * the allocating file and released with it.
 */
static int wildcat_open(struct drm_device *dev, struct drm_file *file)
{
	struct wildcat_file *priv = kzalloc(sizeof(*priv), GFP_KERNEL);

	if (!priv)
		return -ENOMEM;
	priv->file = file;
	INIT_LIST_HEAD(&priv->x11_link);
	file->driver_priv = priv;
	return 0;
}

static void wildcat_postclose(struct drm_device *dev, struct drm_file *file)
{
	wc_scanout_lease_drop_file(to_wildcat(dev), file);
	/*
	 * A tag must never outlive the file that armed it.  Retire
	 * UNCONDITIONALLY -- do not gate on task identity.  Gating is exactly how
	 * the Solaris kernel leaks its own fast-clear ownership
	 * (ifb_cleanup_minordev@0010cea0 releases only when the CLOSING thread's
	 * ktid equals the ACQUIRING thread's), and rank 4 died with device state
	 * outstanding across a module reload.
	 */
	if (to_wildcat(dev)->context3d.fastclear.armed)
		wc_3d_fastclear_retire(to_wildcat(dev));

	struct wildcat_device *wc = to_wildcat(dev);
	bool release_double_buffer, release_target, release_msaa;
	bool release_hidden;

	mutex_lock(&wc->dma_mutex);
	wc_snapshot_release_grants(wc, file);
	wc_tex_release_file(wc, file);
	release_double_buffer = wc->context3d.double_buffer_owner == file;
	release_double_buffer |= wildcat_x11_drop_locked(wc, file);
	release_hidden = wc_3d_hidden_draw_remove(wc, file);
	release_target = wc->context3d.target_owner == file;
	release_msaa = wc->context3d.msaa_owner == file;
	if (wc->context3d.accum_owner == file)
		wc->context3d.accum_owner = NULL;
	if (!wc->context3d.accum_owner)
		wc->context3d.accum_cookie = 0;
	/* fastclear=2 history is per process in spirit but device-wide in
	 * storage: a fresh client starts with the tag path available. */
	wc->context3d.fastclear_draw_retired = false;
	{
		unsigned int image;
		for (image = 0; image < ARRAY_SIZE(wc->snapshot_writer); image++)
			if (wc->snapshot_writer[image] == file) {
				wc->snapshot_writer[image] = NULL;
				wc->snapshot_generation[image]++;
			}
	}
	wc_dma_unlock(wc);

	/* The resolver/store uses the display target and double-buffer routing, so
	 * retire it before restoring either of those independently. */
	if (release_msaa && wc_3d_force_msaa_off(wc)) {
		mutex_lock(&wc->dma_mutex);
		if (wc->context3d.msaa_owner == file)
			wc->context3d.msaa_owner = NULL;
		wc_dma_unlock(wc);
	}

	/*
	 * Put buffering back to the module-parameter default.  Without this a
	 * client that crashed while double-buffered would leave the 2D path
	 * drawing into whichever IMAGE happens to be hidden.  Takes dma_mutex
	 * itself, hence outside the section above.
	 */
	if (release_target) {
		int target_ret;

		mutex_lock(&wc->render_target_mutex);
		target_ret = wc_3d_set_target(wc, file, false, 0, 0, NULL);
		mutex_unlock(&wc->render_target_mutex);
		if (target_ret) {
		/* A wedged/stopping device cannot execute the ordering boundary.
		 * It rejects further work anyway, but never retain a closing file's
		 * pointer or private-target policy in persistent context state. */
			mutex_lock(&wc->render_target_mutex);
			mutex_lock(&wc->dma_mutex);
			if (wc->context3d.target_owner == file) {
				wc_3d_trace_target_locked(wc, file, "postclose-drop", target_ret);
				wc->context3d.target_owner = NULL;
				wc->context3d.target_owner_coexists = false;
				wc->context3d.target_owner_color_only = false;
				/* The shared descriptor, which is the display
				 * target only when that is what unbound files
				 * draw into; no boundary is possible here. */
				wc->context3d.explicit_programmed = false;
				wc->context3d.front_programmed = false;
				wc->context3d.target =
					wc->context3d.shared_target;
				wc->context3d.target_generation++;
			}
			if (wc->bound_render_target && wc->bound_render_target->owner == file)
				wc->bound_render_target = NULL;
			wc_dma_unlock(wc);
			mutex_unlock(&wc->render_target_mutex);
		}
	}
	wc_render_targets_release_file(wc, file);
	/* Target restoration must come first: an explicit target deliberately
	 * refuses double buffering.  Once DISPLAY is live, restore the configured
	 * buffering default for a file that owned both policies. */
	if (release_double_buffer) {
		mutex_lock(&wc->dma_mutex);
		if (wc->context3d.double_buffer_owner == file)
			wc->context3d.double_buffer_owner = NULL;
		wc_dma_unlock(wc);
	}
	/* Settle against what remains: hidden files keep the device double-
	 * buffered (with IMAGE0 displayed); nothing left means the module
	 * default. */
	if (release_double_buffer || release_hidden)
		wc_3d_settle_buffering(wc);
	if (release_double_buffer)
		wildcat_restore_scanout(wc);
	wc_recovery_queue(wc);
	kfree(file->driver_priv);
	file->driver_priv = NULL;
}

void wc_scanout_lease_drop_file(struct wildcat_device *wc,
				struct drm_file *file)
{
	mutex_lock(&wc->render_target_mutex);
	mutex_lock(&wc->dma_mutex);
	if ((wc->scanout_lease.active &&
	     (wc->scanout_lease.master == file ||
	      wc->scanout_lease.producer == file)) ||
	    wc->scanout_lease.retired_producer == file)
		wc_scanout_lease_drop_locked(wc);
	wc_dma_unlock(wc);
	mutex_unlock(&wc->render_target_mutex);
}

static void wildcat_master_drop(struct drm_device *dev,
				struct drm_file *file)
{
	struct wildcat_device *wc = to_wildcat(dev);
	bool released, release_msaa;

	(void)file;
	mutex_lock(&wc->render_target_mutex);
	mutex_lock(&wc->dma_mutex);
	/* The sole DRM master owns every grant and every fallback snapshot. */
	wc_scanout_lease_drop_locked(wc);
	release_msaa = wc->context3d.msaa_owner &&
		((struct wildcat_file *)wc->context3d.msaa_owner->driver_priv)->x11_master == file;
	released = wildcat_x11_drop_locked(wc, file);
	wc_dma_unlock(wc);
	mutex_unlock(&wc->render_target_mutex);
	if (release_msaa)
		wc_3d_force_msaa_off(wc);
	if (released)
		wc_3d_settle_buffering(wc);
}

static const struct drm_driver wildcat_drm_driver = {
	/*
	 * DRIVER_RENDER creates the render node, which is what makes this device
	 * usable by a real GL client at all: Mesa's EGL device model assumes that
	 * a device without one cannot render, and refuses to initialize (both
	 * loader_is_device_render_capable() and EGL's own device enumeration skip
	 * such a device).  A render-node file may allocate shmem GEM and bind a
	 * private colour target of its own; it may draw into, finish, wait on and
	 * read back that target only.  KMS, dumb buffers and display selection
	 * remain unavailable (docs/12-buffers-and-presentation.md section 12.12.1).  A
	 * direct GL client under X reaches the engine as an authenticated
	 * primary client instead.
	 */
	.driver_features	= DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC |
				  DRIVER_RENDER,
	.open			= wildcat_open,
	.postclose		= wildcat_postclose,
	.master_drop		= wildcat_master_drop,
	.name			= "wildcat",
	.desc			= "3DLabs Wildcat 4 / Sun XVR-600/1200 (DRM/KMS)",
	.major			= 0,
	.minor			= 6,
	.fops			= &wildcat_fops,
	.ioctls			= wildcat_ioctls,
	.num_ioctls		= ARRAY_SIZE(wildcat_ioctls),
	.gem_create_object	= wc_gem_create_object,
#ifdef DRM_FBDEV_SHMEM_DRIVER_OPS
	DRM_FBDEV_SHMEM_DRIVER_OPS,
#endif
	DRM_GEM_SHMEM_DRIVER_OPS,
};

/*
 * Live state, read-only: /sys/kernel/debug/dri/0/wildcat_state
 *
 * Which image is being displayed is not readable from any register -- display
 * selection is a control-plane FILL, so this bookkeeping is the only account of
 * it.  Without it, a userspace grab of "the front buffer" cannot know which
 * plane that is, and every double-buffering measurement is guesswork: the back
 * buffer is legitimately half-drawn at any instant, so grabbing the wrong one
 * looks exactly like missing content.  That mistake has cost real time.
 */
static int wildcat_debugfs_state(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *ent = m->private;
	struct wildcat_device *wc = to_wildcat(ent->dev);

	/* Safe for lab-tool preflight: this reads software latches, never a BAR. */
	seq_printf(m, "engine_wedged     %u\n", wc_engine_is_wedged(wc));
	seq_printf(m,
		   "fastclear      %s armed=%llu retired=%llu outstanding=%u owner=%p auto-skipped=%llu draw-retired=%u\n",
		   param_fastclear == 2 ? "auto" : param_fastclear ? "on" : "off",
		   (unsigned long long)wc->context3d.fastclear_armed_count,
		   (unsigned long long)wc->context3d.fastclear_retired_count,
		   wc->context3d.fastclear.armed,
		   wc->context3d.fastclear_owner,
		   (unsigned long long)wc->context3d.fastclear_auto_skipped,
		   wc->context3d.fastclear_draw_retired);
	/* The two live destinations and which one is programmed: a draw that
	 * lands in neither the caller's target nor the scanout is answered here
	 * rather than by inference.  docs/12-buffers-and-presentation.md 12.2.6 */
	seq_printf(m,
		   "target programmed %s owner=%s%s\n",
		   wc->context3d.explicit_programmed ? "explicit" : "shared",
		   wc->context3d.target_owner || wc->render_target_count ? "held" : "none",
		   wc->render_target_count ? " (render node)" :
		   wc->context3d.target_owner_color_only ? " (X11 colour only)" : "");
	seq_printf(m, "render_targets_bound %u\n", wc->render_target_count);
	seq_printf(m,
		   "  shared   %ux%u base +%08x percougar +%08x colour %08x clear %08x expl=%u\n",
		   wc->context3d.shared_target.width,
		   wc->context3d.shared_target.height,
		   wc->context3d.shared_target.global_byte_offset,
		   wc->context3d.shared_target.per_cougar_byte_offset,
		   wc->context3d.shared_target.color_mode,
		   wc->context3d.shared_target.clear_mode,
		   wc->context3d.shared_target.explicit_base);
	seq_printf(m,
		   "  explicit %ux%u base +%08x percougar +%08x colour %08x clear %08x expl=%u\n",
		   wc->context3d.explicit_target.width,
		   wc->context3d.explicit_target.height,
		   wc->context3d.explicit_target.global_byte_offset,
		   wc->context3d.explicit_target.per_cougar_byte_offset,
		   wc->context3d.explicit_target.color_mode,
		   wc->context3d.explicit_target.clear_mode,
		   wc->context3d.explicit_target.explicit_base);
	seq_printf(m,
		   "  current  %ux%u base +%08x percougar +%08x colour %08x clear %08x expl=%u\n",
		   wc->context3d.target.width, wc->context3d.target.height,
		   wc->context3d.target.global_byte_offset,
		   wc->context3d.target.per_cougar_byte_offset,
		   wc->context3d.target.color_mode,
		   wc->context3d.target.clear_mode,
		   wc->context3d.target.explicit_base);
	seq_printf(m, "double_buffered   %u\n", wc->context3d.double_buffered);
	seq_printf(m, "display_image     %u\n", wc->context3d.display_image);
	seq_printf(m, "draw_image        %u\n", wc->context3d.draw_image);
	seq_printf(m, "drawn_images      %#x\n", wc->context3d.drawn_images);
	seq_printf(m, "double_buf_owner  %s\n",
		   wc->context3d.double_buffer_owner ? "held" : "none");
	seq_printf(m, "hidden_draw_files %u\n",
		   wc->context3d.hidden_draw_count);
	seq_printf(m, "x11_front_draws  %llu\n",
		   (unsigned long long)wc->x11_front_draws);
	seq_printf(m, "msaa_active       %u\n", wc->context3d.msaa_active);
	seq_printf(m, "msaa_owner        %s\n",
		   wc->context3d.msaa_owner ? "held" : "none");
	seq_printf(m, "accum_owner       %s\n",
		   wc->context3d.accum_owner ? "held" : "none");
	seq_printf(m, "accum_cookie      0x%08x\n",
		   wc->context3d.accum_cookie);
	seq_printf(m, "msaa_msctrl       0x%08x\n",
		   wc->context3d.msaa_msctrl);
	seq_printf(m,
		   "msaa_store        base_tile 0x%08x, base_word 0x%08x, global +0x%08x, pitch %u, %u blocks/cougar, %u bytes\n",
		   wc->context3d.msaa_layout.base_tile,
		   wc->context3d.msaa_layout.base_word,
		   wc->context3d.msaa_layout.global_byte_offset,
		   wc->context3d.msaa_layout.pitch,
		   wc->context3d.msaa_layout.blocks_per_cougar,
		   wc->context3d.msaa_layout.total_bytes);
	seq_printf(m, "img0_offset       0x%x\n", wc->img0);
	seq_printf(m, "img1_offset       0x%x\n", wc->img1);
	seq_printf(m, "swap_count        %u\n", wc->swap_count);
	seq_printf(m, "draw_img          %u / %u\n",
		   wc->draw_img[0], wc->draw_img[1]);
	seq_printf(m, "swap_img          %u / %u\n",
		   wc->swap_img[0], wc->swap_img[1]);
	seq_printf(m, "swap_skipped      %u (nothing drawn -- kept the frame)\n",
		   wc->swap_skipped_undrawn);
	seq_printf(m, "swap_after_expl   %u (switched back from an explicit target)\n",
		   wc->swap_after_explicit);
	seq_printf(m, "target_keep_buf   %u (binds that kept the display buffering)\n",
		   wc->target_keep_buffering);
	seq_printf(m, "front_switches    %u (display image switches, GL_FRONT %s)\n",
		   wc->front_image_switches,
		   wc->context3d.front_programmed ? "programmed" : "not programmed");
	seq_printf(m, "snapshot_copies   %u\n", wc->snapshot_copies);
	seq_printf(m, "snapshot_area     %llu copied / %llu full, %llu partial, %llu fallback\n",
		   wc->snapshot_pixels, wc->snapshot_full_pixels,
		   wc->snapshot_partial, wc->snapshot_fallback);
	seq_printf(m,
		   "swap_stream_wait  %u swaps: finish %llu us avg, %llu us max; beam in blank %u, first eighth %u, mid-frame %u (last vpos %d)\n",
		   wc->swap_wait_runs,
		   wc->swap_wait_runs ?
		   div_u64(wc->swap_wait_ns / 1000, wc->swap_wait_runs) : 0ull,
		   div_u64(wc->swap_wait_max_ns, 1000),
		   wc->swap_wait_in_blank, wc->swap_wait_after_blank,
		   wc->swap_wait_mid_frame, wc->swap_wait_last_vpos);
	seq_printf(m,
		   "texcopy_ring      %u queued, %u witnessed (%u by the worker), %u pending, %u FRAMEs without a drain (%u paced, %llu us), %llu us IRQ deferred%s\n",
		   wc->texcopy_ring_jobs, wc->texcopy_ring_witnessed,
		   wc->texcopy_ring_by_worker, READ_ONCE(wc->texcopy_ring_queued),
		   wc->texcopy_frame_unblocked, wc->texcopy_frame_throttled,
		   div_u64(wc->texcopy_frame_throttle_ns, 1000),
		   div_u64(wc->texcopy_masked_ns, 1000),
		   READ_ONCE(wc->texcopy_irq_masked) ? " (deferred now)" : "");
	seq_printf(m,
		   "swap_async        %u released by VRT, %u forced, %llu us avg hold (param %d)\n",
		   wc->swap_async_vrt, wc->swap_async_forced,
		   (wc->swap_async_vrt + wc->swap_async_forced) ?
		   div_u64(wc->swap_async_hold_ns / 1000,
			   wc->swap_async_vrt + wc->swap_async_forced) : 0ull,
		   param_swap_async);
	seq_printf(m,
		   "swap_worker       %u finish triplets run at the quiesced boundary, %u gave up\n",
		   wc->swap_worker_runs, wc->swap_worker_gaveup);
	seq_printf(m,
		   "hold_waiters      %u producers slept for a held swap, %llu us total, %llu us avg\n",
		   wc->hold_waiters, div_u64(wc->hold_wait_ns, 1000),
		   wc->hold_waiters ?
		   div_u64(wc->hold_wait_ns / 1000, wc->hold_waiters) : 0ull);
	seq_printf(m,
		   "swap_isr          %llu ns avg, %u ns worst (IRQ entry -> display-select GO); %u edge(s) skipped as late, %u as not-ready, period %u ns\n",
		   wc->swap_async_vrt ?
		   div_u64(wc->swap_isr_ns, wc->swap_async_vrt) : 0ull,
		   wc->swap_isr_max_ns, wc->swap_async_late,
		   wc->swap_async_notready, wc->vrt_period_ns);
	seq_printf(m, "swap_vblank       %u in-window, %u missed (param %d)\n",
		   wc->swap_vblank_hits, wc->swap_vblank_misses,
		   param_swap_vblank);
	seq_printf(m, "irq_counts        %u total, %u DMA, %u VRT, %u pause\n",
		   wc->intrs, wc->dma_intrs, wc->vblank_intrs, wc->pause_intrs);
	seq_printf(m, "irq_subsys        last status 0x%08x, %u ack(s) with no leaf (run %u)%s\n",
		   wc->last_irq_status, wc->subsys_noleaf, wc->subsys_noleaf_run,
		   wc->subsys_stormed ? ", SOURCE MASKED" : "");
	seq_printf(m,
		   "thermal          %d mC, monitor %s, DRAW %s, samples %u, errors %u, throttle events %u (trip %d / hyst %d mC)\n",
		   READ_ONCE(wc->thermal_mdeg),
		   READ_ONCE(wc->thermal_monitor_active) ? "on" : "off",
		   READ_ONCE(wc->thermal_throttled) ? "slow" : "normal",
		   wc->thermal_samples, wc->thermal_read_errors,
		   wc->thermal_throttle_events, WC_THERMAL_TRIP_MDEG,
		   WC_THERMAL_HYST_MDEG);
	seq_printf(m,
		   "thermal_irq       %s, OS leaf %s, irqs %u, spurious %u, re-arms %u, pending %s\n",
		   wc->thermal_irq_stormed ? "GIVEN UP (group held by an unknown leaf)" :
		   wc->thermal_irq_armed ? "armed" : "off",
		   /* Never an MMIO read on a wedged card: on sparc64 it can be a
		    * panic, and this file is read by scripts that outlive a wedge. */
		   wc->thermal_sensor_present && wc->regs &&
		   !wc_engine_is_wedged(wc) &&
		   (readl(wc->regs + WC_I2C_SENSOR) & WC_I2C_SENSOR_OS) ?
			"ASSERTED" : "clear",
		   wc->thermal_irqs, wc->thermal_irq_spurious,
		   wc->thermal_irq_rearms,
		   wc->thermal_irq_pending ? "yes" : "no");
	seq_printf(m, "connect_leaf      %u acknowledged (%u by the poll), %u hot-plug uevents (%u head-0 status changes), last low byte %02x, group storm latch %u\n",
		   wc->connect_acks, wc->connect_polled, wc->connect_uevents,
		   wc->connect_head0_changes, wc->connect_status,
		   wc->thermal_irq_stormed);
	seq_printf(m, "vblank_irq        %s\n",
		   wc->vblank_irq_enabled ? "armed" : "disarmed");
	seq_printf(m, "wait_count        %u (sleeps %u)\n",
		   wc->wait_count, wc->wait_sleeps);
	seq_printf(m, "engine_lock       %u engine primitives ran without it\n",
		   wc->engine_lock_misses);
	seq_printf(m, "ring_drain        %u calls, %u spins, %u sleeps, %u missed-IRQ wakeups, %llu ns waiting\n",
		   wc->drain_calls, wc->drain_spins, wc->drain_sleeps,
		   wc->drain_poll_timeouts, wc->drain_wait_ns);
	seq_printf(m, "restore_settle    %u 3D-to-2D transitions waited for the geometry engine, %llu us in all, longest %u us\n",
		   wc->settle_count,
		   (unsigned long long)div_u64(wc->settle_ns, 1000),
		   wc->settle_max_us);
	seq_printf(m, "ring_drain_idle   %u spins, %u sleeps, %u ran out, %llu ns waiting for rasterizer\n",
		   wc->drain_idle_spins, wc->drain_idle_sleeps,
		   wc->drain_idle_timeouts, wc->drain_idle_ns);
	seq_printf(m,
		   "execute_tables    %u updates (%llu words): 10=%u 12=%u 13=%u 18=%u 1a=%u 1b=%u 1d=%u 20=%u 21=%u 22=%u 24=%u 25=%u\n",
		   wc->execute_table_updates,
		   (unsigned long long)wc->execute_table_updates *
			WC3D_EXEC_ADDRESS_WORDS,
		   wc->execute_table_function_updates[0x10],
		   wc->execute_table_function_updates[0x12],
		   wc->execute_table_function_updates[0x13],
		   wc->execute_table_function_updates[0x18],
		   wc->execute_table_function_updates[0x1a],
		   wc->execute_table_function_updates[0x1b],
		   wc->execute_table_function_updates[0x1d],
		   wc->execute_table_function_updates[0x20],
		   wc->execute_table_function_updates[0x21],
		   wc->execute_table_function_updates[0x22],
		   wc->execute_table_function_updates[0x24],
		   wc->execute_table_function_updates[0x25]);
	seq_printf(m,
		   "accum_ops        clear %u, load %u, accum %u, return %u, mult %u, add %u; failures %u\n",
		   wc->accum_ops[DRM_WILDCAT_ACCUM_CLEAR],
		   wc->accum_ops[DRM_WILDCAT_ACCUM_LOAD],
		   wc->accum_ops[DRM_WILDCAT_ACCUM_ACCUM],
		   wc->accum_ops[DRM_WILDCAT_ACCUM_RETURN],
		   wc->accum_ops[DRM_WILDCAT_ACCUM_MULT],
		   wc->accum_ops[DRM_WILDCAT_ACCUM_ADD],
		   wc->accum_failures);
	/*
	 * wait_ns and the swap_*_ns counters were accumulated but never
	 * printed, which made them useless: a per-draw blocking WAIT is the
	 * suspected frame cost and nothing could measure it.  Snapshot these
	 * either side of a timed interval to get the delta.  wait_ns covers
	 * only waits that succeeded (the fence-advanced return path).
	 */
	seq_printf(m, "wait_ns           %llu total (%llu us avg per wait)\n",
		   wc->wait_ns,
		   div64_u64(wc->wait_ns / 1000, max_t(u64, wc->wait_count, 1)));
	seq_printf(m, "swap_ns           drain %llu, finish %llu, packet %llu (of which vblank wait %llu), ioctl %llu, lock %llu\n",
		   wc->swap_drain_ns, wc->swap_finish_ns, wc->swap_packet_ns,
		   wc->swap_vblank_wait_ns, wc->swap_ioctl_ns,
		   wc->swap_lock_ns);
	seq_printf(m, "present_copy_ns   %u copies: lock %llu, select %llu, prepare %llu, dma %llu, idle %llu, total %llu\n",
		   wc->present_copy_count, wc->present_copy_lock_ns,
		   wc->present_copy_select_ns, wc->present_copy_prepare_ns,
		   wc->present_copy_dma_ns, wc->present_copy_idle_ns,
		   wc->present_copy_total_ns);
	seq_printf(m, "target_switch_ns  shared %u: retire/drain %llu, finish %llu; explicit %u: retire/drain %llu, finish %llu\n",
		   wc->target_switch_count[0], wc->target_switch_drain_ns[0],
		   wc->target_switch_finish_ns[0], wc->target_switch_count[1],
		   wc->target_switch_drain_ns[1], wc->target_switch_finish_ns[1]);
	seq_printf(m, "target_queued     %u private switches behind a flushed swap\n",
		   wc->target_switch_queued);
	seq_printf(m, "scanout_lease    active %u state %u acquired %llu presented %llu revoked %llu producer %p master %p\n",
		   wc->scanout_lease.active, wc->scanout_lease.state,
		   wc->scanout_lease.acquired, wc->scanout_lease.presented,
		   wc->scanout_lease.revoked, wc->scanout_lease.producer,
		   wc->scanout_lease.master);
	seq_printf(m, "scanout_writes    %u (suppressed %u)\n",
		   wc->scanout_writes, wc->scanout_writes_suppressed);
	seq_printf(m, "tex_blocks        %u total, %u free, %u allocs, peak %u; %u uploads via the ring; %u bank-placed levels\n",
		   wc->tex.total_blocks, wc->tex.free_blocks,
		   wc->tex.num_allocs, wc->tex.peak_used_blocks,
		   wc->tex_ring_uploads, wc->tex.bank_placed);
	seq_printf(m, "tex_orphans       %u snapshots kept for a buffer their owner let go\n",
		   wc->tex.orphans);
	seq_printf(m, "tex_straddles     %u avoided, %u allowed (tex_allow_straddle)\n",
		   wc->tex.straddles_avoided, wc->tex.straddles_allowed);
	return 0;
}

/*
 * The signature field the vendor keeps.
 *
 * jfb_get_misr@0x00123210 (/solaris9/jfb) gates on bit 31 and then copies out
 * exactly 30 bits:
 *
 *   001234c4: sethi %hi(0x80000000),g4   ; g4 = 0x80000000
 *   001234c8: andcc g5,g4,g0             ; test VALID
 *   001234cc: bpne,pn %icc,0x001234ec    ; set -> keep going
 *   001234d0: _sethi %hi(0x3ffffc00),g4  ; (delay slot)
 *   001234d4: call  mutex_exit           ; clear -> return 4 (EINTR-ish)
 *   001234ec: add   g4,0x3ff,g4          ; g4 = 0x3fffffff
 *   001234f0: and   g5,g4,g4             ; sig = v & 0x3fffffff
 *   0012350c: call  ddi_copyout          ; ...and THAT is what userland sees
 *
 * Bit 30 is discarded without comment and its meaning is unknown -- see
 * docs/03-probe-init-and-safety.md section 3.12.  We
 * print the raw word as well, because throwing away the only bit that could
 * explain a mismatch would be the wrong trade for an instrument.
 */
#define WC_MISR_VALID	BIT(31)
#define WC_MISR_SIG	0x3fffffffu

/*
 * One MISR access: the vendor's ARM (write 0, then its flush read), or the read.
 */
/*
 * The MISR is a Cougar register, read from a debugfs file that takes no lock
 * the engine's producers take -- concurrently with whatever the engine runs.
 * A Cougar that has stopped answering turns a plain read into an
 * unrecoverable bus-error trap: a probe that stalled the Cougar panicked the
 * host exactly here, in wcswapmisr's MISR reader.  So the accesses are
 * guarded, and a failure latches the wedge instead (docs/03-probe-init-and-
 * safety.md section 3.14.1).  Returns -EIO once the engine is wedged.
 */
static int wc_misr_access(struct wildcat_device *wc, bool arm, u32 *out)
{
	if (wc_engine_is_wedged(wc))
		return -EIO;
#ifdef SPARC64_HAVE_GUARDED_MMIO
	if (arm ? sparc64_writel_guarded(wc->regs + WC_MISR, 0) :
		  sparc64_readl_guarded(wc->regs + WC_MISR, out)) {
		wc_engine_wedge(wc, "guarded MISR access");
		return -EIO;
	}
#else
	if (arm)
		writel(0, wc->regs + WC_MISR);
	else
		*out = readl(wc->regs + WC_MISR);
#endif
	/*
	 * The vendor's flush: after the poke jfb_get_misr reads BAR1 0x3040
	 * (PY_DMACSR, our WC_DMA_CTRL) into sc->dwRegisterReadback and issues a
	 * membar (0x0012338c..0x00123394).  Our next access used to be a read of
	 * WC_MISR itself, so the ordering held by accident of code shape; make
	 * it explicit, and use the same register the vendor does.
	 */
	if (arm)
		readl(wc->regs + WC_DMA_CTRL);
	return 0;
}

/*
 * Four consecutive frame signatures of what is actually being SCANNED OUT.
 *
 * This is the only way to see the composed output: a BAR0 grab reads an IMAGE
 * plane's memory, which says nothing about which plane the display is currently
 * sourcing -- and buffer selection here is a control-plane FILL, not a readable
 * register.  With a frozen client (so `display_image` cannot change), four equal
 * signatures mean the hardware is sourcing one plane steadily; alternating
 * values mean it is not, which no memory grab could distinguish.
 *
 * ============ WHAT THE VENDOR DOES, AND WHAT SURVIVED HARDWARE ============
 *
 * jfb_get_misr@0x00123210 (/solaris9/jfb, read from the disassembly -- Ghidra
 * loses the body to a wait_piosafe model error) contains no delay and no poll:
 *
 *    0x001232b8  jfb_wait_for_vrt(sc, pipe)                          -- edge N
 *    0x00123358  jfb_set_subsysrouting(sc, aPipes[pipe].dwSubsysRoutingLoad)
 *    0x00123384  ifb_poke32(0x80c8, 0)                               -- ARM
 *    0x0012338c  read BAR1 0x3040 -> sc->dwRegisterReadback; membar  -- flush
 *    0x00123400  jfb_wait_for_vrt(sc, pipe)                        -- edge N+1
 *    0x00123464  jfb_set_subsysrouting(sc, ...dwSubsysRoutingLoad)    -- again
 *    0x00123480  ifb_peek32(0x80c8, &v)                              -- READ
 *    0x001234c4  require v & 0x80000000, else return 4
 *    0x001234ec  copy out v & 0x3fffffff
 *
 * Three of those were candidates for us.  Exactly ONE survived measurement on
 * this board (console quieted -- ignore_loglevel=N -- because a
 * 9600-baud serial console writes every printk with IRQs off and wrecks any
 * timing A/B):
 *
 *  MASK 0x3fffffff -- ADOPTED.  Cited at 0x001234d0/ec/f0, gated on bit 31 at
 *    0x001234c4, and it is what ddi_copyout hands userland.  Bit 30's meaning
 *    is unknown (OG-9), so the raw word is printed too: discarding the only bit
 *    that could explain a mismatch is the wrong trade for an instrument.
 *
 *  ROUTING to dwSubsysRoutingLoad -- REJECTED, measured harmful.  Replayed with
 *    a wc_write_gsr() pair under mutex_trylock(&wc->dma_mutex), it (a) never
 *    returned VALID, so every sample fell through to the poll and the printed
 *    value was the unrouted one anyway, and (b) broke frame atomicity: cold
 *    tests/wcswapmisr.c went 2 -> 3 distinct signatures.  dma_mutex serialises
 *    the engine PRODUCERS, but the display-select that completes a swap runs in
 *    the VRT ISR, which does not take it, so a GSR write from a debugfs reader
 *    can land mid-swap and select under gsr_load (0x010f0101 = Cougar 0 of two).
 *    No lock available here closes that window.
 *
 *  TWO-EDGE VBLANK BRACKET -- REJECTED, measured ineffective AND perturbing.
 *    With wc_vblank_window_open/close around the arm and the read, every sample
 *    still reported "not valid at edge N+1" and fell through to the poll below:
 *    our precise udelay poll returns as soon as CSR bit 24 appears, which is
 *    earlier in the blanking interval than the vendor's condvar wakeup, and the
 *    MISR has not latched yet.  Meanwhile open() calls wc_swap_release_hold()
 *    and masks the subsystem IRQ, which delayed the first swap enough that a
 *    cold wcswapmisr run reliably sampled the pre-swap CONSOLE frame and called
 *    it a third signature.  A/B, console quiet, same host binary, same boot:
 *    pre-change module cold PASS (2 sigs, 193 swaps); bracket cold FAIL (3 sigs,
 *    193 swaps, third == the console signature); bracket warm PASS (2 sigs).
 *    The third signature was never a mixed frame -- a blend of two solid colours
 *    cannot equal the console's signature, and it tracked console content
 *    (it changed when the fbcon cursor was disabled).
 *
 * So this function keeps the vendor's mask and its flush read, and otherwise
 * arms and polls exactly as it did before.  Anyone re-adding the
 * routing or the bracket must first settle why the routed read does not go
 * VALID and how to exclude the VRT ISR -- and must re-run a COLD wcswapmisr,
 * which is the only check that caught either problem.
 */
static int wildcat_debugfs_misr(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *ent = m->private;
	struct wildcat_device *wc = to_wildcat(ent->dev);
	int i;

	seq_printf(m, "display_image %u draw_image %u\n",
		   wc->context3d.display_image, wc->context3d.draw_image);
	for (i = 0; i < 4; i++) {
		u32 v = 0;
		int t;

		if (wc_misr_access(wc, true, NULL))		/* arm */
			return -EIO;
		for (t = 0; t < 400; t++) {
			if (wc_misr_access(wc, false, &v))
				return -EIO;
			if (v & WC_MISR_VALID)
				break;
			usleep_range(200, 400);
		}
		seq_printf(m, "misr[%d] %08x sig=%08x valid=%d%s\n",
			   i, v, v & WC_MISR_SIG, !!(v & WC_MISR_VALID),
			   (v & WC_MISR_VALID) ? "" : "  (never went valid)");
	}
	return 0;
}

/*
 * The lifecycle state capture.
 *
 * "Quiesce and save every state the vendor lifecycle saves" is the goal, and
 * unlike the re-init leg it is fully derived: every offset below comes from the
 * vendor's own save/restore code, enumerated in
 * docs/03-probe-init-and-safety.md sections 3.5 and 3.12
 * "THE SAVE/RESTORE REGISTER LIST".
 *
 * ⚠ TIERED BY EVIDENCE, ON PURPOSE.  Two kernel panics came from
 * reading BAR1 offsets that had never been read on this board -- once from a
 * blind sweep, once from an offset justified "by symmetry".  A bus error here
 * is a panic, not an error return, so "the vendor reads it" is NOT sufficient
 * warrant to read it from our driver.  Tier 1 is every offset with a prior
 * successful read on this hardware; tier 2 is the rest, and it is opt-in and
 * logs each offset BEFORE touching it so a fault names its own cause.
 *
 * Nothing here writes anything.  Nothing here touches WC_JFB_ENGINE (0x6000).
 */
struct wc_lifecycle_state {
	/* tier 1 -- all read successfully on this board */
	u32 py_csr, py_sdramcsr, py_dmacsr, py_clksrc;
	u32 r31d8, r31dc, r31e0, r31e4;
	u32 pll_40a0, pll_40b0, pll_40c0, pll_44a0, pll_44b0;
	u32 gsr, cg_csr, ramdac, vtg, refresh, fbmemctl, texmemctl, resolver;
	u32 mslink[4];
	u32 hdr[20];
	bool tier2_valid;
	/* tier 2 -- cited by the vendor save list, never read here before */
	u32 r6050, r6080, r4090, r4490, r8140;
	u32 r3004, r3020, r3028, r3184, r3190, r3198, r31a4, r31a8, r31ac, r80d0;
};

static void wc_lifecycle_save_tier1(struct wildcat_device *wc,
				    struct wc_lifecycle_state *st)
{
	void __iomem *r = wc->regs;
	int i;

	st->py_csr      = readl(r + WC_PY_CSR);
	st->py_sdramcsr = readl(r + WC_PY_SDRAMCSR);
	st->py_dmacsr   = readl(r + WC_DMA_CTRL);
	st->py_clksrc   = readl(r + WC_PY_CLKSRC);
	st->r31d8 = readl(r + WC_BAR1_31D8);
	st->r31dc = readl(r + WC_BAR1_31DC);
	st->r31e0 = readl(r + WC_BAR1_31E0);
	st->r31e4 = readl(r + WC_I2C_SENSOR);
	st->pll_40a0 = readl(r + WC_BAR1_40A0);
	st->pll_40b0 = readl(r + WC_PLL_DATA);
	st->pll_40c0 = readl(r + WC_PLL_STROBE);
	st->pll_44a0 = readl(r + (WC_BAR1_40A0 + WC_TC_CBUS_STRIDE));
	st->pll_44b0 = readl(r + (WC_PLL_DATA + WC_TC_CBUS_STRIDE));
	st->gsr       = readl(r + WC_CG_GSR);
	st->cg_csr    = readl(r + WC_STATUS);
	st->ramdac    = readl(r + WC_CG_RAMDAC_CTRL);
	st->vtg       = readl(r + WC_CG_VTG_CTRL);
	st->refresh   = readl(r + WC_CG_BYTE(CG_RFRSHCTRL));
	st->fbmemctl  = readl(r + WC_CG_BYTE(CG_FRMBUFMEMCTRL));
	st->texmemctl = readl(r + WC_CG_BYTE(CG_TXTMEMCTRL));
	st->resolver  = readl(r + WC_CG_RESOLVER);
	st->mslink[0] = readl(r + WC_CG_MSLINK0);
	st->mslink[1] = readl(r + WC_CG_MSLINK1);
	st->mslink[2] = readl(r + WC_CG_MSLINK2);
	st->mslink[3] = readl(r + WC_CG_MSLINK3);
	for (i = 0; i < 20; i++)
		st->hdr[i] = readl(r + WC_PY_CONFIG_HEADER_REGION + i * 4);
}

/*
 * Tier 2.  Each offset is announced with drm_info() BEFORE it is read, so that
 * if one of them bus-errors the last line on the console names it -- the exact
 * discipline whose absence made those panics unattributable.
 */
static void wc_lifecycle_save_tier2(struct wildcat_device *wc,
				    struct wc_lifecycle_state *st)
{
	static const struct { u32 off; const char *name; } tier2[] = {
		{ WC_BAR1_6050, "memory-clock 0x1814" }, { WC_BAR1_6080, "memory-clock 0x1820" },
		{ WC_BAR1_4090, "PLL bank0 0x1024"   }, { (WC_BAR1_4090 + WC_TC_CBUS_STRIDE), "PLL bank1 0x1124"   },
		{ WC_CG_BYTE(CG_BUSPLLCTRL), "CG_BUSPLLCTRL"      }, { WC_PY_DCSR, "PY_DCSR"            },
		{ WC_PY_TBUSCTL, "PY_TBUSCTL"         }, { WC_BAR1_3028, "PY word 0xc0a"      },
		{ WC_BAR1_3184, "PY word 0xc61"      }, { WC_BAR1_3190, "ICS9161 status"     },
		{ WC_BAR1_3198, "PY word 0xc66"      }, { WC_BAR1_31A4, "ICS9161 byte 0"     },
		{ WC_BAR1_31A8, "ICS9161 byte 1"     }, { WC_BAR1_31AC, "ICS9161 byte 2"     },
		{ WC_CG_FIFO_DA_CTRL, "CG_PIXELFIFODACTRL" },
	};
	u32 *slot[] = { &st->r6050, &st->r6080, &st->r4090, &st->r4490, &st->r8140,
			&st->r3004, &st->r3020, &st->r3028, &st->r3184, &st->r3190,
			&st->r3198, &st->r31a4, &st->r31a8, &st->r31ac, &st->r80d0 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(tier2); i++) {
		drm_info(&wc->drm, "lifecycle tier2: about to read 0x%04x (%s)\n",
			 tier2[i].off, tier2[i].name);
		*slot[i] = readl(wc->regs + tier2[i].off);
	}
	st->tier2_valid = true;
	drm_info(&wc->drm, "lifecycle tier2: all %u reads completed\n",
		 (unsigned int)ARRAY_SIZE(tier2));
}

/* The pre-wedge DMA event trace (enum wc_dmatrace_kind).  RAM only, so it is
 * safe to read after a wedge, when nothing may read the card. */
static int wildcat_debugfs_dmatrace(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *ent = m->private;
	struct wildcat_device *wc = to_wildcat(ent->dev);

	seq_printf(m, "live, %u events recorded (index, time before the newest, kind, slot, ring head/tail, a b c d):\n",
		   (unsigned int)atomic_read(&wc->dmatrace_pos));
	wc_dmatrace_show(m, wc->dmatrace,
			 (unsigned int)atomic_read(&wc->dmatrace_pos));
	if (READ_ONCE(wc->dmatrace_wedge_valid)) {
		seq_puts(m, "frozen at the wedge:\n");
		wc_dmatrace_show(m, wc->dmatrace_wedge,
				 wc->dmatrace_wedge_pos);
	}
	return 0;
}

/* RAM-only status for diagnostics with user BAR mappings. In particular, do
 * not add register reads or queue a recovery from this report. */
static int wildcat_debugfs_health(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *ent = m->private;
	struct wildcat_device *wc = to_wildcat(ent->dev);

	seq_printf(m, "wedged %u\nrecovering %u\nrecovery_attempts %u\n",
		   !!atomic_read(&wc->engine_wedged),
		   READ_ONCE(wc->recovery_active),
		   READ_ONCE(wc->recovery_attempts));
	return 0;
}

/* Recovery status and optional healthy-card lifecycle capture.
 * unwedge=1 requests the vendor worker; it never clears a latch by itself. */
static int wildcat_debugfs_recover(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *ent = m->private;
	struct wildcat_device *wc = to_wildcat(ent->dev);
	u32 csr, intr, ctrl, cur, next;
	u16 cmd = 0;

	seq_printf(m, "vendor_recovery    %u attempted, %u succeeded, result %d, active %u, ready %u\n",
		   wc->recovery_attempts, wc->recovery_successes,
		   wc->recovery_result, READ_ONCE(wc->recovery_active),
		   READ_ONCE(wc->recovery_ready));
	if (READ_ONCE(param_unwedge))
		wc_recovery_queue(wc);
	if (wc_engine_is_wedged(wc)) {
		seq_puts(m, "wedged/recovering: register reads suppressed\n");
		return 0;
	}

	/* The report below is available only while the engine is healthy, and
	 * the Cougar must not be read while a texture copy may be executing. */
	if (READ_ONCE(wc->texcopy_irq_masked)) {
		seq_puts(m, "texture copy in flight: register reads deferred, read again\n");
		return 0;
	}
	csr  = readl(wc->regs + WC_STATUS);
	intr = readl(wc->regs + WC_INTR_STATUS);
	ctrl = readl(wc->regs + WC_DMA_CTRL);
	cur  = readl(wc->regs + WC_DMA_CURCB);
	next = readl(wc->regs + WC_DMA_NEXTCB);
	pci_read_config_word(to_pci_dev(wc->drm.dev), PCI_COMMAND, &cmd);

	seq_printf(m, "wedged            %s\n",
		   wc_engine_is_wedged(wc) ? "YES" : "no");
	seq_printf(m, "cg_csr            0x%08x  (a DMA wedge leaves this reading IDLE)\n",
		   csr);
	seq_printf(m, "py_csr            0x%08x\n", intr);
	seq_printf(m, "dma ctrl/cur/next 0x%08x / 0x%08x / 0x%08x%s\n",
		   ctrl, cur, next,
		   cur == next ? "   <-- cur == next: the chain is not advancing" : "");
	/* A producer that found all WC_RING_SLOTS in flight and had to sleep --
	 * behind a held swap that is the client re-coupling to the vblank edge. */
	seq_printf(m, "ring_full         %u waits, %u timeouts (%u slots)\n",
		   wc->ring_full_waits, wc->ring_timeouts, WC_RING_SLOTS);
	seq_printf(m,
		   "ring              %u submitted, %u reaped, %u restarts (producer %u, reaper %u), last NEXTCB %08x slot %u\n",
		   wc->ring_submitted, wc->ring_reaped, wc->ring_restarts,
		   wc->ring_restart_producer, wc->ring_restart_reaper,
		   wc->ring_restart_addr, wc->ring_restart_slot);
	seq_printf(m, "draw_rejects      entry %u, tail %u, build %u; last: index %u type %#x hdr %#08x ret %d\n",
		   wc->draw_reject_entry, wc->draw_reject_tail,
		   wc->draw_reject_build, wc->draw_reject_last_index,
		   wc->draw_reject_last_type, wc->draw_reject_last_hdr,
		   wc->draw_reject_last_ret);
	seq_printf(m, "pci command       0x%04x  (mem %s, bus-master %s)\n", cmd,
		   cmd & PCI_COMMAND_MEMORY ? "on" : "OFF",
		   cmd & PCI_COMMAND_MASTER ? "on" : "OFF");

	if (param_lifecycle) {
		struct wc_lifecycle_state a = {}, b = {};
		int i, diff = 0;

		/*
		 * Capture twice and diff.  A field that differs between two
		 * back-to-back reads is either genuinely live (CG_CSR's VRT
		 * bits, the DMA pointers) or is not state at all -- and either
		 * way it cannot be "restored" by writing the saved value.  This
		 * is the cheapest way to find out which rows of the vendor's
		 * save list are actually restorable, and it costs nothing.
		 */
		wc_lifecycle_save_tier1(wc, &a);
		if (param_lifecycle >= 2)
			wc_lifecycle_save_tier2(wc, &a);
		wc_lifecycle_save_tier1(wc, &b);
		if (param_lifecycle >= 2)
			wc_lifecycle_save_tier2(wc, &b);

		seq_puts(m, "\n-- lifecycle state capture --\n");
#define WC_LC(f, nm) do {						\
		seq_printf(m, "  %-20s 0x%08x%s\n", nm, a.f,		\
			   a.f != b.f ? "   <-- NOT STABLE" : "");	\
		if (a.f != b.f)						\
			diff++;						\
	} while (0)
		WC_LC(py_csr, "PY_CSR");
		WC_LC(py_sdramcsr, "PY_SDRAMCSR");
		WC_LC(py_dmacsr, "PY_DMACSR");
		WC_LC(py_clksrc, "PY_CLKSRC");
		WC_LC(r31d8, "0x31d8");
		WC_LC(r31dc, "0x31dc");
		WC_LC(r31e0, "0x31e0");
		WC_LC(r31e4, "0x31e4 LM75");
		WC_LC(pll_40a0, "PLL 0x40a0");
		WC_LC(pll_40b0, "PLL data 0x40b0");
		WC_LC(pll_40c0, "PLL strobe 0x40c0");
		WC_LC(pll_44a0, "PLL 0x44a0");
		WC_LC(pll_44b0, "PLL 0x44b0");
		WC_LC(gsr, "CG_GSR");
		WC_LC(cg_csr, "CG_CSR");
		WC_LC(ramdac, "CG_RAMDACCTRL");
		WC_LC(vtg, "CG_VTGCTRL");
		WC_LC(refresh, "CG_RFRSHCTRL");
		WC_LC(fbmemctl, "CG_FRMBUFMEMCTRL");
		WC_LC(texmemctl, "CG_TXTMEMCTRL");
		WC_LC(resolver, "CG_RESOLVER");
		if (a.tier2_valid) {
			seq_puts(m, "  -- tier 2 (vendor-cited, first read on this board) --\n");
			WC_LC(r6050, "0x6050 memclk");
			WC_LC(r6080, "0x6080 memclk");
			WC_LC(r4090, "0x4090");
			WC_LC(r4490, "0x4490");
			WC_LC(r8140, "CG_BUSPLLCTRL");
			WC_LC(r3004, "PY_DCSR");
			WC_LC(r3020, "PY_TBUSCTL");
			WC_LC(r3028, "PY 0xc0a");
			WC_LC(r3184, "PY 0xc61");
			WC_LC(r3190, "ICS9161 status");
			WC_LC(r3198, "PY 0xc66");
			WC_LC(r31a4, "ICS9161 byte0");
			WC_LC(r31a8, "ICS9161 byte1");
			WC_LC(r31ac, "ICS9161 byte2");
			WC_LC(r80d0, "CG_PIXELFIFODACTRL");
		}
#undef WC_LC
		for (i = 0; i < 4; i++)
			seq_printf(m, "  %-20s 0x%08x%s\n", "mslink", a.mslink[i],
				   a.mslink[i] != b.mslink[i] ? "   <-- NOT STABLE" : "");
		for (i = 0; i < 20; i++)
			if (a.hdr[i] != b.hdr[i])
				diff++;
		seq_printf(m, "  board header 0x32a0..0x32ef: %s\n",
			   diff ? "see above" : "20 words, stable");
		seq_printf(m, "  unstable fields: %d%s\n", diff,
			   diff ? "  (these cannot be restored by writing the saved word)"
				: "  -- every captured row is restorable state");
	}

	return 0;
}

static int wildcat_debugfs_texcopy_probe(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *ent = m->private;
	struct wildcat_device *wc = to_wildcat(ent->dev);
	const u32 tex_w = 128, tex_h = 128;
	u32 blocks, logical = 0, address;
	int ret;

	if (!READ_ONCE(param_texcopy_probe))
		return -EPERM;
	blocks = wc3d_tex_rgba8_target_blocks(DRM_WILDCAT_TEX_TARGET_2D,
					      tex_w, tex_h, 1);
	mutex_lock(&wc->dma_mutex);
	if (!wc_tex_pool_ready(wc)) {
		wc_dma_unlock(wc);
		seq_puts(m, "texture pool not ready\n");
		return -EOPNOTSUPP;
	}
	ret = wc_tex_pool_take(wc, blocks, -1, &logical);
	if (ret) {
		wc_dma_unlock(wc);
		seq_printf(m, "texture allocation failed (%d)\n", ret);
		return ret;
	}
	address = wc_tex_encode_address(wc, logical);
	wc_engine_lock(wc);
	ret = wc_texcopy_probe_run(m, wc, address, tex_w, tex_h);
	wc_tex_pool_give(wc, logical, blocks);
	wc_dma_unlock(wc);
	return ret;
}

static int wildcat_debugfs_zswrite_probe(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *ent = m->private;
	struct wildcat_device *wc = to_wildcat(ent->dev);
	int ret;

	if (!READ_ONCE(param_zswrite_probe))
		return -EPERM;
	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	ret = wc_zswrite_probe_run(m, wc);
	wc_dma_unlock(wc);
	return ret;
}

static int wildcat_debugfs_msaa_probe(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *ent = m->private;
	struct wildcat_device *wc = to_wildcat(ent->dev);

	return wc_msaa_probe_run(m, wc);
}

/*
 * Engine instrumentation, read-only: /sys/kernel/debug/dri/0/wildcat_engine
 *
 * CG_CSR and LAST_VALID_HEADER are the two registers that make a wedged FIFO
 * name the command word that wedged it.  Every FIFO wedge this project has
 * chased -- the naked 0x61 register load under geometry microcode, the
 * swap_vblank wedge -- cost a bisect and a power cycle to attribute, because
 * nothing reported WHICH header the Cougar had last accepted.  This does.
 *
 * The default read writes no register: CG_CSR (== WC_STATUS, word 0x2011) and
 * LAST_VALID_HEADER (word 0x2012) are read under whatever routing is already
 * programmed, but no BAR read is safe after a latched wedge.  The two things
 * that are NOT read-only are both off by
 * default and say so in their MODULE_PARM_DESC:
 *
 *   reqfifo_peek  -- a read of word 0x2013 POPS the request FIFO.  That is how
 *                    the vendor's WCReadProcStatus@0x27362 sees what the engine
 *                    is choking ON rather than only that it choked, but it
 *                    consumes the evidence and any data behind it.
 *   cougar_probe  -- the per-Cougar walk WRITES CG_GSR.  GSR selects the
 *                    scanout composition (two distinct stable MISR classes were
 *                    measured for 0x010f0103 vs 0x010f0202,
 *                    docs/04-display-and-modeset.md section 4.2), so the
 *                    walk is visible on screen for its duration.  Use it only
 *                    while the engine still answers and has not latched a wedge.
 *
 * Both are for a responsive engine only.  A post-wedge BAR read can panic
 * sparc64, as the MSAA stencil experiment demonstrated.
 */
static int param_reqfifo_peek;
module_param_named(reqfifo_peek, param_reqfifo_peek, int, 0644);
MODULE_PARM_DESC(reqfifo_peek,
		 "wildcat_engine: 1=peek up to ten words out of the Cougar request FIFO when CG_CSR says data is present. NOT read-only -- the read POPS the FIFO. 0=report the bit only (default)");

static int param_cougar_probe;
module_param_named(cougar_probe, param_cougar_probe, int, 0644);
MODULE_PARM_DESC(cougar_probe,
		 "wildcat_engine: 1=re-route CG_GSR to each Cougar in turn while healthy, and read its status, as WCReadProcStatus does. NOT read-only -- it writes the routing register and changes scanout composition while it runs. 0=read under the running routing (default)");

/*
 * Cougar command-opcode names, for decoding LAST_VALID_HEADER.  Straight out of
 * the Solaris jfbdaemon validator process_cougar@0x16ed8, transcribed in
 * docs/08-command-stream.md section 8.4.  An opcode not listed
 * there has no name in any binary we have read, and stays numeric.
 */
static const char *wc_cougar_opcode_name(u8 op)
{
	switch (op) {
	case 0x11: return "Rectangle2D";
	case 0x12: return "Rectangle2DFastFill";
	case 0x13: return "Bitmap";
	case 0x14: return "Line";
	case 0x15: return "Point";
	case 0x16: return "Triangle";
	case 0x21: return "Image";
	case 0x22: return "ImageFromTexture";
	case 0x23: return "ImageFromHostCpu";
	case 0x24: return "ImageToHostCpu";
	case 0x25: return "ImageScale";
	case 0x26: return "Copy";
	case 0x31: return "RasterizeTriangle";
	case 0x32: return "RasterizeLine";
	case 0x33: return "RasterizePoint";
	case 0x40: return "PacketHeader";
	case 0x41: return "ReadColorImage";
	case 0x42: return "WriteColorImage";
	case 0x43: return "ReadDepthImage";
	case 0x44: return "ReadStencilImage";
	case WC_CG_OP_NOOP: return "Noop";
	case 0x52: return "Interlock";
	case 0x53: return "Wait";
	case 0x54: return "SetPipelineRouting";
	case 0x55: return "WriteTextureMemory";
	case 0x56: return "ReadTextureMemory";
	case 0x57: return "GenerateTextureMipmap";
	case 0x58: return "WriteGraphicsMemory";
	case 0x59: return "ReadGraphicsMemory";
	case 0x5a: return "PassThrough";
	case 0x5b: return "PassToken";
	case 0x5c: return "SetPipeLineLoadRouting";
	case 0x61: return "LoadRasterizationRegisters";
	case 0x62: return "LoadTextureRegisters";
	case 0x63: return "LoadFragmentRegisters";
	case 0x64: return "LoadFragmentSystemRegisters";
	case 0x65: return "LoadPipelineColorTable";
	case 0x66: return "LoadColorMatrix";
	case 0x67: return "LoadPolygonStipple";
	case 0x68: return "LoadFogTable";
	case 0x6a: return "LoadJitterOffsetTable";
	case WC_CG_OP_LOAD_TEX_STAGE_REGISTERS: return "LoadTexStageRegisters";
	case WC_CG_OP_LOAD_FAST_CLEAR_GRADIENT_REGS: return "LoadFastClearGradientRegs";
	}
	return NULL;
}

#define WC_DBG_PAD	"                  "

/*
 * Decode one command header word the way the stream is framed: opcode in the
 * top byte, and for the four register-bank loads a bitmask in the low 24 bits
 * whose bit N selects the Nth register of that bank's 24-register window
 * (word count = popcount(mask) + 1, payload in ascending register order).  The
 * bank bases are the derived map of the command-stream register windows; the
 * register indices are printed numerically because most of the window has no
 * name in any binary we have read.
 */
static void wc_decode_cmd_header(struct seq_file *m, u32 hdr)
{
	u8 op = hdr >> 24;
	const char *name = wc_cougar_opcode_name(op);
	u32 base;
	int i;

	seq_printf(m, WC_DBG_PAD "opcode 0x%02x %s\n", op,
		   name ? name : "(unnamed in every binary we have read)");

	switch (op) {
	case 0x40:
		seq_printf(m, WC_DBG_PAD "packet header, %u body word(s)\n",
			   hdr & ~WC_CG_OPCODE_MASK);
		return;
	case 0x51:
		seq_printf(m, WC_DBG_PAD "%u word(s)\n", (hdr & 0xff) + 1);
		return;
	case WC_CG_OP_LOAD_RASTERIZATION_REGISTERS: base = WC_CG_BANK_0x61_BASE; break;
	case WC_CG_OP_LOAD_TEXTURE_REGISTERS: base = WC_CG_BANK_0x62_BASE; break;
	case WC_CG_OP_LOAD_FRAGMENT_REGISTERS: base = WC_CG_BANK_0x63_BASE; break;
	case WC_CG_OP_LOAD_FRAGMENT_SYSTEM_REGISTERS: base = WC_CG_BANK_0x64_BASE; break;
	case 0x6d:
		/*
		 * LoadTexStageRegisters is NOT one of the four register-bank
		 * loads: process_cougar@00051930 in the Solaris DDX masks its
		 * register set with 0xffff, not 0xffffff, so bits [23:16] are
		 * the texture STAGE index and 0xff broadcasts to all of them
		 * (the RHEL3 kernel's own teardown word is 0x6dff0001).  The
		 * four stage registers are combine equation, RGB source/operand
		 * control, alpha source/operand control, environment colour.
		 */
		seq_printf(m, WC_DBG_PAD
			   "%u word(s), stage 0x%02x, register mask 0x%04x\n",
			   hweight32(hdr & 0xffff) + 1, (hdr >> 16) & 0xff,
			   hdr & 0xffff);
		return;
	case 0x6e:
		seq_printf(m, WC_DBG_PAD "%u word(s), mask 0x%06x\n",
			   hweight32(hdr & ~WC_CG_OPCODE_MASK) + 1, hdr & ~WC_CG_OPCODE_MASK);
		return;
	default:
		return;
	}

	seq_printf(m, WC_DBG_PAD "%u word(s), reg",
		   hweight32(hdr & ~WC_CG_OPCODE_MASK) + 1);
	for (i = 0; i < 24; i++)
		if (hdr & BIT(i))
			seq_printf(m, " 0x%04x", base + i);
	if (!(hdr & ~WC_CG_OPCODE_MASK))
		seq_puts(m, " (none -- empty mask)");
	seq_puts(m, "\n");
}

/*
 * One Cougar's request-processor state.  Reads only; the request-FIFO peek is
 * separate because it pops.  Follows WCReadProcStatus's own reporting: the
 * error bit first, then idle, then the FIFO.
 */
static int wc_debugfs_engine_read(struct wildcat_device *wc, u32 reg, u32 *value)
{
	if (wc_engine_is_wedged(wc))
		return -EIO;
#ifdef SPARC64_HAVE_GUARDED_MMIO
	if (sparc64_readl_guarded(wc->regs + reg, value)) {
		wc_engine_wedge(wc, "wildcat_engine guarded register read");
		return -EIO;
	}
#else
	*value = readl(wc->regs + reg);
#endif
	return 0;
}

static int wc_dump_cougar_status(struct seq_file *m, struct wildcat_device *wc)
{
	u32 csr, hdr;
	u32 drawstat;
	u32 frame_line;
	int i;

	if (wc_debugfs_engine_read(wc, WC_STATUS, &csr) ||
	    wc_debugfs_engine_read(wc, WC_CG_LAST_VALID_HDR, &hdr))
		return -EIO;
	seq_printf(m, "cg_csr            0x%08x  %s, %s, %s\n", csr,
		   (csr & WC_STATUS_DONE) ? "idle" : "NOT IDLE",
		   (csr & WC_CSR_REQ_ERR) ? "REQUEST ERROR" : "no request error",
		   (csr & WC_CSR_REQ_DATA) ? "request data present" :
					     "no request data");
	seq_printf(m, WC_DBG_PAD "vrt %s%s, paused-dma %s\n",
		   (csr & WC_STATUS_VRT_EN) ? "enabled" : "disabled",
		   (csr & WC_STATUS_VRT_PEND) ? " PENDING" : "",
		   (csr & WC_STATUS_PAUSE_PEND) ? "PENDING" : "idle");
	seq_printf(m, "last_valid_header 0x%08x\n", hdr);
	if (hdr)
		wc_decode_cmd_header(m, hdr);
	else
		seq_puts(m, WC_DBG_PAD "reads zero -- no header recorded\n");

	/* B1 discharged R1's reconciliation on hardware: CG_FRMLN is the beam
	 * position in half-lines; CG_MVDRAWSTAT remains an unarmed zero.
	 */
	if (wc_debugfs_engine_read(wc, WC_CG_DRAW_STAT, &drawstat))
		return -EIO;
	seq_printf(m, "drawstat          0x%08x  line %u, frame %u%s\n", drawstat,
		   drawstat & WC_DRAWSTAT_LINE,
		   (drawstat & WC_DRAWSTAT_FRAME) >> 16,
		   (drawstat & WC_DRAWSTAT_MISSED) ? ", MISSED" : "");
	if (wc_debugfs_engine_read(wc, WC_CG_FRAME_LINE, &frame_line))
		return -EIO;
	seq_printf(m, "frame_line        0x%08x  half %u line %u%s frame %u bit21 %u (unknown)\n",
		   frame_line,
		   frame_line & WC_FRMLN_HALF_LINE_MASK,
		   (frame_line & WC_FRMLN_HALF_LINE_MASK) >> 1,
		   (frame_line & 1) ? ".5" : "",
		   (frame_line & WC_FRMLN_FRAME_MASK) >> WC_FRMLN_FRAME_SHIFT,
		   !!(frame_line & WC_FRMLN_UNKNOWN21));
	seq_printf(m, "scanout_timestamp %d queries, %d deferred during texture copy, last raw 0x%08x vpos %d hpos %d\n",
		   atomic_read(&wc->scanout_queries),
		   atomic_read(&wc->scanout_deferred),
		   READ_ONCE(wc->scanout_last_raw),
		   READ_ONCE(wc->scanout_last_vpos),
		   READ_ONCE(wc->scanout_last_hpos));

	if (!(csr & WC_CSR_REQ_DATA)) {
		seq_puts(m, "reqfifo           empty (CG_CSR bit 0x10 clear)\n");
		return 0;
	}
	if (!param_reqfifo_peek) {
		seq_puts(m, "reqfifo           DATA PRESENT, not read -- a read of word 0x2013\n"
			 WC_DBG_PAD "pops the FIFO.  wildcat_kms.reqfifo_peek=1 drains up\n"
			 WC_DBG_PAD "to ten words, as WCReadProcStatus does\n");
		return 0;
	}
	/* The vendor peeks only when the Cougar is also not idle; say so rather
	 * than silently declining, since the knob was set deliberately. */
	if (csr & WC_STATUS_DONE)
		seq_puts(m, "reqfifo           (idle with data present -- the vendor does not peek here)\n");
	seq_puts(m, "reqfifo           peek, each read POPS one word:\n");
	for (i = 0; i < 10; i++) {
		u32 w;

		if (wc_debugfs_engine_read(wc, WC_CG_REQ_FIFO, &w))
			return -EIO;
		seq_printf(m, WC_DBG_PAD "[%d] 0x%08x\n", i, w);
		if (wc_debugfs_engine_read(wc, WC_STATUS, &csr))
			return -EIO;
		if (!(csr & WC_CSR_REQ_DATA))
			break;
	}
	return 0;
}

static int wildcat_debugfs_engine(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *ent = m->private;
	struct wildcat_device *wc = to_wildcat(ent->dev);
	unsigned int i;
	u32 gsr;

	/* A latched wedge can poison all BAR1 reads.  This file is often read
	 * specifically after a failed draw, so check before its first MMIO. */
	if (wc_engine_is_wedged(wc)) {
		seq_puts(m, "wedged/recovering: register reads suppressed\n");
		return 0;
	}
	/* No Cougar read while a texture copy may be executing. */
	if (READ_ONCE(wc->texcopy_irq_masked)) {
		seq_puts(m, "texture copy in flight: register reads deferred, read again\n");
		return 0;
	}
	if (wc_debugfs_engine_read(wc, WC_CG_GSR, &gsr))
		goto read_failed;
	seq_printf(m, "gsr               0x%08x  cougar mask 0x%02x, [15:8] 0x%02x (%u cougar(s))\n",
		   gsr, gsr & 0xff, (gsr >> 8) & 0xff, wc->num_cougars);
	if (wc->num_cougars > 1 && !param_cougar_probe)
		seq_puts(m, WC_DBG_PAD "read under the running routing, NOT attributed to one\n"
			 WC_DBG_PAD "cougar; wildcat_kms.cougar_probe=1 walks them (writes GSR)\n");
	if (wc_dump_cougar_status(m, wc))
		goto read_failed;

	if (!param_cougar_probe)
		return 0;

	/*
	 * dma_mutex is the single producer lock across geometry, scanout and 2D;
	 * a FIFO write under a routing the producer did not choose is a fatal
	 * bus error on this board, so the walk must exclude it.  trylock, not
	 * lock: the case this instrument exists for is a producer wedged holding
	 * that mutex, and blocking there would lose the un-routed read above.
	 */
	if (!mutex_trylock(&wc->dma_mutex)) {
		seq_puts(m, "\ncougar_probe      skipped: the engine producer lock is held\n");
		return 0;
	}
	if (wc_engine_is_wedged(wc)) {
		wc_dma_unlock(wc);
		goto read_failed;
	}
	for (i = 0; i < wc->num_cougars; i++) {
		u32 route = WC_GSR_ROUTE_COUGAR(i) | WC_GSR_ROUTE_BASE;

		/* Per-cougar routings write-enable ONE cougar; the routed
		 * subsystem IRQ must be masked while they are installed, or the
		 * deselected cougar's armed leaf livelocks the ISR.  Park once
		 * around the whole walk, not per iteration. */
		if (!i)
			wc_gsr_park(wc, route);
		else
			wc_write_gsr(wc, route);
		seq_printf(m, "\ncougar %u          routing 0x%08x\n", i, route);
		if (wc_dump_cougar_status(m, wc))
			break;
	}
	if (wc->num_cougars && !wc_engine_is_wedged(wc))
		wc_gsr_unpark(wc);	/* restores the entry routing */
	wc_dma_unlock(wc);
	if (wc_engine_is_wedged(wc))
		goto read_failed;
	return 0;

read_failed:
	seq_puts(m, "wedged: register reads stopped\n");
	return 0;
}

static int wildcat_debugfs_thermal_probe(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *ent = m->private;
	struct wildcat_device *wc = to_wildcat(ent->dev);

	return wc_thermal_probe_run(m, wc);
}

/* Stable display snapshot, under the same producer exclusion as gamma.
 * Only already measured registers are read; no GSR routing is changed.
 */
static int wildcat_debugfs_display(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *ent = m->private;
	struct wildcat_device *wc = to_wildcat(ent->dev);
	static const u32 offsets[] = {
		WC_DPMS_STATE, WC_CG_VTG_CTRL, WC_CG_RESOLVER,
		WC_CG_HSYNC, WC_CG_HBLANK,
		WC_CG_VSYNC_P(4), WC_CG_VSYNC_P(5),
		WC_CG_VBLANK_P(4), WC_CG_VBLANK_P(5),
		WC_COLOR_MODE0, WC_COLOR_MODE0 + 4,
		WC_COLOR_MODE0 + 8, WC_COLOR_MODE0 + 12,
		WC_CONFIG, WC_RESOLUTION, WC_FB32_ADDR0, WC_FB32_ADDR1,
		WC_FB8_ADDR0, WC_FB8_ADDR1, WC_CG_DEPTH_ADDR,
		WC_CG_STENCIL_ADDR, WC_CG_INVALID_ADDR,
	};
	unsigned int i;

	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		wc_dma_unlock(wc);
		return -EIO;
	}
	for (i = 0; i < ARRAY_SIZE(offsets); i++)
		seq_printf(m, "%04x %08x\n", offsets[i],
			   readl(wc->regs + offsets[i]));
	seq_printf(m, "cpu_window %u stride %u\n", wc->cpu_vram_bytes, wc->stride_px);
	seq_printf(m, "private valid %u base %u bytes %u end %llu\n",
		   wc->context3d.private_target.valid,
		   wc->context3d.private_target.global_byte_offset,
		   wc->context3d.private_target.total_bytes,
		   (u64)wc->context3d.private_target.global_byte_offset +
		   wc->context3d.private_target.total_bytes);
	wc_dma_unlock(wc);
	return 0;
}

/*
 * Head 1's EDID, raw (edid-decode reads it as is): block 0 and its first
 * extension, over the read-only head-1 DDC adapter.  ENXIO when 0x31c0 says
 * no display is present on head 1.  Every read is a fresh DDC transfer.
 */
static int wildcat_debugfs_head1_edid(struct seq_file *m, void *unused)
{
	struct drm_debugfs_entry *ent = m->private;
	struct wildcat_device *wc = to_wildcat(ent->dev);
	size_t len;
	u8 *edid;
	int ret;

	edid = kmalloc(256, GFP_KERNEL);
	if (!edid)
		return -ENOMEM;
	ret = wc_ddc1_read_edid(wc, edid, 256, &len);
	if (!ret)
		seq_write(m, edid, len);
	kfree(edid);
	return ret;
}

static const struct drm_debugfs_info wildcat_debugfs_list[] = {
	{ "wildcat_display", wildcat_debugfs_display, 0 },
	{ "wildcat_state", wildcat_debugfs_state, 0 },
	{ "wildcat_misr", wildcat_debugfs_misr, 0 },
	{ "wildcat_msaa_probe", wildcat_debugfs_msaa_probe, 0 },
	{ "wildcat_texcopy_probe", wildcat_debugfs_texcopy_probe, 0 },
	{ "wildcat_zswrite_probe", wildcat_debugfs_zswrite_probe, 0 },
	{ "wildcat_engine", wildcat_debugfs_engine, 0 },
	{ "wildcat_thermal_probe", wildcat_debugfs_thermal_probe, 0 },
	{ "wildcat_recover", wildcat_debugfs_recover, 0 },
	{ "wildcat_health", wildcat_debugfs_health, 0 },
	{ "wildcat_dmatrace", wildcat_debugfs_dmatrace, 0 },
	{ "wildcat_head1_edid", wildcat_debugfs_head1_edid, 0 },
};

/* Primary-plane scanout formats (used only here, at pipe init). */
static const u32 wildcat_formats[] = {
	/* The host-order shadow is consumed as CPU-native 0x00RRGGBB words.  This is
	 * XRGB8888 on little-endian and BGRX8888 ("BX24") on sparc64.  It must
	 * match quirk_addfb_prefer_host_byte_order below, which also makes fbdev
	 * and legacy AddFB select the host-order format.
	 *
	 * Software Wayland compositors also request canonical XRGB8888 ("XR24")
	 * on big-endian hosts.  Advertise it as well and let the scanout upload
	 * distinguish its canonical [B,G,R,X] bytes from host-order BX24.  On
	 * little-endian the two macros are identical, so avoid placing the same
	 * format in the list twice. */
	DRM_FORMAT_HOST_XRGB8888,
#ifdef __BIG_ENDIAN
	DRM_FORMAT_XRGB8888,
#endif
};

/* ---- probe --------------------------------------------------------------- */

/* Skip the generic fbdev/fbcon emulation (no /dev/fb0, no monitor text
 * console).  This is useful for isolated experiments which must not have a
 * console damage worker.  Live unload/reload with fbdev is supported on the
 * Blade's patched kernel: the historical crash was a sparc64 module-memory
 * bug, not a Wildcat fbdev teardown bug (docs/13-linux-reference-drivers.md
 * section 13.2). */
static int param_nofbdev;
module_param_named(nofbdev, param_nofbdev, int, 0444);
MODULE_PARM_DESC(nofbdev,
	"1=skip fbdev/fbcon setup (no /dev/fb0, no monitor console); 0=normal fbdev console (default)");

/*
 * PCI_INTERRUPT_LINE is free scratch on sun4u: pci_assign_irq()
 * (drivers/pci/irq.c) returns early unless the host bridge provides ->map_irq,
 * and only the sparc32 LEON hosts do (arch/sparc/kernel/leon_pci*.c) -- sun4u
 * never touches it.  The vendor driver writes the same byte itself
 * (ifb_pm_hw_init: pci_config_put32(0x3c, 0x109) => Interrupt Line 9), which is
 * what proves the device implements it read/write.  A board reset clears it; a
 * warm reboot did in the one measured case (docs/03-probe-init-and-safety.md
 * section 3.14.8).  See wildcat_kms.h for why config space is the only safe
 * aperture here.
 */
static int param_ignore_wedge;
module_param_named(ignore_wedge, param_ignore_wedge, int, 0444);
MODULE_PARM_DESC(ignore_wedge,
	"1=load even when the PCI breadcrumb says the previous run wedged or died (DANGEROUS: the first MMIO access on a wedged board panics the machine); 0=refuse (default)");

void wc_mark_write(struct pci_dev *pdev, u8 mark)
{
	/* config space only -- poke-guarded, cannot panic on a dead aperture */
	pci_write_config_byte(pdev, PCI_INTERRUPT_LINE, mark);
}

/* Dword read only; see the WC_MARK_* comment in wildcat_kms.h. */
static u8 wc_mark_read(struct pci_dev *pdev)
{
	u32 dw = U32_MAX;

	if (pci_read_config_dword(pdev, PCI_INTERRUPT_LINE, &dw) ||
	    dw == U32_MAX)
		return WC_MARK_CLEAR;	/* not answering config space at all */
	return (u8)(dw & 0xff);
}

/*
 * Config-space-only preflight.  Must run before pcim_enable_device(), before
 * the aperture is mapped, and above all before the first writel() -- which on a
 * wedged board is a guaranteed panic rather than an error return.
 */
static int wc_pci_preflight(struct pci_dev *pdev)
{
	u32 vid = U32_MAX, cmdsts = U32_MAX;
	u8 mark;

	if (pci_read_config_dword(pdev, PCI_VENDOR_ID, &vid) ||
	    vid == U32_MAX) {
		dev_err(&pdev->dev,
			"preflight: device does not answer PCI config space; refusing\n");
		return -ENODEV;
	}
	(void)pci_read_config_dword(pdev, PCI_COMMAND, &cmdsts);
	mark = wc_mark_read(pdev);
	dev_info(&pdev->dev,
		 "preflight: id %08x, cmd/status %08x, breadcrumb %02x\n",
		 vid, cmdsts, mark);

	/* Logged, never gated on: OBP probing can legitimately leave these set,
	 * and the Schizo PBM's own comment says excessive retries may not be
	 * visible in config status at all. Diagnosis only. */
	if (cmdsts & ((u32)(PCI_STATUS_SIG_TARGET_ABORT | PCI_STATUS_REC_TARGET_ABORT |
			    PCI_STATUS_REC_MASTER_ABORT | PCI_STATUS_SIG_SYSTEM_ERROR |
			    PCI_STATUS_DETECTED_PARITY) << 16))
		dev_warn(&pdev->dev,
			 "preflight: latched PCI error status %04x (informational)\n",
			 cmdsts >> 16);

	if (mark != WC_MARK_ACTIVE && mark != WC_MARK_WEDGED)
		return 0;

	dev_err(&pdev->dev,
		"preflight: previous run %s (breadcrumb %02x).\n"
		"  Refusing MMIO until the board has been reset or verified healthy.\n"
		"  Some wedges recovered after a warm reboot; automatic recovery of\n"
		"  a poisoned aperture is not established. Refusing to load.\n"
		"  If you are certain the board is sane:  setpci -s %s INTERRUPT_LINE=00\n"
		"  or load with wildcat_kms.ignore_wedge=1.\n",
		mark == WC_MARK_WEDGED ? "wedged the graphics engine"
				       : "did not shut down cleanly",
		mark, pci_name(pdev));

	if (!param_ignore_wedge)
		return -EIO;
	dev_warn(&pdev->dev, "preflight: ignore_wedge=1, proceeding into MMIO anyway\n");
	return 0;
}

static int wildcat_pci_probe(struct pci_dev *pdev,
			     const struct pci_device_id *id)
{
	struct wildcat_device *wc;
	struct drm_device *dev;
	u32 mask;
	u8 strap;
	int ret;

	if (PCI_FUNC(pdev->devfn) != 0)
		return -ENODEV;		/* head 0 only for now */

	/* Config space only, and BEFORE anything maps or touches the aperture. */
	ret = wc_pci_preflight(pdev);
	if (ret)
		return ret;

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;

	/* Evict anything currently owning the FB aperture (e.g. the in-tree
	 * sunxvr500fb "e3d", or an OF simple-framebuffer). */
	ret = aperture_remove_conflicting_pci_devices(pdev,
						     wildcat_drm_driver.name);
	if (ret)
		return ret;

	wc = devm_drm_dev_alloc(&pdev->dev, &wildcat_drm_driver,
				struct wildcat_device, drm);
	if (IS_ERR(wc))
		return PTR_ERR(wc);
	dev = &wc->drm;
	pci_set_drvdata(pdev, dev);

	wc->regs = pcim_iomap(pdev, 1, 0);	/* register BAR */
	wc->fb   = pcim_iomap(pdev, 0, 0);	/* FB aperture */
	if (!wc->regs || !wc->fb)
		return -ENOMEM;

	/* OpenBoot leaves PCI bus mastering enabled and a warm reboot does not
	 * reliably reset the Wildcat DMA block.  Kill any inherited command
	 * before allocating objects whose addresses a stale CB could corrupt.
	 * wc_dma_init() explicitly restores PCI MASTER when DMA is requested. */
	pci_clear_master(pdev);
	/*
	 * Arm the breadcrumb immediately before the FIRST MMIO access.  From
	 * here on, a failure that leaves the aperture poisoned is indistinguish-
	 * able from a wedge, so the mark stays ACTIVE and the next load refuses
	 * rather than panicking.  Cleared only by a clean remove/shutdown or by
	 * a board reset.  Fail-safe by construction: the risky direction is to
	 * forget to set it, not to forget to clear it.
	 */
	wc_mark_write(pdev, WC_MARK_ACTIVE);
	writel(0, wc->regs + WC_DMA_CTRL);
	writel(0, wc->regs + WC_DMA_NEXTCB);
	writel(0, wc->regs + WC_DMA_CURCB);
	writel(0, wc->regs + WC_DMA_STATUS1);
	readl(wc->regs + WC_DMA_CTRL);

	/* Board parameters from the config-header straps, exactly as the
	 * vendor driver's DetermineConfiguration3 reads them.  Single-pipe
	 * layout: ALL cougars drive head 0 (matches OBP's GSR 0x010f0103). */
	wc->num_cougars = readb(wc->regs + WC_STRAP_NCOUGARS) & 0xf;
	wc->clkgen_c2 = (u32)readb(wc->regs + WC_STRAP_CLKGENC0) * 2;
	strap = readb(wc->regs + WC_STRAP_FLAGS);
	wc->vtg_bit18 = strap & 0x04;
	wc->suppress_1c_vcc_bit1 = strap & 0x80;
	if ((wc->num_cougars != 1 && wc->num_cougars != 2) || !wc->clkgen_c2) {
		dev_err(&pdev->dev,
			"implausible config straps: %u cougars, clkgen*2 %u\n",
			wc->num_cougars, wc->clkgen_c2);
		return -ENODEV;
	}
	wc->tex_mem_bytes = wc_texmem_from_strap(readb(wc->regs +
						       WC_STRAP_TEXMEM));
	/* One bank's dword span. Solaris jfb selects bank 1 with address bit 31
	 * and restarts the low 31-bit offset at zero for that bank.  Use the same
	 * conservative fallback as wc_texmem_usable() so an unknown strap never
	 * turns the upper fallback bank into an unflagged linear address. */
	wc->tex_wrap_bit = ((wc->tex_mem_bytes ? wc->tex_mem_bytes :
			     WC_TEX_POOL_BYTES_MIN) >>
			    WC_TEX_BLOCK_BYTES_LOG2) << 8;
	/* pipe-0 routing words (DetermineConfiguration3; slave != 0 means the
	 * SECOND COUGAR of this head, not a second display head) */
	mask = (1u << wc->num_cougars) - 1;
	wc->gsr_main  = (1u << 8) | WC_GSR_ROUTE_BASE | mask;
	wc->gsr_load  = WC_GSR_ROUTE_COUGAR(0) | WC_GSR_ROUTE_BASE;
	wc->gsr_slave = wc->num_cougars >= 2 ?
			((mask & ~1u) | (2u << 8)) | WC_GSR_ROUTE_BASE : 0;
	wc->fb_base32 = (u32)(pci_resource_start(pdev, 0) & 0xfffffff0);
	wc->truecolor = param_truecolor;
	wc->heal      = param_heal;

	if (wc->truecolor) {
		/* One converted row, including the widest admitted mode. */
		wc->linebuf = devm_kmalloc(&pdev->dev, WC_MAX_WIDTH * sizeof(u32),
					   GFP_KERNEL);
		if (!wc->linebuf)
			return -ENOMEM;
	} else {
		wc->scratch = devm_kzalloc(&pdev->dev, WC_SCRATCH_SIZE,
					   GFP_KERNEL);
		if (!wc->scratch)
			return -ENOMEM;
	}

	/* I2C: thermal sensor + monitor DDC. Both are conveniences — a dead
	 * bus must not kill the display driver, so failures only warn. */
	ret = wc_i2c_register(&pdev->dev, &wc->i2c_sensor, "wildcat sensor",
			      wc->regs + WC_I2C_SENSOR, 0, false);
	if (ret)
		dev_warn(&pdev->dev, "sensor i2c bus failed (%d), no hwmon\n",
			 ret);
	wc->have_sensor = !ret;
	ret = wc_i2c_register(&pdev->dev, &wc->i2c_ddc, "wildcat ddc",
			      wc->regs + WC_I2C_DDC, 0, true);
	if (ret)
		dev_warn(&pdev->dev, "ddc i2c bus failed (%d), no EDID\n",
			 ret);
	wc->have_ddc = !ret;
	/* Head 1's DDC: read-only, on demand (wildcat_head1_edid), no connector.
	 * It shares head 0's register and lock, so it needs head 0's adapter. */
	if (wc->have_ddc) {
		ret = wc_ddc1_register(&pdev->dev, wc);
		if (ret)
			dev_warn(&pdev->dev, "head-1 ddc i2c bus failed (%d)\n",
				 ret);
		wc->have_ddc1 = !ret;
	}

	if (wc->have_sensor) {
		struct device *hdev;
		s32 mdeg;

		/* probe the LM75 once: no/other board variant -> no hwmon */
		if (wc_lm75_read16(&wc->i2c_sensor, 0, &mdeg) == 0) {
			wc->thermal_sensor_present = true;
			wc->thermal_mdeg = mdeg;
			hdev = devm_hwmon_device_register_with_info(&pdev->dev,
					"wildcat", &wc->i2c_sensor,
					&wc_hwmon_chip, NULL);
			if (IS_ERR(hdev))
				dev_warn(&pdev->dev, "hwmon failed (%ld)\n",
					 PTR_ERR(hdev));
			else
				dev_info(&pdev->dev, "LM75 at %d.%03u degC\n",
					 mdeg / 1000, mdeg % 1000);
		} else {
			dev_info(&pdev->dev, "no LM75 answer, no hwmon\n");
		}
	}

	/* IRQ + DMA engine (soft-fails into PIO-only mode) */
	wc_dma_init(wc, pdev);
	wc_3d_context_init(wc);
	wc_tex_pool_init(wc, wc_texmem_usable(wc));
	wc_recovery_init(wc);
	if (param_dual_head) {
		ret = wc_two_pipe_probe(wc);
		if (ret)
			drm_warn(dev, "dual_head: two-pipe topology refused (%d); one head\n",
				 ret);
		if (wc_engine_is_wedged(wc))
			return -EIO;	/* the replay failed: reboot */
	}
	dev_info(&pdev->dev,
		 "texture memory: %u MB per cougar x %u = %u MB fitted (mirrored), %u MB usable in %u blocks\n",
		 wc->tex_mem_bytes >> 20, wc->num_cougars,
		 (wc->tex_mem_bytes >> 20) * wc->num_cougars,
		 (u32)(((u64)wc->tex.total_blocks << WC_TEX_BLOCK_BYTES_LOG2) >>
		       20),
		 wc->tex.total_blocks);

	ret = drmm_mode_config_init(dev);
	if (ret)
		return ret;
	/* min_* bound FRAMEBUFFER dimensions, not modes (modes are pruned by
	 * max_*, the connector DMT list and wc_mode_check). Keep it small so the
	 * 32x32 hardware-cursor fb is accepted (min_width=320 rejected it). */
	dev->mode_config.min_width  = WC_CURSOR_SIZE;
	dev->mode_config.max_width  = WC_MAX_WIDTH;
	dev->mode_config.min_height = WC_CURSOR_SIZE;
	dev->mode_config.max_height = WC_MAX_HEIGHT;
	dev->mode_config.preferred_depth = 24;	/* XRGB8888 fbdev */
	dev->mode_config.funcs = &wildcat_mode_config_funcs;
	/* DRM disables the ADDFB2 ioctl on big-endian by default ("addfb2 broken
	 * on bigendian"): fourcc codes are LE-defined but the fb is host order.
	 * wlroots (labwc) ONLY uses ADDFB2, so without this it can't create a
	 * scanout FB and falls back to headless. Opt in: the scanout flush handles
	 * host-order BX24 and canonical XR24 separately, while fbcon/Xorg's legacy
	 * AddFB path keeps selecting the proven host-order format. */
	dev->mode_config.quirk_addfb_prefer_host_byte_order = true;

	drm_connector_helper_add(&wc->connector, &wildcat_conn_helper_funcs);
	ret = drm_connector_init(dev, &wc->connector, &wildcat_conn_funcs,
				 DRM_MODE_CONNECTOR_DVII);
	if (ret)
		return ret;

	ret = wc_display_properties_init(wc);
	if (ret)
		return ret;

	ret = drm_simple_display_pipe_init(dev, &wc->pipe, &wildcat_pipe_funcs,
					   wildcat_formats,
					   ARRAY_SIZE(wildcat_formats),
					   wildcat_modifiers,
					   &wc->connector);
	if (ret)
		return ret;
	if (!wc->dual_head)
		wc_install_scanout_position(wc);
	if (wc->truecolor) {
		ret = drm_mode_crtc_set_gamma_size(&wc->pipe.crtc, WC_GAMMA_SIZE);
		if (ret)
			return ret;
		drm_crtc_enable_color_mgmt(&wc->pipe.crtc, 0, false, WC_GAMMA_SIZE);
	}
	/* dual_head: head 1 is a second simple pipe -- CRTC, primary plane,
	 * encoder -- and a second connector, so any KMS client can drive it. */
	if (wc->dual_head) {
		drm_connector_helper_add(&wc->connector1,
					 &wildcat_conn1_helper_funcs);
		ret = drm_connector_init(dev, &wc->connector1,
					 &wildcat_conn1_funcs,
					 DRM_MODE_CONNECTOR_DVII);
		if (ret)
			return ret;
		if (wc->dpms_property)
			drm_object_attach_property(&wc->connector1.base,
						   wc->dpms_property,
						   DRM_MODE_DPMS_ON);
		ret = drm_simple_display_pipe_init(dev, &wc->pipe1,
						   &wildcat_pipe_funcs,
						   wildcat_formats,
						   ARRAY_SIZE(wildcat_formats),
						   wildcat_modifiers,
						   &wc->connector1);
		if (ret)
			return ret;
		ret = drm_mode_crtc_set_gamma_size(&wc->pipe1.crtc, WC_GAMMA_SIZE);
		if (ret)
			return ret;
		drm_crtc_enable_color_mgmt(&wc->pipe1.crtc, 0, false,
					   WC_GAMMA_SIZE);
		drm_plane_enable_fb_damage_clips(&wc->pipe1.plane);
	}
	if (wc->dual_head)
		wc_soft_vblank_init(wc);
	if (wc->irq_requested || wc->dual_head) {
		ret = drm_vblank_init(dev, wc->dual_head ? 2 : 1);
		if (ret)
			return ret;
	} else if (!wc->dual_head) {
		drm_warn(dev, "no IRQ: hardware vblank/page-flip events disabled\n");
	}

	/* expose FB_DAMAGE_CLIPS so fbdev/clients send fine-grained damage
	 * (else every update reports full-frame and we repaint the whole screen) */
	drm_plane_enable_fb_damage_clips(&wc->pipe.plane);

	wildcat_cursor_init(wc);

	drm_mode_config_reset(dev);

	drm_debugfs_add_files(dev, wildcat_debugfs_list,
			      ARRAY_SIZE(wildcat_debugfs_list));
	wc_two_pipe_init(wc);	/* lab: head-1 first light, writable */

	ret = drm_dev_register(dev, 0);
	if (ret)
		return ret;

	ret = sysfs_create_group(&pdev->dev.kobj, &wc_mem_info_group);
	if (ret)
		drm_warn(dev, "could not create standard VRAM sysfs attributes (%d)\n",
			 ret);
	else
		wc->mem_info_sysfs = true;

	if (!param_nofbdev)
#ifdef DRM_FBDEV_SHMEM_DRIVER_OPS
		/* preferred_depth (24) picks XRGB8888 */
		drm_client_setup(dev, NULL);
#elif WC_KERNEL_AT_LEAST(6, 12, 0)
		drm_fbdev_shmem_setup(dev, 0);	/* preferred_depth (24) picks XRGB8888 */
#else
		drm_fbdev_generic_setup(dev, 0);	/* 6.6 has no shmem-specific helper */
#endif
	else
		drm_info(dev, "nofbdev=1: no fbdev/fbcon (reload-safe, no /dev/fb0)\n");

	dev_info(&pdev->dev,
		 "wildcat KMS v0.9 (%s%s): %u cougar(s), clkgen*2 %u, vtg18 %d, GSR %08x/%08x/%08x%s\n",
		 wc->truecolor ? "truecolor XRGB8888, IMAGE0"
			       : "8bpp RGB332 overlay fallback",
		 wc->dma_ok ? ", DMA+IRQ" : ", PIO only",
		 wc->num_cougars, wc->clkgen_c2, wc->vtg_bit18,
		 wc->gsr_main, wc->gsr_load, wc->gsr_slave,
		 wc->truecolor ? "" : wc->heal ? ", buf1 via engine copy (heal)"
					       : ", buf1 via CPU mirror");

	/* Probe-time DMA self-tests (see param_dmatest). The FIFO test needs
	 * the initial fbdev modeset to have run (stride_px/buf0 valid) AND
	 * the Tomcat microcode (a DMA'd command stream dies in the ucode-less
	 * geometry stage — hw-observed), so ucode loads in between. */
	if (wc->dma_ok && param_dmatest >= 1 && !wc->dual_head)
		wc_dma_fence_test(wc);
	/* dual_head loaded the pass-through image at probe, before the first
	 * mode set; the geometry program and its tests are single-head only. */
	if (!wc->dual_head) {
		wc_ucode_load(wc);
		if (wc->dma_ok && !wc->raw_dma_blocked) {
			wc_dma_warmup(wc);	/* absorb the first-image-write drop */
			/* Replace the boot firmware's 2D state, then repaint
			 * whatever the console flushed on top of it. */
			if (!wc_dma_establish_2d(wc))
				wildcat_restore_scanout(wc);
		}
	}
	if (wc->dma_ok && !wc->raw_dma_blocked && param_dmatest == 2)
		wc_dma_fifo_test(wc);
	if (wc->dma_ok && !wc->raw_dma_blocked && param_dmatest >= 3)
		wc_dma_image_test(wc);
	if (wc->dma_ok && !wc->raw_dma_blocked && param_dmatest >= 4)
		wc_dma_wide_test(wc);
	if (wc->dma_ok && !wc->raw_dma_blocked && param_dmabench > 0)
		wc_dma_bench(wc);
	if (wc->dma_ok && wc->raw_dma_blocked &&
	    (param_dmatest >= 2 || param_dmabench > 0))
		drm_info(dev,
			 "raw DMA 2D tests skipped for current Tomcat firmware state\n");
	wc_thermal_monitor_start(wc);
	wc_recovery_start(wc);
	return 0;
}
/*
 * Clear the breadcrumb only when there is something clean to record.
 *
 * A wedged engine poisons the aperture until PCI RST#, which is why
 * wc_engine_wedge() persists WC_MARK_WEDGED in config space: so the next probe
 * refuses instead of walking into it.  Clearing the mark on the way out defeats
 * that, and it is not hypothetical -- it cost a machine:
 *
 *   planet wedges the engine
 *   rmmod   -> this path wrote WC_MARK_CLEAR over the wedge mark
 *   insmod  -> preflight read breadcrumb 00, found nothing to refuse
 *           -> wildcat_pipe_enable's first MMIO took a Cheetah deferred error
 *           -> "Bus error response from system bus", unrecoverable panic
 *
 * Driver teardown must leave the mark set.  A warm reboot cleared it and
 * restored an idle engine in the one measured case; other failures may
 * differ, so preflight still refuses whenever the mark remains.
 */
static void wc_mark_teardown(struct pci_dev *pdev, struct wildcat_device *wc)
{
	if (wc_engine_is_wedged(wc))
		return;
	wc_mark_write(pdev, WC_MARK_CLEAR);
}

static void wildcat_pci_remove(struct pci_dev *pdev)
{
	struct drm_device *dev = pci_get_drvdata(pdev);
	struct wildcat_device *wc = to_wildcat(dev);

	wc_mem_info_unregister(pdev, wc);
	WRITE_ONCE(wc->dma_stopping, true);
	wc_recovery_stop(wc);
	wc_thermal_monitor_stop(wc, !wc_engine_is_wedged(wc));
	wc_mark_teardown(pdev, wc);
	drm_dev_unplug(dev);
	drm_atomic_helper_shutdown(dev);	/* pipe_disable drains the ring */
	wc_dma_shutdown(wc, pdev);
	wc_two_pipe_teardown(wc);	/* dual_head: one pipe for the next load */
	wc_tex_pool_fini(wc);
}

static void wildcat_pci_shutdown(struct pci_dev *pdev)
{
	struct drm_device *dev = pci_get_drvdata(pdev);
	struct wildcat_device *wc = to_wildcat(dev);

	WRITE_ONCE(wc->dma_stopping, true);
	wc_recovery_stop(wc);
	wc_thermal_monitor_stop(wc, !wc_engine_is_wedged(wc));
	wc_mark_teardown(pdev, wc);
	drm_atomic_helper_shutdown(dev);
	wc_dma_shutdown(wc, pdev);
	wc_two_pipe_teardown(wc);
}

static const struct pci_device_id wildcat_ids[] = {
	{ PCI_DEVICE(0x3d3d, 0x07a2) },	/* Wildcat-5110 silicon (XVR-1200/-600) */
	{ }
};
/* No MODULE_DEVICE_TABLE on purpose: no modalias -> udev cannot autoload. */

static struct pci_driver wildcat_kms_pci_driver = {
	.name     = "wildcat_kms",
	.id_table = wildcat_ids,
	.probe    = wildcat_pci_probe,
	.remove   = wildcat_pci_remove,
	.shutdown = wildcat_pci_shutdown,
};

static int __init wildcat_init(void)
{
	/* Refuse before binding PCI or touching the aperture. Recovery replays
	 * the one-pipe machine start and cannot restore this topology. */
	if (param_dual_head && wc_recovery_requested()) {
		pr_err("wildcat: dual_head and auto_recover cannot be combined\n");
		return -EINVAL;
	}
	/* Keep the kernel-version-specific GEM defaults, replacing only dispatch. */
	wildcat_fops = wildcat_gem_fops;
	wildcat_fops.unlocked_ioctl = wildcat_ioctl;
	wildcat_fops.compat_ioctl = wildcat_compat_ioctl;
	return pci_register_driver(&wildcat_kms_pci_driver);
}
module_init(wildcat_init);

static void __exit wildcat_exit(void)
{
	pci_unregister_driver(&wildcat_kms_pci_driver);
}
module_exit(wildcat_exit);

MODULE_AUTHOR("BogDan Vatra");
MODULE_DESCRIPTION("3DLabs Wildcat 4 / Sun XVR-1200 DRM/KMS driver");
MODULE_FIRMWARE("wildcat/jfb.ucode");
MODULE_FIRMWARE("wildcat/jfb_pt.ucode");
MODULE_LICENSE("GPL");
