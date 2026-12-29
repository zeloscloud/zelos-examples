/*
 * The MMS core driven by hand: bytes in, TPKTs out, time injected. The
 * transport and association requests are a client's, as captured; the other
 * vectors are the layouts of ISO 9506-2 and IEC 61850-8-1.
 */

#include <zelos/mms.h>

#include <errno.h>
#include <string.h>

#include <zephyr/ztest.h>

/* The values read() fills. */
enum {
	BEH,
	IND,
	IND_Q,
	VOL,
	VALUES,
};

static union zelos_mms_value values[VALUES];

static void read_values(union zelos_mms_value *out)
{
	memcpy(out, values, sizeof(values));
}

static const struct zelos_mms_leaf leaves[] = {
	{"LLN0", "ST", "Beh$stVal", ZELOS_MMS_ENUM, BEH},
	{"LLN0", "ST", "Beh$q", ZELOS_MMS_QUALITY, ZELOS_MMS_NO_VALUE},
	{"LLN0", "ST", "Beh$t", ZELOS_MMS_TIME, ZELOS_MMS_NO_VALUE},
	{"GGIO1", "ST", "Ind1$stVal", ZELOS_MMS_BOOLEAN, IND},
	{"GGIO1", "ST", "Ind1$q", ZELOS_MMS_QUALITY, IND_Q},
	{"GGIO1", "ST", "Ind1$t", ZELOS_MMS_TIME, ZELOS_MMS_NO_VALUE},
	{"MMXU1", "MX", "Vol$mag$f", ZELOS_MMS_FLOAT32, VOL},
	{"MMXU1", "MX", "Vol$q", ZELOS_MMS_QUALITY, ZELOS_MMS_NO_VALUE},
	{"MMXU1", "MX", "Vol$t", ZELOS_MMS_TIME, ZELOS_MMS_NO_VALUE},
};

/* Ind1.stVal, Ind1.q, Vol.mag.f. */
static const uint8_t members[] = {3, 4, 6};
static const struct zelos_mms_data_set data_sets[] = {{"LLN0$ds", members, 3}};

enum {
	BRCB,
	URCB,
};

static const struct zelos_mms_rcb rcbs[] = {
	{"LLN0", "brcb01", true, 0, 1},
	{"LLN0", "urcb01", false, 0, 1},
};

static const struct zelos_mms_model model = {
	.ld = "IED",
	.vendor = "V",
	.name = "M",
	.revision = "1",
	.leaves = leaves,
	.leaf_count = ARRAY_SIZE(leaves),
	.data_sets = data_sets,
	.data_set_count = ARRAY_SIZE(data_sets),
	.rcbs = rcbs,
	.rcb_count = ARRAY_SIZE(rcbs),
	.value_count = VALUES,
	.read = read_values,
};

/* What the core did: per socket, each session message whole, and whether it closed. */
#define MESSAGES 48
static uint8_t sent[ZELOS_MMS_SOCKETS][MESSAGES][ZELOS_MMS_FRAME_MAX];
static size_t sent_len[ZELOS_MMS_SOCKETS][MESSAGES];
static int sends[ZELOS_MMS_SOCKETS];
static int tpkts[ZELOS_MMS_SOCKETS];
static size_t partial[ZELOS_MMS_SOCKETS];
static bool closed[ZELOS_MMS_SOCKETS];

/* Joins the data TPDUs of a message; any other TPDU is a message as it is. */
static bool fake_send(void *ctx, int s, const uint8_t *data, size_t len)
{
	uint8_t *m = sent[s][sends[s]];
	const bool dt = data[5] == 0xF0;
	const size_t skip = dt ? 7 : 0;

	ARG_UNUSED(ctx);
	zassert_true(sends[s] < MESSAGES && len >= 7 && data[0] == 3);
	zassert_equal((size_t)data[2] << 8 | data[3], len, "TPKT length");
	tpkts[s]++;
	memcpy(&m[partial[s]], data + skip, len - skip);
	partial[s] += len - skip;
	if (!dt || (data[6] & 0x80) != 0) {
		sent_len[s][sends[s]++] = partial[s];
		partial[s] = 0;
	}
	return true;
}

static void fake_close(void *ctx, int s)
{
	ARG_UNUSED(ctx);
	closed[s] = true;
}

static const struct zelos_mms_ops ops = {fake_send, fake_close};
static struct zelos_mms_core mms;
static int64_t now;
static uint8_t invoke_id;

static const uint8_t peer[] = {10, 0, 0, 1};
static const uint8_t other[] = {10, 0, 0, 2};

/* A client's connection request: TPDU size 1024, TSAPs 0001. */
static const uint8_t cr[] = {0x03, 0x00, 0x00, 0x16, 0x11, 0xE0, 0x00, 0x00, 0x00, 0x01, 0x00,
			     0xC0, 0x01, 0x0A, 0xC2, 0x02, 0x00, 0x01, 0xC1, 0x02, 0x00, 0x01};

/*
 * Its association: session CONNECT, presentation CP (ACSE as context 1, MMS as
 * context 3), AARQ, MMS initiate-Request proposing a PDU of 65000.
 */
static const uint8_t association[] = {
	0x03, 0x00, 0x00, 0xBB, 0x02, 0xF0, 0x80, 0x0D, 0xB2, 0x05, 0x06, 0x13, 0x01, 0x00, 0x16,
	0x01, 0x02, 0x14, 0x02, 0x00, 0x02, 0x33, 0x02, 0x00, 0x01, 0x34, 0x02, 0x00, 0x01, 0xC1,
	0x9C, 0x31, 0x81, 0x99, 0xA0, 0x03, 0x80, 0x01, 0x01, 0xA2, 0x81, 0x91, 0x81, 0x04, 0x00,
	0x00, 0x00, 0x01, 0x82, 0x04, 0x00, 0x00, 0x00, 0x01, 0xA4, 0x23, 0x30, 0x0F, 0x02, 0x01,
	0x01, 0x06, 0x04, 0x52, 0x01, 0x00, 0x01, 0x30, 0x04, 0x06, 0x02, 0x51, 0x01, 0x30, 0x10,
	0x02, 0x01, 0x03, 0x06, 0x05, 0x28, 0xCA, 0x22, 0x02, 0x01, 0x30, 0x04, 0x06, 0x02, 0x51,
	0x01, 0x61, 0x5E, 0x30, 0x5C, 0x02, 0x01, 0x01, 0xA0, 0x57, 0x60, 0x55, 0xA1, 0x07, 0x06,
	0x05, 0x28, 0xCA, 0x22, 0x02, 0x03, 0xA2, 0x07, 0x06, 0x05, 0x29, 0x01, 0x87, 0x67, 0x01,
	0xA3, 0x03, 0x02, 0x01, 0x0C, 0xA6, 0x06, 0x06, 0x04, 0x29, 0x01, 0x87, 0x67, 0xA7, 0x03,
	0x02, 0x01, 0x0C, 0xBE, 0x2F, 0x28, 0x2D, 0x02, 0x01, 0x03, 0xA0, 0x28, 0xA8, 0x26, 0x80,
	0x03, 0x00, 0xFD, 0xE8, 0x81, 0x01, 0x05, 0x82, 0x01, 0x05, 0x83, 0x01, 0x0A, 0xA4, 0x16,
	0x80, 0x01, 0x01, 0x81, 0x03, 0x05, 0xF1, 0x00, 0x82, 0x0C, 0x03, 0xEE, 0x1C, 0x00, 0x00,
	0x04, 0x08, 0x00, 0x00, 0x79, 0xEF, 0x18,
};
/* Where the proposed PDU size is in it. */
#define ASSOCIATION_PDU_SIZE 152

/* Header size of the BER TLV at p, its content length in *len. */
static size_t tl(const uint8_t *p, size_t *len)
{
	if (p[1] < 0x80) {
		*len = p[1];
		return 2;
	}
	if (p[1] == 0x81) {
		*len = p[2];
		return 3;
	}
	*len = (size_t)p[2] << 8 | p[3];
	return 4;
}

/* The MMS PDU of the i-th message sent on socket s: under data transfer, context 3. */
static const uint8_t *pdu(int s, int i, size_t *len)
{
	static const uint8_t data_transfer[] = {0x01, 0x00, 0x01, 0x00};
	const uint8_t *p = sent[s][i];

	zassert_true(i < sends[s], "message %d of %d", i, sends[s]);
	zassert_mem_equal(p, data_transfer, 4);
	p += 4;
	zassert_equal(p[0], 0x61);
	p += tl(p, len);
	zassert_equal(p[0], 0x30);
	p += tl(p, len);
	zassert_mem_equal(p, ((uint8_t[]){0x02, 0x01, 0x03, 0xA0}), 4);
	p += 3;
	p += tl(p, len);
	zassert_equal_ptr(p + *len, &sent[s][i][sent_len[s][i]], "PDU ends with the message");
	return p;
}

