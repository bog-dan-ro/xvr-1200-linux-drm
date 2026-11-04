// SPDX-License-Identifier: GPL-2.0
/*
 * wcconfig — Solaris `fbconfig -prconf`-style report for the Sun XVR-1200
 * under the wildcat_kms Linux driver. Root only (mmaps BARs + /dev/mem).
 *
 * Data sources (all reverse-engineered; see docs/03-probe-init-and-safety.md
 * section 3.6 and the jfb_getfru/prconf decompiles):
 *  - FRU strings: last page of the 64KB FCode ROM (ROM BAR), CPU-readable
 *    after setting the ROM-enable bit. Offsets: product 0xfb3b,
 *    manufacturer 0xfb8b, serial 0xfbcb (13 digits), hw-rev "NNRR" 0xfbda,
 *    board timestamp (BE time_t) 0xfb37. PROM banner = "@(#)..." string.
 *  - Straps (BAR1): cougars 0x32a4, clkgen 0x32b2, VRAM/16MB 0x32d0.
 *  - Current mode: RESOLUTION 0x8070 / CONFIG 0x8074 / DPMS 0x80e4.
 *  - Temperature: the driver's LM75 hwmon ("wildcat").
 *  - EDID: /sys/class/drm/card0-<conn>/edid (published by the driver).
 *
 * Build (on the blade): gcc -O2 -o wcconfig wcconfig.c
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>

#include "../wildcat_bar_guard.h"

#define BDF "0003:00:02.0"
#define SYSDEV "/sys/bus/pci/devices/" BDF

static uint32_t reg_rd(volatile uint32_t *bar1, uint32_t off)
{
	wc_bar_check();
	return __builtin_bswap32(bar1[off / 4]);	/* LE regs, BE host */
}

static int read_file(const char *path, char *buf, size_t len)
{
	FILE *f = fopen(path, "r");
	size_t n;

	if (!f)
		return -1;
	n = fread(buf, 1, len - 1, f);
	fclose(f);
	buf[n] = 0;
	return (int)n;
}

/* Find this card's 64KB ROM window CPU address in /proc/iomem. */
static uint64_t rom_phys(void)
{
	char line[256];
	FILE *f = fopen("/proc/iomem", "r");
	uint64_t s = 0, e = 0, best = 0;

	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f))
		if (strstr(line, BDF) &&
		    sscanf(line, " %lx-%lx", &s, &e) == 2 &&
		    e - s + 1 == 0x10000)
			best = s;
	fclose(f);
	return best;
}

/* Enable ROM decode, copy the 64KB image, disable again. */
static uint8_t *rom_read(void)
{
	wc_bar_check();
	static uint8_t img[0x10000];
	uint8_t cfg[4];
	uint64_t phys = rom_phys();
	int cf, mf;
	void *m;

	if (!phys)
		return NULL;
	cf = open(SYSDEV "/config", O_RDWR);
	if (cf < 0)
		return NULL;
	pread(cf, cfg, 4, 0x30);
	cfg[0] |= 1;				/* ROM enable (LE byte 0) */
	pwrite(cf, cfg, 4, 0x30);
	mf = open("/dev/mem", O_RDONLY);
	m = mf < 0 ? MAP_FAILED :
	    mmap(NULL, 0x10000, PROT_READ, MAP_SHARED, mf, phys);
	if (m != MAP_FAILED) {
		memcpy(img, m, 0x10000);
		munmap(m, 0x10000);
	}
	if (mf >= 0)
		close(mf);
	cfg[0] &= ~1;
	pwrite(cf, cfg, 4, 0x30);
	close(cf);
	return m == MAP_FAILED ? NULL : img;
}

static void print_padded(const char *tag, const uint8_t *s, int max)
{
	printf("%s", tag);
	for (int i = 0; i < max && s[i] >= 0x20 && s[i] < 0x7f; i++)
		putchar(s[i]);
	putchar('\n');
}

static void edid_report(void)
{
	char path[256];
	uint8_t e[256];
	DIR *d = opendir("/sys/class/drm");
	struct dirent *de;
	FILE *f;
	size_t n = 0;

	if (!d)
		return;
	while ((de = readdir(d))) {
		if (!strstr(de->d_name, "card0-"))
			continue;
		snprintf(path, sizeof(path), "/sys/class/drm/%s/edid",
			 de->d_name);
		f = fopen(path, "r");
		if (!f)
			continue;
		n = fread(e, 1, sizeof(e), f);
		fclose(f);
		if (n >= 128)
			break;
	}
	closedir(d);
	printf("\nMonitor/Resolution Information:\n");
	if (n < 128) {
		printf("   EDID Data: Not available\n");
		return;
	}
	uint16_t pnp = e[8] << 8 | e[9];
	printf("   EDID Data: Available - EDID version %d revision %d\n",
	       e[18], e[19]);
	printf("   Monitor type: %c%c%c product code %d S/N %u DOM week %d of %d\n",
	       '@' + ((pnp >> 10) & 0x1f), '@' + ((pnp >> 5) & 0x1f),
	       '@' + (pnp & 0x1f), e[10] | e[11] << 8,
	       (unsigned)(e[12] | e[13] << 8 | e[14] << 16 | (uint32_t)e[15] << 24),
	       e[16], 1990 + e[17]);
	for (int i = 0x36; i <= 0x6c; i += 18)	/* descriptor blocks */
		if (e[i] == 0 && e[i + 1] == 0 && e[i + 3] == 0xfc) {
			char name[14];
			memcpy(name, &e[i + 5], 13);
			name[13] = 0;
			for (char *p = name; *p; p++)
				if (*p == '\n')
					*p = 0;
			printf("   Monitor name: %s\n", name);
		}
	/* preferred (first) detailed timing */
	int px = (e[0x36] | e[0x37] << 8) * 10;	/* kHz */
	int w = e[0x38] | (e[0x3a] & 0xf0) << 4;
	int h = e[0x3b] | (e[0x3d] & 0xf0) << 4;
	if (px)
		printf("   Monitor preferred resolution: %dx%d (%d.%02d MHz)\n",
		       w, h, px / 1000, px % 1000 / 10);
}

