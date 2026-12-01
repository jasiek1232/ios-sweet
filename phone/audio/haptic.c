/*
 * miami's vibration motor (branch audio, step 5): an awinic haptic driver on the audio I2C bus (qi2c.c).
 *
 * From the stock device tree (miami.dts, awinic_haptic@5a, compatible "awinic,haptic_nv"): I2C 0x5a (some chips of
 * the family answer at 0x58, "aw862xx_i2c_addr"), reset gpio102 (active high: held low = chip off), interrupt
 * gpio87 (not used here: everything is polled). The DT properties are named aw8622x_vib_*, so the expected chip is
 * an AW86223 / AW86224 / AW86225 (chip id 0x00, told apart by register EFRD9).
 *
 * Register use follows Motorola's driver (LineageOS android_kernel_motorola_sm6375, drivers/misc/awinic/aw862x:
 * haptic_nv.c probe, aw8622x.c aw8622x_haptic_init / misc_para_init / haptic_cont / haptic_stop), with the miami
 * DT values. Only CONT mode is used: the chip drives the motor at its resonance by itself (f0 tracking), which needs
 * neither the waveform RAM (Moto loads it from a firmware file) nor an f0 calibration.
 */
#include <stdio.h>
#include <stdint.h>
#include <unistd.h>
#include "pmem.h"
#include "qi2c.h"
#include "haptic.h"

#define TLMM		0x00500000ull
#define GPIO_RESET	102u
#define GPIO_IRQ	87u

#define R_ID		0x00
#define R_SYSST		0x01
#define R_SYSINT	0x02
#define R_SYSER		0x05
#define R_PLAYCFG2	0x07	/* gain (RAM/RTP) */
#define R_PLAYCFG3	0x08	/* bits 1:0 play mode: 0 RAM, 1 RTP, 2 CONT; bit 2 auto brake */
#define R_PLAYCFG4	0x09	/* bit 0 GO, bit 1 STOP */
#define R_CONTCFG3	0x1a	/* drive width */
#define R_CONTCFG5	0x1c	/* bits 3:0 brake gain */
#define R_CONTCFG6	0x1d	/* bit 7 f0 tracking, bits 6:0 drive level 1 */
#define R_CONTCFG7	0x1e	/* drive level 2 */
#define R_CONTCFG9	0x20	/* drive 2 time (0xff: until stopped) */
#define R_CONTCFG10	0x21	/* brake time */
#define R_CONTCFG13	0x24	/* bits 7:4 tset, 3:0 bemf */
#define R_GLBRD5	0x3f	/* bits 3:0 state: 0 standby, 6 CONT go, 11 brake, 12 end */
#define R_SYSCTRL1	0x43	/* bit 7 vbat mode HW, bit 3 RAM init */
#define R_SYSCTRL2	0x44	/* bit 6 standby, bits 1:0 data rate (2 = 12 kHz) */
#define R_SYSCTRL3	0x45	/* ..0x48: sine/cosine table */
#define R_SYSCTRL7	0x49	/* bits 2:0 D2S gain */
#define R_PWMCFG1	0x4c	/* bit 7 protection */
#define R_PWMCFG3	0x4e	/* bit 7 protection */
#define R_DETCFG1	0x51	/* bit 3 protection mode invalid */
#define R_DETCFG2	0x52	/* bit 0 offset calibration go */
#define R_TRIMCFG1	0x58	/* bit 6 trim source: register */
#define R_EFRD9		0x64
#define R_ANACFG8	0x77

/* miami DT (aw8622x_vib_*) */
#define DT_DRV1_LVL	0x7f
#define DT_DRV2_LVL	0x36
#define DT_BRK_TIME	0x0c
#define DT_TSET		0x6
#define DT_BEMF_SET	0x2
#define DT_DRV_WIDTH	0x48
#define DT_BRK_GAIN	0x0a
#define DT_D2S_GAIN	0x7
static const uint8_t dt_sine[4] = { 0x05, 0xb2, 0xff, 0xef };

static unsigned addr;		/* where the chip answered; 0 = not found */
static int ready;

