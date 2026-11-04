// SPDX-License-Identifier: GPL-2.0
#include "wildcat_kms.h"
#include <linux/iopoll.h>

/* ===================== M10b: Tomcat microcode upload =======================
 *
 * Why here: DMA'd command streams (TBus 0x6000) pass through the Tomcat
 * geometry stage; without microcode the stream is consumed and nothing
 * reaches the rasterizers (hw-observed: packet DMA completes, doesn't draw —
 * PIO to the BAR1+0x6000 window bypasses the Tomcat, which is why the 2D
 * console never needed ucode). The 0xa0000000-framed loader stream below is
 * the Tomcat's hardware bootstrap path and works without any ucode present.
 *
 * Container + loader RE (docs/07-tomcat-microcode.md + jfbdaemon
 * tomcat_load_ucode @0x12620, full decompile):
 *   "TCAT" | n_init(<=0x400) | n_init init-command words |
 *   "TCAT" | format_version | software_version | packed type/segment counts |
 *   segments: { id, class, load_addr, size_in_32B_units(<=0xfff) } + code
 * COLD-LOAD MODELS (closed against clean Solaris 9 and RHEL3 decompilation):
 * RHEL3 TCLoadCode uploads segment 0 only, caches segments 1..12, and leaves
 * both overlay slots empty until TCProcessRequestBuffer demand-loads one.
 * Solaris jfbdaemon instead calls tomcat_load_ucode for segment 0 and then
 * segment 12 before it reports IFB_UCODE_LOADED; it never cold-loads segment 8.
 * The target is Solaris/SPARC, so the default below follows its resident state
 * {type0=0, type1=0, type2=12}. overlays=0 deliberately selects the RHEL3
 * segment-0-only policy for A/B diagnosis. Segment 12 residency is a proved
 * Solaris readiness prerequisite, not proof that an ordinary triangle executes
 * that overlay. Segments 1..12 remain cached for future demand loading.
 *
 * Every non-zero segment is preceded by {0x13c00001, 0} (processor select);
 * segment 0 has no prefix. Each chunk = frame word
 * 0xa0000000|n_units|(unit_addr<<12) + n_units*32 bytes of code.
 * Solaris 9 ships format 2; the later, five-instruction-longer image is format
 * 3.  Their header and segment layouts are identical.  The format-2 segment 0
 * is the one byte-aligned with the RHEL3 vertex-function table above 0x1d.
 * After each segment: the file's init commands + a fixed 9-word JFB tail. All
 * words are LITTLE-ENDIAN in host memory: the LE file bytes are copied RAW
 * (jfbdaemon's readswap()+byte-swapped DMA mapping net to the same thing;
 * CB-LE proven on hw).
 *
 * The blob is Sun's property (not redistributable) — loaded at runtime via
 * request_firmware from /lib/firmware/wildcat/jfb.ucode, never shipped. */

#define WC_TCAT_MAGIC		0x54414354	/* "TCAT" read LE */
#define WC_UCODE_CHUNK_UNITS	0x180		/* 12KB of code per DMA */

static const u32 wc_ucode_tail[9] = {
	WC_CG_PACKET_HEADER(8), WC_CG_ENVELOPE_OPEN_TOKEN, WC_CG_ENVELOPE_OPEN, WC_CG_SET_PIPELINE_ROUTING(0xff01ffu), WC_CG_LOAD_ROUTING_ALL,
	WC_CG_LOAD(0x63, CG_MSCTRL), 0x00000000, WC_CG_ENVELOPE_CLOSE, WC_CG_ENVELOPE_CLOSE_TOKEN,
};

/*
 * RHEL3 TCInit -> TCLoadConstants submits this self-framed 25-word block
 * unconditionally after loading the firmware and initializing Tomcat system
 * memory.  The Solaris container carries the preceding 29-word TC3Constants
 * block, but not this driver-resident point table.
 */
static const u32 wc_tc3_ms_point_table[25] = {
	0x109e8018, 0x00000000, 0x3f800000, 0x3e05a8a8,
	0x3f7dcf55, 0x3e8483ee, 0x3f7746ea, 0x3ec3ef15,
	0x3f6c835e, 0x3f000000, 0x3f5db3d7, 0x3f1bd7ca,
	0x3f4b1934, 0x3f3504f3, 0x3f3504f3, 0x3f4b1934,
	0x3f1bd7ca, 0x3f5db3d7, 0x3f000000, 0x3f6c835e,
	0x3ec3ef15, 0x3f7746ea, 0x3e8483ee, 0x3f7dcf55,
	0x3e05a8a8,
};

