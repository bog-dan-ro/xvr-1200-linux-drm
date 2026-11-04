/* wcreg — XVR-1200 BAR1 register peek/poke via sysfs resource mmap.
 * Registers are little-endian; sparc64 CPU is big-endian → bswap.
 *
 *   wcreg dump                 dump the cougar display block
 *   wcreg rd  <off>            read 32-bit reg at BAR1 offset
 *   wcreg wr  <off> <val>      write (immediate)
 *   wcreg vwr <off> <val>      write inside vblank window (poll CSR bit24, write, ack)
 *   wcreg vsync                report CSR vblank flag behavior for 2s
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <time.h>

#include "../wildcat_bar_guard.h"

#define RES1 "/sys/bus/pci/devices/0003:00:02.0/resource1"
#define BAR1_LEN 0x20000
#define CSR 0x8044

static volatile uint32_t *base;

static uint32_t rd(uint32_t off)
{
	wc_bar_check();
	return __builtin_bswap32(base[off/4]);
}
static void wr(uint32_t off, uint32_t val)
{
	wc_bar_check();
	base[off/4] = __builtin_bswap32(val);
}

static void dumpone(const char *name, uint32_t off)
{
    printf("  %-38s 0x%04x = 0x%08x\n", name, off, rd(off));
}

static void dump(void)
{
    dumpone("GRAPHICS_SUBSYSTEM_ROUTING", 0x8040);
    dumpone("CSR (ControlStatus)", 0x8044);
    dumpone("LAST_VALID_REQUEST_HEADER", 0x8048);
    dumpone("FRAME_LINE", 0x8050);
    dumpone("FRAME_LINE_INTERRUPT", 0x8054);
    dumpone("GRAPHICS_CONFIGURATION (magnify)", 0x8058);
    dumpone("RESOLVER_CONTROL", 0x805c);
    dumpone("MULTISAMPLE_EVEN_LINK", 0x8060);
    dumpone("MULTISAMPLE_ODD_LINK", 0x8064);
    dumpone("DISPLAY_CLIP_LOW", 0x8068);
    dumpone("DISPLAY_CLIP_HIGH", 0x806c);
    dumpone("DIRECT_ACCESS_DESKTOP_SIZE", 0x8070);
    dumpone("DIRECT_ACCESS_CONFIGURATION", 0x8074);
    dumpone("IMAGE_BUFFER_0_BASE", 0x8078);
    dumpone("IMAGE_BUFFER_1_BASE", 0x807c);
    dumpone("OVERLAY_BUFFER_0_BASE", 0x8080);
    dumpone("OVERLAY_BUFFER_1_BASE", 0x8084);
    dumpone("DEPTH_BUFFER_BASE", 0x8088);
    dumpone("STENCIL_BUFFER_BASE", 0x808c);
    dumpone("FRAME_BUFFER_INVALID_BASE", 0x8090);
    dumpone("TEXTURE_PRECISION_CONTROL", 0x8094);
    dumpone("TEXTURE_MEMORY_CONTROL", 0x8098);
    dumpone("COLOR_MODE_CTRL0", 0x809c);
    dumpone("COLOR_MODE_CTRL1", 0x80a0);
    dumpone("COLOR_MODE_CTRL2", 0x80a4);
    dumpone("COLOR_MODE_CTRL3", 0x80a8);
    dumpone("CURSOR_CONTROL", 0x80ac);
    dumpone("CURSOR_POSITION", 0x80b0);
    dumpone("RAMDAC_CONTROL", 0x80c4);
    dumpone("DOG_TRACK_TIMING", 0x80cc);
    dumpone("FRAME_BUFFER_MEMORY_CONTROL", 0x80d8);
    dumpone("DPMS_CONTROL", 0x80e4);
    dumpone("REFRESH_CONTROL", 0x80e8);
    dumpone("VTG_CONTROL", 0x80ec);
}

/* wait for vblank flag (CSR bit24). Arms the VRT machinery (bit16) like
 * jfb_arm_vrt's 0x1010000 combo, polls, then disarms. Returns 1 on flag. */
static int wait_vblank(void)
{
    uint32_t cur = rd(CSR);
    wr(CSR, (cur & 0x7f000b) | 0x1010000);   /* VRT enable + clear pending */
    (void)rd(CSR);
    int hit = 0;
    for (long i = 0; i < 40000000L; i++) {
        if (rd(CSR) & 0x1000000) { hit = 1; break; }
    }
    return hit;
}

