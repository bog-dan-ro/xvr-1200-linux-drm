// SPDX-License-Identifier: MIT
/*
 * wcasibench -- the ASI / VIS correctness-and-performance matrix.
 *
 * This benchmarks the word-stream transformations THIS STACK actually
 * performs, not generic copies.  Every operation below is a transcription of
 * driver code, cited at its definition:
 *
 *   cmdswap   dst[i] = bswap32(src[i])
 *             mesa wildcat_cs.c:515-517 (util_cpu_to_le32 into the command BO)
 *             and every kernel cpu_to_le32/le32_to_cpu command loop.
 *   scanout   dst[i] = rol32(src[i], 8)
 *             wc_xrgb_to_dma(), drm-wildcat/wildcat_kms.h:416-421, consumed by
 *             wildcat_display.c:79 and wildcat_dma.c:704,855,2101,2120.
 *   readback  dst[i] = wc_xrgb_to_rlow(le32_to_cpu(src[i])) & 0x00ffffff
 *             drm-wildcat/wildcat_main.c:1814 (the readback ioctl's per-pixel
 *             conversion).
 *   texswz    BGRA <-> RGBA byte swizzle, bytes [0,1,2,3] -> [2,1,0,3]
 *             mesa wildcat_vbuf.c:1356-1359 (the POT-pad/swizzle upload loop)
 *             and wildcat_vbuf.c:1780-1786 (glReadPixels' per-pixel swizzle).
 *   copy      dst[i] = src[i]
 *             the wc3c_put_f word-at-a-time stream copy,
 *             mesa wildcat_3d_client.h:387-393, and the vertex pack path.
 *
 * Implementations compared per operation:
 *   scalar    the C the driver has today
 *   builtin   __builtin_bswap32 (cmdswap only; a distinct code generator)
 *   asi32     lduwa [x]ASI_PRIMARY_LITTLE -- the vendor primitive.  Solaris'
 *             ifb_endian_swap32 is an 8-way unrolled loop of exactly this.
 *   asi32s    plain load + stwa [x]ASI_PRIMARY_LITTLE (swap on the store side)
 *   asi64     ldxa [x]ASI_PRIMARY_LITTLE, 8 bytes per load
 *   vis       BMASK/BSHUFFLE, 8 bytes per instruction (VIS 2.0)
 *   vis4      the same, unrolled 4x (32 bytes per iteration)
 *   vis_fd    ALIGNADDR/FALIGNDATA + BSHUFFLE: works for any source phase
 *   memcpy    libc (copy only)
 *
 * The GSR.mask constants come from wcvisprobe on this hardware:
 *   the 8 mask nibbles select output bytes MSB-first, and the 16 bytes of
 *   frs1||frs2 are numbered 0..15 from the MSB of frs1.  Every mask here is
 *   also proved bit-exact against the reference C before it is timed.
 *
 * Build on the blade:
 *   gcc -O2 -mcpu=ultrasparc3 -mvis2 -Wall -Wextra -I/usr/include/libdrm \
 *       -o wcasibench wcasibench.c -ldrm
 *
 * BIG ENDIAN ONLY.  Every mask constant assumes that a 64-bit FP load presents
 * the first memory byte as the most significant byte.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/mman.h>

#include <xf86drm.h>
#include <drm/drm_mode.h>

#include "../../wildcat_bar_guard.h"

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_BIG_ENDIAN__
#error "wcasibench encodes big-endian byte numbering"
#endif

/* ---- primitives ---------------------------------------------------------- */

#define ASI_PL 0x88			/* ASI_PRIMARY_LITTLE */

typedef double dbl_t __attribute__((may_alias));

static inline void vis_bmask(uint32_t mask)
{
	__asm__ volatile("bmask %0, %%g0, %%g0" : : "r"((uint64_t)mask));
}

static inline double vis_bshuffle(double a, double b)
{
	double r;

	__asm__ volatile("bshuffle %1, %2, %0" : "=e"(r) : "e"(a), "e"(b));
	return r;
}

