/* SPDX-License-Identifier: MIT */
/* Test tools only: never consult a register-backed debugfs node for health. */
#ifndef WILDCAT_BAR_GUARD_H
#define WILDCAT_BAR_GUARD_H

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

static unsigned int wc_bar_generation;
static int wc_bar_generation_valid;

static inline void wc_bar_stop(const char *reason)
{
	fprintf(stderr, "%s; BAR left alone\n", reason);
	exit(EXIT_FAILURE);
}

static inline void wc_bar_check(void)
{
	FILE *health;
	unsigned int wedged, recovering, generation;
	int saved_errno = errno, fields;

	/* This node reads RAM only, including while recovery programs clocks.
	 * Fail closed on an old driver, an unreadable node or an unknown format.
	 * A tool's mappings and snapshots belong to one recovery generation. */
	health = fopen("/sys/kernel/debug/dri/0/wildcat_health", "r");
	if (!health)
		wc_bar_stop("cannot read wildcat_health (matching driver required)");
	fields = fscanf(health, "wedged %u\nrecovering %u\nrecovery_attempts %u",
			&wedged, &recovering, &generation);
	fclose(health);
	if (fields != 3)
		wc_bar_stop("invalid wildcat_health report");
	if (wedged || recovering)
		wc_bar_stop("engine wedged or recovering");
	if (wc_bar_generation_valid && generation != wc_bar_generation)
		wc_bar_stop("device recovered during this test");
	wc_bar_generation = generation;
	wc_bar_generation_valid = 1;
	errno = saved_errno;
}

static inline int wc_bar_ioctl_result(int ret)
{
	int saved_errno = errno;

	if (ret && (saved_errno == EIO || saved_errno == ETIMEDOUT))
		wc_bar_stop("engine ioctl reported device loss or timeout");
	errno = saved_errno;
	return ret;
}

/* Include after the system/libdrm headers. Self references expand to the real
 * functions. Abort at the failed operation, before any later BAR access or
 * misleading passing pixel comparison, including in negative-test arms. */
#define drmIoctl(...) wc_bar_ioctl_result(drmIoctl(__VA_ARGS__))
#define ioctl(...) wc_bar_ioctl_result(ioctl(__VA_ARGS__))
#define mmap(...) (wc_bar_check(), mmap(__VA_ARGS__))

#endif