/* Into the PDU: the content of the TLVs with these tags, each inside the one before. */
static const uint8_t *inside(const uint8_t *p, size_t *len, const uint8_t *tags, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		const uint8_t *end = p + *len;

		while (p < end && p[0] != tags[i]) {
			size_t skip;

			p += tl(p, &skip);
			p += skip;
		}
		zassert_true(p < end, "no tag 0x%02x", tags[i]);
		p += tl(p, len);
	}
	return p;
}

/* The last PDU sent on s is exactly these bytes. */
#define PDU(s, ...)                                                                                \
	do {                                                                                       \
		const uint8_t want_[] = {__VA_ARGS__};                                             \
		size_t len_;                                                                       \
		const uint8_t *got_ = pdu(s, sends[s] - 1, &len_);                                 \
		zassert_equal(len_, sizeof(want_), "length %zu", len_);                            \
		zassert_mem_equal(got_, want_, sizeof(want_));                                     \
	} while (0)

/* The access results of message i on s, a report: unconfirmed, informationReport on RPT. */
static const uint8_t *report(int s, int i, size_t *len)
{
	const uint8_t *p = pdu(s, i, len);
	size_t n = *len;

	zassert_mem_equal(inside(p, &n, (uint8_t[]){0xA3, 0xA0, 0xA1}, 3),
			  ((uint8_t[]){0x80, 0x03, 'R', 'P', 'T'}), 5);
	return inside(p, len, (uint8_t[]){0xA3, 0xA0, 0xA0}, 3);
}

#define REPORT(s, i, ...)                                                                          \
	do {                                                                                       \
		const uint8_t want_[] = {__VA_ARGS__};                                             \
		size_t len_;                                                                       \
		const uint8_t *got_ = report(s, i, &len_);                                         \
		zassert_equal(len_, sizeof(want_), "length %zu", len_);                            \
		zassert_mem_equal(got_, want_, sizeof(want_));                                     \
	} while (0)

/* Message i on s, the response to a read or a write, has exactly these results. */
#define RESULTS_AT(s, i, service, ...)                                                             \
	do {                                                                                       \
		const uint8_t want_[] = {__VA_ARGS__};                                             \
		size_t len_;                                                                       \
		const uint8_t *got_ = pdu(s, i, &len_);                                            \
		got_ = (service) == 0xA4 ? inside(got_, &len_, (uint8_t[]){0xA1, 0xA4, 0xA1}, 3)   \
					 : inside(got_, &len_, (uint8_t[]){0xA1, 0xA5}, 2);        \
		zassert_equal(len_, sizeof(want_), "length %zu", len_);                            \
		zassert_mem_equal(got_, want_, sizeof(want_));                                     \
	} while (0)
#define RESULTS(s, service, ...) RESULTS_AT(s, sends[s] - 1, service, __VA_ARGS__)

/* Bytes from the client, feed_step at a time. */
static size_t feed_step = SIZE_MAX;

static void feed(int s, const uint8_t *data, size_t len)
{
	while (len > 0) {
		const size_t n = MIN(len, feed_step);

		zelos_mms_core_receive(&mms, s, data, n, now);
		data += n;
		len -= n;
	}
}

/* A session message from the client, as data TPDUs of at most chunk bytes. */
static void tsdu(int s, const uint8_t *data, size_t len, size_t chunk)
{
	while (len > 0) {
		const size_t n = MIN(len, chunk);
		const uint8_t tpkt[7] = {0x03, 0x00, (uint8_t)((7 + n) >> 8), (uint8_t)(7 + n),
					 0x02, 0xF0, n == len ? 0x80 : 0x00};

		feed(s, tpkt, sizeof(tpkt));
		feed(s, data, n);
		data += n;
		len -= n;
	}
}

static size_t put(uint8_t *out, uint8_t tag, const void *v, size_t n)
{
	zassert_true(n < 0x80);
	out[0] = tag;
	out[1] = (uint8_t)n;
	memcpy(&out[2], v, n);
	return 2 + n;
}

/* An MMS PDU from the client: data transfer, presentation context 3. */
static void request(int s, const uint8_t *req, size_t len)
{
	uint8_t m[256] = {0x01,
			  0x00,
			  0x01,
			  0x00,
			  0x61,
			  0x81,
			  (uint8_t)(len + 9),
			  0x30,
			  0x81,
			  (uint8_t)(len + 6),
			  0x02,
			  0x01,
			  0x03,
			  0xA0,
			  0x81,
			  (uint8_t)len};

	zassert_true(len + 16 <= sizeof(m));
	memcpy(&m[16], req, len);
	tsdu(s, m, 16 + len, SIZE_MAX);
}

#define REQUEST(s, ...)                                                                            \
	do {                                                                                       \
		const uint8_t req_[] = {__VA_ARGS__};                                              \
		request(s, req_, sizeof(req_));                                                    \
	} while (0)

/* A confirmed request of one service, with the next invokeID. */
static void confirmed(int s, uint8_t service, const uint8_t *arg, size_t len)
{
	uint8_t req[200] = {0xA0, (uint8_t)(3 + 2 + len), 0x02, 0x01, ++invoke_id};

	(void)put(&req[5], service, arg, len);
	request(s, req, 7 + len);
}

/* ObjectName, domain-specific: IED, item. */
static size_t object_name(uint8_t *out, const char *item)
{
	uint8_t name[80];
	size_t n = put(name, 0x1A, "IED", 3);

	n += put(&name[n], 0x1A, item, strlen(item));
	return put(out, 0xA1, name, n);
}

/* A variable list of one: SEQUENCE { name [0] ObjectName }. */
static size_t variable(uint8_t *out, const char *item)
{
	uint8_t name[90];
	uint8_t spec[90];
	size_t n = object_name(name, item);

	n = put(spec, 0xA0, name, n);
	return put(out, 0x30, spec, n);
}

static void read_items(int s, const char *const *items, size_t count)
{
	uint8_t list[160];
	uint8_t spec[170];
	uint8_t arg[180];
	size_t n = 0;

	for (size_t i = 0; i < count; i++) {
		n += variable(&list[n], items[i]);
	}
	n = put(spec, 0xA0, list, n);
	n = put(arg, 0xA1, spec, n);
	confirmed(s, 0xA4, arg, n);
}

static void read_item(int s, const char *item)
{
	read_items(s, &item, 1);
}

static void write_item(int s, const char *item, const uint8_t *data, size_t len)
{
	uint8_t list[100];
	uint8_t arg[150];
	size_t n = variable(list, item);

	n = put(arg, 0xA0, list, n);
	n += put(&arg[n], 0xA0, data, len);
	confirmed(s, 0xA5, arg, n);
}

/*
 * Write an attribute and expect success, or the DataAccessError code. The
 * response comes first; reports the write set going follow it.
 */
#define WRITE_ATTR(s, item, code, ...)                                                             \
	do {                                                                                       \
		const uint8_t data_[] = {__VA_ARGS__};                                             \
		const int at_ = sends[s];                                                          \
		write_item(s, item, data_, sizeof(data_));                                         \
		if ((code) < 0) {                                                                  \
			RESULTS_AT(s, at_, 0xA5, 0x81, 0x00);                                      \
		} else {                                                                           \
			RESULTS_AT(s, at_, 0xA5, 0x80, 0x01, (uint8_t)(code));                     \
		}                                                                                  \
	} while (0)

#define WRITTEN -1
#define TEMPORARILY_UNAVAILABLE 2
#define ACCESS_DENIED 3
#define NON_EXISTENT 10
#define VALUE_INVALID 11
#define B_TRUE 0x83, 0x01, 0xFF
#define B_FALSE 0x83, 0x01, 0x00

/* A client from address `from`, associated; pdu_size 0 leaves its proposal at 65000. */
static int associate(const uint8_t *from, uint16_t pdu_size)
{
	uint8_t m[sizeof(association)];
	const int s = zelos_mms_core_accept(&mms, from, 4, now);

	zassert_true(s >= 0);
	sends[s] = 0;
	tpkts[s] = 0;
	partial[s] = 0;
	closed[s] = false;
	memcpy(m, association, sizeof(m));
	if (pdu_size != 0) {
		m[ASSOCIATION_PDU_SIZE] = (uint8_t)(pdu_size >> 8);
		m[ASSOCIATION_PDU_SIZE + 1] = (uint8_t)pdu_size;
	}
	zelos_mms_core_receive(&mms, s, cr, sizeof(cr), now);
	zelos_mms_core_receive(&mms, s, m, sizeof(m), now);
	zassert_equal(mms.conn[s].state, ZELOS_MMS_ASSOCIATED);
	sends[s] = 0;
	return s;
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);
	memset(values, 0, sizeof(values));
	memset(sends, 0, sizeof(sends));
	memset(partial, 0, sizeof(partial));
	memset(closed, 0, sizeof(closed));
	feed_step = SIZE_MAX;
	now = 1000;
	invoke_id = 0;
	zassert_ok(zelos_mms_core_init(&mms, &model, 0, &ops, NULL));
}

