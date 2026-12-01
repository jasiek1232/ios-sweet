/*
 * The IPCRTR channel over GLINK, and QRTR on it: enough of Linux
 * qcom_glink_native.c and net/qrtr to talk QMI to the modem. Polled. The modem
 * is QRTR node 0; we are node 1. Channel 0 is IPCRTR (opened when the remote
 * opens it, as before); channels 1.. are optional, opened from our side by name with
 * link_chan_open() / link_aux_open() (the audio build: APR on "apr_audio_svc" and
 * FastRPC on "fastrpcglink-apps-dsp" to the ADSP), their packets go to their own
 * callbacks. GLINK_IPCC: see glink.c.
 */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "miami.h"
#include "glink.h"
#include "link.h"
#include "pmem.h"

#ifndef GLINK_IPCC
#define GLINK_IPCC	IPCC_CLIENT_MPSS
#endif
#define N_INTENTS	8
#define INTENT_SIZE	4096
#define FEAT_INTENT_REUSE 1
#define MAX_RINTENTS	256
#define NCHAN		4

/* lcid = ours (index + 1), rcid = the remote's id for the same channel */
static struct chan {
	const char *name;
	uint32_t lcid, rcid;
	int open_tx, open_acked, opened_by_remote;
	struct { uint32_t size, iid; int busy; } rintent[MAX_RINTENTS];
	int nrintent;
	volatile int intent_req_acked;
	uint8_t rxbuf[65536];		/* reassembly of a TX_DATA spread over chunks */
	uint32_t rxoff;
	void (*rx)(const uint8_t *d, uint32_t n);
} chans[NCHAN];
static int version_done;
/* every channel the remote opened, so one we only open later (apr_audio_svc: the ADSP opens it at once) still matches */
static struct { char name[32]; uint32_t rcid; } ropen[16];
static int nropen;

static qrtr_cb_t qrtr_cb;

int verbose_link = 1;
unsigned link_stats[4];
void (*link_idle)(void);
#define LOG(...) do { if (verbose_link) { printf("[%6llu] ", (unsigned long long)link_ms()); printf(__VA_ARGS__); } } while (0)

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static uint64_t t0;
uint64_t link_ms(void)
{
	if (!t0)
		t0 = now_ms();
	return now_ms() - t0;
}

static void send_open(struct chan *c)
{
	uint32_t len = (uint32_t)strlen(c->name) + 1;
	glink_send(GLINK_CMD_OPEN, (uint16_t)c->lcid, len, c->name, len);
	c->open_tx = 1;
}

static void advertise_intents(struct chan *c)
{
	uint32_t p[N_INTENTS * 2];
	for (int i = 0; i < N_INTENTS; i++) {
		p[2 * i] = INTENT_SIZE;
		p[2 * i + 1] = i + 1;
	}
	glink_send(GLINK_CMD_INTENT, (uint16_t)c->lcid, N_INTENTS, p, sizeof(p));
}

static struct chan *by_rcid(uint32_t rcid)
{
	for (int i = 0; i < NCHAN; i++)
		if (chans[i].name && chans[i].opened_by_remote && chans[i].rcid == rcid)
			return &chans[i];
	return NULL;
}

static struct chan *by_lcid(uint32_t lcid)
{
	return lcid >= 1 && lcid <= NCHAN && chans[lcid - 1].name ? &chans[lcid - 1] : NULL;
}

static void handle_data(const uint8_t *d, uint32_t n);

static void chans_setup(void)
{
	if (!chans[0].name) {
		chans[0].name = "IPCRTR";
		chans[0].lcid = 1;
		chans[0].rx = handle_data;
	}
}