/* Preserve the existing bring-up switch, but give it the now-proved meaning:
 * 1 follows Solaris cold readiness (segment 0 + group-B segment 12);
 * 0 follows RHEL3 cold readiness (segment 0 only). Neither vendor cold-loads
 * segment 8. */
static int param_overlays = 1;
module_param_named(overlays, param_overlays, int, 0444);
MODULE_PARM_DESC(overlays,
	"1=Solaris cold-load seg0+12 (default), 0=RHEL3 seg0-only");

static bool param_point_table = true;
module_param_named(point_table, param_point_table, bool, 0444);
MODULE_PARM_DESC(point_table,
	"Send vendor point constants (default 1); 0 is a lifecycle lab experiment");

static bool param_ucode_idle;
module_param_named(ucode_idle, param_ucode_idle, bool, 0444);
MODULE_PARM_DESC(ucode_idle,
	"Lab only: run the vendor four-rung idle handshake before instruction uploads");

static int wc_ucode_idle(struct wildcat_device *wc)
{
	u32 value;
	int ret = 0;

	if (!param_ucode_idle)
		return 0;
	mutex_lock(&wc->dma_mutex);
	wc_engine_lock(wc);
	wc_ring_drain(wc);
	if (wc_engine_is_wedged(wc)) {
		ret = -EIO;
		goto out;
	}
	ret = readl_poll_timeout(wc->regs + WC_DMA_CTRL, value,
				!(value & WC_DMA_BUSY), 10, 100000);
	if (!ret)
		ret = readl_poll_timeout(wc->regs + WC_PY_GRFSTAT, value,
			(value & WC_GRFSTAT_IN_MASK) == WC_GRFSTAT_IN_EMPTY,
			10, 100000);
	if (!ret)
		ret = readl_poll_timeout(wc->regs + WC_PY_GRFSTAT, value,
					value & 0x8000, 10, 100000);
	if (!ret)
		ret = readl_poll_timeout(wc->regs + WC_TC_STAT, value,
					value & WC_TC_STAT_IDLE, 10, 100000);
out:
	wc_dma_unlock(wc);
	drm_info(&wc->drm, "ucode idle handshake: result %d\n", ret);
	return ret;
}

/*
 * RHEL3 installs five primitive dispatch functions before the first execute
 * block.  Keep the reconstructed transaction opt-in until it passes the live
 * triangle gate; the parameter is read-only because changing instruction RAM
 * requires an ordered upload, not a scalar runtime toggle.
 */
static bool param_indirect_exec;
module_param_named(indirect_exec, param_indirect_exec, bool, 0444);
MODULE_PARM_DESC(indirect_exec,
	"1=make the five-entry Tomcat primitive execute table available to paths that require it (native MSAA); ordinary direct-function draws do not rewrite it");

/* Send one segment: framed code chunks, then init commands + JFB tail
 * (jfbdaemon emits init+tail after EVERY segment; kept faithful). */
static int wc_ucode_send_segment(struct wildcat_device *wc, const u8 *code,
				 u32 units, u32 addr, bool prefix,
				 const u8 *init, u32 n_init)
{
	u32 *b = wc->dmabuf;
	u32 i, n, len;
	int ret;

	ret = wc_ucode_idle(wc);
	if (ret)
		return ret;
	while (units) {
		n = min_t(u32, units, WC_UCODE_CHUNK_UNITS);
		i = 0;
		if (prefix) {		/* once, before the first frame */
			b[i++] = cpu_to_le32(WC_TC_LOAD_WCS_SYNC);
			b[i++] = 0;
			prefix = false;
		}
		b[i++] = cpu_to_le32(0xa0000000 | n | (addr << 12));
		memcpy(&b[i], code, n * 32);	/* LE file bytes, raw */
		len = i * 4 + n * 32;
		ret = wc_dma_submit_sync(wc, wc->dmabuf_bus, len,
					 WC_TBUS_FIFO, 0);
		if (ret)
			return ret;
		code += n * 32;
		addr += n;
		units -= n;
	}

	memcpy(b, init, n_init * 4);		/* LE file bytes, raw */
	for (i = 0; i < ARRAY_SIZE(wc_ucode_tail); i++)
		b[n_init + i] = cpu_to_le32(wc_ucode_tail[i]);
	return wc_dma_submit_sync(wc, wc->dmabuf_bus,
				  (n_init + ARRAY_SIZE(wc_ucode_tail)) * 4,
				  WC_TBUS_FIFO, 0);
}

