/*
 * adspd: bring up miami's audio DSP (ADSP, LPASS Hexagon) from userland, like wland does the modem, and reach its
 * APR audio services. Step 2 of the audio plan in NOTES.md (branch audio): nothing plays yet.
 *
 *   adspd boot          SMP2P out item, TrustZone PAS boot of the ADSP (firmware /var/local/fw/adsp/adsp.mdt + .bNN),
 *                       wait for its SMP2P "ready"
 *   adspd up [SECS]     boot, then GLINK on the ADSP edge (IPCRTR: QRTR + pd-mapper from the .jsn files there), then
 *                       the APR channel "apr_audio_svc": ADSP core state until ready, its service versions; keeps the
 *                       links serviced for SECS seconds (default 30) and prints what the ADSP sends
 *   adspd smp2p         the ADSP's SMP2P state (in: 443, out: 429)
 *   adspd amp           READ-ONLY: the audio I2C bus (QUP1 SE4, qi2c.c) - who answers, and the AW882xx smart amps'
 *                       registers 0x00-0x0f at 0x34 (speaker) / 0x35 (receiver), 16-bit big-endian
 *   adspd i2c ADDR REG [N]   READ-ONLY: N (default 1) bytes from a register of a device on that bus
 *   adspd haptic [MS] [LEVEL]  step 5: the vibration motor (haptic.c): reset (gpio102), chip id at 0x5a/0x58, setup,
 *                       then MS (default 300, 0 = none, at most 3000) of vibration at strength LEVEL (1-255, default 255). Don't run it while sound plays (the boot
 *                       job's serve uses the same I2C bus)
 *   adspd tone [SECS] [afe]  step 3b: boot + APR as "up", then LPASS HW votes, LPI pins gpio10-13, SEC MI2S bit clock,
 *                       AFE port 0x1002 I2S config + start, AW88261 0x34 power-up (PLL check) and unmute, then (unless
 *                       "afe") apps SMMU identity for stream 0xa1/0xf, ASM shared memory + PCM stream, ADM COPP +
 *                       route, run, SECS (default 3) seconds of 440 Hz at -6 dBFS; then everything is stopped again.
 *                       TONE_BITS=16|32 (I2S slot width, default 16), TONE_ATT=amp attenuation in dB (default 12)
 *
 * miami DT (NOTES.md "AUDIO"): qcom,lpass@a400000 pas-id 1, firmware "adsp", memory adsp@86700000 32 MB; SMEM
 * host / GLINK remote pid 2 ("lpass" edge), IPCC client 3 (signal 0 GLINK, 2 SMP2P); qcom,smem = <443 429>.
 * APR (Linux drivers/soc/qcom/apr.c, sound/soc/qcom/qdsp6/q6core.c): 20-byte header, domains apps 5 / adsp 4,
 * ADSP core service 3. Built with ../wifi/{smem,pmem,glink,link,qmi,pdmapper}.c and GLINK_HOST=2 GLINK_IPCC=3
 * PDMAPPER_JSN_DIR="/var/local/fw/adsp" (.github/workflows/wifi.yml).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <math.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/un.h>
#include "miami.h"
#include "pmem.h"
#include "smem.h"
#include "link.h"
#include "pdmapper.h"
#include "qi2c.h"
#include "haptic.h"
#include "qmi.h"

#define ADSP_HOST	2
#define ADSP_IPCC	3		/* IPCC client LPASS */
#define ADSP_PAS	1
#define ADSP_PA		0x86700000ull	/* DT adsp@86700000 */
#define ADSP_SIZE	0x02000000ull
#define FW_DIR		"/var/local/fw/adsp"
#define SMP2P_OUT	429
#define SMP2P_IN	443
#define SCM_PIL(cmd)	(0x42000000ull | (2u << 8) | (cmd))

static void kick(unsigned signal)
{
	ipcc_send(ADSP_IPCC, signal);
}

/* ---------------------------------------------------------------- SMP2P (as wland.c, ADSP items) */

static void wr_name(uint64_t pa, const char *name)
{
	char n[16] = { 0 };
	strncpy(n, name, sizeof(n));
	for (int i = 0; i < 16; i += 4) {
		uint32_t w;
		memcpy(&w, n + i, 4);
		wr32(pa + i, w);
	}
}

static uint64_t smp2p_out_pa;

static int smp2p_create(void)
{
	uint64_t pa;
	if (smem_alloc(ADSP_HOST, SMP2P_OUT, 20 + 16 * 20, &pa)) {
		fprintf(stderr, "smp2p: cannot allocate item %u\n", SMP2P_OUT);
		return -1;
	}
	if (rd32(pa) != 0x504d5324) {
		wr32(pa + 8, 0 | ((uint32_t)ADSP_HOST << 16));	/* local pid 0, remote pid 2 */
		wr32(pa + 12, 16 | (1u << 16));		/* total 16 entries, 1 valid */
		wr32(pa + 16, 0);
		wr_name(pa + 20, "master-kernel");
		wr32(pa + 36, 0);
		wr32(pa + 0, 0x504d5324);		/* "$SMP" */
		__asm__ volatile("dsb sy" ::: "memory");
		wr32(pa + 4, 1 | (1u << 8));		/* version 1 last, features: SSR ack */
	}
	smp2p_out_pa = pa;
	kick(IPCC_SIG_SMP2P);
	return 0;
}

static int smp2p_in_entry(const char *name, uint64_t *va)
{
	uint64_t pa;
	uint32_t sz;
	if (smem_get(ADSP_HOST, SMP2P_IN, &pa, &sz))
		return -1;
	uint32_t n = rd32(pa + 12) >> 16;
	for (uint32_t i = 0; i < n && i < 16; i++) {
		uint64_t e = pa + 20 + 20ull * i;
		char nm[17];
		for (int k = 0; k < 16; k++)
			nm[k] = (char)(rd32(e + (k & ~3)) >> (8 * (k & 3)));
		nm[16] = 0;
		if (!strcmp(nm, name)) {
			*va = e + 16;
			return 0;
		}
	}
	return -1;
}

static int smp2p_in_value(const char *name, uint32_t *v)
{
	uint64_t va;
	if (smp2p_in_entry(name, &va))
		return -1;
	*v = rd32(va);
	return 0;
}

static uint32_t adsp_state = 0xffffffff;

static void smp2p_service(void)
{
	uint64_t ip;
	uint32_t sz, v;
	if (!smp2p_out_pa && smem_get(ADSP_HOST, SMP2P_OUT, &smp2p_out_pa, &sz))
		return;
	if (smem_get(ADSP_HOST, SMP2P_IN, &ip, &sz) == 0) {
		uint32_t want = (rd32(ip + 16) & 1) ? 2 : 0;
		if ((rd32(smp2p_out_pa + 16) & 2) != want) {
			wr32(smp2p_out_pa + 16, (rd32(smp2p_out_pa + 16) & ~2u) | want);
			kick(IPCC_SIG_SMP2P);
			printf("smp2p: restart %s\n", want ? "acked" : "ack cleared");
		}
	}
	if (smp2p_in_value("slave-kernel", &v) == 0 && v != adsp_state) {
		printf("[%6llu] smp2p: adsp state %x%s%s%s%s\n", (unsigned long long)link_ms(), v, v & 1 ? " ERR-FATAL" : "",
		       v & 2 ? " ready" : "", v & 4 ? " handover" : "", v & 8 ? " stop-ack" : "");
		adsp_state = v;
	}
}

static void smp2p_show(void)
{
	uint64_t pa;
	uint32_t sz;
	for (int k = 0; k < 2; k++) {
		unsigned item = k ? SMP2P_OUT : SMP2P_IN;
		if (smem_get(ADSP_HOST, item, &pa, &sz)) {
			printf("smp2p %s (item %u): none\n", k ? "out" : "in", item);
			continue;
		}
		uint32_t n = rd32(pa + 12) >> 16;
		printf("smp2p %s (item %u at %llx): magic %08x pids %08x entries %u flags %x\n", k ? "out" : "in", item,
		       (unsigned long long)pa, rd32(pa), rd32(pa + 8), n, rd32(pa + 16));
		for (uint32_t i = 0; i < n && i < 16; i++) {
			uint64_t e = pa + 20 + 20ull * i;
			char nm[17];
			for (int c = 0; c < 16; c++)
				nm[c] = (char)(rd32(e + (c & ~3)) >> (8 * (c & 3)));
			nm[16] = 0;
			printf("  %-16s %08x\n", nm, rd32(e + 16));
		}
	}
}

/* ---------------------------------------------------------------- PAS boot (as wland.c boot_modem) */

static int64_t scm(uint32_t cmd, uint64_t arginfo, uint64_t a, uint64_t b, uint64_t c, uint64_t *r1)
{
	uint64_t x[8] = { SCM_PIL(cmd), arginfo, a, b, c, 0, 0, 0 };
	pm_smc(x);
	if (r1)
		*r1 = x[1];
	return (int64_t)x[0];
}

static uint8_t *slurp(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	*len = (size_t)ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *b = malloc(*len + 1);
	if (b && fread(b, 1, *len, f) != *len) {
		free(b);
		b = NULL;
	}
	fclose(f);
	return b;
}

struct phdr { uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align; };

static int boot_adsp(void)
{
	uint32_t v;
	if (smp2p_in_value("slave-kernel", &v) == 0 && (v & 2) && !(v & 1)) {
		printf("boot: the ADSP already says ready (state %x): not booting it again\n", v);
		return 0;
	}
	if (smp2p_create())
		return -1;
	size_t mlen;
	uint8_t *mdt = slurp(FW_DIR "/adsp.mdt", &mlen);
	if (!mdt) {
		fprintf(stderr, "boot: no %s/adsp.mdt\n", FW_DIR);
		return -1;
	}
	uint32_t phoff, phnum = 0;
	memcpy(&phoff, mdt + 0x1c, 4);
	memcpy(&phnum, mdt + 0x2c, 2);
	struct phdr *ph = (struct phdr *)(mdt + phoff);
	int hash = -1;
	for (uint32_t i = 0; i < phnum; i++)
		if (((ph[i].flags >> 24) & 7) == 2)
			hash = (int)i;
	if (hash < 0) {
		fprintf(stderr, "boot: no hash segment\n");
		return -1;
	}
	size_t ehsz = phoff + 32ull * phnum, meta_len = ehsz + ph[hash].filesz;
	uint8_t *meta = malloc(meta_len);
	memcpy(meta, mdt, ehsz);
	if (ph[hash].offset + ph[hash].filesz <= mlen) {
		memcpy(meta + ehsz, mdt + ph[hash].offset, ph[hash].filesz);
	} else {
		char path[128];
		size_t hl;
		snprintf(path, sizeof(path), FW_DIR "/adsp.b%02d", hash);
		uint8_t *h = slurp(path, &hl);
		if (!h || hl < ph[hash].filesz) {
			fprintf(stderr, "boot: hash segment %s missing\n", path);
			return -1;
		}
		memcpy(meta + ehsz, h, ph[hash].filesz);
		free(h);
	}
	/*
	 * Linux qcom_mdt_load: the ADSP image is linked at 0x53400000 (seen 2026-11-30: "segment 2 at 53400000") and
	 * marked relocatable (p_flags bit 27): every loadable segment goes to region + (p_paddr - lowest p_paddr), and
	 * the memory set up for TrustZone is region + (highest end - lowest p_paddr). Not relocatable: as linked.
	 */
	uint64_t min_addr = ~0ull, max_addr = 0;
	int relocate = 0;
	for (uint32_t i = 0; i < phnum; i++) {
		if (ph[i].type != 1 || (int)i == hash || !ph[i].memsz)
			continue;
		if (ph[i].flags & (1u << 27))
			relocate = 1;
		if (ph[i].paddr < min_addr)
			min_addr = ph[i].paddr;
		if ((uint64_t)ph[i].paddr + ph[i].memsz > max_addr)
			max_addr = (uint64_t)ph[i].paddr + ph[i].memsz;
	}
	uint64_t span = max_addr - min_addr, reloc = relocate ? min_addr : ADSP_PA;
	printf("boot: segments %llx..%llx (%llu KB), %s\n", (unsigned long long)min_addr, (unsigned long long)max_addr,
	       (unsigned long long)(span >> 10), relocate ? "relocatable: loaded at 0x86700000" : "not relocatable: as linked");
	if (relocate && span > ADSP_SIZE) {
		fprintf(stderr, "boot: image larger than the region\n");
		return -1;
	}
	uint64_t meta_pa = pm_alloc(meta_len, 0x1000);
	if (!meta_pa)
		return -1;
	pm_wr(meta_pa, meta, meta_len);
	uint64_t r1 = 0;
	int64_t rc = scm(1, 2 | (2u << 6), ADSP_PAS, meta_pa, 0, &r1);
	printf("boot: init image (%zu bytes metadata at %llx) -> %lld/%llx\n", meta_len, (unsigned long long)meta_pa,
	       (long long)rc, (unsigned long long)r1);
	if (rc || r1) {
		/* a run that stopped after init image (as the first try did) leaves the PAS state half set up */
		int64_t s = scm(6, 1, ADSP_PAS, 0, 0, &r1);
		printf("boot: shutdown (to clear an earlier try) -> %lld/%llx; init image again\n", (long long)s,
		       (unsigned long long)r1);
		rc = scm(1, 2 | (2u << 6), ADSP_PAS, meta_pa, 0, &r1);
		printf("boot: init image -> %lld/%llx\n", (long long)rc, (unsigned long long)r1);
		if (rc || r1)
			return -1;
	}
	uint64_t setup = relocate ? span : ADSP_SIZE;
	rc = scm(2, 3, ADSP_PAS, ADSP_PA, setup, &r1);
	printf("boot: mem setup %llx+%llx -> %lld/%llx\n", ADSP_PA, (unsigned long long)setup, (long long)rc,
	       (unsigned long long)r1);
	if (rc || r1)
		return -1;
	uint64_t total = 0;
	static uint8_t zeros[0x10000];
	for (uint32_t i = 0; i < phnum; i++) {
		if (ph[i].type != 1 || (int)i == hash || !ph[i].memsz)
			continue;
		uint64_t pa = ADSP_PA + (ph[i].paddr - reloc);
		if (pa < ADSP_PA || pa + ph[i].memsz > ADSP_PA + ADSP_SIZE) {
			fprintf(stderr, "boot: segment %u at %llx outside the region\n", i, (unsigned long long)pa);
			return -1;
		}
		if (ph[i].filesz) {
			char path[128];
			size_t sl;
			snprintf(path, sizeof(path), FW_DIR "/adsp.b%02u", i);
			uint8_t *seg = slurp(path, &sl);
			if (!seg || sl < ph[i].filesz) {
				fprintf(stderr, "boot: %s missing or short\n", path);
				return -1;
			}
			pm_wr(pa, seg, (ph[i].filesz + 3) & ~3u);
			free(seg);
			total += ph[i].filesz;
		}
		for (uint64_t o = (ph[i].filesz + 3) & ~3ull; o < ph[i].memsz; o += sizeof(zeros)) {
			uint64_t n = ph[i].memsz - o < sizeof(zeros) ? ph[i].memsz - o : sizeof(zeros);
			pm_wr(pa + o, zeros, (n + 3) & ~3ull);
		}
	}
	printf("boot: %llu bytes of segments loaded\n", (unsigned long long)total);
	uint64_t ve;
	if (smp2p_in_entry("slave-kernel", &ve) == 0)
		wr32(ve, 0);
	adsp_state = 0xffffffff;
	rc = scm(5, 1, ADSP_PAS, 0, 0, &r1);
	printf("boot: auth and reset -> %lld/%llx\n", (long long)rc, (unsigned long long)r1);
	if (rc || r1)
		return -1;
	for (int t = 0; t < 300; t++) {
		smp2p_service();
		if (smp2p_in_value("slave-kernel", &v) == 0 && (v & 2) && !(v & 1)) {
			printf("boot: adsp ready after %d00 ms\n", t);
			return 0;
		}
		usleep(100000);
	}
	printf("boot: no ready from the ADSP in 30 s\n");
	smp2p_show();
	return -1;
}