/* one command from the FIFO; returns 0 if incomplete (wait for more) */
static int rx_one(void)
{
	size_t avail = glink_rx_avail();
	if (avail < 8)
		return 0;
	uint8_t h[16];
	glink_rx_peek(h, 0, 8);
	uint16_t cmd, p1;
	uint32_t p2;
	memcpy(&cmd, h, 2);
	memcpy(&p1, h + 2, 2);
	memcpy(&p2, h + 4, 4);
	size_t adv = 8;

	switch (cmd) {
	case GLINK_CMD_VERSION:
		LOG("glink: < VERSION %u features %#x\n", p1, p2);
		glink_send(GLINK_CMD_VERSION_ACK, 1, p2 & FEAT_INTENT_REUSE, NULL, 0);
		if (!version_done) {
			glink_send(GLINK_CMD_VERSION, 1, FEAT_INTENT_REUSE, NULL, 0);
		}
		break;
	case GLINK_CMD_VERSION_ACK:
		LOG("glink: < VERSION_ACK %u features %#x\n", p1, p2);
		version_done = 1;
		break;
	case GLINK_CMD_OPEN: {
		size_t nl = (p2 + 7) & ~7u;
		if (avail < 8 + nl)
			return 0;
		char name[64] = { 0 };
		glink_rx_peek(name, 8, p2 < 63 ? p2 : 63);
		adv += nl;
		LOG("glink: < OPEN rcid %u \"%s\"\n", p1, name);
		/* Linux acks every remote open; our channels (IPCRTR, the aux one) get opened from our side too */
		glink_send(GLINK_CMD_OPEN_ACK, p1, 0, NULL, 0);
		if (nropen < 16) {
			snprintf(ropen[nropen].name, sizeof(ropen[nropen].name), "%s", name);
			ropen[nropen++].rcid = p1;
		}
		for (int i = 0; i < NCHAN; i++) {
			struct chan *c = &chans[i];
			if (c->name && !strcmp(name, c->name)) {
				c->rcid = p1;
				c->opened_by_remote = 1;
				if (!c->open_tx)
					send_open(c);
			}
		}
		break;
	}
	case GLINK_CMD_OPEN_ACK: {
		LOG("glink: < OPEN_ACK lcid %u\n", p1);
		struct chan *c = by_lcid(p1);
		if (c && !c->open_acked) {
			c->open_acked = 1;
			advertise_intents(c);
		}
		break;
	}
	case GLINK_CMD_CLOSE:
		LOG("glink: < CLOSE rcid %u\n", p1);
		glink_send(GLINK_CMD_CLOSE_ACK, p1, 0, NULL, 0);
		break;
	case GLINK_CMD_CLOSE_ACK:
		LOG("glink: < CLOSE_ACK %u\n", p1);
		break;
	case GLINK_CMD_INTENT: {
		size_t len = 8 + (size_t)p2 * 8;
		if (avail < len)
			return 0;
		struct chan *c = by_rcid(p1);
		for (uint32_t i = 0; i < p2; i++) {
			uint32_t pr[2];
			glink_rx_peek(pr, 8 + i * 8, 8);
			if (verbose_link > 1)
				LOG("glink: < INTENT rcid %u size %u iid %u\n", p1, pr[0], pr[1]);
			if (c && c->nrintent < MAX_RINTENTS) {	/* intent ids are per channel */
				c->rintent[c->nrintent].size = pr[0];
				c->rintent[c->nrintent].iid = pr[1];
				c->rintent[c->nrintent].busy = 0;
				c->nrintent++;
			}
		}
		adv = (len + 7) & ~7u;
		break;
	}
	case GLINK_CMD_RX_DONE:
	case GLINK_CMD_RX_DONE_W_REUSE: {
		struct chan *c = by_rcid(p1);
		if (!c)
			break;
		if (verbose_link > 1)
			LOG("glink: < RX_DONE%s iid %u\n", cmd == GLINK_CMD_RX_DONE ? "" : "_W_REUSE", p2);
		if (c == &chans[0])
			link_stats[cmd == GLINK_CMD_RX_DONE ? 0 : 1]++;
		for (int i = 0; i < c->nrintent; i++)
			if (c->rintent[i].iid == p2) {
				if (cmd == GLINK_CMD_RX_DONE) {
					c->rintent[i] = c->rintent[--c->nrintent];
				} else {
					c->rintent[i].busy = 0;
				}
				break;
			}
		break;
	}
	case GLINK_CMD_RX_INTENT_REQ: {
		/* we take any data in place, so every request is granted with a fresh intent id */
		struct chan *c = by_rcid(p1);
		if (c) {
			static uint32_t next_iid = 100;
			uint32_t p[2] = { p2 > INTENT_SIZE ? p2 : INTENT_SIZE, next_iid++ };
			glink_send(GLINK_CMD_INTENT, (uint16_t)c->lcid, 1, p, sizeof(p));
			glink_send(GLINK_CMD_RX_INTENT_REQ_ACK, (uint16_t)c->lcid, 1, NULL, 0);
		} else {
			glink_send(GLINK_CMD_RX_INTENT_REQ_ACK, 0, 0, NULL, 0);
		}
		break;
	}
	case GLINK_CMD_RX_INTENT_REQ_ACK:
		/* p1 = the remote's id of the channel that asked; only one request is out at a time */
		for (int i = 0; i < NCHAN; i++)
			chans[i].intent_req_acked = 1;
		if (!p2)
			LOG("glink: < RX_INTENT_REQ_ACK: refused\n");
		break;
	case GLINK_CMD_TX_DATA:
	case GLINK_CMD_TX_DATA_CONT: {
		if (avail < 16)
			return 0;
		glink_rx_peek(h, 0, 16);
		uint32_t chunk, left;
		memcpy(&chunk, h + 8, 4);
		memcpy(&left, h + 12, 4);
		size_t len = 16 + chunk;
		if (avail < len)
			return 0;
		adv = (len + 7) & ~7u;
		struct chan *c = by_rcid(p1);
		if (!c) {
			LOG("glink: < TX_DATA on rcid %u (%u bytes)\n", p1, chunk);
			break;
		}
		if (c->rxoff + chunk <= sizeof(c->rxbuf))
			glink_rx_peek(c->rxbuf + c->rxoff, 16, chunk);
		c->rxoff += chunk;
		if (!left) {
			glink_rx_advance(adv);
			uint32_t n = c->rxoff;
			c->rxoff = 0;
			glink_send(GLINK_CMD_RX_DONE_W_REUSE, (uint16_t)c->lcid, p2, NULL, 0);
			if (c->rx)
				c->rx(c->rxbuf, n);
			return 1;
		}
		break;
	}
	case GLINK_CMD_READ_NOTIF:
		ipcc_send(GLINK_IPCC, IPCC_SIG_GLINK);	/* miami; SM8150: APCS 0x17c0000c bit 12 */
		break;
	case GLINK_CMD_SIGNALS:
		LOG("glink: < SIGNALS %#x\n", p2);
		break;
	default:
		LOG("glink: < unknown cmd %u (%u %#x); dropping the FIFO\n", cmd, p1, p2);
		adv = avail;
		break;
	}
	glink_rx_advance(adv);
	return 1;
}

