/*
 * pd-mapper: the service registry locator (QMI service 0x40), which tells
 * the modem's PD framework which protection domains provide a service. The
 * table is the firmware's own .jsn files (vendor/firmware/modemuw.jsn and
 * the radio's modemr.jsn), as github.com/andersson/pd-mapper reads them.
 */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "link.h"
#include "pdmapper.h"
#include "qmi.h"

#define GET_DOMAIN_LIST	0x21
#define PFR		0x24	/* protection domain failure report */

static const struct { const char *service, *domain; uint32_t instance; } db[] = {
	{ "tms/servreg", "msm/modem/root_pd", 180 },
	{ "gps/gps_service", "msm/modem/root_pd", 180 },
	{ "tms/pdr_enabled", "msm/modem/root_pd", 180 },	/* miami modemr.jsn (asked for in log117) */
	{ "kernel/elf_loader", "msm/modem/wlan_pd", 180 },
	{ "tms/servreg", "msm/modem/wlan_pd", 180 },
	{ "wlan/fw", "msm/modem/wlan_pd", 180 },
};

/*
 * PDMAPPER_JSN_DIR (the audio build: /var/local/fw/adsp): the table comes from the firmware's .jsn files there
 * instead, read at start (sr_domain soc/domain/subdomain + qmi_instance_id, sr_service provider/service), as
 * andersson/pd-mapper does. The static table above stays the modem's.
 */
#define MAX_DYN 48
static struct { char service[48], domain[64]; uint32_t instance; } dyn[MAX_DYN];
static unsigned ndyn;

#ifdef PDMAPPER_JSN_DIR
static const char *json_val(const char *p, const char *key, char *out, size_t outsz)
{
	char k[40];
	snprintf(k, sizeof(k), "\"%s\"", key);
	const char *q = p ? strstr(p, k) : NULL;
	if (!q || !(q = strchr(q + strlen(k), ':')))
		return NULL;
	q++;
	while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')
		q++;
	size_t n = 0;
	if (*q == '"') {
		q++;
		while (*q && *q != '"' && n + 1 < outsz)
			out[n++] = *q++;
	} else {
		while (*q && (*q == '-' || (*q >= '0' && *q <= '9')) && n + 1 < outsz)
			out[n++] = *q++;
	}
	out[n] = 0;
	return q;
}

static void load_jsn(const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f)
		return;
	static char buf[16384];
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = 0;
	char soc[16] = "", dom[16] = "", sub[24] = "", inst[16] = "0", prov[24], svc[24];
	const char *d = strstr(buf, "\"sr_domain\"");
	json_val(d, "soc", soc, sizeof(soc));
	json_val(d, "domain", dom, sizeof(dom));
	json_val(d, "subdomain", sub, sizeof(sub));
	json_val(d, "qmi_instance_id", inst, sizeof(inst));
	const char *p = strstr(buf, "\"sr_service\"");
	while (p && (p = json_val(p, "provider", prov, sizeof(prov))) && (p = json_val(p, "service", svc, sizeof(svc)))) {
		if (ndyn >= MAX_DYN)
			break;
		snprintf(dyn[ndyn].service, sizeof(dyn[ndyn].service), "%s/%s", prov, svc);
		snprintf(dyn[ndyn].domain, sizeof(dyn[ndyn].domain), "%s/%s/%s", soc, dom, sub);
		dyn[ndyn].instance = (uint32_t)strtoul(inst, NULL, 0);
		printf("pd-mapper: %s -> %s (instance %u)\n", dyn[ndyn].service, dyn[ndyn].domain, dyn[ndyn].instance);
		ndyn++;
	}
}
#endif

int pdmapper_init(void)
{
#ifdef PDMAPPER_JSN_DIR
	DIR *dp = opendir(PDMAPPER_JSN_DIR);
	struct dirent *e;
	while (dp && (e = readdir(dp))) {
		size_t l = strlen(e->d_name);
		if (l > 4 && !strcmp(e->d_name + l - 4, ".jsn")) {
			char path[256];
			snprintf(path, sizeof(path), "%s/%s", PDMAPPER_JSN_DIR, e->d_name);
			load_jsn(path);
		}
	}
	if (dp)
		closedir(dp);
	if (!ndyn)
		printf("pd-mapper: no .jsn entries in %s\n", PDMAPPER_JSN_DIR);
#endif
	if (qrtr_new_server(PDMAPPER_SERVICE, 1, 1, PDMAPPER_PORT))
		return -1;
	printf("pd-mapper: serving at %u:%x\n", QRTR_NODE_APPS, PDMAPPER_PORT);
	return 0;
}

void pdmapper_handle(const struct qrtr_hdr *h, const uint8_t *d, uint32_t n)
{
	struct qmi_msg m;
	struct qmi_buf q;
	if (qmi_parse(d, n, &m) || m.type != QMI_REQUEST)
		return;
	qmi_start(&q, QMI_RESPONSE, m.txn, m.id);
	if (m.id == PFR) {
		/* a protection domain failed: the service name and the reason (the PD's SFR string) */
		uint16_t l1 = 0, l2 = 0;
		const uint8_t *svc = qmi_get(&m, 1, &l1), *why = qmi_get(&m, 2, &l2);
		printf("pd-mapper: PD FAILURE \"%.*s\": %.*s\n", svc ? l1 : 0, svc ? (const char *)svc : "",
		       why ? l2 : 0, why ? (const char *)why : "");
		qmi_tlv_result(&q, 0, 0);
	} else if (m.id != GET_DOMAIN_LIST) {
		qmi_dump(&m);
		qmi_tlv_result(&q, 1, 0x47);
	} else {
		uint16_t l = 0;
		const uint8_t *p = qmi_get(&m, 1, &l);
		char name[80] = { 0 };
		uint32_t offset = 0;
		if (p)
			memcpy(name, p, l < 79 ? l : 79);
		qmi_get_u32(&m, 0x10, &offset);
		/* domain_list[]: u8 count, then { u8 len + name, u32 instance, u8 valid, u32 data } */
		uint8_t list[512];
		size_t o = 1;
		uint16_t total = 0;
		unsigned nent = ndyn ? ndyn : sizeof(db) / sizeof(db[0]);
		for (unsigned i = 0; i < nent; i++) {
			const char *service = ndyn ? dyn[i].service : db[i].service;
			const char *domain = ndyn ? dyn[i].domain : db[i].domain;
			uint32_t instance = ndyn ? dyn[i].instance : db[i].instance;
			if (strcmp(service, name))
				continue;
			if (total++ < offset)
				continue;
			uint8_t nl = (uint8_t)strlen(domain);
			list[o++] = nl;
			memcpy(list + o, domain, nl);
			o += nl;
			memcpy(list + o, &instance, 4);
			o += 4;
			list[o++] = 0;
			memset(list + o, 0, 4);
			o += 4;
			list[0]++;
		}
		printf("pd-mapper: \"%s\" -> %u domain(s)\n", name, total);
		qmi_tlv_result(&q, 0, 0);
		qmi_tlv(&q, 0x10, &total, 2);
		uint16_t rev = 1;
		qmi_tlv(&q, 0x11, &rev, 2);
		qmi_tlv(&q, 0x12, list, (uint16_t)o);
	}
	qrtr_send(QRTR_TYPE_DATA, PDMAPPER_PORT, h->src_node, h->src_port, q.b, (uint32_t)qmi_finish(&q));
}
