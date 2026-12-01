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
#include <unistd.h>
#include "miami.h"
#include "pmem.h"
#include "smem.h"
#include "link.h"
#include "pdmapper.h"
#include "qi2c.h"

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
	}
}

/* ---------------------------------------------------------------- APR */

#define APR_DOMAIN_ADSP		4
#define APR_DOMAIN_APPS		5
#define APR_SVC_ADSP_CORE	3
#define APR_HDR_FIELD_SEQ	0x0150		/* msg type 1 (SEQ_CMD) << 8 | header 5 words << 4 | version 0 */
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
	printf("[%6llu] apr: < hdr %#x (%u bytes) svc %u dom %u port %u -> svc %u port %u, token %u, opcode %#x, %u payload words:",
	       (unsigned long long)link_ms(), h.hdr_field, hlen, h.src_svc, h.src_domain, h.src_port, h.dest_svc,
	       h.dest_port, h.token, h.opcode, np);
	for (uint32_t i = 0; i < np && i < 8; i++)
		printf(" %08x", p[i]);
	printf("\n");
	if (h.opcode == AVCS_CMD_RSP_ADSP_EVENT_GET_STATE && np >= 1) {
		core_state = (int)p[0];
	} else if (h.opcode == APR_BASIC_RSP_RESULT && np >= 2) {
		printf("apr:   result for opcode %#x: status %#x\n", p[0], p[1]);
		if (p[0] == AVCS_CMD_ADSP_EVENT_GET_STATE)
			core_state = -2;	/* answered, but not with a state */
	} else if (h.opcode == AVCS_GET_VERSIONS_RSP && np >= 2) {
		/* build id, number of services, then { service id, version } */
		printf("apr:   ADSP build %#x, %u services:", p[0], p[1]);
		for (uint32_t i = 0; i < p[1] && 2 + 2 * i + 1 < np; i++)
			printf(" %#x:v%#x", p[2 + 2 * i], p[3 + 2 * i]);
		printf("\n");
		got_versions = 1;
	}
}

static int apr_send(uint8_t svc, uint32_t opcode, const void *payload, uint32_t len)
{
	uint8_t b[512];
	struct apr_hdr h = {
		.hdr_field = APR_HDR_FIELD_SEQ, .pkt_size = (uint16_t)(sizeof(h) + len),
		.src_svc = svc, .src_domain = APR_DOMAIN_APPS, .src_port = 0,
		.dest_svc = svc, .dest_domain = APR_DOMAIN_ADSP, .dest_port = 0,
		.token = next_token++, .opcode = opcode,
	};
	if (sizeof(h) + len > sizeof(b))
		return -1;
	memcpy(b, &h, sizeof(h));
	if (len)
		memcpy(b + sizeof(h), payload, len);
	printf("[%6llu] apr: > svc %u opcode %#x (%u bytes)\n", (unsigned long long)link_ms(), svc, opcode,
	       (unsigned)(sizeof(h) + len));
	return link_aux_send(b, (uint32_t)(sizeof(h) + len));
}

static void service(unsigned ms)
{
	uint64_t end = link_ms() + ms;
	while (link_ms() < end) {
		link_poll(20);
		smp2p_service();
	}
}

static int up(unsigned secs)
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
	apr_send(APR_SVC_ADSP_CORE, AVCS_GET_VERSIONS, NULL, 0);
	service(1000);
	printf("adspd: servicing for %u s\n", secs);
	service(secs * 1000u);
	return core_state == 1 ? 0 : 1;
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

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc < 2) {
		fprintf(stderr, "usage: adspd boot | up [SECS] | smp2p | amp | i2c ADDR REG [N]\n");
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
	fprintf(stderr, "adspd: unknown command %s\n", argv[1]);
	return 2;
}