static inline void vis_alignaddr(const void *p)
{
	__asm__ volatile("alignaddr %0, %%g0, %%g0" : : "r"(p));
}

static inline double vis_faligndata(double a, double b)
{
	double r;

	__asm__ volatile("faligndata %1, %2, %0" : "=e"(r) : "e"(a), "e"(b));
	return r;
}

static inline uint32_t asi_lduwa(const void *p)
{
	uint32_t v;

	__asm__ volatile("lduwa [%1] %2, %0" : "=r"(v) : "r"(p), "i"(ASI_PL)
			 : "memory");
	return v;
}

static inline uint64_t asi_ldxa(const void *p)
{
	uint64_t v;

	__asm__ volatile("ldxa [%1] %2, %0" : "=r"(v) : "r"(p), "i"(ASI_PL)
			 : "memory");
	return v;
}

static inline void asi_stwa(void *p, uint32_t v)
{
	__asm__ volatile("stwa %0, [%1] %2" : : "r"(v), "r"(p), "i"(ASI_PL)
			 : "memory");
}

/* ---- reference (driver) scalar operations -------------------------------- */

static uint32_t sc_bswap32(uint32_t v)
{
	return (v >> 24) | ((v >> 8) & 0xff00u) | ((v << 8) & 0xff0000u) |
	       (v << 24);
}

static uint32_t sc_rol8(uint32_t v)		/* wc_xrgb_to_dma on BE */
{
	return (v << 8) | (v >> 24);
}

static inline uint32_t wc_xrgb_to_rlow(uint32_t v)
{
	return (v & 0xff00ff00u) | ((v >> 16) & 0xffu) | ((v & 0xffu) << 16);
}

static uint32_t sc_readback(uint32_t mem)	/* wildcat_main.c:1814 */
{
	return wc_xrgb_to_rlow(sc_bswap32(mem)) & 0x00ffffffu;
}

static uint32_t sc_texswz(uint32_t v)		/* bytes [0,1,2,3]->[2,1,0,3] */
{
	return ((v & 0x0000ff00u) << 16) | (v & 0x00ff0000u) |
	       ((v & 0xff000000u) >> 16) | (v & 0xffu);
}

static uint32_t sc_ident(uint32_t v)
{
	return v;
}

/* GSR.mask constants, derived from the byte numbering wcvisprobe measured. */
#define M_CMDSWAP	0x32107654u	/* [b3 b2 b1 b0 | b7 b6 b5 b4]      */
#define M_SCANOUT	0x12305674u	/* [X R G B] -> [R G B X]           */
#define M_READBACK	0x80128456u	/* [R G B X] -> [0 R G B], frs2 = 0 */
#define M_TEXSWZ	0x21036547u	/* [b0 b1 b2 b3] -> [b2 b1 b0 b3]   */

/* ---- kernels ------------------------------------------------------------- */

typedef void (*kern_fn)(void *dst, const void *src, size_t words);

#define SCALAR_KERNEL(name, op)						\
static void name(void *dv, const void *sv, size_t n)			\
{									\
	uint32_t *d = dv;						\
	const uint32_t *s = sv;						\
	size_t i;							\
									\
	for (i = 0; i < n; i++)						\
		d[i] = op(s[i]);					\
}

SCALAR_KERNEL(k_cmdswap_scalar, sc_bswap32)
SCALAR_KERNEL(k_scanout_scalar, sc_rol8)
SCALAR_KERNEL(k_readback_scalar, sc_readback)
SCALAR_KERNEL(k_texswz_scalar, sc_texswz)
SCALAR_KERNEL(k_copy_scalar, sc_ident)
SCALAR_KERNEL(k_cmdswap_builtin, __builtin_bswap32)

static void k_copy_memcpy(void *dv, const void *sv, size_t n)
{
	memcpy(dv, sv, n * 4);
}

/* ASI: the load side carries the swap (Solaris' own primitive). */
static void k_cmdswap_asi32(void *dv, const void *sv, size_t n)
{
	uint32_t *d = dv;
	const uint32_t *s = sv;
	size_t i;

	for (i = 0; i < n; i++)
		d[i] = asi_lduwa(&s[i]);
}