static int wc_ucode_send_point_table(struct wildcat_device *wc)
{
	u32 *b = wc->dmabuf;
	u32 i;

	static_assert(ARRAY_SIZE(wc_tc3_ms_point_table) == 25);
	for (i = 0; i < ARRAY_SIZE(wc_tc3_ms_point_table); i++)
		b[i] = cpu_to_le32(wc_tc3_ms_point_table[i]);
	return wc_dma_submit_sync(wc, wc->dmabuf_bus,
				  sizeof(wc_tc3_ms_point_table),
				  WC_TBUS_FIFO, 0);
}

/* Pass-through microcode: the tiny (17-unit) program that makes the Tomcat
 * geometry stage FORWARD raw command streams to the rasterizers. Loaded by
 * every vendor driver whenever the full ucode isn't active (Solaris
 * jfb_load_pt_ucode — called from attach/resume/reset/state-restore — and
 * RHEL3 WCDownloadPassThruMicrocode). Without it, DMA'd 2D packets die in
 * the geometry stage. The blob ships pre-framed ({0x13c00001,0} processor
 * select + 0xa0001011 + code); byte-identical in the s9 and s10 kernels
 * (extracted from /solaris9/jfb .data 0x128460, verified against
 * solaris10 kernel/jfb @0x28888). */
static int wc_ucode_load_pt(struct wildcat_device *wc)
{
	const struct firmware *fw;
	u32 *b = wc->dmabuf;
	u32 i;
	int ret;

	ret = request_firmware(&fw, "wildcat/jfb_pt.ucode", wc->drm.dev);
	if (ret) {
		drm_info(&wc->drm,
			 "no wildcat/jfb_pt.ucode firmware — Tomcat stays down (2D console unaffected)\n");
		return ret;
	}
	ret = -EINVAL;
	if (fw->size < 12 || fw->size > WC_DMABUF_SIZE || (fw->size & 3)) {
		drm_err(&wc->drm, "jfb_pt.ucode: implausible size %zu\n",
			fw->size);
		goto out;
	}
	/* the blob ships with the {0x13c00001, 0} processor-select prefix,
	 * but every jfb_load_pt_ucode call site passes "no prefix" (attach,
	 * reset, pipe-config all: o1 = 0) — send from the frame word on */
	if (get_unaligned_le32(fw->data) == WC_TC_LOAD_WCS_SYNC) {
		memcpy(b, fw->data + 8, fw->size - 8);
		ret = wc_dma_submit_sync(wc, wc->dmabuf_bus, fw->size - 8,
					 WC_TBUS_FIFO, 0);
	} else {
		memcpy(b, fw->data, fw->size);	/* LE file bytes, raw */
		ret = wc_dma_submit_sync(wc, wc->dmabuf_bus, fw->size,
					 WC_TBUS_FIFO, 0);
	}
	if (!ret) {
		for (i = 0; i < ARRAY_SIZE(wc_ucode_tail); i++)
			b[i] = cpu_to_le32(wc_ucode_tail[i]);
		ret = wc_dma_submit_sync(wc, wc->dmabuf_bus,
					 ARRAY_SIZE(wc_ucode_tail) * 4,
					 WC_TBUS_FIFO, 0);
	}
	if (ret)
		drm_err(&wc->drm, "pass-through ucode upload failed (%d)\n",
			ret);
	else
		drm_info(&wc->drm,
			 "Tomcat pass-through ucode loaded (%zu bytes)\n",
			 fw->size);
out:
	release_firmware(fw);
	if (!ret) {
		wc->ucode_mode = DRM_WILDCAT_UCODE_PASSTHROUGH;
		wc->raw_dma_blocked = false;
	}
	return ret;
}