/* ---------------------------------------------------------------- QRTR (pd-mapper) */

static int pdmapper_up;

/*
 * Service registry notifier (QMI service 0x42, Linux drivers/soc/qcom/pdr_interface.c): whether a protection domain
 * of the ADSP is up. Upstream Linux's APR registers as a listener for "avs/audio"'s domain msm/adsp/audio_pd and only
 * talks to AFE/ASM/ADM once that says UP. We register too, print the state and ack every state change.
 */
#define SERVREG_NOTIFIER	0x42
#define SERVREG_PORT		0x20		/* our QRTR port as its client */
#define SERVREG_REGISTER_LISTENER	0x20
#define SERVREG_STATE_UPDATED		0x22
#define SERVREG_SET_ACK			0x23
static uint32_t sr_node = 0xffffffff, sr_port;
static volatile uint32_t sr_answers, sr_state = 0xffffffff;
static uint16_t sr_txn = 1;

static const char *sr_name(uint32_t st)
{
	return st == 0x1fffffff ? "UP" : st == 0x0fffffff ? "DOWN" : st == 0x2fffffff ? "EARLY_DOWN" :
	       st == 0x7fffffff ? "UNINIT" : "?";
}

static void servreg_send(uint16_t id, const char *path, int with_txn, uint16_t txn)
{
	struct qmi_buf q;
	qmi_start(&q, QMI_REQUEST, sr_txn++, id);
	if (id == SERVREG_REGISTER_LISTENER) {
		qmi_tlv_u8(&q, 0x01, 1);				/* enable */
		qmi_tlv(&q, 0x02, path, (uint16_t)strlen(path));	/* service_path (QMI string: no length byte) */
	} else {
		qmi_tlv(&q, 0x01, path, (uint16_t)strlen(path));
		if (with_txn)
			qmi_tlv(&q, 0x02, &txn, 2);
	}
	qrtr_send(QRTR_TYPE_DATA, SERVREG_PORT, sr_node, sr_port, q.b, (uint32_t)qmi_finish(&q));
}

static void servreg_handle(const uint8_t *d, uint32_t n)
{
	struct qmi_msg m;
	if (qmi_parse(d, n, &m))
		return;
	if (m.type == QMI_RESPONSE && m.id == SERVREG_REGISTER_LISTENER) {
		uint16_t l;
		const uint8_t *r = qmi_get(&m, 0x02, &l);
		uint32_t st = 0xffffffff;
		qmi_get_u32(&m, 0x10, &st);
		printf("[%6llu] servreg: listener registered: result %u error %u, current state %#x %s\n",
		       (unsigned long long)link_ms(), r && l >= 4 ? r[0] | r[1] << 8 : 0xffff,
		       r && l >= 4 ? r[2] | r[3] << 8 : 0xffff, st, sr_name(st));
		sr_state = st;
		sr_answers++;
	} else if (m.type == QMI_INDICATION && m.id == SERVREG_STATE_UPDATED) {
		uint32_t st = 0xffffffff;
		uint16_t l, txn = 0;
		qmi_get_u32(&m, 0x01, &st);
		const uint8_t *path = qmi_get(&m, 0x02, &l);
		const uint8_t *t = qmi_get(&m, 0x03, &(uint16_t){ 0 });
		char pth[65] = { 0 };
		if (path)
			memcpy(pth, path, l < 64 ? l : 64);
		if (t)
			memcpy(&txn, t, 2);
		printf("[%6llu] servreg: %s is now %#x %s (transaction %u) - acking\n", (unsigned long long)link_ms(), pth,
		       st, sr_name(st), txn);
		sr_state = st;
		servreg_send(SERVREG_SET_ACK, pth, 1, txn);
	} else {
		printf("[%6llu] servreg: < type %u id %#x\n", (unsigned long long)link_ms(), m.type, m.id);
		qmi_dump(&m);
	}
}

static void qrtr_cb(const struct qrtr_hdr *h, const uint8_t *d, uint32_t n)
{
	uint32_t w[5] = { 0 };
	memcpy(w, d, n < sizeof(w) ? n : sizeof(w));
	if (h->type == QRTR_TYPE_DATA) {
		if (h->confirm_rx)
			qrtr_resume_tx(h);
		if (h->dst_port == PDMAPPER_PORT) {
			pdmapper_handle(h, d, n);
			return;
		}
		if (h->dst_port == SERVREG_PORT) {
			servreg_handle(d, n);
			return;
		}
		printf("qrtr: < DATA %u:%x -> %u:%x, %u bytes\n", h->src_node, h->src_port, h->dst_node, h->dst_port, n);
		return;
	}
	printf("[%6llu] qrtr: < ctrl type %u (cmd %u) from %u:%x: %x %x %x %x\n", (unsigned long long)link_ms(), h->type,
	       w[0], h->src_node, h->src_port, w[1], w[2], w[3], w[4]);
	if (w[0] == QRTR_TYPE_HELLO) {
		uint32_t hello[5] = { QRTR_TYPE_HELLO };
		qrtr_remote_node = h->src_node;		/* the ADSP's node: our NEW_SERVER goes there */
		qrtr_send(QRTR_TYPE_HELLO, QRTR_PORT_CTRL, h->src_node, QRTR_PORT_CTRL, hello, sizeof(hello));
		if (!pdmapper_up && pdmapper_init() == 0)
			pdmapper_up = 1;
	} else if (w[0] == QRTR_TYPE_NEW_SERVER) {
		printf("qrtr:   server service %#x instance %#x at %u:%x\n", w[1], w[2], w[3], w[4]);
		if (w[1] == SERVREG_NOTIFIER) {
			sr_node = w[3];
			sr_port = w[4];
		}
	}
}

/* ---------------------------------------------------------------- APR */

#define APR_DOMAIN_ADSP		4
#define APR_DOMAIN_APPS		5
#define APR_SVC_ADSP_CORE	3
/*
 * msg type 2 (SEQ_CMD) << 8 | header 5 words << 4 | version 0 = 0x250 (Linux apr.h APR_SEQ_CMD_HDR_FIELD; types:
 * 0 event, 1 CMD_RSP, 2 SEQ_CMD, 3 NSEQ_CMD). Runs 1-11 sent 0x150 = type 1, a *response*: the core service and the
 * AFE HW vote answered anyway, AFE/ASM/ADM dropped every one of them (run 11: AVS state 5 = up, still silent).
 */
#define APR_HDR_FIELD_SEQ	0x0250
#define APR_BASIC_RSP_RESULT	0x000110E8u
#define AVCS_GET_VERSIONS	0x00012905u
#define AVCS_GET_VERSIONS_RSP	0x00012906u
#define AVCS_CMD_ADSP_EVENT_GET_STATE		0x0001290Cu
#define AVCS_CMD_RSP_ADSP_EVENT_GET_STATE	0x0001290Du

struct apr_hdr {
	uint16_t hdr_field, pkt_size;
	uint8_t src_svc, src_domain;
	uint16_t src_port;
	uint8_t dest_svc, dest_domain;
	uint16_t dest_port;
	uint32_t token, opcode;
} __attribute__((packed));

static volatile int core_state = -1, got_versions;
static uint32_t next_token = 1;

/* what the last answers said, for apr_cmd() (tone) */
#define ASM_DATA_EVENT_WRITE_DONE_V2	0x00010D99u
static volatile uint32_t res_seq, res_op, res_status;		/* APR_BASIC_RSP_RESULT */
static volatile uint32_t rsp_seq, rsp_op, rsp_w[8];		/* any other answer */
static volatile uint32_t wdone, wdone_bad;			/* ASM write-done events */

static const char *adsp_err(uint32_t s)
{
	static const char *n[] = { "EOK", "EFAILED", "EBADPARAM", "EUNSUPPORTED", "EVERSION", "EUNEXPECTED", "EPANIC",
				   "ENORESOURCE", "EHANDLE", "EALREADY", "ENOTREADY", "EPENDING", "EBUSY", "EABORTED",
				   "EPREEMPTED", "ECONTINUE", "EIMMEDIATE", "ENOTIMPL", "ENEEDMORE", "ENOMEMORY",
				   "ENOTEXIST" };
	return s < sizeof(n) / sizeof(n[0]) ? n[s] : "?";
}

static void apr_rx(const uint8_t *d, uint32_t n)
{
	struct apr_hdr h;
	if (n < sizeof(h)) {
		printf("apr: < short packet (%u bytes)\n", n);
		return;
	}
	memcpy(&h, d, sizeof(h));
	/*
	 * The header length is in hdr_field (bits 7:4, words): the ADSP answers with 32-byte headers (run 3,
	 * 2026-11-30: 3 extra words - a sequence word 0x04NNNN02 and a 19.2 MHz timestamp - before the payload).
	 */
	uint32_t hlen = ((h.hdr_field >> 4) & 0xf) * 4u;
	if (hlen < sizeof(h) || hlen > n)
		hlen = sizeof(h);
	const uint32_t *p = (const uint32_t *)(d + hlen);
	uint32_t np = (n - hlen) / 4;
	if (h.opcode == ASM_DATA_EVENT_WRITE_DONE_V2) {
		/* { buffer address lsw, msw, status }: only the first few and the failures are printed */
		/* { buffer address lsw, msw, mem map handle, status } (run 12: word 2 is the map handle, not the status) */
		uint32_t st = np >= 4 ? p[3] : 0;
		wdone++;
		if (st)
			wdone_bad++;
		if (wdone <= 3 || st)
			printf("[%6llu] apr: < ASM write done #%u: buffer %08x, status %#x %s\n",
			       (unsigned long long)link_ms(), wdone, np >= 1 ? p[0] : 0, st, adsp_err(st));
		return;
	}
	printf("[%6llu] apr: < hdr %#x (%u bytes) svc %u dom %u port %u -> svc %u port %u, token %u, opcode %#x, %u payload words:",
	       (unsigned long long)link_ms(), h.hdr_field, hlen, h.src_svc, h.src_domain, h.src_port, h.dest_svc,
	       h.dest_port, h.token, h.opcode, np);
	for (uint32_t i = 0; i < np && i < 8; i++)
		printf(" %08x", p[i]);
	printf("\n");
	if (h.opcode == APR_BASIC_RSP_RESULT) {
		if (np < 2)
			return;
		printf("apr:   result for opcode %#x: status %#x %s\n", p[0], p[1], adsp_err(p[1]));
		if (p[0] == AVCS_CMD_ADSP_EVENT_GET_STATE)
			core_state = -2;	/* answered, but not with a state */
		res_op = p[0];
		res_status = p[1];
		res_seq++;
		return;
	}
	rsp_op = h.opcode;
	for (uint32_t i = 0; i < 8; i++)
		rsp_w[i] = i < np ? p[i] : 0;
	rsp_seq++;
	if (h.opcode == AVCS_CMD_RSP_ADSP_EVENT_GET_STATE && np >= 1) {
		core_state = (int)p[0];
	} else if (h.opcode == AVCS_GET_VERSIONS_RSP && np >= 2) {
		/* build id, number of services, then { service id, version } */
		printf("apr:   ADSP build %#x, %u services:", p[0], p[1]);
		for (uint32_t i = 0; i < p[1] && 2 + 2 * i + 1 < np; i++)
			printf(" %#x:v%#x", p[2 + 2 * i], p[3 + 2 * i]);
		printf("\n");
		got_versions = 1;
	}
}

static int apr_dport = -1;	/* when >= 0: dest_port differs from src_port (ADM close: dest = the COPP id) */