/* ASI: the store side carries the swap. */
static void k_cmdswap_asi32s(void *dv, const void *sv, size_t n)
{
	uint32_t *d = dv;
	const uint32_t *s = sv;
	size_t i;

	for (i = 0; i < n; i++)
		asi_stwa(&d[i], s[i]);
}

/*
 * ASI, 8 bytes per load.  ldxa reverses all eight bytes, so the two swapped
 * words come back in the opposite order: the low half is bswap32(src[i]).
 */
static void k_cmdswap_asi64(void *dv, const void *sv, size_t n)
{
	uint32_t *d = dv;
	const uint32_t *s = sv;
	size_t i = 0, pairs;

	/* ldxa needs an 8-byte-aligned source; the stores are 4-byte stw, so
	 * the destination's phase does not matter. */
	if (n && ((uintptr_t)s & 7)) {
		d[0] = asi_lduwa(&s[0]);
		i = 1;
	}
	pairs = (n - i) / 2;
	while (pairs--) {
		uint64_t v = asi_ldxa(&s[i]);

		d[i] = (uint32_t)v;
		d[i + 1] = (uint32_t)(v >> 32);
		i += 2;
	}
	for (; i < n; i++)
		d[i] = asi_lduwa(&s[i]);
}

/* pure copy through ASI on both sides: two reversals cancel */
static void k_copy_asi32(void *dv, const void *sv, size_t n)
{
	uint32_t *d = dv;
	const uint32_t *s = sv;
	size_t i;

	for (i = 0; i < n; i++)
		asi_stwa(&d[i], asi_lduwa(&s[i]));
}

/*
 * VIS: one BSHUFFLE per 8 bytes.  Requires src and dst to share their 8-byte
 * phase; a single leading word and a trailing word are done scalar.  When the
 * phases differ this falls back entirely to scalar -- k_*_vis_fd is the
 * general-phase implementation.
 */
static void vis_perm(uint32_t *d, const uint32_t *s, size_t n, uint32_t mask,
		     int use_zero, uint32_t (*sc)(uint32_t))
{
	const dbl_t *sp;
	dbl_t *dp;
	size_t i = 0, pairs, k;
	double zero = 0.0;

	if (((uintptr_t)s ^ (uintptr_t)d) & 7) {
		for (; i < n; i++)
			d[i] = sc(s[i]);
		return;
	}
	if (n && ((uintptr_t)s & 7)) {
		d[0] = sc(s[0]);
		i = 1;
	}
	pairs = (n - i) / 2;
	sp = (const dbl_t *)(s + i);
	dp = (dbl_t *)(d + i);
	vis_bmask(mask);
	if (use_zero)
		for (k = 0; k < pairs; k++)
			dp[k] = vis_bshuffle(sp[k], zero);
	else
		for (k = 0; k < pairs; k++)
			dp[k] = vis_bshuffle(sp[k], sp[k]);
	i += pairs * 2;
	for (; i < n; i++)
		d[i] = sc(s[i]);
}

static void vis_perm4(uint32_t *d, const uint32_t *s, size_t n, uint32_t mask,
		      int use_zero, uint32_t (*sc)(uint32_t))
{
	const dbl_t *sp;
	dbl_t *dp;
	size_t i = 0, pairs, k = 0;
	double zero = 0.0;

	if (((uintptr_t)s ^ (uintptr_t)d) & 7) {
		for (; i < n; i++)
			d[i] = sc(s[i]);
		return;
	}
	if (n && ((uintptr_t)s & 7)) {
		d[0] = sc(s[0]);
		i = 1;
	}
	pairs = (n - i) / 2;
	sp = (const dbl_t *)(s + i);
	dp = (dbl_t *)(d + i);
	vis_bmask(mask);
	if (use_zero) {
		for (; k + 4 <= pairs; k += 4) {
			dp[k] = vis_bshuffle(sp[k], zero);
			dp[k + 1] = vis_bshuffle(sp[k + 1], zero);
			dp[k + 2] = vis_bshuffle(sp[k + 2], zero);
			dp[k + 3] = vis_bshuffle(sp[k + 3], zero);
		}
		for (; k < pairs; k++)
			dp[k] = vis_bshuffle(sp[k], zero);
	} else {
		for (; k + 4 <= pairs; k += 4) {
			dp[k] = vis_bshuffle(sp[k], sp[k]);
			dp[k + 1] = vis_bshuffle(sp[k + 1], sp[k + 1]);
			dp[k + 2] = vis_bshuffle(sp[k + 2], sp[k + 2]);
			dp[k + 3] = vis_bshuffle(sp[k + 3], sp[k + 3]);
		}
		for (; k < pairs; k++)
			dp[k] = vis_bshuffle(sp[k], sp[k]);
	}
	i += pairs * 2;
	for (; i < n; i++)
		d[i] = sc(s[i]);
}