/* ack pending + disarm VRT enable (jfb's disable mask is 0x7e000b) */
static void vblank_ack(void)
{
    uint32_t cur = rd(CSR);
    wr(CSR, (cur & 0x7e000b) | 0x1000000);
    (void)rd(CSR);
}

#define RES0 "/sys/bus/pci/devices/0003:00:02.0/resource0"
#define MISR 0x80c8

/*
 * The 30-bit signature field the vendor keeps.  jfb_get_misr@0x00123210 in
 * /solaris9/jfb requires bit 31 (VALID) and copies out `v & 0x3fffffff`
 * (`sethi %hi(0x3ffffc00),g4; add g4,0x3ff,g4; and g5,g4,g4` at
 * 0x001234d0/0x001234ec/0x001234f0).  Bit 30 is discarded by the vendor
 * without comment; its meaning is unknown.  tests/wcswapmisr.c and the kernel's
 * wildcat_misr debugfs file use this same mask, so the three instruments cannot
 * disagree about what "the signature" is.
 */
#define MISR_SIG_MASK 0x3fffffffu

/* arm MISR, wait, read signature */
static uint32_t misr_read(void)
{
    wr(MISR, 0);
    (void)rd(CSR);
    usleep(60000);              /* > 1 frame @60Hz */
    return rd(MISR);
}

static void misr_sample(int n)
{
    for (int i = 0; i < n; i++) {
        uint32_t v = misr_read();
        printf("  MISR = 0x%08x  (valid=%d sig=0x%08x)\n",
               v, (v >> 31) & 1, v & MISR_SIG_MASK);
    }
}

/* fill IMAGE_BUFFER_0 (+0) and IMAGE_BUFFER_1 (+0x800000) with a 32bpp gradient.
 * stride 2048 px, 1024 rows, XRGB. Visible width 1280. */
static int fill32(uint32_t phase, int only)
{
	wc_bar_check();
    int fd = open(RES0, O_RDWR | O_SYNC);
    if (fd < 0) { perror("open " RES0); return 1; }
    size_t len = 0x1000000;     /* first 16MB covers both image buffers */
    volatile uint32_t *fb = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fb == MAP_FAILED) { perror("mmap res0"); return 1; }
    for (int buf = 0; buf < 2; buf++) {
        volatile uint32_t *b = fb + buf * (0x800000 / 4);
        if (only >= 0 && buf != only) continue;
        for (int y = 0; y < 1024; y++) {
            uint32_t row = (((y >> 2) + phase) & 0xff) << 8;          /* green ramp vertical */
            for (int x = 0; x < 1280; x++) {
                uint32_t px = row | ((x >> 3) & 0xff) << 16 /* red ramp horizontal */
                              | (0xff - ((x >> 3) & 0xff)); /* blue counter-ramp */
                b[y * 2048 + x] = __builtin_bswap32(px);
            }
        }
    }
    munmap((void *)fb, len);
    close(fd);
    printf("image buffers 0+1 filled with gradient\n");
    return 0;
}

/* Paint each IMAGE buffer a distinct solid color, and optionally a marker
 * band, to characterize how the two buffers compose on screen.
 *   solid2 <c0> <c1>   buf0 = c0 everywhere, buf1 = c1 everywhere
 * If the display shows a c0/c1 checkerboard -> per-tile buffer select, mirror OK.
 * If uniform c0 -> single buffer shown (double-buffer), write one.
 * If c0/c1 vertical stripes -> per-column cougar interleave. */
static int solid2(uint32_t c0, uint32_t c1)
{
	wc_bar_check();
    int fd = open(RES0, O_RDWR | O_SYNC);
    if (fd < 0) { perror("open " RES0); return 1; }
    size_t len = 0x1000000;
    volatile uint32_t *fb = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fb == MAP_FAILED) { perror("mmap res0"); return 1; }
    uint32_t w0 = __builtin_bswap32(c0), w1 = __builtin_bswap32(c1);
    for (int i = 0; i < 0x800000 / 4; i++) fb[i] = w0;
    for (int i = 0; i < 0x800000 / 4; i++) fb[0x800000 / 4 + i] = w1;
    munmap((void *)fb, len);
    close(fd);
    printf("buf0=0x%08x buf1=0x%08x (solid)\n", c0, c1);
    return 0;
}