static int apr_send_p(uint8_t svc, uint16_t port, uint32_t token, uint32_t opcode, const void *payload, uint32_t len,
		      int quiet)
{
	uint8_t b[512];
	struct apr_hdr h = {
		.hdr_field = APR_HDR_FIELD_SEQ, .pkt_size = (uint16_t)(sizeof(h) + len),
		.src_svc = svc, .src_domain = APR_DOMAIN_APPS, .src_port = port,
		.dest_svc = svc, .dest_domain = APR_DOMAIN_ADSP, .dest_port = apr_dport >= 0 ? (uint16_t)apr_dport : port,
		.token = token, .opcode = opcode,
	};
	if (sizeof(h) + len > sizeof(b))
		return -1;
	memcpy(b, &h, sizeof(h));
	if (len)
		memcpy(b + sizeof(h), payload, len);
	if (!quiet)
		printf("[%6llu] apr: > svc %u port %#x token %#x opcode %#x (%u bytes)\n", (unsigned long long)link_ms(), svc,
		       port, token, opcode, (unsigned)(sizeof(h) + len));
	return link_aux_send(b, (uint32_t)(sizeof(h) + len));
}

static int apr_send(uint8_t svc, uint32_t opcode, const void *payload, uint32_t len)
{
	return apr_send_p(svc, 0, next_token++, opcode, payload, len, 0);
}

static void service(unsigned ms)
{
	uint64_t end = link_ms() + ms;
	while (link_ms() < end) {
		link_poll(20);
		smp2p_service();
	}
}

/* boot, GLINK + QRTR, APR channel, ADSP core ready; 0 = ready */
static int bring_up(void)
{
	if (boot_adsp())
		return 1;
	if (link_up(qrtr_cb, 10000))
		return 1;
	service(2000);		/* HELLO, pd-mapper lookups */
	if (link_aux_open("apr_audio_svc", apr_rx, 10000)) {
		service(1000);
		return 1;
	}
	for (int i = 0; i < 40 && core_state != 1; i++) {
		apr_send(APR_SVC_ADSP_CORE, AVCS_CMD_ADSP_EVENT_GET_STATE, NULL, 0);
		service(500);
	}
	printf("apr: ADSP core state %d%s\n", core_state, core_state == 1 ? " (ready)" : "");
	return core_state == 1 ? 0 : 1;
}

static int up(unsigned secs)
{
	int r = bring_up();
	if (r && core_state == -1)
		return 1;
	apr_send(APR_SVC_ADSP_CORE, AVCS_GET_VERSIONS, NULL, 0);
	service(1000);
	printf("adspd: servicing for %u s\n", secs);
	service(secs * 1000u);
	return r;
}

/* ---------------------------------------------------------------- audio I2C bus (read only) */

static int amp_probe(void)
{
	if (qi2c_init())
		return 1;
	static const struct { unsigned addr; const char *what; } bus[] = {
		{ 0x08, "pm8008 (chip)" }, { 0x09, "pm8008 (regulators)" }, { 0x2c, "sx937x SAR?" },
		{ 0x34, "AW882xx speaker" }, { 0x35, "AW882xx receiver" }, { 0x42, "FSA4480" }, { 0x5a, "awinic haptic" },
	};
	qi2c_quiet = 1;
	for (unsigned i = 0; i < sizeof(bus) / sizeof(bus[0]); i++) {
		uint8_t b;
		int r = qi2c_read(bus[i].addr, 0x00, &b, 1);
		printf("i2c: 0x%02x %-22s %s", bus[i].addr, bus[i].what, r ? "no answer\n" : "answers");
		if (!r)
			printf(" (reg 0 = %#04x)\n", b);
	}
	qi2c_quiet = 0;
	for (unsigned a = 0x34; a <= 0x35; a++) {
		printf("aw882xx 0x%02x:", a);
		for (uint8_t r = 0; r < 0x10; r++) {
			uint8_t b[2];
			if (qi2c_read(a, r, b, 2)) {
				printf(" ----");
				continue;
			}
			printf(" %02x%02x", b[0], b[1]);
		}
		printf("   (regs 0x00-0x0f; 0x00 = chip id)\n");
	}
	return 0;
}

/* ---------------------------------------------------------------- step 3b: speaker test tone */

/*
 * The speaker path (NOTES.md "AUDIO"): ADSP AFE port 0x1002 (SECONDARY_MI2S_RX) -> LPI pins gpio10-13 -> AW88261 at
 * I2C 0x34. Command formats from Linux sound/soc/qcom/qdsp6/q6afe.c, q6asm.c, q6adm.c; amp from
 * sound/soc/codecs/aw88261.c. All APR commands use 20-byte headers (APR_HDR_FIELD_SEQ).
 */
#define APR_SVC_AFE		4
#define APR_SVC_ASM		7
#define APR_SVC_ADM		8

#define AFE_PORT_CMD_DEVICE_START	0x000100E5u
#define AFE_PORT_CMD_DEVICE_STOP	0x000100E6u
#define AFE_PORT_CMD_SET_PARAM_V2	0x000100EFu
#define AFE_PORT_CMD_SET_PARAM_V3	0x000100FAu	/* downstream apr_audio-v2.h: param header v3 (instance id) */
#define AFE_SVC_CMD_SET_PARAM_V2	0x000100FCu
#define AFE_SVC_CMD_SET_PARAM		0x000100F3u
#define AFE_CMD_HW_VOTE			0x000100F4u
#define AFE_CMD_RSP_HW_VOTE		0x000100F5u
#define AFE_CMD_HW_DEVOTE		0x000100F6u
#define AFE_MODULE_AUDIO_DEV_INTERFACE	0x0001020Cu
#define AFE_PARAM_ID_I2S_CONFIG		0x0001020Du
#define AFE_MODULE_CLOCK_SET		0x0001028Fu
#define AFE_PARAM_ID_CLOCK_SET		0x00010290u
#define AFE_CLK_SEC_MI2S_IBIT		0x102
#define AFE_PORT_SEC_MI2S_RX		0x1002
#define AFE_HW_MACRO_BLOCK		3
#define AFE_HW_DCODEC_BLOCK		4

#define ASM_CMD_SHARED_MEM_MAP_REGIONS		0x00010D92u
#define ASM_CMDRSP_SHARED_MEM_MAP_REGIONS	0x00010D93u
#define ASM_CMD_SHARED_MEM_UNMAP_REGIONS	0x00010D94u
#define ASM_STREAM_CMD_OPEN_WRITE_V3		0x00010DB3u
#define ASM_STREAM_CMD_CLOSE			0x00010BCDu
#define ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2	0x00010D98u
#define ASM_DATA_CMD_WRITE_V2			0x00010DABu
#define ASM_SESSION_CMD_RUN_V2			0x00010DAAu
#define ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2	0x00010DA5u
#define ASM_NULL_POPP_TOPOLOGY			0x00010C68u
#define ADM_CMD_DEVICE_OPEN_V5			0x00010326u
#define ADM_CMDRSP_DEVICE_OPEN_V5		0x00010329u
#define ADM_CMD_DEVICE_CLOSE_V5			0x00010327u
#define ADM_CMD_MATRIX_MAP_ROUTINGS_V5		0x00010325u
#define NULL_COPP_TOPOLOGY			0x00010312u

#define TONE_SESSION	1
#define TONE_PORT	((TONE_SESSION << 8) | 1)	/* ASM session 1, stream 1 (q6asm_add_hdr) */
#define TONE_RATE	48000
#define TONE_HZ		440
#define CHUNK_FRAMES	(TONE_RATE / 20)		/* 50 ms = exactly 22 periods of 440 Hz */
#define NBUF		8

/*
 * Audio buffers: the low pool (miami.h: RAM below 4 GB that XNU does not use); WLAN takes 0xa0400000 + 16 MB, this
 * is after it. The ADSP reads them through the apps SMMU (stream 0xa1/0xf, identity bank below).
 */
#define AUDIO_PA	(MIAMI_LOWPOOL_PA + 0x01800000ull)
#define AUDIO_MAP_SIZE	0x00020000u
#define SID_BITS	0x1u		/* upper address word: SID 0xa1 & mask 0xf (see smmu_identity call) */

/* LPASS LPI TLMM (DT lpi_pinctrl, like Linux sm6115-lpass-lpi): one 4K page per pin, CFG at +0 */
#define LPI_TLMM_PA	0x0a7c0000ull
#define LPI_CFG(func)	((3u << 6) | ((func) << 2))	/* drive 8 mA ((8/2 - 1) << 6), function, no pull */

/* AW88261 (aw88261.h) */
#define AW_SYSST	0x01
#define AW_SYSINT	0x02
#define AW_SYSCTRL	0x04
#define AW_SYSCTRL2	0x05
#define AW_I2SCTRL1	0x06
#define AW_PWDN		(1u << 0)
#define AW_AMPPD	(1u << 1)
#define AW_HMUTE	(1u << 8)
#define AW_ULS_HMUTE	(1u << 14)
#define AW_PLL_OK	0x0011			/* SYSST: CLKS (bit 4) | PLLS (bit 0) */

/* send, then wait for RSP (when not 0: its own answer opcode) or the basic result for OPCODE; ADSP status, -1 timeout */
static unsigned apr_timeout_ms = 2000;

static int apr_cmd(uint8_t svc, uint16_t port, uint32_t token, uint32_t opcode, const void *pl, uint32_t len,
		   uint32_t rsp)
{
	uint32_t r0 = res_seq, s0 = rsp_seq;
	if (apr_send_p(svc, port, token, opcode, pl, len, 0) < 0) {
		printf("apr: send of %#x failed\n", opcode);
		return -1;
	}
	uint64_t end = link_ms() + apr_timeout_ms;
	while (link_ms() < end) {
		link_poll(10);
		smp2p_service();
		if (rsp && rsp_seq != s0 && rsp_op == rsp)
			return 0;
		if (res_seq != r0 && res_op == opcode) {
			if (res_status || !rsp)
				return (int)res_status;
			r0 = res_seq;	/* "ok" first, the real answer still to come */
		}
	}
	printf("[%6llu] apr: no answer to %#x in %u ms\n", (unsigned long long)link_ms(), opcode, apr_timeout_ms);
	return -1;
}

static int afe_vote(uint32_t block, uint32_t *handle)
{
	struct { uint32_t block; char name[8]; } __attribute__((packed)) v = { block, "adspd" };
	apr_timeout_ms = 10000;		/* run 1 (2026-12-01): no answer at all in 2 s */
	int r = apr_cmd(APR_SVC_AFE, 0, block, AFE_CMD_HW_VOTE, &v, sizeof(v), AFE_CMD_RSP_HW_VOTE);
	apr_timeout_ms = 2000;
	*handle = r ? 0 : rsp_w[0];
	printf("audio: LPASS core HW vote, block %u: %s (handle %#x)\n", block, r ? "FAILED" : "ok", *handle);
	return r;
}

static void afe_devote(uint32_t block, uint32_t handle)
{
	uint32_t v[2] = { block, handle };
	apr_cmd(APR_SVC_AFE, 0, block, AFE_CMD_HW_DEVOTE, v, sizeof(v), 0);
}

/*
 * Two generations of AFE set-param: upstream Linux uses AFE_SVC_CMD_SET_PARAM / AFE_PORT_CMD_SET_PARAM_V2 with a
 * 12-byte param header; downstream (this phone's Android) uses AFE_SVC_CMD_SET_PARAM_V2 / AFE_PORT_CMD_SET_PARAM_V3
 * with the 16-byte v3 header { module, instance u16, reserved u16, param, size u32 } once the ADSP core is v2+
 * (core here: v0x40002). Run 2: the old SVC form got no answer. afe_new: 0 = old first, 1 = new only.
 */
static int afe_new;

static uint32_t param_hdr(uint8_t *b, int v3, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	if (v3) {
		uint32_t h[4] = { module, 0 /* instance 0 */, param, size };
		memcpy(b, h, 16);
		memcpy(b + 16, data, size);
		return 16u + size;
	}
	uint32_t h[3] = { module, param, size };	/* size u16 + reserved u16 */
	memcpy(b, h, 12);
	memcpy(b + 12, data, size);
	return 12u + size;
}

static int afe_svc_param(uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	for (int v3 = afe_new; v3 <= 1; v3++) {
		uint8_t b[96];
		uint32_t n = param_hdr(b + 16, v3, module, param, data, size);
		uint32_t hdr[4] = { n, 0, 0, 0 };	/* payload size, address lsw/msw, handle: in band */
		memcpy(b, hdr, 16);
		int r = apr_cmd(APR_SVC_AFE, 0, 1024, v3 ? AFE_SVC_CMD_SET_PARAM_V2 : AFE_SVC_CMD_SET_PARAM, b, 16 + n, 0);
		printf("audio: AFE svc set-param %s (module %#x param %#x): %s\n", v3 ? "V2 (v3 header)" : "V1", module, param,
		       r < 0 ? "no answer" : r ? "error" : "ok");
		if (r == 0) {
			afe_new = v3;
			return 0;
		}
	}
	return -1;
}

static int afe_port_param(uint16_t port, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	for (int v3 = afe_new; v3 <= 1; v3++) {
		uint8_t b[96];
		uint32_t n;
		int r;
		if (v3) {
			n = param_hdr(b + 20, 1, module, param, data, size);
			uint32_t h[5] = { port, 0, 0, 0, n };	/* port u16 + reserved u16, lsw, msw, handle, payload size */
			memcpy(b, h, 20);
			r = apr_cmd(APR_SVC_AFE, 0, port, AFE_PORT_CMD_SET_PARAM_V3, b, 20 + n, 0);
		} else {
			n = param_hdr(b + 16, 0, module, param, data, size);
			uint16_t ps[2] = { port, (uint16_t)n };
			uint32_t addr[3] = { 0, 0, 0 };
			memcpy(b, ps, 4);
			memcpy(b + 4, addr, 12);
			r = apr_cmd(APR_SVC_AFE, 0, port, AFE_PORT_CMD_SET_PARAM_V2, b, 16 + n, 0);
		}
		printf("audio: AFE port %#x set-param %s (module %#x param %#x): %s\n", port, v3 ? "V3" : "V2", module, param,
		       r < 0 ? "no answer" : r ? "error" : "ok");
		if (r == 0) {
			afe_new = v3;
			return 0;
		}
	}
	return -1;
}