/*
 * General-phase VIS: align the destination with scalar words, then pull each
 * aligned 8-byte output through FALIGNDATA before permuting it.
 *
 * NOTE: this reads up to 8 bytes past the last source word.  The benchmark
 * pads every buffer; a real adopter needs padding or a scalar tail.
 */
static void vis_perm_fd(uint32_t *d, const uint32_t *s, size_t n, uint32_t mask,
			int use_zero, uint32_t (*sc)(uint32_t))
{
	const dbl_t *sp;
	dbl_t *dp;
	size_t i = 0, pairs, k;
	double prev, zero = 0.0;

	while (i < n && ((uintptr_t)(d + i) & 7)) {
		d[i] = sc(s[i]);
		i++;
	}
	pairs = (n - i) / 2;
	if (!pairs)
		goto tail;
	dp = (dbl_t *)(d + i);
	vis_alignaddr(s + i);
	sp = (const dbl_t *)((uintptr_t)(s + i) & ~(uintptr_t)7);
	vis_bmask(mask);
	prev = sp[0];
	for (k = 0; k < pairs; k++) {
		double next = sp[k + 1];
		double a = vis_faligndata(prev, next);

		dp[k] = vis_bshuffle(a, use_zero ? zero : a);
		prev = next;
	}
	i += pairs * 2;
tail:
	for (; i < n; i++)
		d[i] = sc(s[i]);
}

/* plain 8-byte-at-a-time copy through the FP registers */
static void k_copy_vis(void *dv, const void *sv, size_t n)
{
	uint32_t *d = dv;
	const uint32_t *s = sv;
	const dbl_t *sp;
	dbl_t *dp;
	size_t i = 0, pairs, k;

	if (((uintptr_t)s ^ (uintptr_t)d) & 7) {
		for (; i < n; i++)
			d[i] = s[i];
		return;
	}
	if (n && ((uintptr_t)s & 7)) {
		d[0] = s[0];
		i = 1;
	}
	pairs = (n - i) / 2;
	sp = (const dbl_t *)(s + i);
	dp = (dbl_t *)(d + i);
	for (k = 0; k < pairs; k++)
		dp[k] = sp[k];
	i += pairs * 2;
	for (; i < n; i++)
		d[i] = s[i];
}

#define VIS_KERNEL(name, fn, mask, zero, sc)				\
static void name(void *dv, const void *sv, size_t n)			\
{									\
	fn((uint32_t *)dv, (const uint32_t *)sv, n, mask, zero, sc);	\
}

