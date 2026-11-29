/*
 * pmem: read / write physical memory from the shell through /dev/pmem (kernel patch 0131). The phone's toybox
 * has no dd, so this is how to look at hardware registers by hand during the Wi-Fi bring-up.
 *
 *   pmem r ADDR [COUNT]      COUNT 32-bit words from ADDR (default 1), 4 per line
 *   pmem w ADDR VALUE        write one 32-bit word, then read it back
 *   pmem list                buffers allocated through /dev/pmem (PMEM_ALLOC)
 *
 * ADDR and VALUE in C syntax (0x... hex). MMIO accesses must be 4-byte aligned. Reading a block whose clock is
 * off can hang the whole SoC: stick to addresses that are known to be powered.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pmem.h"

static uint64_t
num(const char *s)
{
	char *end;
	errno = 0;
	unsigned long long v = strtoull(s, &end, 0);
	if (errno || *s == '\0' || *end != '\0') {
		fprintf(stderr, "pmem: not a number: %s\n", s);
		exit(2);
	}
	return v;
}

static void
usage(void)
{
	fprintf(stderr, "usage: pmem r ADDR [COUNT] | pmem w ADDR VALUE | pmem list\n");
	exit(2);
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		usage();
	}
	if (!strcmp(argv[1], "r") && (argc == 3 || argc == 4)) {
		uint64_t pa = num(argv[2]), n = argc == 4 ? num(argv[3]) : 1;
		if (pa & 3 || n == 0 || n > 4096) {
			fprintf(stderr, "pmem: ADDR must be 4-byte aligned, COUNT 1-4096\n");
			return 2;
		}
		pm_init();
		for (uint64_t i = 0; i < n; i++) {
			uint32_t v;
			if (pm_rd(pa + 4 * i, &v, 4)) {
				return 1;
			}
			if (i % 4 == 0) {
				printf("%s0x%09llx:", i ? "\n" : "", (unsigned long long)(pa + 4 * i));
			}
			printf(" %08x", v);
		}
		printf("\n");
		return 0;
	}
	if (!strcmp(argv[1], "w") && argc == 4) {
		uint64_t pa = num(argv[2]), v = num(argv[3]);
		if (pa & 3 || v > 0xffffffffull) {
			fprintf(stderr, "pmem: ADDR must be 4-byte aligned, VALUE 32-bit\n");
			return 2;
		}
		pm_init();
		uint32_t w = (uint32_t)v, back;
		if (pm_wr(pa, &w, 4) || pm_rd(pa, &back, 4)) {
			return 1;
		}
		printf("0x%09llx: wrote %08x, reads %08x\n", (unsigned long long)pa, w, back);
		return 0;
	}
	if (!strcmp(argv[1], "list") && argc == 2) {
		pm_init();
		struct pmem_list l;
		if (pm_list(&l)) {
			perror("pmem: list");
			return 1;
		}
		for (uint32_t i = 0; i < l.count && i < PMEM_LIST_MAX; i++) {
			printf("0x%09llx %llu bytes\n", (unsigned long long)l.ent[i].pa, (unsigned long long)l.ent[i].size);
		}
		printf("%u buffers\n", l.count);
		return 0;
	}
	usage();
	return 2;
}
