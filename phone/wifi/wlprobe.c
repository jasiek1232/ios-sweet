/*
 * wlprobe: READ-ONLY look at what the Wi-Fi bring-up depends on, before anything is written (miami, SM6375).
 * Reads only the SMEM carve-out (DRAM, 0x80900000) through /dev/pmem: the SMEM header and partition table, the
 * items in the apps<->modem partition, and the modem SMP2P items (DT qcom,smp2p-modem qcom,smem = 435 in, 428 out).
 * It allocates nothing, takes no hardware lock and touches no MMIO block, so it is safe to run at any time.
 *
 *   wlprobe          everything below
 *   wlprobe items    item numbers only
 */
#include <stdio.h>
#include <string.h>
#include "pmem.h"
#include "smem.h"

/* SMP2P item: magic "$SMP", version/features, local/remote pid, total/valid entries, flags, entries
 * (from ios-flame wland.c smp2p_show) */
static void
smp2p_show(const char *what, unsigned item)
{
	uint64_t pa;
	uint32_t sz;
	if (smem_get(SMEM_HOST_MODEM, item, &pa, &sz)) {
		printf("smp2p %s (item %u): absent\n", what, item);
		return;
	}
	uint32_t w1 = rd32(pa + 4), pids = rd32(pa + 8), counts = rd32(pa + 12);
	printf("smp2p %s (item %u) at %llx size %u: magic %08x ver %u feat %x pids %u->%u entries %u/%u flags %x\n",
	    what, item, (unsigned long long)pa, sz, rd32(pa), w1 & 0xff, w1 >> 8, pids & 0xffff, pids >> 16,
	    counts >> 16, counts & 0xffff, rd32(pa + 16));
	for (uint32_t i = 0; i < (counts >> 16) && i < 16; i++) {
		uint64_t e = pa + 20 + 20ull * i;
		char name[17];
		for (int k = 0; k < 16; k++) {
			name[k] = (char)(rd32(e + (k & ~3)) >> (8 * (k & 3)));
		}
		name[16] = 0;
		printf("  entry %u: %-16s value %08x\n", i, name, rd32(e + 16));
	}
}

int
main(int argc, char **argv)
{
	pm_init();
	if (smem_init()) {
		return 1;
	}
	if (argc > 1 && !strcmp(argv[1], "items")) {
		smem_list();
		return 0;
	}
	smem_dump();
	smem_list();
	smp2p_show("in (modem -> apps)", 435);
	smp2p_show("out (apps -> modem)", 428);
	/* GLINK over SMEM to the modem (Linux qcom_glink_smem: descriptor 478, tx fifo 479, rx fifo 480) */
	static const struct { unsigned item; const char *name; } gl[] = {
		{ 478, "glink descriptor" }, { 479, "glink fifo apps->modem" }, { 480, "glink fifo modem->apps" },
	};
	for (unsigned i = 0; i < sizeof(gl) / sizeof(gl[0]); i++) {
		uint64_t pa;
		uint32_t sz;
		if (smem_get(SMEM_HOST_MODEM, gl[i].item, &pa, &sz)) {
			printf("%s (item %u): absent\n", gl[i].name, gl[i].item);
		} else {
			printf("%s (item %u) at %llx size %u\n", gl[i].name, gl[i].item, (unsigned long long)pa, sz);
		}
	}
	return 0;
}
