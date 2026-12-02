/*
 * dsibl: miami's screen brightness by hand, step 1 of brightness control (branch audio). The panel is an AMOLED,
 * CSOT NT37701 6.28" (ABL: msm_drm.dsi_display0=qcom,mdss_dsi_mot_csot_nt37701_628_1080x2400_dsc_cmd_v1), DSC,
 * command mode, kept refreshed by the display engine itself (autorefresh, kernel 0123). It has no backlight: its
 * brightness is the MIPI DCS command 0x51 (set_display_brightness) with 2 bytes, big-endian, 9..0xdba (3514),
 * default 0x6dd, sent in HS mode (stock DT: qcom,bklt-dcs-2bytes-enabled, mdss-dsi-bl-min/max-level,
 * bl-dsc-cmd-state "dsi_hs_mode"; 0xdbb..0xfff is the panel's high-brightness range).
 *
 * The command goes out through the DSI controller's command DMA in FIFO mode, as Qualcomm's driver does it
 * (techpack/display/msm/dsi/dsi_ctrl_hw_cmn.c kickoff_fifo_command / reset_cmd_fifo, dsi_ctrl.c
 * copy_and_pad_cmd): the packet is written into the test-pattern generator's DMA FIFO, so no memory buffer and no
 * SMMU mapping is needed. DSI0 (qcom,dsi-ctrl-hw-v2.4) at 0x5e94000. Before the trigger it waits for the command
 * engine not to be busy with a frame from the display engine (DSI_STATUS bit 2), like
 * dsi_ctrl_hw_cmn_wait_for_cmd_mode_mdp_idle.
 *
 *   dsibl show                registers (DSI0, INTF_1 tear check / autorefresh)
 *   dsibl set N               brightness N (1..3514; DSIBL_HBM=1 allows up to 4095)
 *
 * Built with ../wifi/pmem.c (.github/workflows/wifi.yml).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pmem.h"

#define DSI		0x05e94000ull
#define D_CTRL		0x004
#define D_STATUS	0x008	/* bit 2: command mode MDP busy, bit 3: DMA busy */
#define D_FIFO_STATUS	0x00c
#define D_DMA_CTRL	0x03c	/* bit 31 broadcast, 30 master, 28 embedded (FIFO), 26 low power */
#define D_MDP_CTRL	0x040
#define D_DMA_LEN	0x04c
#define D_DMA_TRIGGER	0x090
#define D_INT_CTRL	0x110	/* bit 0 DMA done (write 1 to clear), bit 1 its enable */
#define D_TPG_CTRL	0x15c
#define D_TPG_DMA_VAL	0x17c
#define D_TPG_RESET	0x1ec

#define INTF1		0x05e6b800ull
#define I_TEAR_LINE	0x2b0
#define I_AUTOREFRESH	0x2b4

#define BL_MIN		9
#define BL_MAX		0xdba
#define BL_HBM_MAX	0xfff

static uint32_t d_rd(uint32_t off) { return rd32(DSI + off); }
static void d_wr(uint32_t off, uint32_t v) { wr32(DSI + off, v); }

static void show(void)
{
	printf("dsi0: ctrl %#010x status %#010x fifo %#010x dma_ctrl %#010x mdp_ctrl %#010x int_ctrl %#010x tpg %#010x\n",
	       d_rd(D_CTRL), d_rd(D_STATUS), d_rd(D_FIFO_STATUS), d_rd(D_DMA_CTRL), d_rd(D_MDP_CTRL), d_rd(D_INT_CTRL),
	       d_rd(D_TPG_CTRL));
	printf("intf1: autorefresh %#010x tear line %#010x\n", rd32(INTF1 + I_AUTOREFRESH), rd32(INTF1 + I_TEAR_LINE));
}

static int set(unsigned level)
{
	uint32_t ctrl = d_rd(D_CTRL);
	if ((ctrl & 0x5) != 0x5) {
		printf("dsibl: DSI0 not enabled in command mode (ctrl %#x) - nothing sent\n", ctrl);
		return 1;
	}
	/* DCS long write (0x39), 3 bytes: 0x51, level high, level low; MSM byte order + long-packet and last bits */
	uint32_t pkt[2] = {
		0xc0000000u | (0x39u << 16) | 0x0003u,
		0xff000000u | ((level & 0xff) << 16) | (((level >> 8) & 0xff) << 8) | 0x51u,
	};
	uint32_t dma_ctrl = d_rd(D_DMA_CTRL), tpg = d_rd(D_TPG_CTRL);

	/* wait for the display engine's frame to be through (autorefresh keeps sending them) */
	int idle = 0;
	for (int i = 0; i < 200000 && !idle; i++)
		idle = !(d_rd(D_STATUS) & 0x4);
	if (!idle)
		printf("dsibl: command engine stayed busy - sending anyway\n");

	d_wr(D_INT_CTRL, d_rd(D_INT_CTRL) | 0x1);			/* clear an old DMA done */
	d_wr(D_TPG_CTRL, (1u << 1) | (1u << 2) | (3u << 16));		/* TPG DMA FIFO, custom pattern */
	d_wr(D_TPG_DMA_VAL, pkt[0]);
	d_wr(D_TPG_DMA_VAL, pkt[1]);
	d_wr(D_DMA_CTRL, (dma_ctrl & ~((1u << 31) | (1u << 30) | (1u << 26))) | (1u << 28));	/* HS, embedded */
	d_wr(D_DMA_LEN, sizeof(pkt));
	d_wr(D_DMA_TRIGGER, 1);

	int done = 0;
	for (int i = 0; i < 50 && !done; i++) {
		done = d_rd(D_INT_CTRL) & 0x1;
		if (!done)
			delay_ms(1);
	}
	uint32_t st = d_rd(D_STATUS), fs = d_rd(D_FIFO_STATUS);
	d_wr(D_INT_CTRL, d_rd(D_INT_CTRL) | 0x1);
	/* reset_cmd_fifo, then the controller as it was */
	d_wr(D_TPG_CTRL, 0);
	d_wr(D_TPG_RESET, 1);
	delay_ms(1);
	d_wr(D_TPG_RESET, 0);
	d_wr(D_TPG_CTRL, tpg);
	d_wr(D_DMA_CTRL, dma_ctrl);
	printf("dsibl: brightness %u (%#x) %s (status %#x fifo %#x)\n", level, level,
	       done ? "sent" : "NOT confirmed (no DMA done)", st, fs);
	return done ? 0 : 1;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc < 2 || (strcmp(argv[1], "show") && (strcmp(argv[1], "set") || argc < 3))) {
		fprintf(stderr, "usage: dsibl show | set N   (N %u..%u, default %u; DSIBL_HBM=1: up to %u)\n", 1, BL_MAX,
			0x6dd, BL_HBM_MAX);
		return 2;
	}
	pm_init();
	if (!strcmp(argv[1], "show")) {
		show();
		return 0;
	}
	long n = strtol(argv[2], NULL, 0);
	const char *hbm = getenv("DSIBL_HBM");
	long max = hbm && atoi(hbm) ? BL_HBM_MAX : BL_MAX;
	if (n < 1)
		n = 1;
	if (n > max)
		n = max;
	show();
	int r = set((unsigned)n);
	show();
	return r;
}