int main(void)
{
	char buf[128];
	uint8_t *rom;
	int fd;
	volatile uint32_t *bar1;

	printf("--- Hardware Configuration for " BDF " (wildcat_kms) ---\n\n");

	if (read_file(SYSDEV "/vendor", buf, sizeof(buf)) > 0) {
		printf("Type: XVR-1200 (PCI %s", strtok(buf, "\n") + 2);
		if (read_file(SYSDEV "/device", buf, sizeof(buf)) > 0)
			printf(":%s)\n", strtok(buf, "\n") + 2);
	}

	rom = rom_read();
	if (rom) {
		print_padded("Product: ", rom + 0xfb3b, 0x50);
		print_padded("Manufacturer: ", rom + 0xfb8b, 0x40);
		print_padded("Sun Serial Number: ", rom + 0xfbcb, 13);
		printf("Hardware Revision: -%c%c rev%c%c\n",
		       rom[0xfbda], rom[0xfbdb], rom[0xfbdc], rom[0xfbdd]);
		time_t ts = (time_t)(rom[0xfb37] << 24 | rom[0xfb38] << 16 |
				     rom[0xfb39] << 8 | rom[0xfb3a]);
		printf("Board Timestamp: %s", ctime(&ts));
		for (int i = 0; i < 0x10000 - 5; i++)
			if (!memcmp(rom + i, "@(#)", 4)) {
				print_padded("PROM Information: ", rom + i, 64);
				break;
			}
	} else {
		printf("(FRU/ROM not readable — need root + /dev/mem)\n");
	}

	fd = open(SYSDEV "/resource1", O_RDWR | O_SYNC);
	bar1 = fd < 0 ? NULL :
	       mmap(NULL, 0x20000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (bar1 && bar1 != MAP_FAILED) {
		uint32_t res = reg_rd(bar1, 0x8070);
		uint32_t cfg = reg_rd(bar1, 0x8074);
		uint32_t dpms = reg_rd(bar1, 0x80e4);
		/* strap bytes: byte address b within LE word = bswapped
		 * word >> (8*(b&3)) */
		uint8_t ncoug = reg_rd(bar1, 0x32a4) & 0xf;
		uint8_t clk = (reg_rd(bar1, 0x32b0) >> 16) & 0xff;
		uint8_t vram = reg_rd(bar1, 0x32d0) & 0xff;

		printf("\nScreen Information:\n");
		printf("   Current resolution: %ux%u (stride %u px)\n",
		       (res & 0xffff) + 1, (res >> 16) + 1,
		       1u << ((cfg >> 16) & 0xff));
		printf("   Rasterizers: %u Cougar(s), clkgen %u MHz\n",
		       ncoug, clk);
		printf("   DPMS state: %s\n",
		       dpms == 3 ? "on" : dpms == 0 ? "off" : "standby/suspend");
		printf("\nMemory Information:\n");
		printf("   Total Video Memory: %u\n", vram * 16u << 20);
	}

	/* temperature via the driver's hwmon */
	for (int i = 0; i < 8; i++) {
		char p[64];

		snprintf(p, sizeof(p), "/sys/class/hwmon/hwmon%d/name", i);
		if (read_file(p, buf, sizeof(buf)) <= 0 ||
		    strncmp(buf, "wildcat", 7))
			continue;
		snprintf(p, sizeof(p), "/sys/class/hwmon/hwmon%d/temp1_input", i);
		if (read_file(p, buf, sizeof(buf)) > 0) {
			int m = atoi(buf);

			printf("\nThermal Information:\n");
			printf("   Board temperature: %d.%d C", m / 1000,
			       abs(m % 1000) / 100);
			snprintf(p, sizeof(p),
				 "/sys/class/hwmon/hwmon%d/temp1_max", i);
			if (read_file(p, buf, sizeof(buf)) > 0)
				printf(" (overtemp limit %d C)", atoi(buf) / 1000);
			putchar('\n');
		}
		break;
	}

	edid_report();
	return 0;
}