/* Fill the ENTIRE BAR0 (128 MB) with one repeating 32-bit color.
 * If the screen then shows that color uniformly, scanout reads within BAR0 and
 * the only bug is that we don't write every tile the display samples. */
static int fillall(uint32_t color)
{
	wc_bar_check();
    int fd = open(RES0, O_RDWR | O_SYNC);
    if (fd < 0) { perror("open " RES0); return 1; }
    size_t len = 0x8000000;     /* 128 MB */
    volatile uint32_t *fb = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fb == MAP_FAILED) { perror("mmap res0 128M"); return 1; }
    uint32_t w = __builtin_bswap32(color);
    for (size_t i = 0; i < len / 4; i++) fb[i] = w;
    munmap((void *)fb, len);
    close(fd);
    printf("filled all 128MB with 0x%08x\n", color);
    return 0;
}

/* Write a per-tile screen-linear ID pattern into BOTH buffers identically:
 * each 32x32 screen tile filled with a solid color derived from (tx,ty).
 * A clean mirror. If this checkerboards -> the two buffers use different
 * per-tile addressing (compacted/interleaved), so screen-linear is wrong. */
static int tilegrid(void)
{
	wc_bar_check();
    int fd = open(RES0, O_RDWR | O_SYNC);
    if (fd < 0) { perror("open " RES0); return 1; }
    size_t len = 0x1000000;
    volatile uint32_t *fb = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fb == MAP_FAILED) { perror("mmap res0"); return 1; }
    for (int y = 0; y < 1024; y++) {
        for (int x = 0; x < 1280; x++) {
            uint32_t tx = x >> 5, ty = y >> 5;
            /* checkerboard of two easily-told-apart colors + ramp so tile
             * position is visible: even tiles cyan-ish, odd tiles magenta-ish */
            uint32_t c = ((tx ^ ty) & 1)
                ? (0xff0000 | (tx * 4 & 0xff))         /* red family */
                : (0x0000ff | ((ty * 4 & 0xff) << 8)); /* blue/green family */
            uint32_t w = __builtin_bswap32(c);
            fb[y * 2048 + x] = w;
            fb[0x800000 / 4 + y * 2048 + x] = w;
        }
    }
    munmap((void *)fb, len);
    close(fd);
    printf("tilegrid written to both buffers (32x32 tiles, red/blue checker)\n");
    return 0;
}

/* vblank-synced write of all four CMC registers */
static int cmc_set(uint32_t v[4])
{
    uint32_t old[4];
    for (int i = 0; i < 4; i++) old[i] = rd(0x809c + 4 * i);
    int invb = wait_vblank();
    if (!invb) printf("  (no vblank flag; writing immediately)\n");
    for (int i = 0; i < 4; i++) wr(0x809c + 4 * i, v[i]);
    (void)rd(CSR);
    vblank_ack();
    for (int i = 0; i < 4; i++)
        printf("  CMC%d: 0x%08x -> 0x%08x (readback 0x%08x)\n",
               i, old[i], v[i], rd(0x809c + 4 * i));
    return 0;
}

/* faithful CGWriteSubsystemRoutingRegister: write GSR; if the 0xff00 field
 * changed, rewrite DogTrackTiming with its own value 10x (latch strobe) */
static void gsr_write(uint32_t val)
{
    uint32_t old = rd(0x8040);
    uint32_t dtt = rd(0x80cc);
    wr(0x8040, val);
    if ((old ^ val) & 0xff00)
        for (int i = 0; i < 10; i++)
            wr(0x80cc, dtt);
    (void)rd(CSR);
}

/* Guarded JFB command-FIFO submit (engine @0x6000, all words to the same port).
 * SAFETY (learned the hard way — Cheetah deferred bus-error panic ):
 *   - refuse to run unless GSR == the fresh-boot OBP value 0x010f0103
 *     (a wrong routing value made the 0x6000 port bounce host writes ⇒ fatal);
 *     override with fifo! only after thinking twice;
 *   - poll WC_STATUS.DONE (0x8044 bit2) before and after, M3 protocol. */
