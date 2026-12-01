/*
 * GENI I2C from userland through /dev/pmem, for the audio bus: QUPv3 wrapper 1 serial engine 4 (DT i2c@4c90000,
 * "qcom,i2c-geni", clocks GCC 0x88/0x8e/0x8f, pins gpio4/gpio5 function qup14 = 1, pull-up). On it (miami DT):
 * AW882xx smart amps 0x34 (speaker) / 0x35 (receiver), FSA4480 0x42, awinic haptic 0x5a, pm8008 0x08/0x09,
 * sx937x SAR sensor, aw2033 LED.
 *
 * A port of the kernel's fuel-gauge driver (xnu/patches/0128, sweet_gauge.c: FIFO mode, polled, 100 kHz from
 * 19.2 MHz), with the SE4 clock from Linux gcc-sm6375.c: GCC_QUPV3_WRAP1_S4_CLK halt 0x534d8, vote 0x7900c bit 25,
 * RCG 0x534dc. The clocks go on before any SE register is touched (an unclocked block can stall the CPU).
 */
#include <stdio.h>
#include <unistd.h>
#include "pmem.h"
#include "qi2c.h"

#define GCC		0x01400000ull
#define GCC_VOTE	(GCC + 0x7900cull)	/* bit 17 WRAP_1 M_AHB, 18 WRAP_1 S_AHB, 25 WRAP1 S4 */
#define VOTE_BITS	((1u << 17) | (1u << 18) | (1u << 25))
#define GCC_M_AHB	(GCC + 0x53004ull)
#define GCC_S_AHB	(GCC + 0x53008ull)
#define GCC_S4_HALT	(GCC + 0x534d8ull)
#define GCC_S4_RCG	(GCC + 0x534dcull)	/* +4 CFG, +0x14 DFSR */
#define TLMM		0x00500000ull
#define GPIO_SDA	4u
#define GPIO_SCL	5u
#define FUNC_QUP14	1u
#define SE		0x04c90000ull

#define SE_FORCE_DEFAULT 0x20u
#define SE_OUTPUT_CTRL   0x24u
#define SE_CGC_CTRL      0x28u
#define SE_STATUS        0x40u
#define SE_M_CLK_CFG     0x48u
#define SE_IF_DISABLE    0x64u
#define SE_FW_REV        0x68u
#define SE_CLK_SEL       0x7cu
#define SE_TX_PACK0      0x260u
#define SE_TX_PACK1      0x264u
#define SE_I2C_TXLEN     0x26cu
#define SE_I2C_RXLEN     0x270u
#define SE_I2C_SCL_CNT   0x278u
#define SE_RX_PACK0      0x284u
#define SE_RX_PACK1      0x288u
#define SE_BYTE_GRAN     0x254u
#define SE_DMA_MODE_EN   0x258u
#define SE_M_CMD0        0x600u
#define SE_M_CMD_CTRL    0x604u
#define SE_M_IRQ_STATUS  0x610u
#define SE_M_IRQ_EN      0x614u
#define SE_M_IRQ_CLEAR   0x618u
#define SE_TX_FIFO       0x700u
#define SE_RX_FIFO       0x780u
#define SE_RX_FIFO_ST    0x804u
#define SE_TX_WM         0x80cu
#define SE_RX_WM         0x810u
#define SE_RX_RFR_WM     0x814u
#define SE_GSI_EVENT_EN  0xe18u
#define SE_HW_PARAM_0    0xe24u
#define SE_DMA_GENCFG    0xe30u

#define M_CMD_DONE       (1u << 0)
#define M_CMD_OVERRUN    (1u << 1)
#define M_ILLEGAL_CMD    (1u << 2)
#define M_CMD_FAILURE    (1u << 3)
#define M_CMD_ABORT      (1u << 5)
#define M_GP_IRQ_0       (1u << 9)
#define M_GP_IRQ_1       (1u << 10)	/* NACK */
#define M_GP_IRQ_3       (1u << 12)
#define M_GP_IRQ_4       (1u << 13)
#define M_RX_WM          (1u << 26)
#define M_RX_LAST        (1u << 27)
#define M_TX_WM          (1u << 30)
#define M_ERRORS         (M_CMD_OVERRUN | M_ILLEGAL_CMD | M_CMD_FAILURE | M_CMD_ABORT | M_GP_IRQ_0 | \
			  M_GP_IRQ_1 | M_GP_IRQ_3 | M_GP_IRQ_4)
#define I2C_WRITE        1u
#define I2C_READ         2u
#define STOP_STRETCH     (1u << 2)
#define SLV_ADDR_SHFT    9

int qi2c_quiet;
static int ready;

static uint32_t se_rd(uint32_t off) { return rd32(SE + off); }
static void se_wr(uint32_t off, uint32_t v) { wr32(SE + off, v); }