static int rd(uint8_t reg, uint8_t *v) { return qi2c_read(addr, reg, v, 1); }
static int wr(uint8_t reg, uint8_t v) { return qi2c_write(addr, reg, &v, 1); }
static int upd(uint8_t reg, uint8_t clear, uint8_t set)
{
	uint8_t v;
	if (rd(reg, &v))
		return -1;
	return wr(reg, (uint8_t)((v & ~clear) | set));
}

/* TLMM: CFG at +0 (bits 5:2 function, 8:6 drive, 9 output enable, 1:0 pull), IO at +4 (bit 0 in, bit 1 out) */
static void gpio_out(unsigned n, int high)
{
	uint64_t pa = TLMM + 0x1000ull * n;
	wr32(pa + 4, high ? 2u : 0u);
	uint32_t v = (1u << 9);				/* gpio function, 2 mA, no pull, output */
	if (rd32(pa) & (1u << 11))
		v |= 1u << 12;				/* eGPIO: claim it for the apps processor */
	wr32(pa, v);
	wr32(pa + 4, high ? 2u : 0u);
}

static const char *chip_name(uint8_t id, uint8_t ef)
{
	switch (id) {
	case 0x24: return "AW8624";
	case 0x01: return "AW86214";
	case 0x00: return (ef & 0x41) == 0x00 ? "AW86224/AW86225" : (ef & 0x41) == 0x01 ? "AW86223" : "AW8622x (unknown ef id)";
	default: return "unknown";
	}
}

static int wait_standby(void)
{
	for (int i = 0; i < 40; i++) {
		uint8_t s;
		if (!rd(R_GLBRD5, &s) && (s & 0x0f) == 0)
			return 0;
		usleep(2000);
	}
	/* force it, as Moto's driver does */
	upd(R_SYSCTRL2, 0x40, 0x40);
	upd(R_SYSCTRL2, 0x40, 0x00);
	return -1;
}

int haptic_init(int verbose)
{
	ready = 0;
	addr = 0;
	if (qi2c_init())
		return -1;
	uint64_t rp = TLMM + 0x1000ull * GPIO_RESET, ip = TLMM + 0x1000ull * GPIO_IRQ;
	if (verbose)
		printf("haptic: before: gpio%u (reset) cfg %#x io %#x, gpio%u (irq) cfg %#x io %#x\n", GPIO_RESET,
		       rd32(rp), rd32(rp + 4), GPIO_IRQ, rd32(ip), rd32(ip + 4));
	/* hardware reset: low 2 ms, high, 4 ms to wake (haptic_nv_hw_reset) */
	gpio_out(GPIO_RESET, 0);
	usleep(2000);
	gpio_out(GPIO_RESET, 1);
	usleep(4000);
	if (verbose)
		printf("haptic: after reset: gpio%u cfg %#x io %#x\n", GPIO_RESET, rd32(rp), rd32(rp + 4));

	static const unsigned try[] = { 0x5a, 0x58 };
	uint8_t id = 0xff;
	qi2c_quiet = 1;
	for (unsigned i = 0; i < 2 && !addr; i++) {
		addr = try[i];
		if (rd(R_ID, &id))
			addr = 0;
		if (verbose)
			printf("haptic: i2c 0x%02x %s", try[i], addr ? "answers" : "no answer\n");
		if (verbose && addr)
			printf(" (chip id %#04x)\n", id);
	}
	qi2c_quiet = 0;
	if (!addr) {
		if (verbose)
			printf("haptic: no chip found\n");
		return -1;
	}
	uint8_t ef = 0xff;
	rd(R_EFRD9, &ef);
	if (verbose) {
		printf("haptic: %s (id %#04x, efrd9 %#04x) at 0x%02x\n", chip_name(id, ef), id, ef, addr);
		printf("haptic: regs 0x00-0x0f:");
		for (uint8_t r = 0; r < 0x10; r++) {
			uint8_t v;
			if (rd(r, &v))
				printf(" --");
			else
				printf(" %02x", v);
		}
		printf("\n");
	}
	if (id != 0x00 || !((ef & 0x41) == 0x00 || (ef & 0x41) == 0x01)) {
		if (verbose)
			printf("haptic: not an AW8622x - not driven (yet)\n");
		return -1;
	}

	/* soft reset (haptic_nv_haptic_softreset), then aw8622x_haptic_init with miami's DT values */
	wr(R_ID, 0xaa);
	usleep(2000);
	wr(R_PLAYCFG4, 0x02);				/* stop */
	wait_standby();
	upd(R_SYSCTRL2, 0x03, 0x02);			/* 12 kHz */
	qi2c_write(addr, R_SYSCTRL3, dt_sine, 4);
	upd(R_ANACFG8, 0x40, 0xc0);
	upd(R_SYSCTRL7, 0x07, DT_D2S_GAIN);
	upd(R_CONTCFG13, 0xff, (DT_TSET << 4) | DT_BEMF_SET);
	wr(R_CONTCFG10, DT_BRK_TIME);
	wr(R_CONTCFG3, DT_DRV_WIDTH);
	upd(R_CONTCFG5, 0x0f, DT_BRK_GAIN);
	/* motor protection off (swicth_motor_protect_config(0, 0)) */
	upd(R_DETCFG1, 0x08, 0x08);
	upd(R_PWMCFG1, 0x80, 0x00);
	upd(R_PWMCFG3, 0x80, 0x00);
	/* offset calibration */
	upd(R_SYSCTRL1, 0x08, 0x08);
	upd(R_DETCFG2, 0x01, 0x01);
	int n = 0;
	for (uint8_t v = 1; n < 200 && !rd(R_DETCFG2, &v) && (v & 1); n++)
		usleep(500);
	upd(R_SYSCTRL1, 0x08, 0x00);
	if (verbose && n >= 200)
		printf("haptic: offset calibration did not finish\n");
	upd(R_PLAYCFG3, 0x04, 0x00);			/* auto brake off */
	upd(R_SYSCTRL1, 0x80, 0x80);			/* battery voltage compensation by the chip */
	upd(R_TRIMCFG1, 0x40, 0x40);
	ready = 1;
	if (verbose)
		printf("haptic: set up for CONT mode (drive %#x/%#x, f0 tracking)\n", DT_DRV1_LVL, DT_DRV2_LVL);
	return 0;
}