static int mi2s_clock(uint32_t hz)
{
	/* struct afe_clk_set: minor 1, clk id, freq, attri (COUPLE_NO), root (default), enable */
	uint8_t c[20];
	uint32_t a[3] = { 1, AFE_CLK_SEC_MI2S_IBIT, hz };
	uint16_t ar[2] = { 1, 0 };
	uint32_t en = hz != 0;
	memcpy(c, a, 12);
	memcpy(c + 12, ar, 4);
	memcpy(c + 16, &en, 4);
	int r = afe_svc_param(AFE_MODULE_CLOCK_SET, AFE_PARAM_ID_CLOCK_SET, c, sizeof(c));
	printf("audio: SEC MI2S bit clock %u Hz: %s\n", hz, r ? "FAILED" : "ok");
	return r;
}

/* ---- apps SMMU: an identity (M = 0) context bank for a stream, as radio.c smmu_wlan_identity() does for WLAN */

#define SMMU_PA		0x0c600000ull
#define SMMU_SIZE	0x00100000u

static int smr_match(uint32_t smr, uint32_t sid, uint32_t mask)
{
	uint32_t id = smr & 0x7fff, m = (smr >> 16) & 0x7fff;
	return ((id ^ sid) & ~(m | mask) & 0x7fff) == 0;
}

static int smmu_identity(uint32_t sid, uint32_t mask)
{
	uint64_t s = SMMU_PA;
	uint32_t id0 = rd32(s + 0x20), id1 = rd32(s + 0x24);
	uint32_t nsmr = id0 & 0xff, ncb = id1 & 0xff;
	uint32_t psize = (id1 >> 31) ? 0x10000 : 0x1000, npage = 1u << (((id1 >> 28) & 7) + 1);
	uint64_t used[4] = { 0 };
	int slot = -1, cb = -1;

	printf("smmu: sCR0 %08x, %u SMRs, %u context banks\n", rd32(s), nsmr, ncb);
	for (uint32_t i = 0; i < nsmr && i < 128; i++) {
		uint32_t smr = rd32(s + 0x800 + 4 * i), s2cr = rd32(s + 0xc00 + 4 * i);
		if (!(smr >> 31)) {
			if (slot < 0)
				slot = (int)i;
			continue;
		}
		if (((s2cr >> 16) & 3) == 0)
			used[(s2cr & 0xff) / 64] |= 1ull << ((s2cr & 0xff) % 64);
		if (smr_match(smr, sid, mask)) {
			uint32_t c = s2cr & 0xff;
			uint64_t cbp = s + (uint64_t)npage * psize + (uint64_t)c * psize;
			printf("smmu: SMR%u %08x already matches %#x: S2CR %08x, CB%u SCTLR %08x\n", i, smr, sid, s2cr, c,
			       rd32(cbp));
			return (((s2cr >> 16) & 3) == 0 && !(rd32(cbp) & 1)) || ((s2cr >> 16) & 3) == 1 ? 0 : -1;
		}
	}
	for (uint32_t c = 0; c < ncb && c < 256; c++) {
		uint64_t cbp = s + (uint64_t)npage * psize + (uint64_t)c * psize;
		if (!(used[c / 64] & (1ull << (c % 64))) && !(rd32(cbp) & 1) && rd32(s + psize + 4 * c) == 0) {
			cb = (int)c;
			break;
		}
	}
	if (slot < 0 || cb < 0 || (uint64_t)(npage + cb + 1) * psize > SMMU_SIZE) {
		printf("smmu: no free SMR/bank (SMR %d, bank %d)\n", slot, cb);
		return -1;
	}
	uint64_t gr1 = s + psize, cbp = s + (uint64_t)npage * psize + (uint64_t)cb * psize;
	wr32(cbp + 0x58, 0xffffffff);			/* FSR: clear */
	wr32(cbp + 0x20, 0);				/* TTBR0 */
	wr32(cbp + 0x24, 0);
	wr32(cbp + 0x30, 0);				/* TCR */
	wr32(cbp + 0x10, 0);				/* TCR2 */
	wr32(cbp + 0x38, 0);				/* MAIR */
	wr32(cbp + 0x3c, 0);
	wr32(gr1 + 0x800 + 4 * cb, 0x00000001u);	/* CBA2R: AArch64 */
	wr32(gr1 + 4 * cb, 0x0001f000u);		/* CBAR: S1 translation, S2 bypass, as ABL's banks */
	wr32(cbp, 0x000000e0u);				/* SCTLR: CFCFG | CFIE | CFRE, M = 0 (identity); last */
	wr32(s + 0xc00 + 4 * slot, (uint32_t)cb);	/* S2CR: translate through this bank */
	wr32(s + 0x800 + 4 * slot, (1u << 31) | (mask << 16) | sid);	/* SMR valid, last */
	wr32(s + 0x70, 0);				/* sTLBGSYNC */
	for (int i = 0; i < 1000 && (rd32(s + 0x74) & 1); i++)
		delay_ms(1);
	uint32_t smr = rd32(s + 0x800 + 4 * slot), s2cr = rd32(s + 0xc00 + 4 * slot);
	int ok = (smr >> 31) && smr_match(smr, sid, mask) && ((s2cr >> 16) & 3) == 0 && (s2cr & 0xff) == (uint32_t)cb;
	printf("smmu: stream %#x/%#x -> CB%d via SMR%d: SMR %08x S2CR %08x SCTLR %08x -> %s\n", sid, mask, cb, slot, smr,
	       s2cr, rd32(cbp), ok ? "ok" : "NOT as written");
	return ok ? 0 : -1;
}

/* ---- AW88261 over I2C (16-bit big-endian registers) */

static int aw_rd(unsigned a, uint8_t reg, uint16_t *v)
{
	uint8_t b[2];
	if (qi2c_read(a, reg, b, 2))
		return -1;
	*v = (uint16_t)(b[0] << 8 | b[1]);
	return 0;
}

static int aw_wr(unsigned a, uint8_t reg, uint16_t v)
{
	uint8_t b[2] = { (uint8_t)(v >> 8), (uint8_t)v };
	return qi2c_write(a, reg, b, 2);
}

static int aw_upd(unsigned a, uint8_t reg, uint16_t clear, uint16_t set)
{
	uint16_t v;
	if (aw_rd(a, reg, &v))
		return -1;
	return aw_wr(a, reg, (uint16_t)((v & ~clear) | set));
}

static void aw_show(unsigned a, const char *when)
{
	uint16_t st = 0, ctl = 0, ctl2 = 0, i2s = 0, irq = 0;
	aw_rd(a, AW_SYSST, &st);
	aw_rd(a, AW_SYSINT, &irq);
	aw_rd(a, AW_SYSCTRL, &ctl);
	aw_rd(a, AW_SYSCTRL2, &ctl2);
	aw_rd(a, AW_I2SCTRL1, &i2s);
	printf("amp 0x%02x %-14s SYSST %04x (PLL %s) SYSINT %04x SYSCTRL %04x SYSCTRL2 %04x I2SCTRL1 %04x\n", a, when, st,
	       (st & AW_PLL_OK) == AW_PLL_OK ? "locked" : "NOT locked", irq, ctl, ctl2, i2s);
}

/* aw88261_dev_start without the vendor .acf: I2S format, power up, PLL check, amp on, unmute at -ATT dB */
static int aw_start(unsigned a, unsigned bits, unsigned att_db)
{
	uint16_t st = 0;
	/* I2SCTRL1 low byte: FS [7:6] (0 = 16 bit, 3 = 32), BCK [5:4] (0 = 32 fs, 2 = 64 fs), SR [3:0] (8 = 48 kHz) */
	uint16_t fmt = bits == 32 ? 0x00e8 : 0x0008;
	aw_show(a, "before");
	if (aw_upd(a, AW_I2SCTRL1, 0x00ff, fmt) || aw_upd(a, AW_SYSCTRL, AW_PWDN, 0))
		return -1;
	usleep(2000);
	int i;
	for (i = 0; i < 10; i++) {
		if (aw_rd(a, AW_SYSST, &st) == 0 && (st & AW_PLL_OK) == AW_PLL_OK)
			break;
		usleep(2000);
	}
	printf("amp 0x%02x: PLL %s (SYSST %04x after %d checks)\n", a, i < 10 ? "locked" : "NOT locked - no I2S clock?",
	       st, i + 1);
	aw_upd(a, AW_SYSCTRL, AW_AMPPD, 0);
	usleep(1000);
	unsigned v = att_db * 8;			/* DB_TO_REG_VAL: 6 dB steps in [9:6], 1/8 dB in [5:0] */
	aw_upd(a, AW_SYSCTRL2, 0x03ff, (uint16_t)(((v / 48) << 6) + (v % 48)));
	aw_upd(a, AW_SYSCTRL, AW_HMUTE | AW_ULS_HMUTE, 0);
	aw_show(a, "started");
	return i < 10 ? 0 : 1;
}

static void aw_stop(unsigned a)
{
	aw_upd(a, AW_SYSCTRL, 0, AW_HMUTE);
	aw_upd(a, AW_SYSCTRL, 0, AW_AMPPD);
	aw_upd(a, AW_SYSCTRL, 0, AW_PWDN);
	aw_show(a, "stopped");
}

/* ---- FastRPC: start the ADSP's audio PD ("audiopd" static process), as Android's audioadsprpcd does ---- */

/*
 * Runs 2-4 (2026-12-01): the ADSP core answers, so does the LPASS HW vote, but AFE set-param / DEVICE_STOP, ASM and
 * ADM never answer, though servreg calls msm/adsp/audio_pd UP. The firmware's adspua.jsn is a *user* audio PD, and
 * the phone's DT has qcom,msm_fastrpc with qcom,fastrpc-adsp-audio-pdr, qcom,adsp-remoteheap-vmid = <22 37> and an
 * 8 MB "adsp_region" pool (qcom,msm-adsprpc-mem, restrict-access): on Android `audioadsprpcd audiopd adsp` creates
 * that PD over FastRPC and gives it the heap. This is Linux drivers/misc/fastrpc.c
 * fastrpc_init_create_static_process() + the probe-time qcom_scm_assign_mem() of the remote heap.
 */
#define FRPC_CHANNEL	"fastrpcglink-apps-dsp"
#define FRPC_SID	0xa3			/* DT adsprpc-smd compute cb10: iommus <&apps_smmu 0xa3 0x0> */
#define FRPC_SID_BITS	(3ull << 32)		/* FastRPC/msm-audio-ion: SID & 0xf in address bits 32+ */
#define FRPC_BUF_PA	(AUDIO_PA + 0x100000ull)	/* the invoke's argument buffer (one page) */
#define SCM_BUF_PA	(AUDIO_PA + 0x110000ull)	/* hyp-assign argument lists */
/*
 * The remote heap: 8 MB, 4 MB aligned, below 4 GB, in the free low RAM (miami.h); after the assign only the ADSP
 * can touch it, HLOS (XNU, /dev/pmem) must not - until the next reboot.
 */
#define AUDIO_HEAP_PA	0xa2000000ull
#define AUDIO_HEAP_MAX	0x00800000ull
/*
 * How much of it the audio PD gets: Android's libadsprpc asks for 3 MB for the audio static PD (quic/fastrpc
 * fastrpc_apps_user.c: memlen = 3 * 1024 * 1024) and the downstream kernel hands the DSP that much of the pool;
 * upstream Linux hands over the whole reserved region. Runs 5-9 gave 8 MB. TONE_HEAP_MB overrides (default 3).
 */
static uint64_t audio_heap_size = 0x300000ull;
#define AUDIO_HEAP_SIZE	audio_heap_size
#define VMID_HLOS	3
#define VMID_LPASS	22
#define VMID_ADSP_HEAP	37

static int frpc_ch = -1;
static int32_t frpc_pid;	/* the "process group" the audio PD belongs to (adspd's pid) */

/*
 * Invokes in flight, one per slot; the slot is in the context id (ctx = (slot + 1) << 4 | USER_PD) and comes back
 * in the answer. Each slot has its own argument area: slots 0-2 16 KB each at FRPC_BUF_PA, slot 3 (the listener's
 * adsp_listener_next2, which carries file data) 4 MB at FRPC_BIG_PA.
 */
#define FRPC_SLOTS	4
#define FRPC_SL_LST	3
#define FRPC_BIG_PA	(AUDIO_PA + 0x200000ull)	/* .. 0xa1e00000, below the remote heap */
#define FRPC_BIG_SIZE	0x400000u
static struct {
	volatile int done;
	volatile int32_t ret;
	int n;
	uint32_t off[16], len[16];
} fs[FRPC_SLOTS];

static uint64_t slot_pa(int s)
{
	return s == FRPC_SL_LST ? FRPC_BIG_PA : FRPC_BUF_PA + (uint64_t)s * 0x4000;
}

static uint32_t slot_size(int s)
{
	return s == FRPC_SL_LST ? FRPC_BIG_SIZE : 0x4000;
}

static void frpc_rx(const uint8_t *d, uint32_t n)
{
	if (n < 12) {
		printf("[%6llu] fastrpc: < %u bytes?\n", (unsigned long long)link_ms(), n);
		return;
	}
	uint64_t ctx;
	int32_t r;
	memcpy(&ctx, d, 8);
	memcpy(&r, d + 8, 4);
	int s = (int)((ctx >> 4) & 0xf) - 1;
	if (s < 0 || s >= FRPC_SLOTS) {
		printf("[%6llu] fastrpc: < %u bytes, ctx %#llx retval %#x (no such invoke)\n", (unsigned long long)link_ms(),
		       n, (unsigned long long)ctx, (uint32_t)r);
		return;
	}
	if (s != FRPC_SL_LST || r)
		printf("[%6llu] fastrpc: < answer slot %d: retval %d (%#x)\n", (unsigned long long)link_ms(), s, r,
		       (uint32_t)r);
	fs[s].ret = r;
	fs[s].done = 1;
}