int link_poll(unsigned ms)
{
	uint64_t end = now_ms() + ms;
	int n = 0;
	do {
		while (rx_one())
			n++;
		if (link_idle)
			link_idle();
		if (ms)
			delay_ms(1);
	} while (now_ms() < end);
	return n;
}

int link_up(qrtr_cb_t cb, unsigned timeout_ms)
{
	struct chan *c = &chans[0];
	chans_setup();
	qrtr_cb = cb;
	if (glink_init())
		return -1;
	glink_send(GLINK_CMD_VERSION, 1, FEAT_INTENT_REUSE, NULL, 0);
	uint64_t end = now_ms() + timeout_ms;
	while (now_ms() < end && !(c->open_acked && c->opened_by_remote))
		link_poll(10);
	if (!(c->open_acked && c->opened_by_remote)) {
		printf("glink: IPCRTR not open (version %d, remote open %d, ack %d)\n",
		       version_done, c->opened_by_remote, c->open_acked);
		return -1;
	}
	printf("glink: IPCRTR open (rcid %u)\n", c->rcid);
	return 0;
}

/* Another channel, opened from our side (after link_up): its number (1..), once both ends have opened it; -1 if not. */
int link_chan_open(const char *name, void (*rx)(const uint8_t *d, uint32_t n), unsigned timeout_ms)
{
	int ch = 1;
	while (ch < NCHAN && chans[ch].name)
		ch++;
	if (ch >= NCHAN)
		return -1;
	struct chan *c = &chans[ch];
	c->name = name;
	c->lcid = (uint32_t)ch + 1;
	c->rx = rx;
	for (int i = 0; i < nropen; i++)
		if (!strcmp(ropen[i].name, name)) {	/* the remote opened it already */
			c->rcid = ropen[i].rcid;
			c->opened_by_remote = 1;
		}
	send_open(c);
	uint64_t end = now_ms() + timeout_ms;
	while (now_ms() < end && !(c->open_acked && c->opened_by_remote))
		link_poll(10);
	printf("glink: %s %s (ack %d, remote open %d, rcid %u)\n", name,
	       c->open_acked && c->opened_by_remote ? "open" : "NOT open", c->open_acked, c->opened_by_remote, c->rcid);
	return c->open_acked && c->opened_by_remote ? ch : -1;
}

/* the first such channel (APR): 0 once open */
int link_aux_open(const char *name, void (*rx)(const uint8_t *d, uint32_t n), unsigned timeout_ms)
{
	return link_chan_open(name, rx, timeout_ms) == 1 ? 0 : -1;
}

static int find_intent(struct chan *c, uint32_t len)
{
	int best = -1;
	for (int i = 0; i < c->nrintent; i++)
		if (!c->rintent[i].busy && c->rintent[i].size >= len &&
		    (best < 0 || c->rintent[i].size < c->rintent[best].size))
			best = i;
	return best;
}