ZTEST(mms, test_association)
{
	const int s = zelos_mms_core_accept(&mms, peer, sizeof(peer), now);

	/* Connection confirm: the peer's reference, ours, the size and TSAPs back. */
	zelos_mms_core_receive(&mms, s, cr, sizeof(cr), now);
	zassert_equal(sent_len[s][0], 22);
	zassert_mem_equal(sent[s][0], ((uint8_t[]){0x03, 0x00, 0x00, 0x16, 0x11, 0xD0, 0x00, 0x01,
						   0x00, 0x01, 0x00, 0xC0, 0x01, 0x0A, 0xC2, 0x02,
						   0x00, 0x01, 0xC1, 0x02, 0x00, 0x01}),
			  22);

	/*
	 * The association, split anywhere. ACCEPT: CPA with both contexts
	 * accepted in BER, AARE accepted, initiate-Response: PDU 1024, one
	 * request outstanding each way, nesting 10, version 1, CBB str2 vnam
	 * vlis, the services of the header.
	 */
	zelos_mms_core_receive(&mms, s, association, 100, now);
	zassert_equal(sends[s], 1);
	zelos_mms_core_receive(&mms, s, &association[100], sizeof(association) - 100, now);
	static const uint8_t accept[] = {
		0x0E, 0x81, 0x05, 0x06, 0x13, 0x01, 0x00, 0x16, 0x01, 0x02, 0x14, 0x02, 0x00, 0x02,
		0xC1, 0x73, 0x31, 0x71, 0xA0, 0x03, 0x80, 0x01, 0x01, 0xA2, 0x6A, 0x83, 0x04, 0x00,
		0x00, 0x00, 0x01, 0xA5, 0x12, 0x30, 0x07, 0x80, 0x01, 0x00, 0x81, 0x02, 0x51, 0x01,
		0x30, 0x07, 0x80, 0x01, 0x00, 0x81, 0x02, 0x51, 0x01, 0x61, 0x4E, 0x30, 0x4C, 0x02,
		0x01, 0x01, 0xA0, 0x47, 0x61, 0x45, 0xA1, 0x07, 0x06, 0x05, 0x28, 0xCA, 0x22, 0x02,
		0x03, 0xA2, 0x03, 0x02, 0x01, 0x00, 0xA3, 0x05, 0xA1, 0x03, 0x02, 0x01, 0x00, 0xBE,
		0x2E, 0x28, 0x2C, 0x02, 0x01, 0x03, 0xA0, 0x27, 0xA9, 0x25, 0x80, 0x02, 0x04, 0x00,
		0x81, 0x01, 0x01, 0x82, 0x01, 0x01, 0x83, 0x01, 0x0A, 0xA4, 0x16, 0x80, 0x01, 0x01,
		0x81, 0x03, 0x05, 0x61, 0x00, 0x82, 0x0C, 0x03, 0x4E, 0x08, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x01, 0x10,
	};

	zassert_equal(sent_len[s][1], sizeof(accept), "length %zu", sent_len[s][1]);
	zassert_mem_equal(sent[s][1], accept, sizeof(accept));
	zassert_equal(zelos_mms_core_clients(&mms), 1);
	zassert_equal(mms.conn[s].pdu_size, 1024);

	/* Conclude, then the session's FINISH: DISCONNECT with the release response, closed. */
	REQUEST(s, 0x8B, 0x00);
	PDU(s, 0x8C, 0x00);
	tsdu(s, (uint8_t[]){0x09, 0x00}, 2, SIZE_MAX);
	zassert_mem_equal(sent[s][3],
			  ((uint8_t[]){0x0A, 0x10, 0xC1, 0x0E, 0x61, 0x0C, 0x30, 0x0A, 0x02, 0x01,
				       0x01, 0xA0, 0x05, 0x63, 0x03, 0x80, 0x01, 0x00}),
			  18);
	zassert_true(closed[s]);
	zassert_equal(zelos_mms_core_clients(&mms), 0);
}

ZTEST(mms, test_read)
{
	const int s = associate(peer, 0);
	static const char *const three[] = {"MMXU1$MX$Vol$mag$f", "GGIO1$ST$Nope", "MMXU1"};

	/* A data object, IED/GGIO1$ST$Ind1: a structure of stVal, q (good) and t (not changed). */
	REQUEST(s, 0xA0, 0x23, 0x02, 0x01, 0x01, 0xA4, 0x1E, 0xA1, 0x1C, 0xA0, 0x1A, 0x30, 0x18,
		0xA0, 0x16, 0xA1, 0x14, 0x1A, 0x03, 'I', 'E', 'D', 0x1A, 0x0D, 'G', 'G', 'I', 'O',
		'1', '$', 'S', 'T', '$', 'I', 'n', 'd', '1');
	PDU(s, 0xA1, 0x1B, 0x02, 0x01, 0x01, 0xA4, 0x16, 0xA1, 0x14, 0xA2, 0x12, B_FALSE, 0x84,
	    0x03, 0x03, 0x00, 0x00, 0x91, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3F);

	/* It changes 1.5 s after boot, its quality to invalid: t is then, clock not synchronized.
	 */
	now = 1500;
	values[IND].boolean = true;
	values[IND_Q].quality = 0x4000;
	read_item(s, "GGIO1$ST$Ind1");
	RESULTS(s, 0xA4, 0xA2, 0x12, B_TRUE, 0x84, 0x03, 0x03, 0x40, 0x00, 0x91, 0x08, 0x00, 0x00,
		0x00, 0x01, 0x80, 0x00, 0x00, 0x3F);

	/* Several: a leaf, a name that does not exist, a logical node down to its leaves. */
	values[VOL].f32 = 12.5f;
	read_items(s, three, ARRAY_SIZE(three));
	RESULTS(s, 0xA4, 0x87, 0x05, 0x08, 0x41, 0x48, 0x00, 0x00, 0x80, 0x01, NON_EXISTENT, 0xA2,
		0x1C, 0xA2, 0x1A, 0xA2, 0x18, 0xA2, 0x07, 0x87, 0x05, 0x08, 0x41, 0x48, 0x00, 0x00,
		0x84, 0x03, 0x03, 0x00, 0x00, 0x91, 0x08, 0x00, 0x00, 0x00, 0x01, 0x80, 0x00, 0x00,
		0x3F);

	/* The data set as a named variable list: its members in order. */
	REQUEST(s, 0xA0, 0x19, 0x02, 0x01, 0x09, 0xA4, 0x14, 0xA1, 0x12, 0xA1, 0x10, 0xA1, 0x0E,
		0x1A, 0x03, 'I', 'E', 'D', 0x1A, 0x07, 'L', 'L', 'N', '0', '$', 'd', 's');
	RESULTS(s, 0xA4, B_TRUE, 0x84, 0x03, 0x03, 0x40, 0x00, 0x87, 0x05, 0x08, 0x41, 0x48, 0x00,
		0x00);

	/* The object's type: named components, a quality of up to 13 bits, a UTC time. */
	REQUEST(s, 0xA0, 0x1D, 0x02, 0x01, 0x0A, 0xA6, 0x18, 0xA0, 0x16, 0xA1, 0x14, 0x1A, 0x03,
		'I', 'E', 'D', 0x1A, 0x0D, 'G', 'G', 'I', 'O', '1', '$', 'S', 'T', '$', 'I', 'n',
		'd', '1');
	PDU(s, 0xA1, 0x2E, 0x02, 0x01, 0x0A, 0xA6, 0x29, 0x80, 0x01, 0x00, 0xA2, 0x24, 0xA2, 0x22,
	    0xA1, 0x20, 0x30, 0x0B, 0x80, 0x05, 's', 't', 'V', 'a', 'l', 0xA1, 0x02, 0x83, 0x00,
	    0x30, 0x08, 0x80, 0x01, 'q', 0xA1, 0x03, 0x84, 0x01, 0xF3, 0x30, 0x07, 0x80, 0x01, 't',
	    0xA1, 0x02, 0x91, 0x00);

	/* The data set's members: getNamedVariableListAttributes, not deletable. */
	REQUEST(s, 0xA0, 0x15, 0x02, 0x01, 0x0B, 0xAC, 0x10, 0xA1, 0x0E, 0x1A, 0x03, 'I', 'E', 'D',
		0x1A, 0x07, 'L', 'L', 'N', '0', '$', 'd', 's');
	PDU(s, 0xA1, 0x65, 0x02, 0x01, 0x0B, 0xAC, 0x60, 0x80, 0x01, 0x00, 0xA1, 0x5B, 0x30, 0x1E,
	    0xA0, 0x1C, 0xA1, 0x1A, 0x1A, 0x03, 'I', 'E', 'D', 0x1A, 0x13, 'G', 'G', 'I', 'O', '1',
	    '$', 'S', 'T', '$', 'I', 'n', 'd', '1', '$', 's', 't', 'V', 'a', 'l', 0x30, 0x1A, 0xA0,
	    0x18, 0xA1, 0x16, 0x1A, 0x03, 'I', 'E', 'D', 0x1A, 0x0F, 'G', 'G', 'I', 'O', '1', '$',
	    'S', 'T', '$', 'I', 'n', 'd', '1', '$', 'q', 0x30, 0x1D, 0xA0, 0x1B, 0xA1, 0x19, 0x1A,
	    0x03, 'I', 'E', 'D', 0x1A, 0x12, 'M', 'M', 'X', 'U', '1', '$', 'M', 'X', '$', 'V', 'o',
	    'l', '$', 'm', 'a', 'g', '$', 'f');
}