/*
 * One invoke (Linux fastrpc_get_args + fastrpc_invoke_send): remote args { pv, len }, invoke bufs { num, pgidx },
 * phy pages { addr, size }, fdlist (16 x u64), crclist (64 x u32), poll word; each buffer at a 128-byte boundary.
 * Addresses carry the SID bits; the DSP takes a buffer's offset within its page from pv. Output buffers are read
 * back with frpc_out() once fs[slot].done.
 */
static int frpc_send(int s, int32_t pid, uint32_t handle, uint32_t method, int nin, const void *const *in,
		     const uint32_t *inl, int nout, const uint32_t *outl)
{
	static uint8_t buf[FRPC_BIG_SIZE];
	int n = nin + nout;
	uint64_t pa = slot_pa(s);
	uint32_t meta = (uint32_t)n * (16 + 8 + 16) + 16 * 8 + 64 * 4 + 4, off = (meta + 127) & ~127u;
	memset(buf, 0, off);
	for (int i = 0; i < n; i++) {
		uint32_t len = i < nin ? inl[i] : outl[i - nin];
		off = (off + 127) & ~127u;
		if (off + len > slot_size(s)) {
			printf("fastrpc: invoke too big for slot %d (%u bytes)\n", s, off + len);
			return -1;
		}
		uint64_t a = pa + off, first = a & ~0xfffull, last = (a + (len ? len : 1) - 1) & ~0xfffull;
		uint64_t ra[2] = { a, len };
		uint32_t ib[2] = { len ? 1u : 0u, (uint32_t)i };
		uint64_t pg[2] = { first | FRPC_SID_BITS, last - first + 0x1000 };
		memcpy(buf + 16 * i, ra, 16);
		memcpy(buf + 16 * n + 8 * i, ib, 8);
		memcpy(buf + 24 * n + 16 * i, pg, 16);
		if (i < nin)
			memcpy(buf + off, in[i], len);
		else
			memset(buf + off, 0, len);
		fs[s].off[i] = off;
		fs[s].len[i] = len;
		off += len;
	}
	fs[s].n = n;
	pm_wr(pa, buf, (off + 3) & ~3u);
	struct { int32_t client_id, tid; uint64_t ctx; uint32_t handle, sc; uint64_t addr, size; } __attribute__((packed))
		msg = { pid, pid ? pid : 1, ((uint64_t)(s + 1) << 4) | 1 /* USER_PD */, handle,
			(method << 24) | ((uint32_t)nin << 16) | ((uint32_t)nout << 8), pa | FRPC_SID_BITS,
			(off + 0xfff) & ~0xfffu };
	fs[s].done = 0;
	return link_chan_send(frpc_ch, &msg, sizeof(msg));
}

static void frpc_out(int s, int i, void *dst, uint32_t len)
{
	static uint8_t t[FRPC_BIG_SIZE];
	uint32_t n = len < fs[s].len[i] ? len : fs[s].len[i];
	pm_rd(slot_pa(s) + fs[s].off[i], t, (n + 3) & ~3u);
	memcpy(dst, t, n);
}

static int frpc_wait(int s, unsigned ms)
{
	uint64_t end = link_ms() + ms;
	while (link_ms() < end && !fs[s].done)
		service(10);
	if (!fs[s].done) {
		printf("fastrpc: slot %d: no answer in %u ms\n", s, ms);
		return -1;
	}
	return fs[s].ret;
}

/* synchronous invoke in slot 1 */
static int frpc_call(uint32_t handle, uint32_t method, int nin, const void *const *in, const uint32_t *inl, int nout,
		     const uint32_t *outl)
{
	if (frpc_send(1, frpc_pid, handle, method, nin, in, inl, nout, outl))
		return -1;
	return frpc_wait(1, 5000);
}

/* qcom_scm_assign_mem(): HLOS -> LPASS + ADSP_HEAP, RWX; SCM MP_ASSIGN (svc 0xc cmd 0x16), 7 args, 4..7 in memory */
static int heap_assign(void)
{
	uint8_t b[256] = { 0 };
	uint32_t src = VMID_HLOS;
	uint64_t mem[2] = { AUDIO_HEAP_PA, AUDIO_HEAP_SIZE };
	struct { uint32_t vmid, perm; uint64_t ctx; uint32_t ctx_size, unused; } dst[2] = {
		{ VMID_LPASS, 7, 0, 0, 0 }, { VMID_ADSP_HEAP, 7, 0, 0, 0 } };
	memcpy(b + 0, &src, 4);			/* source VM list at +0 */
	memcpy(b + 64, mem, 16);		/* memory list at +64 */
	memcpy(b + 128, dst, sizeof(dst));	/* destination VM list at +128 */
	uint64_t ext[7] = { 4 /* src size */, SCM_BUF_PA + 128, sizeof(dst), 0, 0, 0, 0 };
	memcpy(b + 192, ext, sizeof(ext) - 8);	/* args 3..6 (x5 points here) */
	pm_wr(SCM_BUF_PA, b, sizeof(b));
	uint64_t x[8] = { 0x42000000ull | (0x0cu << 8) | 0x16, 7 | (1u << 4) | (1u << 8) | (1u << 12),
			  SCM_BUF_PA + 64, 16, SCM_BUF_PA + 0, SCM_BUF_PA + 192, 0, 0 };
	pm_smc(x);
	printf("fastrpc: remote heap %#llx + %#llx assigned to VMs %u + %u: x0 %#llx x1 %#llx -> %s\n",
	       (unsigned long long)AUDIO_HEAP_PA, (unsigned long long)AUDIO_HEAP_SIZE, VMID_LPASS, VMID_ADSP_HEAP,
	       (unsigned long long)x[0], (unsigned long long)x[1], x[0] == 0 && x[1] == 0 ? "ok" : "FAILED");
	return x[0] == 0 && x[1] == 0 ? 0 : -1;
}

#define AEE_EBADPID	0x80000450	/* quic/fastrpc AEEStdErr.h: DSP_AEE_EOFFSET + 0x50, "Bad PID from HLOS" */

/* INIT_CREATE_STATIC "audiopd" (handle 1, method 8): inbuf { pgid, namelen, pageslen }, name, the heap page */
static int create_static(int32_t pgid, int32_t msg_pid)
{
	static const char name[] = "audiopd";
	struct { int32_t client_id; uint32_t namelen, pageslen; } inbuf = { pgid, sizeof(name), 1 };
	struct { uint64_t addr, size; } heap = { AUDIO_HEAP_PA, AUDIO_HEAP_SIZE };
	const void *in[3] = { &inbuf, name, &heap };
	uint32_t inl[3] = { sizeof(inbuf), sizeof(name), sizeof(heap) };
	printf("[%6llu] fastrpc: > create static process \"%s\" (pgid %d, message pid %d, heap %#llx + %#llx)\n",
	       (unsigned long long)link_ms(), name, pgid, msg_pid, (unsigned long long)AUDIO_HEAP_PA,
	       (unsigned long long)AUDIO_HEAP_SIZE);
	if (frpc_send(0, msg_pid, 1, 8, 3, in, inl, 0, NULL))
		return -1;
	int r = frpc_wait(0, 10000);
	printf("fastrpc: audiopd create -> retval %d (%#x)%s\n", r, (uint32_t)r, r == 0 ? " - audio PD started" :
	       (uint32_t)r == AEE_EBADPID ? " AEE_EBADPID" : "");
	return r;
}

/* ---- the listener: the audio PD's calls back to us (Android: audioadsprpcd = adsp_default_listener) ---- */

/*
 * The protocol as linux-msm/hexagonrpc (hexagonrpcd) implements it: open "adsp_default_listener" through remotectl
 * (static handle 0, method 0), call its register (method 0), then adsp_listener (static handle 3): init2 (method 3),
 * then next2 (method 4) in a loop. next2 { in rctx, result, encoded outbufs of the last call; out rctx, handle, sc,
 * encoded inbufs of the next call }. Encoded buffers: u32 length, padding to 8, data, for each. The calls are
 * apps_remotectl (handle 0: open/close by name), and what it opened: apps_std (1, file I/O from ADSP_LIBRARY_PATH /
 * ADSP_AVS_CFG_PATH) and apps_mem (2, logged, refused). Files come from LST_DIRS on the phone.
 */
#define AEE_HLOS_EFAILED	1	/* HLOS-side AEE codes (AEE_EOFFSET 0) */
#define AEE_HLOS_EBADPARM	14
#define AEE_HLOS_EUNSUPPORTED	20
#define AEE_HLOS_ENOSUCHFILE	0x45
static const char *const LST_DIRS[] = { "/var/local/fw/dsp/adsp", "/var/local/fw/dsp", "/var/local/fw/adsp",
					"/var/local/fw/acdb", NULL };
static int lst_on, lst_busy, lst_calls;
static FILE *lst_fd[64];
static unsigned lst_reads[64];

struct iob { uint32_t s; uint8_t *p; };

static FILE *lst_open(const char *name, char *found, size_t fsz)
{
	const char *base = strrchr(name, '/') ? strrchr(name, '/') + 1 : name;
	if (name[0] == '/') {
		FILE *f = fopen(name, "rb");
		if (f) {
			snprintf(found, fsz, "%s", name);
			return f;
		}
	}
	for (int k = 0; k < 2; k++)
		for (int i = 0; LST_DIRS[i]; i++) {
			snprintf(found, fsz, "%s/%s", LST_DIRS[i], k ? base : name);
			FILE *f = fopen(found, "rb");
			if (f)
				return f;
		}
	found[0] = 0;
	return NULL;
}

static const char *bufstr(const struct iob *b)
{
	static char t[4][300];
	static int k;
	char *o = t[k++ & 3];
	uint32_t n = b->s < 299 ? b->s : 299;
	memcpy(o, b->p, n);
	o[n] = 0;
	return o;
}

