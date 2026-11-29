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

#endif
