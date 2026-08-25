/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Pure CG_FRMLN decoder shared by the kernel callback and its host oracle.
 *
 * B1 measured the low 16 bits over 4000 samples and proved them against the
 * programmed P5 blanking interval: they count half-lines from zero through
 * exactly 2*vtotal.  Bits 20:16 are a five-bit frame counter.  Bit 21 was
 * always one in the measured mode, but its meaning remains unknown and it is
 * deliberately reported rather than interpreted.
 */
#ifndef _WILDCAT_SCANOUT_H_
#define _WILDCAT_SCANOUT_H_

#define WC_FRMLN_HALF_LINE_MASK	0x0000ffffu
#define WC_FRMLN_FRAME_MASK	0x001f0000u
#define WC_FRMLN_FRAME_SHIFT	16
#define WC_FRMLN_UNKNOWN21	0x00200000u

struct wc_scanout_position {
	unsigned int half_line;
	unsigned int frame;
	unsigned int unknown21;
	int vpos;
	int hpos;
};

/*
 * Convert the active-first hardware counter to DRM's scanout convention:
 * active lines count up from zero, while blanking lines are negative and
 * count toward zero at the next active frame.  The odd half-line phase is
 * represented as htotal/2 so the timestamp calculation retains the precision
 * the register actually supplies.
 */
static inline int
wc_decode_scanout_position(unsigned int raw, unsigned int vdisplay,
			   unsigned int vtotal, unsigned int htotal,
			   struct wc_scanout_position *position)
{
	unsigned int frame_half_lines;
	unsigned int half_line;
	unsigned int line;

	if (!position || !vtotal || !htotal || vdisplay > vtotal ||
	    vtotal > WC_FRMLN_HALF_LINE_MASK / 2u)
		return -1;

	frame_half_lines = vtotal * 2u;
	half_line = (raw & WC_FRMLN_HALF_LINE_MASK) % frame_half_lines;
	line = half_line >> 1;

	position->half_line = half_line;
	position->frame = (raw & WC_FRMLN_FRAME_MASK) >>
			  WC_FRMLN_FRAME_SHIFT;
	position->unknown21 = !!(raw & WC_FRMLN_UNKNOWN21);
	position->vpos = line < vdisplay ? (int)line :
			 (int)line - (int)vtotal;
	position->hpos = (half_line & 1u) ? (int)(htotal / 2u) : 0;

	return 0;
}

#endif /* _WILDCAT_SCANOUT_H_ */