/* one call from the DSP: inbufs in[0..nin), outbufs out[0..nout) allocated here; returns the result code */
static uint32_t lst_handle(uint32_t handle, uint32_t sc, int nin, struct iob *in, int nout, struct iob *out)
{
	uint32_t method = (sc >> 24) & 0x1f;
	const uint32_t *p0 = nin > 0 && in[0].s >= 4 ? (const uint32_t *)in[0].p : NULL;
	if (method == 31 && p0) {		/* extended method id first in the primary input */
		method = p0[0];
		p0++;
	}
#define OUT(i, sz) do { if ((i) < nout) { out[i].s = (sz); out[i].p = calloc(1, (sz) ? (sz) : 1); } } while (0)
	lst_calls++;
	if (handle == 0 && method == 0 && p0 && nin >= 2) {		/* remotectl open(name) */
		const char *name = bufstr(&in[1]);
		uint32_t h = !strcmp(name, "apps_std") ? 1 : !strcmp(name, "apps_mem") ? 2 : 0;
		OUT(0, 8);
		OUT(1, p0[1]);
		printf("listener: open \"%s\" -> %s\n", name, h ? "ok" : "not provided");
		if (nout > 0) {
			uint32_t r[2] = { h, h ? 0 : (uint32_t)-5 };
			memcpy(out[0].p, r, 8);
		}
		return h ? 0 : (uint32_t)-5;
	}
	if (handle == 0 && method == 1) {				/* remotectl close */
		OUT(0, 4);
		OUT(1, p0 && nin >= 1 && in[0].s >= 8 ? p0[1] : 0);
		printf("listener: close handle %u\n", p0 ? p0[0] : 0);
		return 0;
	}
	if (handle == 1 && method == 19 && nin >= 5) {			/* apps_std fopen_with_env(env, delim, name, mode) */
		const char *env = bufstr(&in[1]), *name = bufstr(&in[3]), *mode = bufstr(&in[4]);
		char found[256];
		OUT(0, 4);
		if (mode[0] == 'w' || mode[0] == 'a') {
			printf("listener: fopen $%s/%s \"%s\": write refused\n", env, name, mode);
			return AEE_HLOS_EUNSUPPORTED;
		}
		FILE *f = lst_open(name, found, sizeof(found));
		int fd = 0;
		for (int i = 1; f && i < 64; i++)
			if (!lst_fd[i]) {
				lst_fd[i] = f;
				lst_reads[i] = 0;
				fd = i;
				break;
			}
		printf("listener: fopen $%s / \"%s\" (%s) -> %s%s\n", env, name, mode, f ? found : "NOT FOUND",
		       f ? "" : " (in none of /var/local/fw/{dsp/adsp,dsp,adsp,acdb})");
		if (!fd) {
			if (f)
				fclose(f);
			return AEE_HLOS_ENOSUCHFILE;
		}
		memcpy(out[0].p, &fd, 4);
		return 0;
	}
	if (handle == 1 && method == 4 && p0 && in[0].s >= 8) {	/* fread(fd, size) -> { written, eof }, data */
		uint32_t fd = p0[0], want = p0[1];
		OUT(0, 8);
		OUT(1, want);
		if (fd >= 64 || !lst_fd[fd])
			return AEE_HLOS_EBADPARM;
		size_t got = want ? fread(out[1].p, 1, want, lst_fd[fd]) : 0;
		uint32_t r[2] = { (uint32_t)got, feof(lst_fd[fd]) ? 1u : 0u };
		memcpy(out[0].p, r, 8);
		if (lst_reads[fd]++ < 2)
			printf("listener: fread fd %u, %u bytes -> %u%s\n", fd, want, r[0], r[1] ? " (eof)" : "");
		return 0;
	}
	if (handle == 1 && method == 9 && p0 && in[0].s >= 12) {	/* fseek(fd, offset, whence) */
		uint32_t fd = p0[0];
		int32_t offs = (int32_t)p0[1];
		if (fd >= 64 || !lst_fd[fd])
			return AEE_HLOS_EBADPARM;
		int wh = p0[2] == 1 ? SEEK_CUR : p0[2] == 2 ? SEEK_END : SEEK_SET;
		return fseek(lst_fd[fd], offs, wh) ? AEE_HLOS_EFAILED : 0;
	}
	if (handle == 1 && method == 3 && p0) {			/* fclose(fd) */
		uint32_t fd = p0[0];
		if (fd < 64 && lst_fd[fd]) {
			fclose(lst_fd[fd]);
			lst_fd[fd] = NULL;
		}
		return 0;
	}
	if (handle == 1 && method == 2)					/* fflush */
		return 0;
	/* run 8: after reading 512 bytes of adsp_avs_config.acdb the DSP called ftell; the rest of the small ones too */
	FILE *f1 = handle == 1 && p0 && p0[0] < 64 ? lst_fd[p0[0]] : NULL;
	if (handle == 1 && (method == 8 || method == 10 || method == 11 || method == 12 || method == 13 ||
			    method == 14 || method == 6 || method == 7 || method == 20)) {
		if (!f1)
			return AEE_HLOS_EBADPARM;
		if (method == 8) {						/* ftell(fd) -> int */
			OUT(0, 4);
			int32_t pos = (int32_t)ftell(f1);
			memcpy(out[0].p, &pos, 4);
		} else if (method == 10) {					/* flen(fd) -> u64 */
			OUT(0, 8);
			long cur = ftell(f1);
			fseek(f1, 0, SEEK_END);
			uint64_t len = (uint64_t)ftell(f1);
			fseek(f1, cur, SEEK_SET);
			memcpy(out[0].p, &len, 8);
		} else if (method == 11) {					/* rewind */
			rewind(f1);
		} else if (method == 12 || method == 13) {			/* feof / ferror -> int */
			OUT(0, 4);
			int32_t v = method == 12 ? (feof(f1) ? 1 : 0) : (ferror(f1) ? 1 : 0);
			memcpy(out[0].p, &v, 4);
		} else if (method == 14) {					/* clearerr */
			clearerr(f1);
		} else if (method == 6 && in[0].s >= 8) {			/* fgetpos(fd, posLen) -> posLenReq, pos */
			int64_t pos = ftell(f1);
			uint32_t req = 8;
			OUT(0, 4);
			OUT(1, p0[1]);
			memcpy(out[0].p, &req, 4);
			memcpy(out[1].p, &pos, p0[1] < 8 ? p0[1] : 8);
		} else if (method == 7 && nin >= 2 && in[1].s >= 8) {		/* fsetpos(fd, pos) */
			int64_t pos;
			memcpy(&pos, in[1].p, 8);
			if (fseek(f1, (long)pos, SEEK_SET))
				return AEE_HLOS_EFAILED;
		} else if (method == 20 && in[0].s >= 8) {			/* fgets(fd, bufLen) -> bEOF, buf */
			OUT(0, 4);
			OUT(1, p0[1]);
			int32_t eof = fgets((char *)out[1].p, (int)p0[1], f1) == NULL;
			memcpy(out[0].p, &eof, 4);
		} else {
			return AEE_HLOS_EBADPARM;
		}
		return 0;
	}
	if (handle == 1 && method == 15 && nin >= 2) {			/* print_string: the DSP's own messages */
		printf("dsp: %s\n", bufstr(&in[1]));
		return 0;
	}
	if (handle == 1 && method == 22 && nin >= 2) {			/* fileExists(path) -> bool */
		char found[256];
		FILE *f = lst_open(bufstr(&in[1]), found, sizeof(found));
		OUT(0, 1);
		out[0].p[0] = f ? 1 : 0;
		printf("listener: exists \"%s\" -> %s\n", bufstr(&in[1]), f ? found : "no");
		if (f)
			fclose(f);
		return 0;
	}
	if (handle == 1 && method == 16 && nin >= 2 && in[0].s >= 8) {	/* getenv(name) -> not set */
		OUT(0, 4);
		OUT(1, p0[1]);
		printf("listener: getenv \"%s\" -> not set\n", bufstr(&in[1]));
		return AEE_HLOS_EFAILED;
	}
	if (handle == 1 && method == 31 && nin >= 2) {			/* stat(path) */
		char found[256];
		const char *name = bufstr(&in[1]);
		OUT(0, 96);
		FILE *f = lst_open(name, found, sizeof(found));
		printf("listener: stat \"%s\" -> %s\n", name, f ? found : "NOT FOUND");
		if (!f)
			return AEE_HLOS_ENOSUCHFILE;
		fseek(f, 0, SEEK_END);
		uint64_t sz = (uint64_t)ftell(f);
		fclose(f);
		uint32_t mode = 0100644, nlink = 1;
		memcpy(out[0].p + 28, &mode, 4);
		memcpy(out[0].p + 32, &nlink, 4);
		memcpy(out[0].p + 40, &sz, 8);
		return 0;
	}
	/* anything else: show it and refuse */
	static const char *const std_names[] = { "fopen", "freopen", "fflush", "fclose", "fread", "fwrite", "fgetpos",
		"fsetpos", "ftell", "fseek", "flen", "rewind", "feof", "ferror", "clearerr", "print_string", "getenv",
		"setenv", "unsetenv", "fopen_with_env", "fgets", "get_search_paths_with_env", "fileExists", "fsync",
		"fremove", "fdopen_decrypt", "opendir", "closedir", "readdir", "mkdir", "rmdir", "stat", "ftrunc",
		"frename", "fopen_fd", "fclose_fd", "fopen_with_env_fd" };
	printf("listener: UNHANDLED call handle %u method %u%s%s (sc %#x, %d in, %d out):", handle, method,
	       handle == 1 && method < sizeof(std_names) / sizeof(std_names[0]) ? " apps_std_" : "",
	       handle == 1 && method < sizeof(std_names) / sizeof(std_names[0]) ? std_names[method] : "", sc, nin, nout);
	for (int i = 0; i < nin; i++) {
		printf(" [%u:", in[i].s);
		for (uint32_t j = 0; j < in[i].s && j < 24; j++)
			printf("%02x", in[i].p[j]);
		printf("]");
	}
	printf(" \"%s\"\n", nin > 1 ? bufstr(&in[1]) : "");
	return AEE_HLOS_EUNSUPPORTED;
#undef OUT
}

static uint8_t lst_enc[FRPC_BIG_SIZE];
static uint32_t lst_enclen, lst_rctx, lst_result = 0xffffffff;

static int lst_post(void)
{
	uint32_t prim[4] = { lst_rctx, lst_result, lst_enclen, 1024 };
	const void *in[2] = { prim, lst_enc };
	uint32_t inl[2] = { sizeof(prim), lst_enclen }, outl[2] = { 16, 1024 };
	return frpc_send(FRPC_SL_LST, frpc_pid, 3, 4, 2, in, inl, 2, outl);
}

/* called from the GLINK poll loop: a next2 came back -> serve that call, post the next next2 */
static void listener_pump(void)
{
	if (!lst_on || lst_busy || !fs[FRPC_SL_LST].done)
		return;
	lst_busy = 1;
	if (fs[FRPC_SL_LST].ret) {
		printf("listener: next2 failed (%#x) - listener stops\n", (uint32_t)fs[FRPC_SL_LST].ret);
		lst_on = 0;
		lst_busy = 0;
		return;
	}
	uint32_t o[4];
	static uint8_t enc[1024];
	frpc_out(FRPC_SL_LST, 2, o, 16);
	frpc_out(FRPC_SL_LST, 3, enc, sizeof(enc));
	uint32_t rctx = o[0], handle = o[1], sc = o[2], inlen = o[3] < sizeof(enc) ? o[3] : sizeof(enc);
	int nin = (sc >> 16) & 0xff, nout = (sc >> 8) & 0xff;
	struct iob in[16] = { { 0, NULL } }, out[16] = { { 0, NULL } };
	uint32_t pos = 0;
	for (int i = 0; i < nin && i < 16; i++) {		/* decode: u32 len, align 8, data */
		uint32_t l = 0;
		if (pos + 4 <= inlen)
			memcpy(&l, enc + pos, 4);
		pos += 4;
		if (l && (pos & 7))
			pos = (pos + 7) & ~7u;
		in[i].s = pos + l <= inlen ? l : 0;
		in[i].p = enc + pos;
		pos += l;
	}
	uint32_t result = lst_handle(handle, sc, nin, in, nout, out);
	uint32_t e = 0;						/* encode the outbufs the same way */
	for (int i = 0; i < nout && i < 16; i++) {
		memcpy(lst_enc + e, &out[i].s, 4);
		e += 4;
		if (out[i].s && (e & 7))
			e = (e + 7) & ~7u;
		if (out[i].s && out[i].p && e + out[i].s < sizeof(lst_enc) - 64)
			memcpy(lst_enc + e, out[i].p, out[i].s);
		e += out[i].s;
		free(out[i].p);
	}
	lst_rctx = rctx;
	lst_result = result;
	lst_enclen = e;
	if (lst_post()) {
		printf("listener: could not post next2\n");
		lst_on = 0;
	}
	lst_busy = 0;
}

static void link_idle_pump(void)
{
	listener_pump();
}

static int start_listener(void)
{
	static const char name[] = "adsp_default_listener";
	uint32_t prim[2] = { sizeof(name), 256 }, outl[2] = { 8, 256 };
	const void *in[2] = { prim, name };
	uint32_t inl[2] = { sizeof(prim), sizeof(name) };
	int r = frpc_call(0, 0, 2, in, inl, 2, outl);		/* remotectl open */
	uint32_t o[2] = { 0, 0 };
	char err[257] = { 0 };
	if (r == 0) {
		frpc_out(1, 2, o, 8);
		frpc_out(1, 3, err, 256);
	}
	printf("listener: remotectl open \"%s\" -> %d, handle %#x, error %d \"%s\"\n", name, r, o[0], (int32_t)o[1], err);
	if (r || o[1])
		return -1;
	r = frpc_call(o[0], 0, 0, NULL, NULL, 0, NULL);		/* adsp_default_listener_register */
	printf("listener: register -> %d\n", r);
	if (r)
		return -1;
	r = frpc_call(3, 3, 0, NULL, NULL, 0, NULL);		/* adsp_listener_init2 */
	printf("listener: init2 -> %d\n", r);
	if (r)
		return -1;
	lst_enclen = 0;
	lst_rctx = 0;
	lst_result = 0xffffffff;
	if (lst_post())
		return -1;
	lst_on = 1;
	link_idle = link_idle_pump;
	printf("listener: running\n");
	return 0;
}

static int start_audiopd(void)
{
	frpc_ch = link_chan_open(FRPC_CHANNEL, frpc_rx, 5000);
	if (frpc_ch < 0)
		return -1;
	/* zero the heap while HLOS still owns it, then give it away */
	{
		static const uint8_t z[65536];
		for (uint64_t o = 0; o < AUDIO_HEAP_SIZE; o += sizeof(z))
			pm_wr(AUDIO_HEAP_PA + o, z, sizeof(z));
	}
	if (heap_assign())
		return -1;
	if (smmu_identity(FRPC_SID, 0))
		return -1;
	/*
	 * Run 5: client id 0 in both places -> AEE_EBADPID. Run 6: inbuf.pgid = adspd's pid, message pid 0 -> 0, the
	 * audio PD started - but AFE/ASM/ADM still silent. Run 7: then the listener (audioadsprpcd's other half).
	 */
	frpc_pid = (int32_t)getpid();
	int r = create_static(frpc_pid, 0);
	if (r == (int)AEE_EBADPID)
		r = create_static(frpc_pid, frpc_pid);
	if (r)
		return -1;
	if (getenv("TONE_NO_LISTENER"))
		return 0;
	if (start_listener())
		printf("listener: NOT started\n");
	return 0;
}

/* ---- the speaker path: DSP audio up, then port + amp + stream (run 12, 2026-12-01: first sound) ---- */

/*
 * The DSP's audio side up: boot + APR (bring_up), the audio PD over FastRPC with its listener, then AVCS state 5
 * ("all modules loaded"), and the SMMU entry the stream's buffers need (stream 0xa1: done here, once, so all of
 * adspd's SMMU writes happen together). 0 = ready.
 */
static int dsp_audio_up(void)
{
	const char *hm = getenv("TONE_HEAP_MB");
	if (hm && atoi(hm) >= 1 && atoi(hm) <= 8)
		audio_heap_size = (uint64_t)atoi(hm) << 20;
	if (bring_up())
		return 1;
	if (!getenv("TONE_NO_AUDIOPD")) {
		int r = start_audiopd();
		printf("audio: audio PD %s\n", r ? "NOT started (see above)" : "started");
	}
	int st = -1;
	for (int i = 0; i < 30 && st != 5; i++) {
		core_state = -1;
		apr_send_p(APR_SVC_ADSP_CORE, 0, next_token++, AVCS_CMD_ADSP_EVENT_GET_STATE, NULL, 0, 1);
		service(1000);
		if (core_state != st)
			printf("[%6llu] audio: ADSP state %d%s\n", (unsigned long long)link_ms(), core_state,
			       core_state == 5 ? " (AVS up, all modules loaded)" : "");
		st = core_state;
	}
	/*
	 * DT qcom,msm-audio-ion: iommus <&apps_smmu 0xa1 0x0>, qcom,smmu-sid-mask = 0xf. Downstream msm_audio_ion puts
	 * (0xa1 & 0xf) << 32 into every buffer address it gives the ADSP, and the ADSP turns those upper bits into the
	 * low bits of its stream id: buffer addresses carry SID_BITS, and the SMMU entry is for exactly 0xa1.
	 */
	if (smmu_identity(0xa1, 0x0))
		return 1;
	return st == 5 ? 0 : 1;
}