/*
 * Strength: CONT mode kicks the motor with drive level 1 (DRV1, for drv1_time half-periods), then holds it at drive
 * level 2 (DRV2, for drv2_time: 0xff = until stopped). Both are scaled from the DT's values by level/255, with a
 * floor (HAP_FLOOR of 127) below which the chip's f0 tracking loses the motor and nothing is felt anyway.
 */
#define HAP_FLOOR	12
static unsigned scale(unsigned dt, unsigned level)
{
	unsigned v = dt * (level > 255 ? 255 : level) / 255;
	return v < HAP_FLOOR ? HAP_FLOOR : v > 0x7f ? 0x7f : v;
}

int haptic_level(unsigned level)
{
	if (!ready)
		return -1;
	wr(R_CONTCFG6, (uint8_t)(0x80 | scale(DT_DRV1_LVL, level)));	/* f0 tracking + drive level 1 */
	return wr(R_CONTCFG7, (uint8_t)scale(DT_DRV2_LVL, level));
}

int haptic_on(unsigned level)
{
	if (!ready)
		return -1;
	upd(R_PLAYCFG3, 0x03, 0x02);			/* CONT */
	haptic_level(level);
	wr(R_CONTCFG9, 0xff);
	return wr(R_PLAYCFG4, 0x01);			/* GO */
}

int haptic_off(void)
{
	if (!ready)
		return -1;
	wr(R_PLAYCFG4, 0x02);
	return wait_standby();
}

int haptic_test(unsigned ms, unsigned level)
{
	if (haptic_init(1))
		return 1;
	if (!ms)
		return 0;
	uint8_t s = 0, st = 0, er = 0;
	printf("haptic: vibrating for %u ms at strength %u/255\n", ms, level);
	haptic_on(level);
	usleep(5000);
	rd(R_GLBRD5, &s);
	printf("haptic: state %u (6 = CONT go)\n", s & 0x0f);
	usleep(ms > 5 ? (ms - 5) * 1000 : 0);
	int r = haptic_off();
	rd(R_SYSST, &st);
	rd(R_SYSER, &er);
	printf("haptic: stopped%s; sysst %#04x syser %#04x%s%s%s\n", r ? " (forced to standby)" : "", st, er,
	       st & 0x20 ? " UNDERVOLTAGE" : "", st & 0x04 ? " OVERCURRENT" : "", st & 0x02 ? " OVERTEMP" : "");
	return 0;
}
