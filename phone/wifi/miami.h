/*
 * miami (Motorola Edge 30 Neo, SM6375) hardware for the Wi-Fi port. ios-flame's wland was written for the Pixel 4
 * (SM8150); its SoC-specific constants are replaced from here, with the SM8150 value in a comment where they differ.
 * Source for every value: the phone's own device tree (miami.dts, see NOTES.md "Modem plumbing").
 */
#ifndef MIAMI_H
#define MIAMI_H
#include <stdint.h>
#include "pmem.h"

/*
 * IPCC (DT qcom,ipcc@208000), Linux drivers/mailbox/qcom-ipcc.c: a write of (client << 16) | signal to SEND_ID
 * raises that signal at the remote. Replaces SM8150's APCS IPC register (0x17c0000c, one bit per signal).
 * Modem = client 2 (DT mboxes = <&ipcc 2 0> for GLINK, <&ipcc 2 2> for SMP2P).
 */
#define IPCC_PA			0x208000ull
#define IPCC_SEND_ID		0x0c
#define IPCC_CLIENT_MPSS	2
#define IPCC_SIG_GLINK		0
#define IPCC_SIG_SMP2P		2

static inline void ipcc_send(unsigned client, unsigned signal)
{
	wr32(IPCC_PA + IPCC_SEND_ID, (client << 16) | (signal & 0xffff));
}

/* modem: DT qcom,mss@06000000 pas-id 4, memory-region mpss_wlan@8b800000 (256 MB) (SM8150: 0x8dc00000 + 0xb400000) */
#define MIAMI_PAS_MODEM		4
#define MIAMI_MPSS_PA		0x8b800000ull
#define MIAMI_MPSS_SIZE		0x10000000ull

/*
 * Low pool: RAM below 4 GB for buffers a remote processor reads by address. The modem's rmtfs requests carry 32-bit
 * addresses (log117: the phone reset silently right after rmtfs handed out a buffer at 0x1895d5000; most likely the
 * modem used 0x895d5000, inside the CDSP carve-out, and the memory protection reset the SoC - not yet confirmed),
 * and on this port XNU and /dev/pmem PMEM_ALLOC only have the bank above 4 GB (mkadt --highmem). Free low RAM:
 * 0x9b800000 (end of mpss_wlan) .. 0xaefa1800 (mmi_annotate / tzlog / wdog ctx / ramoops below 0xaf100000); the
 * dynamic Android pools (secure_display, qseecom, ...) only exist when Linux places them. /dev/pmem maps it as
 * device memory, so no cache maintenance is needed.
 *   0xa0000000 + 4K guard, rmtfs 2.5 MB, 4K guard   (rmtfs.c)
 *   0xa0400000 ..                                   free (WLAN rings / buffers, later)
 *   0xa1800000 + 1.1 MB                             adspd: audio buffers, FastRPC/SCM argument pages (audio/adspd.c)
 *   0xa2000000 + 8 MB (outside the pool, still free low RAM): adspd's ADSP audio-PD remote heap; hyp-assigned to
 *   the LPASS / ADSP_HEAP VMs once adspd starts the audio PD - HLOS must not touch it until reboot
 */
#define MIAMI_LOWPOOL_PA	0xa0000000ull
#define MIAMI_LOWPOOL_SIZE	0x02000000ull
#define MIAMI_RMTFS_PA		(MIAMI_LOWPOOL_PA + 0x1000ull)

#endif