VIS_KERNEL(k_cmdswap_vis,   vis_perm,    M_CMDSWAP,  0, sc_bswap32)
VIS_KERNEL(k_cmdswap_vis4,  vis_perm4,   M_CMDSWAP,  0, sc_bswap32)
VIS_KERNEL(k_cmdswap_visfd, vis_perm_fd, M_CMDSWAP,  0, sc_bswap32)
VIS_KERNEL(k_scanout_vis,   vis_perm,    M_SCANOUT,  0, sc_rol8)
VIS_KERNEL(k_scanout_vis4,  vis_perm4,   M_SCANOUT,  0, sc_rol8)
VIS_KERNEL(k_scanout_visfd, vis_perm_fd, M_SCANOUT,  0, sc_rol8)
VIS_KERNEL(k_readback_vis,  vis_perm,    M_READBACK, 1, sc_readback)
VIS_KERNEL(k_readback_vis4, vis_perm4,   M_READBACK, 1, sc_readback)
VIS_KERNEL(k_readback_visfd, vis_perm_fd, M_READBACK, 1, sc_readback)
VIS_KERNEL(k_texswz_vis,    vis_perm,    M_TEXSWZ,   0, sc_texswz)
VIS_KERNEL(k_texswz_vis4,   vis_perm4,   M_TEXSWZ,   0, sc_texswz)
VIS_KERNEL(k_texswz_visfd,  vis_perm_fd, M_TEXSWZ,   0, sc_texswz)

/* ---- operation / variant tables ------------------------------------------ */

struct variant {
	const char *name;
	kern_fn fn;
	int matched_phase_only;	/* falls back to scalar when phases differ */
};

struct op {
	const char *name;
	const char *cite;
	uint32_t (*ref)(uint32_t);
	struct variant var[10];
};

static struct op ops[] = {
	{ "cmdswap", "mesa wildcat_cs.c:517", sc_bswap32, {
		{ "scalar",  k_cmdswap_scalar,  0 },
		{ "builtin", k_cmdswap_builtin, 0 },
		{ "asi32",   k_cmdswap_asi32,   0 },
		{ "asi32s",  k_cmdswap_asi32s,  0 },
		{ "asi64",   k_cmdswap_asi64,   0 },
		{ "vis",     k_cmdswap_vis,     1 },
		{ "vis4",    k_cmdswap_vis4,    1 },
		{ "vis_fd",  k_cmdswap_visfd,   0 },
		{ NULL, NULL, 0 } } },
	{ "scanout", "wildcat_kms.h:416", sc_rol8, {
		{ "scalar",  k_scanout_scalar,  0 },
		{ "vis",     k_scanout_vis,     1 },
		{ "vis4",    k_scanout_vis4,    1 },
		{ "vis_fd",  k_scanout_visfd,   0 },
		{ NULL, NULL, 0 } } },
	{ "readback", "wildcat_main.c:1814", sc_readback, {
		{ "scalar",  k_readback_scalar, 0 },
		{ "vis",     k_readback_vis,    1 },
		{ "vis4",    k_readback_vis4,   1 },
		{ "vis_fd",  k_readback_visfd,  0 },
		{ NULL, NULL, 0 } } },
	{ "texswz", "mesa wildcat_vbuf.c:1356", sc_texswz, {
		{ "scalar",  k_texswz_scalar,   0 },
		{ "vis",     k_texswz_vis,      1 },
		{ "vis4",    k_texswz_vis4,     1 },
		{ "vis_fd",  k_texswz_visfd,    0 },
		{ NULL, NULL, 0 } } },
	{ "copy", "mesa wildcat_3d_client.h:387", sc_ident, {
		{ "scalar",  k_copy_scalar,     0 },
		{ "memcpy",  k_copy_memcpy,     0 },
		{ "asi32",   k_copy_asi32,      0 },
		{ "vis",     k_copy_vis,        1 },
		{ NULL, NULL, 0 } } },
};
#define NOPS ((int)(sizeof(ops) / sizeof(ops[0])))

/* ---- correctness --------------------------------------------------------- */

#define PAD_WORDS 16	/* slack so vis_fd's read-ahead stays in the buffer */

static uint64_t rng_state = 0x123456789abcdefull;

static uint32_t rng(void)
{
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 7;
	rng_state ^= rng_state << 17;
	return (uint32_t)(rng_state >> 11);
}

static const uint32_t edge_words[] = {
	0x00000000u, 0xffffffffu, 0x000000ffu, 0x0000ff00u, 0x00ff0000u,
	0xff000000u, 0x80000000u, 0x00000001u, 0xdeadbeefu, 0x0f0f0f0fu,
	0xf0f0f0f0u, 0x00ffffffu, 0xffffff00u, 0x01020304u,
};