/* what is set up of the path, for path_stop() */
static struct path {
	int v_dcodec, amp_on, afe_on, clk_on, asm_open, mapped, adm_open;
	uint32_t h_dcodec, map_handle, copp;
} pth;

static void path_stop(void)
{
	struct path *p = &pth;
	if (p->amp_on)
		aw_stop(0x34);
	if (p->asm_open)
		apr_cmd(APR_SVC_ASM, TONE_PORT, TONE_SESSION, ASM_STREAM_CMD_CLOSE, NULL, 0, 0);
	if (p->adm_open) {
		apr_dport = (int)p->copp;	/* Linux q6adm_device_close: src_port = the port, dest_port = the COPP */
		apr_cmd(APR_SVC_ADM, AFE_PORT_SEC_MI2S_RX, 0, ADM_CMD_DEVICE_CLOSE_V5, NULL, 0, 0);
		apr_dport = -1;
	}
	if (p->mapped)
		apr_cmd(APR_SVC_ASM, 0, (TONE_SESSION << 8) | 0, ASM_CMD_SHARED_MEM_UNMAP_REGIONS, &p->map_handle, 4, 0);
	if (p->afe_on) {
		uint16_t stop[2] = { AFE_PORT_SEC_MI2S_RX, 0 };
		apr_cmd(APR_SVC_AFE, 0, AFE_PORT_SEC_MI2S_RX, AFE_PORT_CMD_DEVICE_STOP, stop, sizeof(stop), 0);
	}
	if (p->clk_on)
		mi2s_clock(0);
	if (p->v_dcodec)
		afe_devote(AFE_HW_DCODEC_BLOCK, p->h_dcodec);
	memset(p, 0, sizeof(*p));
}

/*
 * Port 0x1002 + amp + a PCM stream of session 1 through a COPP to it, running (no data queued yet): run 12's
 * sequence. full = 0: only the port and the amp (silence). 0 = playing; on failure what was set up is undone.
 */
static int path_start(unsigned bits, unsigned att_db, int full)
{
	struct path *p = &pth;
	unsigned bclk = TONE_RATE * bits * 2;
	int r;

	memset(p, 0, sizeof(*p));
	/* LPASS core HW vote: the DCODEC block (DT lpass_audio_hw_vote) - the LPI pins and LPAIF need it */
	for (int i = 0; i < 3 && !p->v_dcodec; i++)
		if (afe_vote(AFE_HW_DCODEC_BLOCK, &p->h_dcodec) == 0)
			p->v_dcodec = 1;
	if (!p->v_dcodec)
		goto fail;
	/* LPI pins: gpio10 SCK, gpio11 WS (function 1), gpio12 SD0, gpio13 SD1 (function 2), 8 mA, no pull */
	static const struct { unsigned pin, func; } pins[] = { { 10, 1 }, { 11, 1 }, { 12, 2 }, { 13, 2 } };
	for (unsigned i = 0; i < 4; i++)
		wr32(LPI_TLMM_PA + pins[i].pin * 0x1000ull, LPI_CFG(pins[i].func));
	/* MI2S bit clock (the SoC is the I2S master), then port 0x1002: I2S config, start */
	if (mi2s_clock(bclk))
		goto fail;
	p->clk_on = 1;
	struct { uint32_t minor; uint16_t bits, chmode, stereo, ws; uint32_t rate; uint16_t fmt, res; }
		__attribute__((packed)) i2s = { 1, (uint16_t)bits, 1 /* SD0 */, 1 /* stereo */, 1 /* WS internal */,
						TONE_RATE, 0, 0 };
	r = afe_port_param(AFE_PORT_SEC_MI2S_RX, AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_I2S_CONFIG, &i2s, sizeof(i2s));
	if (r)
		goto fail;
	uint16_t start[2] = { AFE_PORT_SEC_MI2S_RX, 0 };
	r = apr_cmd(APR_SVC_AFE, 0, AFE_PORT_SEC_MI2S_RX, AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0);
	printf("audio: AFE port %#x start: %s\n", AFE_PORT_SEC_MI2S_RX, r ? "FAILED" : "ok");
	if (r)
		goto fail;
	p->afe_on = 1;
	/* the amp, now that the bit clock runs (its PLL locks on it) */
	p->amp_on = 1;
	if (aw_start(0x34, bits, att_db) < 0)
		goto fail;
	if (!full)
		return 0;
	/* ASM: map the buffer area, open a PCM playback stream (no post-processing), its format */
	{
		struct { uint16_t pool, nreg; uint32_t prop; uint32_t lsw, msw, size; } __attribute__((packed)) m = {
			3 /* ADSP_MEMORY_MAP_SHMEM8_4K_POOL */, 1, 0, (uint32_t)AUDIO_PA, (uint32_t)(AUDIO_PA >> 32) | SID_BITS,
			AUDIO_MAP_SIZE };
		r = apr_cmd(APR_SVC_ASM, 0, (TONE_SESSION << 8) | 0, ASM_CMD_SHARED_MEM_MAP_REGIONS, &m, sizeof(m),
			    ASM_CMDRSP_SHARED_MEM_MAP_REGIONS);
		if (r)
			goto fail;
		p->map_handle = rsp_w[0];
		p->mapped = 1;
	}
	{
		struct { uint32_t mode; uint16_t sink, bits; uint32_t popp, fmt; } __attribute__((packed)) o = {
			0, 0 /* device matrix */, 16, ASM_NULL_POPP_TOPOLOGY, ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2 };
		if (apr_cmd(APR_SVC_ASM, TONE_PORT, TONE_SESSION, ASM_STREAM_CMD_OPEN_WRITE_V3, &o, sizeof(o), 0))
			goto fail;
		p->asm_open = 1;
	}
	{
		struct { uint32_t blk; uint16_t ch, bits; uint32_t rate; uint16_t sgn, res; uint8_t map[8]; }
			__attribute__((packed)) f = { 20, 2, 16, TONE_RATE, 1, 0, { 1, 2 } };	/* FL, FR */
		if (apr_cmd(APR_SVC_ASM, TONE_PORT, TONE_SESSION, ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2, &f, sizeof(f), 0))
			goto fail;
	}
	/* ADM: a COPP on the port (no processing), the matrix route session 1 -> it */
	{
		struct { uint16_t flags, mode, ep1, ep2; uint32_t topo; uint16_t ch, bits; uint32_t rate; uint8_t map[8]; }
			__attribute__((packed)) o = { 0, 1 /* playback */, AFE_PORT_SEC_MI2S_RX, 0, NULL_COPP_TOPOLOGY, 2,
						      (uint16_t)bits, TONE_RATE, { 1, 2 } };
		r = apr_cmd(APR_SVC_ADM, AFE_PORT_SEC_MI2S_RX, 0, ADM_CMD_DEVICE_OPEN_V5, &o, sizeof(o),
			    ADM_CMDRSP_DEVICE_OPEN_V5);
		p->copp = rsp_w[1] & 0xffff;
		if (r || rsp_w[0] || p->copp == 0xff)
			goto fail;
		p->adm_open = 1;
	}
	{
		struct { uint32_t matrix, nsess; uint16_t session, ncopp; uint16_t copp, pad; } __attribute__((packed)) m = {
			0 /* AUDIO_RX */, 1, TONE_SESSION, 1, (uint16_t)p->copp, 0 };
		if (apr_cmd(APR_SVC_ADM, 0, 0, ADM_CMD_MATRIX_MAP_ROUTINGS_V5, &m, sizeof(m), 0))
			goto fail;
	}
	{
		uint32_t run[3] = { 0, 0, 0 };
		if (apr_cmd(APR_SVC_ASM, TONE_PORT, TONE_SESSION, ASM_SESSION_CMD_RUN_V2, run, sizeof(run), 0))
			goto fail;
	}
	wdone = wdone_bad = 0;
	printf("[%6llu] audio: playing (amp -%u dB)\n", (unsigned long long)link_ms(), att_db);
	return 0;
fail:
	printf("audio: the speaker path did NOT start (see above)\n");
	path_stop();
	return -1;
}

/* queue one buffer of the stream: PA in the mapped area, n bytes */
static int path_write(uint64_t pa, uint32_t bytes, uint32_t seq)
{
	uint32_t w[8] = { (uint32_t)pa, (uint32_t)(pa >> 32) | SID_BITS, pth.map_handle, bytes, seq, 0, 0, 0 };
	return apr_send_p(APR_SVC_ASM, TONE_PORT, seq & 0xff, ASM_DATA_CMD_WRITE_V2, w, sizeof(w), 1);
}

/* ---- the tone (step 3b's test) ---- */

static int tone(unsigned secs, int full, unsigned bits, unsigned att_db)
{
	int rc = 1;
	printf("tone: %u s of %u Hz, 48 kHz stereo, %u-bit I2S, amp at -%u dB, %s\n", secs, TONE_HZ, bits, att_db,
	       full ? "full" : "port + amp only (silence)");
	if (qi2c_init() || dsp_audio_up())
		return 1;
	if (path_start(bits, att_db, full))
		return 1;
	if (!full) {
		service(secs * 1000u);
		path_stop();
		return 0;
	}
	/* NBUF copies of one 50 ms chunk (22 whole periods of 440 Hz, so they loop seamlessly), -6 dBFS */
	static int16_t chunk[CHUNK_FRAMES * 2];
	for (unsigned i = 0; i < CHUNK_FRAMES; i++)
		chunk[2 * i] = chunk[2 * i + 1] = (int16_t)(16384.0 * sin(2.0 * M_PI * TONE_HZ * i / TONE_RATE));
	for (unsigned b = 0; b < NBUF; b++)
		pm_wr(AUDIO_PA + b * sizeof(chunk), chunk, sizeof(chunk));
	uint32_t sent = 0, total = secs * 20u;
	uint64_t end = link_ms() + secs * 1000ull + 3000;
	while (link_ms() < end && wdone < total) {
		while (sent < total && sent < wdone + 4) {
			if (path_write(AUDIO_PA + (sent % NBUF) * (uint64_t)sizeof(chunk), sizeof(chunk), sent) < 0)
				break;
			sent++;
		}
		link_poll(10);
		smp2p_service();
	}
	printf("tone: %u buffers sent, %u done (%u with an error) in %.1f s of audio\n", sent, wdone, wdone_bad,
	       wdone / 20.0);
	rc = wdone >= total && !wdone_bad ? 0 : 1;
	path_stop();
	printf("tone: %s\n", rc ? "did NOT finish cleanly (see above)" : "done");
	return rc;
}

/* ---- serve: iOS's sound to the speaker (step 4) ---- */

/*
 * The audio server's plug-in (SweetAudio.driver, phone/audio/sweet_audio_plugin.c, after HackiOS's RedwoodAudio)
 * sends what iOS mixed for the speaker - 48 kHz, 16-bit, stereo - as datagrams to SWEET_AUDIO_SOCKET. Here they go
 * into a ring (1 s), and from it into the DSP stream: SRV_BUFS buffers of 10 ms, SRV_INFLIGHT of them queued
 * (writes go out as the DSP hands buffers back; when the ring is empty, silence).
 *
 * Run 4a (2026-12-01, serve1.txt): "perfect except about half a second of silence" after a pause - the path took
 * ~0.45 s to start, the sound piled up meanwhile, and the 300 ms backlog limit then threw its first ~0.4 s away. Now:
 *   - the path stays up much longer: after SRV_MUTE_MS of silence only the amp is muted (unmuted again within a
 *     poll round), after SRV_STOP_MS everything is stopped (DSP port, stream, amp powered down);
 *   - sound is never thrown away for being late (only beyond 900 ms, when the ring would overflow): latency is
 *     won back by skipping digital silence (zero frames) while more than SRV_CATCHUP frames wait.
 * Both sides run at "48 kHz" by different clocks (the plug-in's mach time, the DSP's LPASS): the same skipping
 * absorbs the drift.
 */
#define SWEET_AUDIO_SOCKET	"/private/var/run/sweet-audio.sock"
#define SRV_FRAMES		480			/* 10 ms */
#define SRV_BUFS		16
#define SRV_INFLIGHT		6
#define SRV_MUTE_MS		5000
#define SRV_STOP_MS		120000
#define SRV_CATCHUP		2400			/* 50 ms */
#define RING_FRAMES		48000

static int srv_sock = -1;
static uint32_t ring[RING_FRAMES];			/* one stereo frame per word */
static volatile uint64_t ring_in, ring_out;		/* frames ever put in / taken out */
static uint64_t srv_last_sound, srv_frames_in, srv_dropped, srv_skipped;

/* from the GLINK poll loop: everything the plug-in sent since, into the ring */
static void sock_pump(void)
{
	static uint8_t d[8192];
	for (;;) {
		ssize_t n = recv(srv_sock, d, sizeof(d), MSG_DONTWAIT);
		if (n <= 0)
			break;
		uint32_t frames = (uint32_t)n / 4, nz = 0;
		const uint32_t *f = (const uint32_t *)d;
		for (uint32_t i = 0; i < frames; i++) {
			nz |= f[i];
			ring[ring_in++ % RING_FRAMES] = f[i];
		}
		srv_frames_in += frames;
		if (nz)
			srv_last_sound = link_ms();
	}
	if (ring_in - ring_out > RING_FRAMES * 9 / 10) {	/* about to overwrite: the oldest goes */
		srv_dropped += ring_in - ring_out - RING_FRAMES * 9 / 10;
		ring_out = ring_in - RING_FRAMES * 9 / 10;
	}
}

/*
 * The haptics (step 5): the plug-in sends what iOS plays on its "Actuator" (the Taptic Engine's waveforms, mono,
 * 48 kHz) to SWEET_HAPTIC_SOCKET, only the blocks with something in them. The phone's motor driver (haptic.c) runs
 * in CONT mode - its own resonance - so the waveform becomes on/off: on while blocks come, until their length (at
 * least HAP_MIN_MS) plus HAP_TAIL_MS after the last; its strength follows the latest block's peak (HAP_FULL and up =
 * the DT's full drive, haptic.c scales below that). Off: ADSPD_HAPTIC=0 or /var/local/haptic.off
 * (the blocks are then still counted and logged).
 */