static int fifo_submit(int argc, char **argv, int force)
{
    uint32_t gsr = rd(0x8040);
    int i;
    if (!force && gsr != 0x010f0103) {
        printf("fifo: refusing — GSR=0x%08x != 0x010f0103 (use fifo! to override)\n", gsr);
        return 1;
    }
    for (i = 0; i < 1000000 && !(rd(CSR) & 0x4); i++) usleep(1);
    if (!(rd(CSR) & 0x4)) { printf("fifo: engine not idle (CSR=0x%08x)\n", rd(CSR)); return 1; }
    for (i = 2; i < argc; i++)
        wr(0x6000, strtoul(argv[i], NULL, 0));
    (void)rd(CSR);
    for (i = 0; i < 1000000 && !(rd(CSR) & 0x4); i++) usleep(1);
    printf("fifo: %d words sent, CSR=0x%08x %s\n", argc - 2, rd(CSR),
           (rd(CSR) & 0x4) ? "(DONE)" : "(TIMEOUT!)");
    return (rd(CSR) & 0x4) ? 0 : 1;
}

int main(int argc, char **argv)
{
    int fd = open(RES1, O_RDWR | O_SYNC);
    if (fd < 0) { perror("open " RES1); return 1; }
    void *m = mmap(NULL, BAR1_LEN, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { perror("mmap"); return 1; }
    base = m;

    if (argc >= 3 && (!strcmp(argv[1], "fifo") || !strcmp(argv[1], "fifo!")))
        return fifo_submit(argc, argv, argv[1][4] == '!');

    if (argc >= 3 && !strcmp(argv[1], "gsr")) {
        uint32_t val = strtoul(argv[2], NULL, 0);
        uint32_t old = rd(0x8040);
        gsr_write(val);
        printf("GSR: 0x%08x -> 0x%08x (readback 0x%08x)\n", old, val, rd(0x8040));
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "cmcget")) {
        for (int i = 0; i < 4; i++)
            printf("  CMC%d = 0x%08x\n", i, rd(0x809c + 4 * i));
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "misr")) {
        misr_sample(argc >= 3 ? atoi(argv[2]) : 3);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "fill32"))
        return fill32(argc >= 3 ? strtoul(argv[2], NULL, 0) : 0,
                      argc >= 4 ? atoi(argv[3]) : -1);
    if (argc >= 4 && !strcmp(argv[1], "solid2"))
        return solid2(strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
    if (argc >= 2 && !strcmp(argv[1], "tilegrid"))
        return tilegrid();
    if (argc >= 3 && !strcmp(argv[1], "fillall"))
        return fillall(strtoul(argv[2], NULL, 0));
    if (argc >= 6 && !strcmp(argv[1], "cmc")) {
        uint32_t v[4];
        for (int i = 0; i < 4; i++) v[i] = strtoul(argv[2 + i], NULL, 0);
        return cmc_set(v);
    }

    if (argc >= 2 && !strcmp(argv[1], "dump")) {
        dump();
    } else if (argc >= 3 && !strcmp(argv[1], "rd")) {
        uint32_t off = strtoul(argv[2], NULL, 0);
        printf("0x%04x = 0x%08x\n", off, rd(off));
    } else if (argc >= 4 && !strcmp(argv[1], "wr")) {
        uint32_t off = strtoul(argv[2], NULL, 0);
        uint32_t val = strtoul(argv[3], NULL, 0);
        uint32_t old = rd(off);
        wr(off, val);
        (void)rd(CSR);
        printf("0x%04x: 0x%08x -> 0x%08x (readback 0x%08x)\n", off, old, val, rd(off));
    } else if (argc >= 4 && !strcmp(argv[1], "vwr")) {
        uint32_t off = strtoul(argv[2], NULL, 0);
        uint32_t val = strtoul(argv[3], NULL, 0);
        uint32_t old = rd(off);
        if (!wait_vblank()) { printf("vblank timeout!\n"); return 1; }
        wr(off, val);
        (void)rd(CSR);
        vblank_ack();
        printf("0x%04x: 0x%08x -> 0x%08x in vblank (readback 0x%08x)\n",
               off, old, val, rd(off));
    } else if (argc >= 2 && !strcmp(argv[1], "vsync")) {
        int seen = 0;
        for (int t = 0; t < 20; t++) {
            if (wait_vblank()) seen++;
        }
        printf("vblank flag seen %d/20 polls\n", seen);
    } else {
        fprintf(stderr, "usage: %s dump | rd off | wr off val | vwr off val | vsync\n", argv[0]);
        return 2;
    }
    return 0;
}