/* One packet into one of the remote's intents (requested if none fits), in chunks of 8K as Linux does. */
static int chan_send(struct chan *c, const void *data, uint32_t len)
{
	uint64_t start = now_ms(), end = start + 3000;
	int i, asked = 0;
	while ((i = find_intent(c, len)) < 0) {
		if (!asked || (c->intent_req_acked && asked)) {
			if (asked > 3)
				goto fail;
			c->intent_req_acked = 0;
			if (c == &chans[0])
				link_stats[2]++;
			glink_send(GLINK_CMD_RX_INTENT_REQ, (uint16_t)c->lcid, len, NULL, 0);
			asked++;
		}
		if (now_ms() > end)
			goto fail;
		link_poll(1);
	}
	if (c == &chans[0])
		link_stats[3] += (unsigned)(now_ms() - start);
	c->rintent[i].busy = 1;
	if (verbose_link > 1)
		LOG("glink: > TX %u bytes in iid %u (size %u)\n", len, c->rintent[i].iid, c->rintent[i].size);
	const uint8_t *d = data;
	for (uint32_t off = 0; off < len;) {
		uint32_t chunk = len - off > 8192 ? 8192 : len - off;
		uint8_t b[8 + 8192];
		uint32_t hdr[2] = { chunk, len - off - chunk };
		memcpy(b, hdr, 8);
		memcpy(b + 8, d + off, chunk);
		while (glink_send(off ? GLINK_CMD_TX_DATA_CONT : GLINK_CMD_TX_DATA, (uint16_t)c->lcid, c->rintent[i].iid,
				  b, 8 + chunk)) {
			if (now_ms() > end)
				goto fail;
			link_poll(1);
		}
		off += chunk;
	}
	return 0;
fail:
	printf("glink: %s: cannot send %u bytes (intents %d)\n", c->name, len, c->nrintent);
	return -1;
}

int link_send(const void *data, uint32_t len)
{
	return chan_send(&chans[0], data, len);
}

int link_aux_send(const void *data, uint32_t len)
{
	return chans[1].name ? chan_send(&chans[1], data, len) : -1;
}

int link_chan_send(int ch, const void *data, uint32_t len)
{
	return ch >= 1 && ch < NCHAN && chans[ch].name ? chan_send(&chans[ch], data, len) : -1;
}

/* ---- QRTR ---- */

static void handle_data(const uint8_t *d, uint32_t n)
{
	struct qrtr_hdr hd;
	if (n < sizeof(hd)) {
		LOG("qrtr: short packet %u\n", n);
		return;
	}
	memcpy(&hd, d, sizeof(hd));
	if (hd.version != 1) {
		LOG("qrtr: version %u\n", hd.version);
		return;
	}
	if (qrtr_cb)
		qrtr_cb(&hd, d + sizeof(hd), n - sizeof(hd) < hd.size ? n - sizeof(hd) : hd.size);
}

int qrtr_send(uint32_t type, uint32_t src_port, uint32_t dst_node, uint32_t dst_port,
	      const void *payload, uint32_t len)
{
	static uint8_t b[65536 + 64];
	struct qrtr_hdr hd = {
		.version = 1, .type = type, .src_node = QRTR_NODE_APPS, .src_port = src_port,
		.confirm_rx = 0, .size = len, .dst_node = dst_node, .dst_port = dst_port,
	};
	uint32_t padded = (len + 3) & ~3u;
	if (sizeof(hd) + padded > sizeof(b))
		return -1;
	memset(b + sizeof(hd) + len, 0, padded - len);
	memcpy(b, &hd, sizeof(hd));
	memcpy(b + sizeof(hd), payload, len);
	return link_send(b, sizeof(hd) + padded);
}

/* the node our NEW_SERVER announcements go to: the modem (0); adspd sets the ADSP's node from its HELLO */
uint32_t qrtr_remote_node = QRTR_NODE_MODEM;

int qrtr_new_server(uint32_t service, uint32_t version, uint32_t instance, uint32_t port)
{
	uint32_t pkt[5] = { QRTR_TYPE_NEW_SERVER, service, (version & 0xff) | (instance << 8), QRTR_NODE_APPS, port };
	return qrtr_send(QRTR_TYPE_NEW_SERVER, QRTR_PORT_CTRL, qrtr_remote_node, QRTR_PORT_CTRL, pkt, sizeof(pkt));
}

/* After a packet with confirm_rx: tell the sender it may go on (Linux qrtr_port_post: RESUME_TX). */
int qrtr_resume_tx(const struct qrtr_hdr *h)
{
	/* struct qrtr_ctrl_pkt: cmd, then client { node, port } (the union's first two words) */
	uint32_t pkt[5] = { QRTR_TYPE_RESUME_TX, h->dst_node, h->dst_port, 0, 0 };
	return qrtr_send(QRTR_TYPE_RESUME_TX, h->dst_port, h->src_node, h->src_port, pkt, sizeof(pkt));
}