/* getNameList of the domain's named variables after `after`; the names' TLVs, more in *more. */
static const uint8_t *name_list(int s, const char *after, size_t *len, bool *more)
{
	uint8_t arg[100] = {0xA0, 0x03, 0x80, 0x01, 0x00, 0xA1, 0x05, 0x81, 0x03, 'I', 'E', 'D'};
	size_t n = 12;
	const uint8_t *p;
	const uint8_t *flag;
	size_t flag_len;

	if (after != NULL) {
		n += put(&arg[n], 0x82, after, strlen(after));
	}
	confirmed(s, 0xA1, arg, n);
	p = pdu(s, sends[s] - 1, len);
	flag_len = *len;
	flag = inside(p, &flag_len, (uint8_t[]){0xA1, 0xA1, 0x81}, 3);
	*more = flag[0] != 0;
	return inside(p, len, (uint8_t[]){0xA1, 0xA1, 0xA0}, 3);
}

ZTEST(mms, test_name_list)
{
	/* A PDU of 256: the list takes several pages. */
	const int s = associate(peer, 256);
	/* The first: every level once, in the model's order, as far as 256 bytes go. */
	static const char *const first[] = {
		"LLN0",
		"LLN0$ST",
		"LLN0$ST$Beh",
		"LLN0$ST$Beh$stVal",
		"LLN0$ST$Beh$q",
		"LLN0$ST$Beh$t",
		"LLN0$RP",
		"LLN0$RP$urcb01",
		"LLN0$RP$urcb01$RptID",
		"LLN0$RP$urcb01$RptEna",
		"LLN0$RP$urcb01$Resv",
		"LLN0$RP$urcb01$DatSet",
		"LLN0$RP$urcb01$ConfRev",
	};
	char after[ZELOS_MMS_NAME_MAX + 1] = "";
	uint8_t name[20];
	uint8_t arg[22];
	const uint8_t *p;
	size_t len;
	size_t n;
	bool more;
	int names = 0;
	int pages = 1;

	zassert_equal(mms.conn[s].pdu_size, 256);
	/*
	 * Request: class named variable, domain IED. Response: 215 bytes of
	 * names, then moreFollows.
	 */
	REQUEST(s, 0xA0, 0x11, 0x02, 0x01, 0x01, 0xA1, 0x0C, 0xA0, 0x03, 0x80, 0x01, 0x00, 0xA1,
		0x05, 0x81, 0x03, 'I', 'E', 'D');
	p = pdu(s, 0, &len);
	zassert_equal(len, 230);
	zassert_mem_equal(p,
			  ((uint8_t[]){0xA1, 0x81, 0xE3, 0x02, 0x01, 0x01, 0xA1, 0x81, 0xDD, 0xA0,
				       0x81, 0xD7}),
			  12);
	for (p += 12; names < (int)ARRAY_SIZE(first); p += 2 + p[1], names++) {
		zassert_equal(p[0], 0x1A);
		zassert_equal(p[1], strlen(first[names]));
		zassert_mem_equal(&p[2], first[names], p[1]);
	}
	zassert_mem_equal(p, ((uint8_t[]){0x81, 0x01, 0xFF}), 3);

	/* The pages after it, each continuing after the last name of the one before. */
	invoke_id = 1;
	strcpy(after, first[ARRAY_SIZE(first) - 1]);
	for (more = true; more; pages++) {
		const uint8_t *end;

		p = name_list(s, after, &len, &more);
		zassert_true(sent_len[s][sends[s] - 1] <= 256 + 19, "a page fits the PDU");
		for (end = p + len; p < end; p += 2 + p[1], names++) {
			memcpy(after, &p[2], p[1]);
			after[p[1]] = 0;
		}
	}
	/*
	 * LLN0 6, its unbuffered block 2 + 12 and buffered block 2 + 15, GGIO1 6,
	 * MMXU1 7; the last is the last leaf.
	 */
	zassert_equal(names, 50);
	zassert_true(pages >= 4);
	zassert_ok(strcmp(after, "MMXU1$MX$Vol$t"));

	/* An unknown continueAfter: service error, continuation-invalid. */
	(void)confirmed(s, 0xA1,
			(uint8_t[]){0xA0, 0x03, 0x80, 0x01, 0x00, 0xA1, 0x05, 0x81, 0x03, 'I', 'E',
				    'D', 0x82, 0x01, 'X'},
			15);
	PDU(s, 0xA2, 0x0A, 0x80, 0x01, invoke_id, 0xA2, 0x05, 0xA0, 0x03, 0x84, 0x01, 0x04);

	/* An answer larger than the PDU agreed, the type of LLN0: service error, pdu-size. */
	n = object_name(name, "LLN0");
	n = put(arg, 0xA0, name, n);
	confirmed(s, 0xA6, arg, n);
	PDU(s, 0xA2, 0x0A, 0x80, 0x01, invoke_id, 0xA2, 0x05, 0xA0, 0x03, 0x84, 0x01, 0x03);

	/* The VMD's domains, the domain's named variable lists, another domain. */
	confirmed(s, 0xA1, (uint8_t[]){0xA0, 0x03, 0x80, 0x01, 0x09, 0xA1, 0x02, 0x80, 0x00}, 9);
	PDU(s, 0xA1, 0x0F, 0x02, 0x01, invoke_id, 0xA1, 0x0A, 0xA0, 0x05, 0x1A, 0x03, 'I', 'E', 'D',
	    0x81, 0x01, 0x00);
	confirmed(s, 0xA1,
		  (uint8_t[]){0xA0, 0x03, 0x80, 0x01, 0x02, 0xA1, 0x05, 0x81, 0x03, 'I', 'E', 'D'},
		  12);
	PDU(s, 0xA1, 0x13, 0x02, 0x01, invoke_id, 0xA1, 0x0E, 0xA0, 0x09, 0x1A, 0x07, 'L', 'L', 'N',
	    '0', '$', 'd', 's', 0x81, 0x01, 0x00);
	confirmed(s, 0xA1,
		  (uint8_t[]){0xA0, 0x03, 0x80, 0x01, 0x00, 0xA1, 0x05, 0x81, 0x03, 'X', 'E', 'D'},
		  12);
	PDU(s, 0xA2, 0x0A, 0x80, 0x01, invoke_id, 0xA2, 0x05, 0xA0, 0x03, 0x82, 0x01, 0x01);
}

/* What every report of the unbuffered block starts with: RptID, then OptFlds as reported. */
#define URCB_ID                                                                                    \
	0x8A, 0x12, 'I', 'E', 'D', '/', 'L', 'L', 'N', '0', '$', 'R', 'P', '$', 'u', 'r', 'c',     \
		'b', '0', '1'
#define BRCB_ID                                                                                    \
	0x8A, 0x12, 'I', 'E', 'D', '/', 'L', 'L', 'N', '0', '$', 'B', 'R', '$', 'b', 'r', 'c',     \
		'b', '0', '1'