static void gpio_i2c(unsigned n)
{
	uint64_t pa = TLMM + 0x1000ull * n;
	uint32_t v = 3u | (FUNC_QUP14 << 2) | (0u << 6);	/* pull-up, qup14, 2 mA */
	if (rd32(pa) & (1u << 11))
		v |= 1u << 12;					/* eGPIO: claim it for the apps processor */
	wr32(pa, v);
}

static int clocks_on(void)
{
	wr32(GCC_VOTE, rd32(GCC_VOTE) | VOTE_BITS);
	usleep(2000);
	uint32_t cfg = rd32(GCC_S4_RCG + 4);
	int dfs = rd32(GCC_S4_RCG + 0x14) & 1;
	if (!dfs) {
		wr32(GCC_S4_RCG + 4, 1u);			/* XO 19.2 MHz, divider 1 */
		wr32(GCC_S4_RCG, rd32(GCC_S4_RCG) | 1u);	/* update */
		for (int i = 0; i < 1000 && (rd32(GCC_S4_RCG) & 1u); i++)
			usleep(10);
		wr32(GCC_S4_RCG, rd32(GCC_S4_RCG) | 2u);	/* root enable */
		usleep(1000);
	}
	uint32_t m = rd32(GCC_M_AHB), s = rd32(GCC_S_AHB), c = rd32(GCC_S4_HALT);
	printf("i2c: QUP1 clocks m_ahb %#x s_ahb %#x s4 %#x (rcg cfg %#x%s)\n", m, s, c, cfg, dfs ? ", DFS" : "");
#define OFF(r) (((r) & (1u << 31)) && !((r) & (1u << 1)))	/* off and not under hardware gating */
	return OFF(m) || OFF(s) || OFF(c) ? -1 : 0;
#undef OFF
}

static void packing(void)
{
	uint32_t cfg[4];
	for (int i = 0; i < 4; i++)
		cfg[i] = ((uint32_t)(i * 8 + 7) << 5) | (1u << 4) | (7u << 1);
	cfg[3] |= 1u;
	uint32_t c0 = cfg[0] | (cfg[1] << 10), c1 = cfg[2] | (cfg[3] << 10);
	se_wr(SE_TX_PACK0, c0);
	se_wr(SE_TX_PACK1, c1);
	se_wr(SE_RX_PACK0, c0);
	se_wr(SE_RX_PACK1, c1);
	se_wr(SE_BYTE_GRAN, 0);
}

int qi2c_init(void)
{
	if (ready)
		return 0;
	if (clocks_on()) {
		printf("i2c: QUP1 SE4 clocks did not turn on: not touching the serial engine\n");
		return -1;
	}
	uint32_t fw = se_rd(SE_FW_REV), ifd = se_rd(SE_IF_DISABLE), hp0 = se_rd(SE_HW_PARAM_0);
	printf("i2c: SE4 fw %#x ifdis %#x hw0 %#x status %#x\n", fw, ifd, hp0, se_rd(SE_STATUS));
	if (((fw >> 8) & 0xffu) != 3u) {
		printf("i2c: serial engine protocol %u, not I2C\n", (fw >> 8) & 0xffu);
		return -1;
	}
	if (ifd & 1u) {
		printf("i2c: FIFO interface disabled\n");
		return -1;
	}
	unsigned depth = (hp0 >> 16) & 0x3fu;
	if (!depth)
		depth = 16;
	gpio_i2c(GPIO_SDA);
	gpio_i2c(GPIO_SCL);
	se_wr(SE_CGC_CTRL, se_rd(SE_CGC_CTRL) | 0x7fu);
	se_wr(SE_DMA_GENCFG, se_rd(SE_DMA_GENCFG) | 0xfu);
	se_wr(SE_OUTPUT_CTRL, 0x7fu);
	se_wr(SE_FORCE_DEFAULT, 1u);
	se_wr(SE_DMA_MODE_EN, se_rd(SE_DMA_MODE_EN) & ~1u);
	se_wr(SE_GSI_EVENT_EN, 0);
	se_wr(SE_RX_WM, 1);
	se_wr(SE_RX_RFR_WM, depth - 2u);
	se_wr(SE_TX_WM, 0);
	se_wr(SE_M_IRQ_EN, M_CMD_DONE | M_ERRORS | (0x3fu << 9) | M_RX_WM | M_RX_LAST | M_TX_WM);
	se_wr(SE_M_IRQ_CLEAR, 0xffffffffu);
	packing();
	se_wr(SE_CLK_SEL, 0);
	se_wr(SE_M_CLK_CFG, (7u << 4) | 1u);			/* 100 kHz from 19.2 MHz */
	se_wr(SE_I2C_SCL_CNT, (10u << 20) | (11u << 10) | 26u);
	ready = 1;
	return 0;
}

static uint32_t wait_irq(uint32_t want)
{
	for (int i = 0; i < 5000; i++) {
		uint32_t st = se_rd(SE_M_IRQ_STATUS);
		if (st & (want | M_ERRORS))
			return st;
		usleep(10);
	}
	return 0;
}

