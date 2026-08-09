/*
 * wcvisprobe -- establish, on the hardware, exactly what the UltraSPARC IIIi
 * byte-permutation primitives do.  Nothing here is benchmarked; this program
 * only produces the evidence the benchmark kernels' constants rest on.
 *
 * Three questions:
 *   1. BMASK/BSHUFFLE (VIS 2.0): which GSR.mask nibble drives which output
 *      byte, and how are the 16 bytes of the frs1||frs2 concatenation
 *      numbered?  Every permutation kernel below is a mask constant derived
 *      from this answer, so it must be measured, not recalled.
 *   2. ALIGNADDR/FALIGNDATA (VIS 1.0): the misaligned-load primitive.
 *   3. ASI_PRIMARY_LITTLE (0x88) loads/stores: the vendor's own byte-swap
 *      primitive (Solaris' ifb_endian_swap32 is an unrolled lduwa loop).
 *
 * Build on the blade:
 *   gcc -O2 -mcpu=ultrasparc3 -mvis2 -Wall -Wextra -o wcvisprobe wcvisprobe.c
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- primitives, spelled as inline asm so there is no doubt what ran ---- */

/* BMASK rs1, rs2, rd:  GSR.mask <- (rs1 + rs2)[31:0].  rd is written too. */
static inline void vis_bmask(uint32_t mask)
{
	__asm__ volatile("bmask %0, %%g0, %%g0" : : "r"((uint64_t)mask));
}

/* BSHUFFLE frs1, frs2, frd: permute the 16 bytes of frs1||frs2 per GSR.mask */
static inline uint64_t vis_bshuffle(uint64_t a, uint64_t b)
{
	double da, db, dr;
	uint64_t r;

	memcpy(&da, &a, 8);
	memcpy(&db, &b, 8);
	__asm__ volatile("bshuffle %1, %2, %0" : "=e"(dr) : "e"(da), "e"(db));
	memcpy(&r, &dr, 8);
	return r;
}

/* ALIGNADDR rs1, rs2, rd: rd <- (rs1+rs2) & ~7, GSR.align <- (rs1+rs2) & 7 */
static inline void vis_alignaddr(const void *p)
{
	__asm__ volatile("alignaddr %0, %%g0, %%g0" : : "r"(p));
}

static inline uint64_t vis_faligndata(uint64_t a, uint64_t b)
{
	double da, db, dr;
	uint64_t r;

	memcpy(&da, &a, 8);
	memcpy(&db, &b, 8);
	__asm__ volatile("faligndata %1, %2, %0" : "=e"(dr) : "e"(da), "e"(db));
	memcpy(&r, &dr, 8);
	return r;
}

#define ASI_PL 0x88	/* ASI_PRIMARY_LITTLE */

static inline uint32_t asi_lduwa(const void *p)
{
	uint32_t v;

	__asm__ volatile("lduwa [%1] %2, %0" : "=r"(v) : "r"(p), "i"(ASI_PL));
	return v;
}

static inline uint64_t asi_ldxa(const void *p)
{
	uint64_t v;

	__asm__ volatile("ldxa [%1] %2, %0" : "=r"(v) : "r"(p), "i"(ASI_PL));
	return v;
}

static inline void asi_stwa(void *p, uint32_t v)
{
	__asm__ volatile("stwa %0, [%1] %2" : : "r"(v), "r"(p), "i"(ASI_PL)
			 : "memory");
}

static inline void asi_stxa(void *p, uint64_t v)
{
	__asm__ volatile("stxa %0, [%1] %2" : : "r"(v), "r"(p), "i"(ASI_PL)
			 : "memory");
}

/* ldda with an alternate ASI loads a 64-bit FP register byte-reversed. */
static inline uint64_t asi_ldda(const void *p)
{
	double d;
	uint64_t r;

	__asm__ volatile("ldda [%1] %2, %0" : "=e"(d) : "r"(p), "i"(ASI_PL));
	memcpy(&r, &d, 8);
	return r;
}

/* ---- the probe ---------------------------------------------------------- */

/*
 * a||b holds the 16 bytes 0x00,0x11,...,0xff, so byte number i (whatever
 * numbering the hardware uses) carries the value i*0x11 and each output byte
 * names the index that produced it.
 */
static const uint64_t A = 0x0011223344556677ull;
static const uint64_t B = 0x8899aabbccddeeffull;

static void show_bshuffle(uint32_t mask)
{
	uint64_t r;
	int i;

	vis_bmask(mask);
	r = vis_bshuffle(A, B);
	printf("  mask %08x -> %016llx   selected indices (out MSB..LSB):",
	       mask, (unsigned long long)r);
	for (i = 7; i >= 0; i--)
		printf(" %x", (unsigned)((r >> (i * 8)) & 0xff) / 0x11);
	printf("\n");
}

int main(void)
{
	uint8_t buf[32] __attribute__((aligned(8)));
	uint64_t r64;
	uint32_t r32;
	unsigned i;

	printf("=== 1. BMASK / BSHUFFLE ===\n");
	printf("  frs1=%016llx frs2=%016llx (byte n has value n*0x11)\n",
	       (unsigned long long)A, (unsigned long long)B);
	show_bshuffle(0x01234567);
	show_bshuffle(0x76543210);
	show_bshuffle(0x89abcdef);
	show_bshuffle(0xfedcba98);
	show_bshuffle(0x00000000);
	show_bshuffle(0xffffffff);

	printf("\n=== 2. ALIGNADDR / FALIGNDATA ===\n");
	for (i = 0; i < 8; i++) {
		vis_alignaddr((const void *)(uintptr_t)i);
		r64 = vis_faligndata(A, B);
		printf("  GSR.align=%u -> %016llx\n", i,
		       (unsigned long long)r64);
	}

	printf("\n=== 3. ASI_PRIMARY_LITTLE (0x88) ===\n");
	for (i = 0; i < 8; i++)
		buf[i] = (uint8_t)(i * 0x11);
	printf("  memory bytes ascending: ");
	for (i = 0; i < 8; i++)
		printf("%02x ", buf[i]);
	printf("\n");
	r32 = asi_lduwa(buf);
	printf("  lduwa  [buf+0]0x88 = %08x   (plain load would be %08x)\n",
	       r32, (unsigned)(buf[0] << 24 | buf[1] << 16 | buf[2] << 8 |
			       buf[3]));
	r32 = asi_lduwa(buf + 4);
	printf("  lduwa  [buf+4]0x88 = %08x\n", r32);
	r64 = asi_ldxa(buf);
	printf("  ldxa   [buf+0]0x88 = %016llx\n", (unsigned long long)r64);
	r64 = asi_ldda(buf);
	printf("  ldda   [buf+0]0x88 = %016llx\n", (unsigned long long)r64);

	memset(buf + 8, 0, 16);
	asi_stwa(buf + 8, 0x00112233u);
	printf("  stwa 0x00112233 -> bytes:");
	for (i = 8; i < 12; i++)
		printf(" %02x", buf[i]);
	printf("\n");
	asi_stxa(buf + 16, 0x0011223344556677ull);
	printf("  stxa 0x0011223344556677 -> bytes:");
	for (i = 16; i < 24; i++)
		printf(" %02x", buf[i]);
	printf("\n");

	return 0;
}