#define DAT_SET 0x8A, 0x0B, 'I', 'E', 'D', '/', 'L', 'L', 'N', '0', '$', 'd', 's'
/* Reasons for inclusion. */
#define DCHG 0x84, 0x02, 0x01, 0x40
#define QCHG 0x84, 0x02, 0x01, 0x20
#define INTEGRITY 0x84, 0x02, 0x01, 0x08
#define GI 0x84, 0x02, 0x01, 0x04
#define UNSIGNED(v) 0x86, 0x01, v

ZTEST(mms, test_unbuffered_reports)
{
	const int s = associate(peer, 0);

	/*
	 * Reserve; OptFlds sequence number, time stamp, reason, data set name,
	 * data reference, and the two a block without a buffer does not report;
	 * TrgOps all; integrity every second; enable; interrogate.
	 */
	WRITE_ATTR(s, "LLN0$RP$urcb01$Resv", WRITTEN, B_TRUE);
	WRITE_ATTR(s, "LLN0$RP$urcb01$OptFlds", WRITTEN, 0x84, 0x03, 0x06, 0x7F, 0x00);
	WRITE_ATTR(s, "LLN0$RP$urcb01$TrgOps", WRITTEN, 0x84, 0x02, 0x02, 0x6C);
	WRITE_ATTR(s, "LLN0$RP$urcb01$IntgPd", WRITTEN, 0x86, 0x02, 0x03, 0xE8);
	WRITE_ATTR(s, "LLN0$RP$urcb01$RptEna", WRITTEN, B_TRUE);
	sends[s] = 0;
	WRITE_ATTR(s, "LLN0$RP$urcb01$GI", WRITTEN, B_TRUE);
	zassert_equal(sends[s], 2);
	/* Every member: SqNum 0, the time 1 s into 1984-01-01, 3 inclusion bits. */
	REPORT(s, 1, URCB_ID, 0x84, 0x03, 0x06, 0x7C, 0x00, UNSIGNED(0), 0x8C, 0x06, 0x00, 0x00,
	       0x03, 0xE8, 0x00, 0x00, DAT_SET, 0x84, 0x02, 0x05, 0xE0, 0x8A, 0x17, 'I', 'E', 'D',
	       '/', 'G', 'G', 'I', 'O', '1', '$', 'S', 'T', '$', 'I', 'n', 'd', '1', '$', 's', 't',
	       'V', 'a', 'l', 0x8A, 0x13, 'I', 'E', 'D', '/', 'G', 'G', 'I', 'O', '1', '$', 'S',
	       'T', '$', 'I', 'n', 'd', '1', '$', 'q', 0x8A, 0x16, 'I', 'E', 'D', '/', 'M', 'M',
	       'X', 'U', '1', '$', 'M', 'X', '$', 'V', 'o', 'l', '$', 'm', 'a', 'g', '$', 'f',
	       B_FALSE, 0x84, 0x03, 0x03, 0x00, 0x00, 0x87, 0x05, 0x08, 0x00, 0x00, 0x00, 0x00, GI,
	       GI, GI);

	/* The data references off: shorter reports from here. */
	WRITE_ATTR(s, "LLN0$RP$urcb01$RptEna", WRITTEN, B_FALSE);
	WRITE_ATTR(s, "LLN0$RP$urcb01$OptFlds", WRITTEN, 0x84, 0x03, 0x06, 0x78, 0x00);
	WRITE_ATTR(s, "LLN0$RP$urcb01$RptEna", WRITTEN, B_TRUE);
	sends[s] = 0;

	/* A value changes: that member alone, data change. SqNum starts over. */
	now = 1200;
	values[IND].boolean = true;
	zelos_mms_core_poke(&mms, now);
	zassert_equal(sends[s], 1);
	REPORT(s, 0, URCB_ID, 0x84, 0x03, 0x06, 0x78, 0x00, UNSIGNED(0), 0x8C, 0x06, 0x00, 0x00,
	       0x04, 0xB0, 0x00, 0x00, DAT_SET, 0x84, 0x02, 0x05, 0x80, B_TRUE, DCHG);

	/* A quality changes: quality change. */
	values[IND_Q].quality = 0xC000;
	zelos_mms_core_poke(&mms, now);
	REPORT(s, 1, URCB_ID, 0x84, 0x03, 0x06, 0x78, 0x00, UNSIGNED(1), 0x8C, 0x06, 0x00, 0x00,
	       0x04, 0xB0, 0x00, 0x00, DAT_SET, 0x84, 0x02, 0x05, 0x40, 0x84, 0x03, 0x03, 0xC0,
	       0x00, QCHG);

	/* Integrity: a period after enabling, not before; every member. */
	zassert_equal(zelos_mms_core_tick(&mms, 1999), 2000);
	zassert_equal(sends[s], 2);
	now = 2000;
	zassert_equal(zelos_mms_core_tick(&mms, now), 3000);
	REPORT(s, 2, URCB_ID, 0x84, 0x03, 0x06, 0x78, 0x00, UNSIGNED(2), 0x8C, 0x06, 0x00, 0x00,
	       0x07, 0xD0, 0x00, 0x00, DAT_SET, 0x84, 0x02, 0x05, 0xE0, B_TRUE, 0x84, 0x03, 0x03,
	       0xC0, 0x00, 0x87, 0x05, 0x08, 0x00, 0x00, 0x00, 0x00, INTEGRITY, INTEGRITY,
	       INTEGRITY);

	/* A trigger that is off reports nothing: quality change without its bit. */
	WRITE_ATTR(s, "LLN0$RP$urcb01$RptEna", WRITTEN, B_FALSE);
	WRITE_ATTR(s, "LLN0$RP$urcb01$TrgOps", WRITTEN, 0x84, 0x02, 0x02, 0x40);
	/* BufTm 100: changes within it go in one report, stamped with the first. */
	WRITE_ATTR(s, "LLN0$RP$urcb01$BufTm", WRITTEN, 0x86, 0x01, 0x64);
	WRITE_ATTR(s, "LLN0$RP$urcb01$RptEna", WRITTEN, B_TRUE);
	sends[s] = 0;
	values[IND_Q].quality = 0;
	values[IND].boolean = false;
	zassert_equal(zelos_mms_core_poke(&mms, now), 2100);
	now = 2050;
	values[VOL].f32 = 1.0f;
	zelos_mms_core_poke(&mms, now);
	zelos_mms_core_tick(&mms, 2099);
	zassert_equal(sends[s], 0);
	now = 2100;
	zelos_mms_core_tick(&mms, now);
	zassert_equal(sends[s], 1);
	REPORT(s, 0, URCB_ID, 0x84, 0x03, 0x06, 0x78, 0x00, UNSIGNED(0), 0x8C, 0x06, 0x00, 0x00,
	       0x07, 0xD0, 0x00, 0x00, DAT_SET, 0x84, 0x02, 0x05, 0xA0, B_FALSE, 0x87, 0x05, 0x08,
	       0x3F, 0x80, 0x00, 0x00, DCHG, DCHG);
	/* A member changing again within BufTm: the report waiting goes at once. */
	values[VOL].f32 = 2.0f;
	zelos_mms_core_poke(&mms, now);
	values[VOL].f32 = 3.0f;
	zelos_mms_core_poke(&mms, now);
	zassert_equal(sends[s], 2);
}

/* OptFlds as the buffered block reports them here: sequence number, BufOvfl, EntryID. */
#define BRCB_HEAD(sq) BRCB_ID, 0x84, 0x03, 0x06, 0x43, 0x00, UNSIGNED(sq)
#define ENTRY_ID(n) 0x89, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, n
#define EVERY 0x84, 0x02, 0x05, 0xE0
#define FIRST_ONLY 0x84, 0x02, 0x05, 0x80
#define BRCB_ITEM "LLN0$BR$brcb01$"