/*
 * Bit-exact validation: every variant, every size 0..48 words, every start
 * phase of source and destination in {0,4} bytes (the only phases a 4-byte
 * aligned word stream can have), plus a large randomized buffer.
 */
static int validate(void)
{
	wc_bar_check();
	const size_t cap = 4096 + PAD_WORDS;
	uint32_t *src = memalign(64, cap * 4);
	uint32_t *got = memalign(64, cap * 4);
	uint32_t *want = memalign(64, cap * 4);
	int fails = 0, o, v;

	if (!src || !got || !want) {
		fprintf(stderr, "out of memory\n");
		exit(1);
	}
	for (o = 0; o < NOPS; o++) {
		struct op *op = &ops[o];

		for (v = 0; op->var[v].name; v++) {
			const struct variant *va = &op->var[v];
			int bad = 0;
			size_t n;
			int sp, dp;

			for (sp = 0; sp <= 1 && !bad; sp++)
			for (dp = 0; dp <= 1 && !bad; dp++)
			for (n = 0; n <= 48 && !bad; n++) {
				size_t i;
				uint32_t *s = src + sp, *g = got + dp,
					 *w = want + dp;

				for (i = 0; i < cap; i++)
					src[i] = (i < sizeof(edge_words) /
						  sizeof(edge_words[0])) ?
						 edge_words[i] : rng();
				memset(got, 0x5a, cap * 4);
				memset(want, 0x5a, cap * 4);
				for (i = 0; i < n; i++)
					w[i] = op->ref(s[i]);
				va->fn(g, s, n);
				if (memcmp(got, want, cap * 4)) {
					printf("  FAIL %s/%s n=%zu src+%d "
					       "dst+%d\n", op->name, va->name,
					       n, sp * 4, dp * 4);
					bad = 1;
				}
			}
			/* one large randomized pass */
			if (!bad) {
				size_t i, big = 4000;

				for (i = 0; i < cap; i++)
					src[i] = rng();
				memset(got, 0x5a, cap * 4);
				memset(want, 0x5a, cap * 4);
				for (i = 0; i < big; i++)
					want[i] = op->ref(src[i]);
				va->fn(got, src, big);
				if (memcmp(got, want, cap * 4)) {
					printf("  FAIL %s/%s large\n",
					       op->name, va->name);
					bad = 1;
				}
			}
			printf("  %-9s %-8s %s\n", op->name, va->name,
			       bad ? "FAIL" : "bit-exact");
			fails += bad;
		}
	}
	free(src);
	free(got);
	free(want);
	return fails;
}

/* ---- timing -------------------------------------------------------------- */

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static sigjmp_buf fault_jmp;
static volatile sig_atomic_t faulted;

static void fault_handler(int sig)
{
	(void)sig;
	faulted = 1;
	siglongjmp(fault_jmp, 1);
}

static int cmp_double(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;

	return x < y ? -1 : x > y ? 1 : 0;
}

/*
 * One measurement: repeat the kernel until at least min_s has elapsed, so a
 * cheap kernel is not measured against clock granularity, and return
 * seconds-per-pass.  Repeated `reps` times; the caller takes the median.
 */
static double measure(kern_fn fn, void *d, const void *s, size_t n, double min_s)
{
	double t0, dt;
	unsigned long iters = 0;

	t0 = now_s();
	do {
		fn(d, s, n);
		iters++;
		dt = now_s() - t0;
	} while (dt < min_s);
	return dt / iters;
}

/*
 * Each cell is `reps` measurements of at least `min_s` seconds each, and the
 * table reports the median plus the min..max spread.  Seconds, not
 * milliseconds: a 100 ms cell on this box is scheduler and clock noise.
 */
static int reps = 5;
static double min_s = 1.0;

struct result {
	double per_pass;	/* seconds */
	double spread;		/* (max-min)/median */
	int faulted;
};

static struct result run_variant(kern_fn fn, void *d, const void *s, size_t n)
{
	double t[16];
	struct result r = { 0, 0, 0 };
	int i;