static bool wc_ucode_segment_layout_valid(u32 id, u32 type, u32 addr)
{
	if (id == 0)
		return type == 0 && addr == 0;
	if (id <= 8)
		return type == 1 && addr == 0xf80;
	return id < WC_UCODE_SEGMENT_COUNT && type == 2 && addr == 0xf00;
}

void wc_ucode_clear_geometry(struct wildcat_device *wc)
{
	if (wc->geometry_fw)
		release_firmware(wc->geometry_fw);
	wc->geometry_fw = NULL;
	wc->ucode_init = NULL;
	wc->ucode_n_init = 0;
	wc->ucode_version = 0;
	memset(wc->ucode_segments, 0, sizeof(wc->ucode_segments));
	memset(wc->ucode_order, 0, sizeof(wc->ucode_order));
	memset(wc->ucode_resident, 0, sizeof(wc->ucode_resident));
	wc->indirect_exec_enabled = false;
	if (wc->ucode_mode == DRM_WILDCAT_UCODE_GEOMETRY)
		wc->ucode_mode = DRM_WILDCAT_UCODE_NONE;
}

static int wc_ucode_load_geometry(struct wildcat_device *wc)
{
	static const u8 expected_order[WC_UCODE_SEGMENT_COUNT] = {
		0, 1, 5, 2, 6, 3, 7, 4, 8, 9, 10, 11, 12,
	};
	const struct firmware *fw;
	const u8 *d;
	size_t off;
	u32 n_init, format_version, counts, segment_count, type_count;
	u32 seen = 0;
	unsigned int i;
	int ret;

	ret = request_firmware(&fw, "wildcat/jfb.ucode", wc->drm.dev);
	if (ret) {
		drm_info(&wc->drm,
			 "no wildcat/jfb.ucode firmware — full geometry disabled\n");
		return ret;
	}
	d = fw->data;
	if (fw->size < 24 || get_unaligned_le32(d) != WC_TCAT_MAGIC)
		goto bad;
	n_init = get_unaligned_le32(d + 4);
	if (n_init > 0x400 || n_init > (fw->size - 24) / 4)
		goto bad;
	off = 8 + (size_t)n_init * 4;
	if (get_unaligned_le32(d + off) != WC_TCAT_MAGIC)
		goto bad;
	format_version = get_unaligned_le32(d + off + 4);
	wc->ucode_version = get_unaligned_le32(d + off + 8);
	counts = get_unaligned_le32(d + off + 12);
	segment_count = counts & 0xff;
	type_count = (counts >> 8) & 0xff;
	if ((format_version != 2 && format_version != 3) ||
	    segment_count != WC_UCODE_SEGMENT_COUNT ||
	    type_count != WC_UCODE_TYPE_COUNT || (counts & 0xffff0000))
		goto bad;
	wc->ucode_init = d + 8;
	wc->ucode_n_init = n_init;
	off += 16;

	for (i = 0; i < WC_UCODE_SEGMENT_COUNT; i++) {
		struct wc_ucode_segment *segment;
		u32 id, type, addr, units;

		if (off > fw->size || fw->size - off < 16)
			goto bad;
		id = get_unaligned_le32(d + off);
		type = get_unaligned_le32(d + off + 4);
		addr = get_unaligned_le32(d + off + 8);
		units = get_unaligned_le32(d + off + 12);
		if (id >= WC_UCODE_SEGMENT_COUNT || (seen & BIT(id)) ||
		    id != expected_order[i] ||
		    !wc_ucode_segment_layout_valid(id, type, addr) ||
		    !units || units > 0xfff ||
		    units > (fw->size - off - 16) / 32)
			goto bad;

		segment = &wc->ucode_segments[id];
		segment->code = d + off + 16;
		segment->id = id;
		segment->type = type;
		segment->addr = addr;
		segment->units = units;
		wc->ucode_order[i] = id;
		seen |= BIT(id);
		off += 16 + (size_t)units * 32;
	}
	if (off != fw->size || seen != GENMASK(WC_UCODE_SEGMENT_COUNT - 1, 0))
		goto bad;

	/* Block raw 2D DMA across the upload (and permanently if it fails); a
	 * successful load re-enables it below — resident segment 0 forwards our
	 * PassThrough-framed 2D image-writes (hw-validated byte-exact scanout
	 * under resident geometry). */
	wc->raw_dma_blocked = true;

	/* Both vendor cold-load paths start with the resident segment-0 dispatcher.
	 * Segment 0 has id 0, so it has no {0x13c00001,0} processor-select prefix. */
	ret = wc_ucode_send_segment(wc, wc->ucode_segments[0].code,
				    wc->ucode_segments[0].units,
				    wc->ucode_segments[0].addr, false,
				    wc->ucode_init, wc->ucode_n_init);
	if (ret)
		goto upload_failed;

	/* Solaris jfbdaemon::sig_handler then cold-loads exactly group-B segment 12
	 * with the processor-select prefix before publishing firmware readiness.
	 * overlays=0 intentionally stops after segment 0, matching RHEL3. */
	if (param_overlays) {
		struct wc_ucode_segment *s = &wc->ucode_segments[12];

		ret = wc_ucode_send_segment(wc, s->code, s->units, s->addr,
					    true, wc->ucode_init,
					    wc->ucode_n_init);
		if (ret)
			goto upload_failed;
		wc->ucode_resident[s->type] = s->id;
	}

	if (param_point_table) {
		ret = wc_ucode_send_point_table(wc);
		if (ret)
			goto upload_failed;
	}

	wc->geometry_fw = fw;
	wc->ucode_mode = DRM_WILDCAT_UCODE_GEOMETRY;
	wc->raw_dma_blocked = false;
	wc->indirect_exec_enabled = param_indirect_exec;
	if (wc->indirect_exec_enabled)
		drm_info(&wc->drm,
			 "Tomcat execute table will be installed after the first context bootstrap\n");
	drm_info(&wc->drm, "Tomcat RHEL3 point constants %s\n",
		 param_point_table ? "loaded (25 words)" : "omitted (lab)");
	drm_info(&wc->drm,
		 "Tomcat geometry ucode v0x%x: resident segments grpA=%u grpB=%u%s; raw 2D DMA stays on\n",
		 wc->ucode_version, wc->ucode_resident[1], wc->ucode_resident[2],
		 param_overlays ? " (Solaris seg0+12)" :
				  " (overlays=0: RHEL3 seg0-only)");
	return 0;

	upload_failed:
	drm_err(&wc->drm,
		"Tomcat geometry ucode upload failed (%d); raw DMA remains disabled\n",
		ret);
	release_firmware(fw);
	wc->ucode_init = NULL;
	memset(wc->ucode_segments, 0, sizeof(wc->ucode_segments));
	memset(wc->ucode_order, 0, sizeof(wc->ucode_order));
	memset(wc->ucode_resident, 0, sizeof(wc->ucode_resident));
	wc->indirect_exec_enabled = false;
	wc->ucode_version = 0;
	wc->ucode_n_init = 0;
	wc->ucode_mode = DRM_WILDCAT_UCODE_NONE;
	return ret;

bad:
	drm_err(&wc->drm,
		"wildcat/jfb.ucode: malformed or unexpected XVR-1200 TCAT container\n");
	release_firmware(fw);
	wc->ucode_init = NULL;
	memset(wc->ucode_segments, 0, sizeof(wc->ucode_segments));
	memset(wc->ucode_order, 0, sizeof(wc->ucode_order));
	memset(wc->ucode_resident, 0, sizeof(wc->ucode_resident));
	wc->indirect_exec_enabled = false;
	wc->ucode_version = 0;
	wc->ucode_n_init = 0;
	return -EINVAL;
}

void wc_ucode_load(struct wildcat_device *wc)
{
	int ret;

	wc->raw_dma_blocked = true;
	if (!wc->dma_ok)
		return;
	if (!param_ucode) {
		drm_info(&wc->drm,
			 "Tomcat ucode disabled; raw DMA scanout unavailable\n");
		return;
	}
	if (param_ucode == 1) {
		wc_ucode_load_pt(wc);
		return;
	}
	if (param_ucode != 2) {
		drm_err(&wc->drm, "invalid ucode=%d; expected 0, 1, or 2\n",
			param_ucode);
		return;
	}
	ret = wc_ucode_load_geometry(wc);
	if (ret)
		drm_info(&wc->drm,
			 "full geometry unavailable (%d); CPU scanout remains active\n",
			 ret);
}