ZTEST(mms, test_buffered_resume)
{
	int a = associate(peer, 0);
	int b;

	WRITE_ATTR(a, BRCB_ITEM "ResvTms", WRITTEN, 0x85, 0x01, 0x05);
	WRITE_ATTR(a, BRCB_ITEM "OptFlds", WRITTEN, 0x84, 0x03, 0x06, 0x43, 0x00);
	WRITE_ATTR(a, BRCB_ITEM "RptEna", WRITTEN, B_TRUE);
	WRITE_ATTR(a, BRCB_ITEM "GI", WRITTEN, B_TRUE);
	sends[a] = 0;
	/* Entry 2 (the interrogation took EntryID 1): received. */
	values[IND].boolean = true;
	zelos_mms_core_poke(&mms, now);
	REPORT(a, 0, BRCB_HEAD(1), B_FALSE, ENTRY_ID(2), FIRST_ONLY, B_TRUE);

	/* The link drops; entries 3 and 4 are made with no client. */
	zelos_mms_core_close(&mms, a, now);
	zassert_true(closed[a]);
	values[IND].boolean = false;
	zelos_mms_core_poke(&mms, now);
	values[IND].boolean = true;
	zelos_mms_core_poke(&mms, now);

	/* Reserved 5 s for its owner's address: another address is refused meanwhile. */
	b = associate(other, 0);
	WRITE_ATTR(b, BRCB_ITEM "RptEna", TEMPORARILY_UNAVAILABLE, B_TRUE);
	a = associate(peer, 0);
	/* Owner, as the client reads it. */
	read_item(a, BRCB_ITEM "Owner");
	RESULTS(a, 0xA4, 0x89, 0x04, 10, 0, 0, 1);
	/* An EntryID never given is refused on that attribute, and changes nothing. */
	WRITE_ATTR(a, BRCB_ITEM "EntryID", VALUE_INVALID, ENTRY_ID(9));
	/* The last one received: exactly what was missed follows, in order, then the interrogation.
	 */
	WRITE_ATTR(a, BRCB_ITEM "EntryID", WRITTEN, ENTRY_ID(2));
	sends[a] = 0;
	WRITE_ATTR(a, BRCB_ITEM "RptEna", WRITTEN, B_TRUE);
	WRITE_ATTR(a, BRCB_ITEM "GI", WRITTEN, B_TRUE);
	zassert_equal(sends[a], 5, "two responses, three reports");
	REPORT(a, 1, BRCB_HEAD(0), B_FALSE, ENTRY_ID(3), FIRST_ONLY, B_FALSE);
	REPORT(a, 2, BRCB_HEAD(1), B_FALSE, ENTRY_ID(4), FIRST_ONLY, B_TRUE);
	REPORT(a, 4, BRCB_HEAD(2), B_FALSE, ENTRY_ID(5), EVERY, B_TRUE, 0x84, 0x03, 0x03, 0x00,
	       0x00, 0x87, 0x05, 0x08, 0x00, 0x00, 0x00, 0x00);
	/* The interrogation's own EntryID resumes too: nothing was missed after it. */
	WRITE_ATTR(a, BRCB_ITEM "RptEna", WRITTEN, B_FALSE);
	WRITE_ATTR(a, BRCB_ITEM "EntryID", WRITTEN, ENTRY_ID(5));
	WRITE_ATTR(a, BRCB_ITEM "RptEna", WRITTEN, B_TRUE);
	sends[a] = 0;
	zelos_mms_core_tick(&mms, now);
	zassert_equal(sends[a], 0);

	/* Writing a setting its own value keeps the buffer; a new value purges it. */
	WRITE_ATTR(a, BRCB_ITEM "RptEna", WRITTEN, B_FALSE);
	WRITE_ATTR(a, BRCB_ITEM "TrgOps", WRITTEN, 0x84, 0x02, 0x02, 0x64);
	WRITE_ATTR(a, BRCB_ITEM "EntryID", WRITTEN, ENTRY_ID(2));
	WRITE_ATTR(a, BRCB_ITEM "IntgPd", WRITTEN, 0x86, 0x02, 0x03, 0xE8);
	WRITE_ATTR(a, BRCB_ITEM "EntryID", VALUE_INVALID, ENTRY_ID(2));
	WRITE_ATTR(a, BRCB_ITEM "IntgPd", WRITTEN, 0x86, 0x01, 0x00);

	/*
	 * Entry 6 resumed from, then more changes than the ring holds while disabled: the
	 * oldest go unsent, BufOvfl says so once.
	 */
	values[IND].boolean = !values[IND].boolean;
	zelos_mms_core_poke(&mms, now);
	WRITE_ATTR(a, BRCB_ITEM "EntryID", WRITTEN, ENTRY_ID(6));
	for (int i = 0; i < ZELOS_MMS_ENTRIES + 1; i++) {
		values[IND].boolean = !values[IND].boolean;
		zelos_mms_core_poke(&mms, now);
	}
	sends[a] = 0;
	WRITE_ATTR(a, BRCB_ITEM "RptEna", WRITTEN, B_TRUE);
	/* ZELOS_MMS_BURST entries at a time: after the response, then per tick. */
	zassert_equal(sends[a], 1 + ZELOS_MMS_BURST);
	REPORT(a, 1, BRCB_HEAD(0), B_TRUE, ENTRY_ID(8), FIRST_ONLY, B_FALSE);
	REPORT(a, 2, BRCB_HEAD(1), B_FALSE, ENTRY_ID(9), FIRST_ONLY, B_TRUE);
	sends[a] = 0;
	zassert_equal(zelos_mms_core_tick(&mms, now), now, "more to send: again at once");
	zassert_equal(sends[a], ZELOS_MMS_BURST);
	while (zelos_mms_core_tick(&mms, now) == now) {
	}
	zassert_equal(sends[a], ZELOS_MMS_ENTRIES - ZELOS_MMS_BURST);

	/* Its client gone for good: free for anyone once ResvTms has passed. */
	WRITE_ATTR(a, BRCB_ITEM "ResvTms", TEMPORARILY_UNAVAILABLE, 0x85, 0x01, 0x05);
	WRITE_ATTR(a, BRCB_ITEM "RptEna", WRITTEN, B_FALSE);
	WRITE_ATTR(a, BRCB_ITEM "ResvTms", WRITTEN, 0x85, 0x01, 0x05);
	zelos_mms_core_close(&mms, a, now);
	zassert_equal(zelos_mms_core_tick(&mms, now), now + 5000);
	now += 4999;
	zelos_mms_core_tick(&mms, now);
	WRITE_ATTR(b, BRCB_ITEM "ResvTms", TEMPORARILY_UNAVAILABLE, 0x85, 0x01, 0x05);
	now += 1;
	zelos_mms_core_tick(&mms, now);
	WRITE_ATTR(b, BRCB_ITEM "ResvTms", WRITTEN, 0x85, 0x01, 0x05);
}

/* Enabled on s: the four entries held, oldest first, BufOvfl on the first. Disabled again. */
static void enable_sends_all(int s)
{
	sends[s] = 0;
	WRITE_ATTR(s, BRCB_ITEM "RptEna", WRITTEN, B_TRUE);
	zassert_equal(sends[s], 5, "the response, four reports");
	REPORT(s, 1, BRCB_HEAD(0), B_TRUE, ENTRY_ID(1), FIRST_ONLY, B_TRUE);
	REPORT(s, 2, BRCB_HEAD(1), B_FALSE, ENTRY_ID(2), FIRST_ONLY, B_FALSE);
	REPORT(s, 3, BRCB_HEAD(2), B_FALSE, ENTRY_ID(3), FIRST_ONLY, B_TRUE);
	REPORT(s, 4, BRCB_HEAD(3), B_FALSE, ENTRY_ID(4), FIRST_ONLY, B_FALSE);
	WRITE_ATTR(s, BRCB_ITEM "RptEna", WRITTEN, B_FALSE);
}

ZTEST(mms, test_buffered_plain_enable)
{
	int a = associate(peer, 0);
	int b;

	WRITE_ATTR(a, BRCB_ITEM "OptFlds", WRITTEN, 0x84, 0x03, 0x06, 0x43, 0x00);
	WRITE_ATTR(a, BRCB_ITEM "RptEna", WRITTEN, B_TRUE);
	sends[a] = 0;
	/* Entries 1 and 2: received. BufOvfl on the first report after an enable. */
	values[IND].boolean = true;
	zelos_mms_core_poke(&mms, now);
	values[IND].boolean = false;
	zelos_mms_core_poke(&mms, now);
	REPORT(a, 0, BRCB_HEAD(0), B_TRUE, ENTRY_ID(1), FIRST_ONLY, B_TRUE);
	REPORT(a, 1, BRCB_HEAD(1), B_FALSE, ENTRY_ID(2), FIRST_ONLY, B_FALSE);

	/* The link drops; entries 3 and 4 are made with no client. */
	zelos_mms_core_close(&mms, a, now);
	values[IND].boolean = true;
	zelos_mms_core_poke(&mms, now);
	values[IND].boolean = false;
	zelos_mms_core_poke(&mms, now);

	/* Enabled with no EntryID written: everything held, those received before too. */
	b = associate(other, 0);
	enable_sends_all(b);

	/* After the EntryID of the last one received: what followed it, no BufOvfl. */
	WRITE_ATTR(b, BRCB_ITEM "EntryID", WRITTEN, ENTRY_ID(2));
	sends[b] = 0;
	WRITE_ATTR(b, BRCB_ITEM "RptEna", WRITTEN, B_TRUE);
	zassert_equal(sends[b], 3, "the response, two reports");
	REPORT(b, 1, BRCB_HEAD(0), B_FALSE, ENTRY_ID(3), FIRST_ONLY, B_TRUE);
	REPORT(b, 2, BRCB_HEAD(1), B_FALSE, ENTRY_ID(4), FIRST_ONLY, B_FALSE);
	WRITE_ATTR(b, BRCB_ITEM "RptEna", WRITTEN, B_FALSE);

	/* That EntryID was for that enable alone. */
	enable_sends_all(b);
	/* Nor does it stand once a later one is refused, or is all zeros: the first entry held. */
	WRITE_ATTR(b, BRCB_ITEM "EntryID", WRITTEN, ENTRY_ID(2));
	WRITE_ATTR(b, BRCB_ITEM "EntryID", VALUE_INVALID, ENTRY_ID(9));
	enable_sends_all(b);
	WRITE_ATTR(b, BRCB_ITEM "EntryID", WRITTEN, ENTRY_ID(2));
	WRITE_ATTR(b, BRCB_ITEM "EntryID", WRITTEN, ENTRY_ID(0));
	enable_sends_all(b);
	/* Nor is it the next client's when the one that wrote it goes without enabling. */
	WRITE_ATTR(b, BRCB_ITEM "EntryID", WRITTEN, ENTRY_ID(2));
	zelos_mms_core_close(&mms, b, now);
	a = associate(peer, 0);
	enable_sends_all(a);
}