	if (reps > 16)
		reps = 16;
	faulted = 0;
	if (sigsetjmp(fault_jmp, 1)) {
		r.faulted = 1;
		return r;
	}
	fn(d, s, n);			/* warm */
	for (i = 0; i < reps; i++)
		t[i] = measure(fn, d, s, n, min_s);
	qsort(t, reps, sizeof(t[0]), cmp_double);
	r.per_pass = t[reps / 2];
	r.spread = (t[reps - 1] - t[0]) / r.per_pass;
	return r;
}

static void print_row(const char *domain, const char *opname, const char *vname,
		      size_t n, struct result r)
{
	if (r.faulted) {
		printf("%-11s %-9s %-7s %8zu  %s\n", domain, opname, vname, n,
		       "SIGBUS/SIGSEGV -- not legal on this mapping");
		return;
	}
	printf("%-11s %-9s %-7s %8zu %10.2f %9.3f %9.1f %7.1f%%\n",
	       domain, opname, vname, n,
	       r.per_pass * 1e6,				/* us/pass */
	       r.per_pass * 1e9 / (double)n,			/* ns/word */
	       (double)n * 4.0 / r.per_pass / 1e6,		/* MB/s */
	       r.spread * 100.0);
}

static void print_header(void)
{
	printf("\n%-11s %-9s %-7s %8s %10s %9s %9s %8s\n",
	       "domain", "op", "variant", "words", "us/pass", "ns/word",
	       "MB/s", "spread");
	printf("---------------------------------------------------"
	       "---------------------------\n");
}

/* Run every op/variant over one src/dst pair. */
static void run_domain(const char *domain, void *dst, const void *src,
		       size_t n, int only_op)
{
	int o, v;

	for (o = 0; o < NOPS; o++) {
		if (only_op >= 0 && o != only_op)
			continue;
		for (v = 0; ops[o].var[v].name; v++)
			print_row(domain, ops[o].name, ops[o].var[v].name, n,
				  run_variant(ops[o].var[v].fn, dst, src, n));
	}
}

/* ---- main ---------------------------------------------------------------- */

static void usage(const char *p)
{
	fprintf(stderr,
		"usage: %s [-r reps] [-t min_seconds] [--no-drm] [--vram]\n"
		"          [--vram-only] [--vram-off BYTES] [--validate-only]\n", p);
}