static int fail(const char *what, unsigned addr, uint8_t reg, uint32_t st)
{
	if (!qi2c_quiet)
		printf("i2c: %s 0x%02x reg %#x failed: irq %#x%s status %#x\n", what, addr, reg, st,
		       st & M_GP_IRQ_1 ? " (NACK)" : !st ? " (timeout)" : "", se_rd(SE_STATUS));
	se_wr(SE_TX_WM, 0);
	se_wr(SE_M_CMD_CTRL, 1u << 1);				/* abort */
	(void)wait_irq(M_CMD_ABORT);
	se_wr(SE_M_IRQ_CLEAR, 0xffffffffu);
	return -1;
}

/* n (1..16) bytes from register reg: write reg (no stop), repeated start, read, stop */
int qi2c_read(unsigned addr, uint8_t reg, uint8_t *buf, unsigned n)
{
	if (!ready || !n || n > 16)
		return -1;
	se_wr(SE_M_IRQ_CLEAR, 0xffffffffu);
	se_wr(SE_I2C_TXLEN, 1);
	se_wr(SE_M_CMD0, (I2C_WRITE << 27) | (addr << SLV_ADDR_SHFT) | STOP_STRETCH);
	se_wr(SE_TX_WM, 1);
	uint32_t st = wait_irq(M_TX_WM);
	if (!(st & M_TX_WM) || (st & M_ERRORS))
		return fail("write", addr, reg, st);
	se_wr(SE_TX_FIFO, reg);
	se_wr(SE_TX_WM, 0);
	se_wr(SE_M_IRQ_CLEAR, M_TX_WM);
	st = wait_irq(M_CMD_DONE);
	if (!(st & M_CMD_DONE) || (st & M_ERRORS))
		return fail("write", addr, reg, st);
	se_wr(SE_M_IRQ_CLEAR, 0xffffffffu);
	se_wr(SE_I2C_RXLEN, n);
	se_wr(SE_M_CMD0, (I2C_READ << 27) | (addr << SLV_ADDR_SHFT));
	unsigned got = 0;
	for (int round = 0; round < 16; round++) {
		st = wait_irq(M_RX_WM | M_RX_LAST | M_CMD_DONE);
		if (!st || (st & M_ERRORS))
			return fail("read", addr, reg, st);
		if (st & (M_RX_WM | M_RX_LAST)) {
			uint32_t words = se_rd(SE_RX_FIFO_ST) & 0x1ffffffu;
			for (uint32_t w = 0; w < words; w++) {
				uint32_t v = se_rd(SE_RX_FIFO);
				for (unsigned b = 0; b < 4 && got < n; b++)
					buf[got++] = (uint8_t)(v >> (8 * b));
			}
			se_wr(SE_M_IRQ_CLEAR, st & (M_RX_WM | M_RX_LAST));
		}
		if (st & M_CMD_DONE) {
			se_wr(SE_M_IRQ_CLEAR, M_CMD_DONE);
			uint32_t words = se_rd(SE_RX_FIFO_ST) & 0x1ffffffu;
			for (uint32_t w = 0; w < words && got < n; w++) {
				uint32_t v = se_rd(SE_RX_FIFO);
				for (unsigned b = 0; b < 4 && got < n; b++)
					buf[got++] = (uint8_t)(v >> (8 * b));
			}
			se_wr(SE_M_IRQ_CLEAR, 0xffffffffu);
			return got == n ? 0 : fail("short read", addr, reg, st);
		}
	}
	return fail("read", addr, reg, st);
}

/* reg followed by n (0..7) data bytes, one transfer with stop */
int qi2c_write(unsigned addr, uint8_t reg, const uint8_t *data, unsigned n)
{
	if (!ready || n > 7)
		return -1;
	se_wr(SE_M_IRQ_CLEAR, 0xffffffffu);
	se_wr(SE_I2C_TXLEN, 1 + n);
	se_wr(SE_M_CMD0, (I2C_WRITE << 27) | (addr << SLV_ADDR_SHFT));
	se_wr(SE_TX_WM, 1);
	uint32_t st = wait_irq(M_TX_WM);
	if (!(st & M_TX_WM) || (st & M_ERRORS))
		return fail("write", addr, reg, st);
	uint8_t b[8] = { reg };
	for (unsigned i = 0; i < n; i++)
		b[1 + i] = data[i];
	uint32_t w0 = b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24;
	uint32_t w1 = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;
	se_wr(SE_TX_FIFO, w0);
	if (n >= 4)
		se_wr(SE_TX_FIFO, w1);
	se_wr(SE_TX_WM, 0);
	se_wr(SE_M_IRQ_CLEAR, M_TX_WM);
	st = wait_irq(M_CMD_DONE);
	if (!(st & M_CMD_DONE) || (st & M_ERRORS))
		return fail("write", addr, reg, st);
	se_wr(SE_M_IRQ_CLEAR, 0xffffffffu);
	return 0;
}