/* In boot 7: EntryID n, and the time of entry n, made n ms after 1 s. */
#define ID_7(n) 0x89, 0x08, 0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00, n
#define MADE(n) 0x8C, 0x06, 0x00, 0x00, 0x03, 0xE8 + (n), 0x00, 0x00
#define NO_ENTRY ENTRY_ID(0), 0x8C, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
/* One entry more than two bursts. */
#define HELD (2 * ZELOS_MMS_BURST + 1)

ZTEST(mms, test_buffered_entry_attributes)
{
	static const char *const entry[] = {BRCB_ITEM "EntryID", BRCB_ITEM "TimeofEntry"};
	int s;

	/* Boot 7, the upper half of every EntryID. Nothing held: both read zeros. */
	zassert_ok(zelos_mms_core_init(&mms, &model, 7, &ops, NULL));
	s = associate(peer, 0);
	read_items(s, entry, 2);
	RESULTS(s, 0xA4, NO_ENTRY);

	/* Not enabled: the newest entry held. */
	for (int n = 1; n <= HELD; n++) {
		values[IND].boolean = !values[IND].boolean;
		zelos_mms_core_poke(&mms, ++now);
	}
	read_items(s, entry, 2);
	RESULTS(s, 0xA4, ID_7(HELD), MADE(HELD));

	/* Enabled with OptFlds as they start: BufOvfl and EntryID in the report. */
	sends[s] = 0;
	WRITE_ATTR(s, BRCB_ITEM "RptEna", WRITTEN, B_TRUE);
	REPORT(s, 1, BRCB_ID, 0x84, 0x03, 0x06, 0x7B, 0x00, UNSIGNED(0), MADE(1), DAT_SET, B_TRUE,
	       ID_7(1), FIRST_ONLY, B_TRUE, DCHG);
	/*
	 * Enabled: the last entry sent. A burst goes whenever bytes come in: one after the
	 * enable, one before the read is answered, the last entry after it.
	 */
	read_items(s, entry, 2);
	RESULTS_AT(s, 1 + 2 * ZELOS_MMS_BURST, 0xA4, ID_7(HELD - 1), MADE(HELD - 1));
	/* A general interrogation takes an EntryID and is no entry. */
	WRITE_ATTR(s, BRCB_ITEM "GI", WRITTEN, B_TRUE);
	read_items(s, entry, 2);
	RESULTS(s, 0xA4, ID_7(HELD), MADE(HELD));

	/* Not enabled again: the same. Purged: none. */
	WRITE_ATTR(s, BRCB_ITEM "RptEna", WRITTEN, B_FALSE);
	read_items(s, entry, 2);
	RESULTS(s, 0xA4, ID_7(HELD), MADE(HELD));
	WRITE_ATTR(s, BRCB_ITEM "PurgeBuf", WRITTEN, B_TRUE);
	read_items(s, entry, 2);
	RESULTS(s, 0xA4, NO_ENTRY);
}

ZTEST(mms, test_refusals)
{
	const int a = associate(peer, 0);
	const int b = associate(other, 0);
	const int c = zelos_mms_core_accept(&mms, other, sizeof(other), now);

	/* A third client: transport connected, then the session refused (congestion), closed. */
	sends[c] = 0;
	closed[c] = false;
	zelos_mms_core_receive(&mms, c, cr, sizeof(cr), now);
	zelos_mms_core_receive(&mms, c, association, sizeof(association), now);
	zassert_equal(sent_len[c][1], 5);
	zassert_mem_equal(sent[c][1], ((uint8_t[]){0x0C, 0x03, 0x32, 0x01, 0x83}), 5);
	zassert_true(closed[c]);
	zassert_equal(zelos_mms_core_clients(&mms), 2);

	/* A block another client reserved or enabled: temporarily-unavailable, then free. */
	WRITE_ATTR(a, "LLN0$RP$urcb01$Resv", WRITTEN, B_TRUE);
	WRITE_ATTR(b, "LLN0$RP$urcb01$Resv", TEMPORARILY_UNAVAILABLE, B_TRUE);
	WRITE_ATTR(b, "LLN0$RP$urcb01$RptEna", TEMPORARILY_UNAVAILABLE, B_TRUE);
	WRITE_ATTR(a, "LLN0$RP$urcb01$RptEna", WRITTEN, B_TRUE);
	/* Enabled: its settings are refused to its own client too; some are never written. */
	WRITE_ATTR(a, "LLN0$RP$urcb01$IntgPd", TEMPORARILY_UNAVAILABLE, 0x86, 0x01, 0x64);
	WRITE_ATTR(a, "LLN0$RP$urcb01$SqNum", ACCESS_DENIED, 0x86, 0x01, 0x01);
	zelos_mms_core_close(&mms, a, now);
	WRITE_ATTR(b, "LLN0$RP$urcb01$RptEna", WRITTEN, B_TRUE);

	/* Only block attributes are written: a value is denied, a name unknown does not exist. */
	WRITE_ATTR(b, "GGIO1$ST$Ind1$stVal", ACCESS_DENIED, B_TRUE);
	WRITE_ATTR(b, "GGIO1$ST$Ind1", ACCESS_DENIED, B_TRUE);
	WRITE_ATTR(b, "GGIO1$ST$Nope", NON_EXISTENT, B_TRUE);
	WRITE_ATTR(b, "LLN0$RP$urcb01$RptEna", 7, 0x86, 0x01, 0x01);

	/* identify and status answer. */
	REQUEST(b, 0xA0, 0x05, 0x02, 0x01, 0x07, 0x82, 0x00);
	PDU(b, 0xA1, 0x0E, 0x02, 0x01, 0x07, 0xA2, 0x09, 0x80, 0x01, 'V', 0x81, 0x01, 'M', 0x82, 0x01,
	    '1');
	REQUEST(b, 0xA0, 0x06, 0x02, 0x01, 0x07, 0x80, 0x01, 0x00);
	PDU(b, 0xA1, 0x0B, 0x02, 0x01, 0x07, 0xA0, 0x06, 0x80, 0x01, 0x00, 0x81, 0x01, 0x00);
	/* Any other confirmed service (deleteNamedVariableList): rejected. A cancel too. */
	REQUEST(b, 0xA0, 0x05, 0x02, 0x01, 0x07, 0xAD, 0x00);
	PDU(b, 0xA4, 0x06, 0x80, 0x01, 0x07, 0x81, 0x01, 0x01);
	REQUEST(b, 0x85, 0x01, 0x07);
	PDU(b, 0xA4, 0x06, 0x80, 0x01, 0x07, 0x87, 0x01, 0x01);
}