int main(int argc, char **argv)
{
	int use_drm = 1, use_vram = 0, validate_only = 0, vram_only = 0, i;
	unsigned long vram_off = 64ul << 20;
	size_t hot = 4096, l2 = 65536, cold = 2097152;
	uint32_t *a, *b;
	struct sigaction sa;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-r") && i + 1 < argc)
			reps = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-t") && i + 1 < argc)
			min_s = atof(argv[++i]);
		else if (!strcmp(argv[i], "--no-drm"))
			use_drm = 0;
		else if (!strcmp(argv[i], "--vram"))
			use_vram = 1;
		else if (!strcmp(argv[i], "--vram-only"))
			use_vram = vram_only = 1;
		else if (!strcmp(argv[i], "--vram-off") && i + 1 < argc)
			vram_off = strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--validate-only"))
			validate_only = 1;
		else {
			usage(argv[0]);
			return 2;
		}
	}

	printf("wcasibench -- ASI/VIS matrix for the operations this stack "
	       "performs\n");
	printf("reps=%d min_time=%.2fs\n\noperations (each transcribed from "
	       "the cited driver line):\n", reps, min_s);
	for (i = 0; i < NOPS; i++)
		printf("  %-9s %s\n", ops[i].name, ops[i].cite);
	printf("\n");

	printf("bit-exactness (sizes 0..48 words x source/destination phase "
	       "0,4 bytes, plus a 4000-word random pass):\n");
	if (validate()) {
		printf("\nVALIDATION FAILED -- timings withheld\n");
		return 1;
	}
	if (validate_only)
		return 0;

	a = memalign(64, (cold + PAD_WORDS) * 4);
	b = memalign(64, (cold + PAD_WORDS) * 4);
	if (!a || !b) {
		fprintf(stderr, "out of memory\n");
		return 1;
	}
	for (i = 0; i < (int)cold + PAD_WORDS; i++)
		a[i] = rng();
	memset(b, 0, (cold + PAD_WORDS) * 4);

	if (!vram_only) {
		print_header();
		run_domain("ram-hot", b, a, hot, -1);
		run_domain("ram-l2", b, a, l2, -1);
		run_domain("ram-cold", b, a, cold, -1);

		/*
		 * Same 8-byte phase but not 8-byte aligned (both +1 word): the
		 * kernels do one scalar word and then run aligned.
		 */
		run_domain("ram-l2+1w", b + 1, a + 1, l2, -1);
		/* Mismatched phase: matched-phase variants degrade to scalar. */
		run_domain("ram-l2-mis", b, a + 1, l2, -1);
	}

	/*
	 * From here on the destination or source is a device or write-combine
	 * mapping, where an FP or alternate-ASI access may simply be illegal.
	 * Catch that and report it as a matrix cell instead of dying.  The RAM
	 * domains above run unprotected on purpose: a fault there is a bug.
	 */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = fault_handler;
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGSEGV, &sa, NULL);

	if (use_drm && !vram_only) {
		int fd = open("/dev/dri/card0", O_RDWR);

		if (fd < 0) {
			printf("\n(no /dev/dri/card0: %s -- skipping the "
			       "command-BO domain)\n", strerror(errno));
		} else {
			struct drm_mode_create_dumb creq;
			struct drm_mode_map_dumb mreq;
			void *map = MAP_FAILED;

			memset(&creq, 0, sizeof(creq));
			creq.width = 32768;	/* WILDCAT_CS_MAX_WORDS */
			creq.height = 1;
			creq.bpp = 32;
			if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq)) {
				printf("\n(CREATE_DUMB failed: %s)\n",
				       strerror(errno));
			} else {
				memset(&mreq, 0, sizeof(mreq));
				mreq.handle = creq.handle;
				if (!drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB,
					      &mreq))
					map = mmap(NULL, creq.size,
						   PROT_READ | PROT_WRITE,
						   MAP_SHARED, fd,
						   mreq.offset);
			}
			if (map != MAP_FAILED && map) {
				printf("\ncommand BO: the real submission "
				       "destination (CREATE_DUMB + mmap, "
				       "%llu bytes)\n",
				       (unsigned long long)creq.size);
				print_header();
				/* one typical draw batch: 510 tris x 6 floats
				 * + state, and the whole BO */
				run_domain("bo-draw", map, a, 3100, -1);
				run_domain("bo-max", map, a, 32768, -1);
				printf("\nBO -> RAM (the direction a readback "
				       "or a re-read would take)\n");
				print_header();
				run_domain("bo-read", b, map, 32768, -1);
				munmap(map, creq.size);
			}
			close(fd);
		}
	}

	if (use_vram) {
		const char *path = "/sys/class/drm/card0/device/resource0";
		int bfd = open(path, O_RDWR);
		size_t vwords = 81920;		/* 1280 x 64 pixels */
		size_t vmap = vram_off + vwords * 4 + 4096;
		uint8_t *bar;

		if (bfd < 0) {
			printf("\n(cannot open %s: %s)\n", path,
			       strerror(errno));
		} else {
			bar = mmap(NULL, vmap, PROT_READ | PROT_WRITE,
				   MAP_SHARED, bfd, 0);
			close(bfd);
			if (bar == MAP_FAILED) {
				printf("\n(cannot map the aperture: %s)\n",
				       strerror(errno));
			} else {
				uint32_t *v = (uint32_t *)(bar + vram_off);

				printf("\nBAR0 aperture at +0x%lx (past img0 "
				       "and img1; %zu words)\n", vram_off,
				       vwords);
				print_header();
				run_domain("vram-wr", v, a, vwords, -1);
				run_domain("vram-rd", b, v, vwords, -1);
				munmap(bar, vmap);
			}
		}
	}

	free(a);
	free(b);
	return 0;
}