#define SWEET_HAPTIC_SOCKET	"/private/var/run/sweet-haptic.sock"
#define HAP_MIN_MS		20
#define HAP_TAIL_MS		10
#define HAP_LOG			20
#define HAP_FULL		16384	/* a peak this high (or higher) is full strength; ADSPD_HAPTIC_FULL to change */

static int hap_sock = -1, hap_ok, hap_on;
static unsigned hap_full = HAP_FULL, hap_want, hap_set;	/* strength 1..255: wanted (latest block), set */
static uint64_t hap_until, hap_blocks, hap_frames;

static void hap_pump(void)
{
	static int16_t d[4096];
	for (;;) {
		ssize_t n = recv(hap_sock, d, sizeof(d), MSG_DONTWAIT);
		if (n <= 0)
			break;
		uint32_t frames = (uint32_t)n / 2;
		int peak = 0;
		for (uint32_t i = 0; i < frames; i++) {
			int v = d[i] < 0 ? -d[i] : d[i];
			peak = v > peak ? v : peak;
		}
		hap_blocks++;
		hap_frames += frames;
		uint64_t now = link_ms(), ms = frames / 48 + HAP_TAIL_MS;
		if (ms < HAP_MIN_MS)
			ms = HAP_MIN_MS;
		if (peak && now + ms > hap_until)
			hap_until = now + ms;
		if (peak) {
			unsigned l = (unsigned)((uint64_t)peak * 255 / hap_full);
			hap_want = l < 1 ? 1 : l > 255 ? 255 : l;
		}
		if (hap_blocks <= HAP_LOG)
			printf("[%6llu] haptic: iOS plays %u frames, peak %d of 32768 -> strength %u/255%s\n",
			       (unsigned long long)now, frames, peak, hap_want, hap_ok ? "" : " (motor off)");
	}
}

/* from the serve loop: the motor on or off */
static void hap_run(uint64_t now)
{
	if (!hap_ok)
		return;
	if (!hap_on && now < hap_until) {
		haptic_on(hap_want);
		hap_set = hap_want;
		hap_on = 1;
	} else if (hap_on && now < hap_until && (hap_want > hap_set + 8 || hap_want + 8 < hap_set)) {
		haptic_level(hap_want);			/* follows the waveform's envelope (a ringtone's fade-in) */
		hap_set = hap_want;
	} else if (hap_on && now >= hap_until) {
		haptic_off();
		hap_on = 0;
	}
}

static int bind_dgram(const char *path, int rcvbuf)
{
	unlink(path);
	int s = socket(AF_UNIX, SOCK_DGRAM, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	strlcpy(a.sun_path, path, sizeof(a.sun_path));
#ifdef __APPLE__
	a.sun_len = (unsigned char)SUN_LEN(&a);
#endif
	if (s < 0 || bind(s, (struct sockaddr *)&a, (socklen_t)SUN_LEN(&a)) ||
	    setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf)) || chmod(path, 0666)) {
		fprintf(stderr, "serve: %s: %s\n", path, strerror(errno));
		if (s >= 0)
			close(s);
		return -1;
	}
	return s;
}

static void idle_pump(void)
{
	listener_pump();
	if (srv_sock >= 0)
		sock_pump();
	if (hap_sock >= 0) {
		hap_pump();
		hap_run(link_ms());	/* here too: path_start and DSP commands wait in poll rounds */
	}
}

static void amp_mute(int on)
{
	aw_upd(0x34, AW_SYSCTRL, on ? 0 : AW_HMUTE, on ? AW_HMUTE : 0);
}

static int serve(unsigned att_db)
{
	if (qi2c_init() || dsp_audio_up())
		return 1;
	link_idle = idle_pump;		/* the listener and the sockets, from every poll round */
	srv_sock = bind_dgram(SWEET_AUDIO_SOCKET, 512 * 1024);
	if (srv_sock < 0)
		return 1;
	const char *eh = getenv("ADSPD_HAPTIC");
	if ((eh && atoi(eh) == 0) || access("/var/local/haptic.off", F_OK) == 0)
		printf("serve: haptics: motor left off (ADSPD_HAPTIC=0 or /var/local/haptic.off)\n");
	else
		hap_ok = haptic_init(1) == 0;
	const char *ef = getenv("ADSPD_HAPTIC_FULL");
	if (ef && atoi(ef) >= 256 && atoi(ef) <= 32767)
		hap_full = (unsigned)atoi(ef);
	if (hap_ok)
		printf("serve: haptics: full strength from peak %u of 32768\n", hap_full);
	hap_sock = bind_dgram(SWEET_HAPTIC_SOCKET, 64 * 1024);
	printf("[%6llu] serve: waiting for sound on %s (amp -%u dB when playing; muted after %u s of silence, off "
	       "after %u s)\n", (unsigned long long)link_ms(), SWEET_AUDIO_SOCKET, att_db, SRV_MUTE_MS / 1000,
	       SRV_STOP_MS / 1000);
	int playing = 0, muted = 0, fails = 0;
	uint32_t sent = 0;
	uint64_t started = 0, report = 0;
	for (;;) {
		link_poll(5);
		smp2p_service();
		if (adsp_state & 1) {
			printf("serve: the ADSP reports a fatal error - stopping\n");
			return 1;
		}
		uint64_t now = link_ms();
		hap_run(now);
		if (!playing) {
			if (srv_last_sound && now - srv_last_sound < 1000) {
				if (path_start(16, att_db, 1) == 0) {
					playing = 1;
					muted = fails = 0;
					sent = 0;
					started = report = now;
				} else if (++fails >= 3) {
					printf("serve: the path failed 3 times - giving up\n");
					return 1;
				} else {
					service(2000);
				}
			}
			continue;
		}
		int quiet_ms = (int)(now - srv_last_sound);
		if (muted && quiet_ms < SRV_MUTE_MS) {
			amp_mute(0);
			muted = 0;
		}
		/* keep SRV_INFLIGHT buffers queued: from the ring (silence skipped while behind), the rest silence */
		while (sent - wdone < SRV_INFLIGHT) {
			static uint32_t b[SRV_FRAMES];
			uint32_t n = 0;
			while (n < SRV_FRAMES && ring_out < ring_in) {
				uint32_t f = ring[ring_out++ % RING_FRAMES];
				if (f == 0 && ring_in - ring_out > SRV_CATCHUP) {
					srv_skipped++;
					continue;
				}
				b[n++] = f;
			}
			memset(b + n, 0, (SRV_FRAMES - n) * 4);
			uint64_t pa = AUDIO_PA + (uint64_t)(sent % SRV_BUFS) * sizeof(b);
			pm_wr(pa, b, sizeof(b));
			if (path_write(pa, sizeof(b), sent) < 0)
				break;
			sent++;
		}
		if (now - report >= 10000 && !muted) {
			printf("[%6llu] serve: %llu s up, %u buffers done (%u errors), %llu frames in, %llu silent skipped, "
			       "%llu dropped, %llu waiting\n", (unsigned long long)now, (unsigned long long)(now - started) / 1000,
			       wdone, wdone_bad, (unsigned long long)srv_frames_in, (unsigned long long)srv_skipped,
			       (unsigned long long)srv_dropped, (unsigned long long)(ring_in - ring_out));
			report = now;
		}
		if (!muted && quiet_ms > SRV_MUTE_MS) {
			amp_mute(1);
			muted = 1;
		}
		if (quiet_ms > SRV_STOP_MS) {
			printf("[%6llu] serve: %u s of silence - stopping the speaker\n", (unsigned long long)now,
			       SRV_STOP_MS / 1000);
			path_stop();
			playing = 0;
			srv_last_sound = 0;
			ring_out = ring_in;
		}
	}
}

/*
 * The boot job (sweet-launchd.py adspd add): as wland's auto - once per phone boot (stamp /var/local/adspd.boot),
 * log /var/local/adspd.log (.prev = the boot before), off with /var/local/adspd.off or boot-arg sweetaudio=0,
 * no jetsam limit. It waits for wland's SMMU entry first (both program free SMMU slots: one at a time), at most
 * 90 s. The amp attenuation: ADSPD_ATT (dB, default 6).
 */
#define ADSPD_LOG	"/var/local/adspd.log"
#define ADSPD_STAMP	"/var/local/adspd.boot"
int memorystatus_control(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t size);
struct memlimit_properties { int32_t active; uint32_t active_attr; int32_t inactive; uint32_t inactive_attr; };

static int smmu_has(uint32_t sid)
{
	uint32_t nsmr = rd32(SMMU_PA + 0x20) & 0xff;
	for (uint32_t i = 0; i < nsmr && i < 128; i++) {
		uint32_t smr = rd32(SMMU_PA + 0x800 + 4 * i);
		if ((smr >> 31) && smr_match(smr, sid, 0))
			return 1;
	}
	return 0;
}

static int auto_serve(void)
{
	struct memlimit_properties ml = { 2048, 0, 2048, 0 };
	int mrc = memorystatus_control(7, getpid(), 0, &ml, sizeof(ml));
	char args[1024] = "";
	size_t n = sizeof(args) - 1;
	sysctlbyname("kern.bootargs", args, &n, NULL, 0);
	if (!access("/var/local/adspd.off", F_OK) || strstr(args, "sweetaudio=0")) {
		fprintf(stderr, "adspd: off (/var/local/adspd.off or sweetaudio=0)\n");
		return 0;
	}
	struct timeval bt = { 0 };
	n = sizeof(bt);
	sysctlbyname("kern.boottime", &bt, &n, NULL, 0);
	char stamp[32] = "", now[32];
	snprintf(now, sizeof(now), "%ld\n", (long)bt.tv_sec);
	FILE *f = fopen(ADSPD_STAMP, "r");
	if (f) {
		if (!fgets(stamp, sizeof(stamp), f))
			stamp[0] = 0;
		fclose(f);
	}
	if (!strcmp(stamp, now)) {
		fprintf(stderr, "adspd: already started in this boot\n");
		return 1;
	}
	if ((f = fopen(ADSPD_STAMP, "w"))) {
		fputs(now, f);
		fclose(f);
	}
	rename(ADSPD_LOG, ADSPD_LOG ".prev");
	if (freopen(ADSPD_LOG, "a", stdout))
		dup2(fileno(stdout), 2);
	setvbuf(stdout, NULL, _IONBF, 0);
	printf("adspd auto: boot %ld, memory limit 2048 MB -> %d\n", (long)bt.tv_sec, mrc);
	if (access("/var/local/wland.off", F_OK)) {
		int i;
		for (i = 0; i < 90 && !smmu_has(0x80); i++)
			sleep(1);
		printf("adspd auto: wland's SMMU entry %s after %d s\n", i < 90 ? "there" : "NOT there", i);
	}
	const char *ea = getenv("ADSPD_ATT");
	unsigned att = ea ? (unsigned)atoi(ea) : 6;
	return serve(att > 90 ? 90 : att);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc < 2) {
		fprintf(stderr, "usage: adspd boot | up [SECS] | smp2p | amp | haptic [MS] [LEVEL] | i2c ADDR REG [N] | tone [SECS] [afe] | serve [ATT_DB] | auto\n");
		return 2;
	}
	pm_init();
	if (smem_init())
		return 1;
	if (!strcmp(argv[1], "smp2p")) {
		smp2p_show();
		return 0;
	}
	if (!strcmp(argv[1], "amp"))
		return amp_probe();
	if (!strcmp(argv[1], "haptic")) {
		unsigned ms = argc > 2 ? (unsigned)atoi(argv[2]) : 300, level = argc > 3 ? (unsigned)atoi(argv[3]) : 255;
		return haptic_test(ms > 3000 ? 3000 : ms, level < 1 ? 1 : level > 255 ? 255 : level);
	}
	if (!strcmp(argv[1], "i2c") && argc >= 4) {
		if (qi2c_init())
			return 1;
		unsigned n = argc > 4 ? (unsigned)strtoul(argv[4], NULL, 0) : 1;
		uint8_t b[16];
		if (n < 1 || n > 16 || qi2c_read((unsigned)strtoul(argv[2], NULL, 0), (uint8_t)strtoul(argv[3], NULL, 0), b, n))
			return 1;
		for (unsigned i = 0; i < n; i++)
			printf("%02x%s", b[i], i + 1 < n ? " " : "\n");
		return 0;
	}
	if (!strcmp(argv[1], "boot"))
		return boot_adsp() ? 1 : 0;
	if (!strcmp(argv[1], "up"))
		return up(argc > 2 ? (unsigned)atoi(argv[2]) : 30);
	if (!strcmp(argv[1], "serve")) {
		const char *ea = getenv("ADSPD_ATT");
		unsigned att = argc > 2 ? (unsigned)atoi(argv[2]) : ea ? (unsigned)atoi(ea) : 6;
		return serve(att > 90 ? 90 : att);
	}
	if (!strcmp(argv[1], "auto"))
		return auto_serve();
	if (!strcmp(argv[1], "tone")) {
		/* TONE_BITS=16|32 (I2S slot width, default 16), TONE_ATT=dB of amp attenuation (default 12) */
		const char *eb = getenv("TONE_BITS"), *ea = getenv("TONE_ATT");
		unsigned bits = eb && atoi(eb) == 32 ? 32 : 16, att = ea ? (unsigned)atoi(ea) : 12;
		unsigned secs = argc > 2 ? (unsigned)atoi(argv[2]) : 3;
		if (secs < 1 || secs > 30)
			secs = 3;
		return tone(secs, !(argc > 3 && !strcmp(argv[3], "afe")), bits, att > 90 ? 90 : att);
	}
	fprintf(stderr, "adspd: unknown command %s\n", argv[1]);
	return 2;
}