ZTEST(mms, test_any_split_and_bad_input)
{
	/* A connection request for TPDUs of 128, no TSAPs. */
	static const uint8_t small_cr[] = {0x03, 0x00, 0x00, 0x0E, 0x09, 0xE0, 0x00,
					   0x00, 0x00, 0x07, 0x00, 0xC0, 0x01, 0x07};
	const int a = associate(peer, 0);
	int b = zelos_mms_core_accept(&mms, other, sizeof(other), now);
	int c;
	uint8_t whole[ZELOS_MMS_FRAME_MAX];
	size_t whole_len;

	/* The logical node LLN0 with both blocks: one data TPDU at 1024. */
	read_item(a, "LLN0");
	whole_len = sent_len[a][sends[a] - 1];
	memcpy(whole, sent[a][sends[a] - 1], whole_len);
	zassert_true(whole_len > 128);
	zassert_equal(tpkts[a], 3, "confirm, accept, one response");

	/*
	 * A client at 128, every byte on its own: its association in three
	 * data TPDUs, the same request, the same answer in TPDUs of at most 128.
	 */
	sends[b] = 0;
	tpkts[b] = 0;
	closed[b] = false;
	feed_step = 1;
	zelos_mms_core_receive(&mms, b, small_cr, sizeof(small_cr), now);
	zassert_mem_equal(sent[b][0],
			  ((uint8_t[]){0x03, 0x00, 0x00, 0x0E, 0x09, 0xD0, 0x00, 0x07, 0x00,
				       (uint8_t)(b + 1), 0x00, 0xC0, 0x01, 0x07}),
			  14);
	tsdu(b, &association[7], sizeof(association) - 7, 80);
	zassert_equal(mms.conn[b].state, ZELOS_MMS_ASSOCIATED);
	zassert_equal(sent_len[b][1], 131);
	zassert_equal(tpkts[b], 3, "confirm, accept in two");
	invoke_id = 0;
	tpkts[b] = 0;
	read_item(b, "LLN0");
	zassert_equal(sent_len[b][2], whole_len);
	zassert_mem_equal(sent[b][2], whole, whole_len);
	zassert_equal((size_t)tpkts[b], (whole_len + 124) / 125);
	feed_step = SIZE_MAX;

	/* A length that passes the end of its PDU: that connection closes, the other serves. */
	REQUEST(b, 0xA0, 0x10, 0x02, 0x01, 0x01, 0xA4, 0x7F);
	zassert_true(closed[b]);
	zassert_false(closed[a]);
	/* Not a TPKT at all. */
	b = zelos_mms_core_accept(&mms, other, sizeof(other), now);
	closed[b] = false;
	zelos_mms_core_receive(&mms, b, (const uint8_t *)"GET / HTTP/1.1\r\n", 16, now);
	zassert_true(closed[b]);
	/* A session message larger than any taken: closed before it is stored. */
	b = associate(other, 0);
	zelos_mms_core_receive(&mms, b, (uint8_t[]){0x03, 0x00, 0x10, 0x00, 0x02, 0xF0, 0x80}, 7,
			       now);
	zassert_true(closed[b]);
	read_item(a, "GGIO1$ST$Ind1$stVal");
	RESULTS(a, 0xA4, B_FALSE);

	/* Three sockets, no fourth. One that does not associate within 5 s is closed. */
	b = zelos_mms_core_accept(&mms, other, sizeof(other), now);
	c = zelos_mms_core_accept(&mms, other, sizeof(other), now);
	zassert_equal(zelos_mms_core_accept(&mms, other, sizeof(other), now), -1);
	closed[b] = false;
	zelos_mms_core_receive(&mms, b, cr, sizeof(cr), now);
	zassert_equal(zelos_mms_core_tick(&mms, now + 4999), now + 5000);
	zassert_false(closed[b]);
	zelos_mms_core_tick(&mms, now + 5000);
	zassert_true(closed[b] && closed[c]);
	zassert_false(closed[a]);
}

ZTEST(mms, test_data_objects)
{
	/* Ind1 and Vol whole: the value, q and t. */
	static const uint8_t whole[] = {3, 6};
	static const struct zelos_mms_data_set sets[] = {{"LLN0$ds", whole, 2, true}};
	/* 0x65000000 s UTC at 2000 ms: 0x014FF000 ms into day 0x38A3 from 1984-01-01. */
	const int64_t ahead = 0x65000000LL * 1000 - 2000;
	struct zelos_mms_model objects = model;
	int s;

	objects.data_sets = sets;
	zassert_ok(zelos_mms_core_init(&mms, &objects, 0, &ops, NULL));
	/* A synchronized clock, to the millisecond. */
	zelos_mms_core_clock(&mms, ahead, 0x0A);
	s = associate(peer, 0);
	/* Sequence number, time stamp, reason and data reference. */
	WRITE_ATTR(s, "LLN0$RP$urcb01$OptFlds", WRITTEN, 0x84, 0x03, 0x06, 0x74, 0x00);
	WRITE_ATTR(s, "LLN0$RP$urcb01$RptEna", WRITTEN, B_TRUE);
	sends[s] = 0;

	/* A value and its quality change: the object whole, named to it, both reasons, t then. */
	now = 2000;
	values[IND].boolean = true;
	values[IND_Q].quality = 0x4000;
	zelos_mms_core_poke(&mms, now);
	zassert_equal(sends[s], 1);
	REPORT(s, 0, URCB_ID, 0x84, 0x03, 0x06, 0x74, 0x00, UNSIGNED(0), 0x8C, 0x06, 0x01, 0x4F,
	       0xF0, 0x00, 0x38, 0xA3, 0x84, 0x02, 0x06, 0x80, 0x8A, 0x11, 'I', 'E', 'D', '/', 'G',
	       'G', 'I', 'O', '1', '$', 'S', 'T', '$', 'I', 'n', 'd', '1', 0xA2, 0x12, B_TRUE, 0x84,
	       0x03, 0x03, 0x40, 0x00, 0x91, 0x08, 0x65, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0A,
	       0x84, 0x02, 0x01, 0x60);

	/* The clock is lost: Ind1's t keeps the quality it was stamped with; Vol never changed. */
	zelos_mms_core_clock(&mms, ahead, ZELOS_MMS_NO_CLOCK);
	REQUEST(s, 0xA0, 0x19, 0x02, 0x01, 0x09, 0xA4, 0x14, 0xA1, 0x12, 0xA1, 0x10, 0xA1, 0x0E,
		0x1A, 0x03, 'I', 'E', 'D', 0x1A, 0x07, 'L', 'L', 'N', '0', '$', 'd', 's');
	RESULTS(s, 0xA4, 0xA2, 0x12, B_TRUE, 0x84, 0x03, 0x03, 0x40, 0x00, 0x91, 0x08, 0x65, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x0A, 0xA2, 0x18, 0xA2, 0x07, 0x87, 0x05, 0x08, 0x00,
		0x00, 0x00, 0x00, 0x84, 0x03, 0x03, 0x00, 0x00, 0x91, 0x08, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x3F);
}

ZTEST(mms, test_scan_period)
{
	struct zelos_mms_model scanned = model;
	int s;

	/* Without a poke the values are read every scan_ms, the first tick at once. */
	scanned.scan_ms = 100;
	zassert_ok(zelos_mms_core_init(&mms, &scanned, 0, &ops, NULL));
	s = associate(peer, 0);
	WRITE_ATTR(s, "LLN0$RP$urcb01$RptEna", WRITTEN, B_TRUE);
	zassert_equal(zelos_mms_core_tick(&mms, now), now + 100);
	sends[s] = 0;
	values[VOL].f32 = 5.0f;
	zelos_mms_core_tick(&mms, now + 99);
	zassert_equal(sends[s], 0);
	zelos_mms_core_tick(&mms, now + 100);
	zassert_equal(sends[s], 1);
}

ZTEST(mms, test_model_is_checked)
{
	/* Leaves of one logical node apart: not depth first. */
	static const struct zelos_mms_leaf apart[] = {
		{"GGIO1", "ST", "Ind1$stVal", ZELOS_MMS_BOOLEAN, IND},
		{"LLN0", "ST", "Beh$stVal", ZELOS_MMS_ENUM, BEH},
		{"GGIO1", "ST", "Ind2$stVal", ZELOS_MMS_BOOLEAN, IND},
	};
	struct zelos_mms_model bad = model;

	bad.leaves = apart;
	bad.leaf_count = ARRAY_SIZE(apart);
	bad.data_set_count = 0;
	bad.rcb_count = 0;
	zassert_equal(zelos_mms_core_init(&mms, &bad, 0, &ops, NULL), -EINVAL);
	/* A value index past the values. */
	bad = model;
	bad.value_count = VOL;
	zassert_equal(zelos_mms_core_init(&mms, &bad, 0, &ops, NULL), -EINVAL);
	/* A data object listed from its second leaf. */
	bad = model;
	bad.data_sets = &(const struct zelos_mms_data_set){"LLN0$ds", &members[1], 1, true};
	zassert_equal(zelos_mms_core_init(&mms, &bad, 0, &ops, NULL), -EINVAL);
}

ZTEST_SUITE(mms, NULL, NULL, before, NULL, NULL);
