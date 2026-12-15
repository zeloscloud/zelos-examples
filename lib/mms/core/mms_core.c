/*
 * MMS server core. No I/O: see include/zelos/mms.h. This file is the stack
 * under MMS (TPKT, class 0 transport, session, presentation, ACSE with the MMS
 * initiate); the services are in mms_service.c, the model's objects in
 * mms_model.c, the report control blocks in mms_report.c.
 */

#include "mms_internal.h"

#define ASSOCIATE_MS 5000

/* TPDU codes (ISO 8073) and the TPDU size parameter: 2^code octets. */
#define TPDU_CR 0xE0
#define TPDU_CC 0xD0
#define TPDU_DT 0xF0
#define TPDU_EOT 0x80
#define TPDU_SIZE 0xC0
#define TPDU_CODE_MIN 7
#define TPDU_CODE_MAX 11
/* TPKT header, then the data TPDU's. */
#define TPKT 4
#define DT_HEADER 7

/* Session SPDUs (ISO 8327) and parameters. */
#define SPDU_FINISH 0x09
#define SPDU_DISCONNECT 0x0A
#define SPDU_REFUSE 0x0C
#define SPDU_CONNECT 0x0D
#define SPDU_ACCEPT 0x0E
#define SESSION_USER_DATA 0xC1
#define SESSION_EXTENDED_USER_DATA 0xC2
/* SPM congestion at connect time. */
#define REFUSE_CONGESTION 0x83

#define INITIATE_REQUEST 0xA8
#define INITIATE_RESPONSE 0xA9

/* Abstract syntaxes: ACSE, and MMS (ISO 9506-2); the BER transfer syntax; MMS over ACSE. */
static const uint8_t acse_syntax[] = {0x52, 0x01, 0x00, 0x01};
static const uint8_t mms_syntax[] = {0x28, 0xCA, 0x22, 0x02, 0x01};
static const uint8_t ber_syntax[] = {0x51, 0x01};
static const uint8_t mms_context[] = {0x28, 0xCA, 0x22, 0x02, 0x03};

/*
 * ParameterSupportOptions str2, vnam, vlis, and ServiceSupportOptions
 * getNameList, read, write, getVariableAccessAttributes,
 * getNamedVariableListAttributes, informationReport, conclude.
 */
#define PARAMETER_CBB 0x61
static const uint8_t services[] = {3,    0x4E, 0x08, 0x00, 0x00, 0x00,
				   0x00, 0x00, 0x00, 0x00, 0x01, 0x10};
#define NESTING 10

uint8_t zelos_mms_core_clients(const struct zelos_mms_core *mms)
{
	uint8_t n = 0;

	for (int i = 0; i < ZELOS_MMS_SOCKETS; i++) {
		n += mms->conn[i].state == ZELOS_MMS_ASSOCIATED;
	}
	return n;
}

int zelos_mms_core_init(struct zelos_mms_core *mms, const struct zelos_mms_model *model,
			uint32_t boot, const struct zelos_mms_ops *ops, void *ctx)
{
	const int err = mms_model_check(model);

	if (err != 0) {
		return err;
	}
	memset(mms, 0, sizeof(*mms));
	mms->model = model;
	mms->ops = ops;
	mms->ctx = ctx;
	mms->time_quality = ZELOS_MMS_NO_CLOCK;
	/* The values at start, before any block looks at them: no change, no report. */
	mms_scan(mms);
	memset(mms->last.changed, 0, sizeof(mms->last.changed));
	mms_rcb_init(mms, boot);
	return 0;
}

void zelos_mms_core_clock(struct zelos_mms_core *mms, int64_t ahead, uint8_t quality)
{
	mms->ahead = ahead;
	mms->time_quality = quality;
}

int zelos_mms_core_accept(struct zelos_mms_core *mms, const uint8_t *peer, size_t peer_len,
			  int64_t now)
{
	for (int i = 0; i < ZELOS_MMS_SOCKETS; i++) {
		struct zelos_mms_conn *conn = &mms->conn[i];

		if (conn->state == ZELOS_MMS_FREE) {
			memset(conn, 0, sizeof(*conn));
			conn->state = ZELOS_MMS_OPEN;
			conn->deadline = now + ASSOCIATE_MS;
			conn->peer_len = (uint8_t)MMS_MIN(peer_len, sizeof(conn->peer));
			if (conn->peer_len > 0) {
				memcpy(conn->peer, peer, conn->peer_len);
			}
			return i;
		}
	}
	return -1;
}

static void close_now(struct zelos_mms_core *mms, int s)
{
	if (mms->conn[s].state == ZELOS_MMS_FREE) {
		return;
	}
	mms->ops->close(mms->ctx, s);
	mms->conn[s].state = ZELOS_MMS_FREE;
	mms_rcb_closed(mms, s);
}

void zelos_mms_core_close(struct zelos_mms_core *mms, int s, int64_t now)
{
	mms->now = now;
	close_now(mms, s);
}

/* A socket that closed while its answer was made gets nothing more. */
static void send(struct zelos_mms_core *mms, int s, const uint8_t *data, size_t len)
{
	if (mms->conn[s].state != ZELOS_MMS_FREE && !mms->ops->send(mms->ctx, s, data, len)) {
		close_now(mms, s);
	}
}

/*
 * Send the session message at p as data TPDUs of the negotiated size. Each
 * TPDU's header is written over the DT_HEADER bytes before its data: free
 * room before the first, bytes already sent before the others.
 */
static void transmit(struct zelos_mms_core *mms, int s, uint8_t *p, size_t len)
{
	const struct zelos_mms_conn *conn = &mms->conn[s];
	const size_t room = conn->tpdu_size - (DT_HEADER - TPKT);

	do {
		const size_t n = MMS_MIN(len, room);
		uint8_t *tpkt = p - DT_HEADER;

		tpkt[0] = 3;
		tpkt[1] = 0;
		tpkt[2] = (uint8_t)((DT_HEADER + n) >> 8);
		tpkt[3] = (uint8_t)(DT_HEADER + n);
		tpkt[4] = 2;
		tpkt[5] = TPDU_DT;
		tpkt[6] = n == len ? TPDU_EOT : 0;
		send(mms, s, tpkt, DT_HEADER + n);
		p += n;
		len -= n;
	} while (len > 0 && conn->state != ZELOS_MMS_FREE);
}

/* A BER tag and length before p; where they start. */
static uint8_t *wrap(uint8_t *p, uint8_t tag, size_t len)
{
	if (len >= 0x100) {
		*--p = (uint8_t)len;
		*--p = (uint8_t)(len >> 8);
		*--p = 0x82;
	} else if (len >= 0x80) {
		*--p = (uint8_t)len;
		*--p = 0x81;
	} else {
		*--p = (uint8_t)len;
	}
	*--p = tag;
	return p;
}

/* A session code and length before p: one octet, or 0xFF and two. */
static uint8_t *session_wrap(uint8_t *p, uint8_t code, size_t len)
{
	if (len >= 0xFF) {
		*--p = (uint8_t)len;
		*--p = (uint8_t)(len >> 8);
		*--p = 0xFF;
	} else {
		*--p = (uint8_t)len;
	}
	*--p = code;
	return p;
}

/* Presentation user data in context ctx around the len bytes at &out[ZELOS_MMS_HEAD]. */
static uint8_t *user_data(struct zelos_mms_core *mms, uint8_t ctx, size_t len)
{
	uint8_t *end = &mms->out[ZELOS_MMS_HEAD + len];
	uint8_t *p = wrap(&mms->out[ZELOS_MMS_HEAD], 0xA0, len);

	*--p = ctx;
	*--p = 1;
	*--p = 0x02;
	p = wrap(p, 0x30, (size_t)(end - p));
	return wrap(p, 0x61, (size_t)(end - p));
}

void mms_send_pdu(struct zelos_mms_core *mms, int s, size_t len)
{
	uint8_t *end = &mms->out[ZELOS_MMS_HEAD + len];
	uint8_t *p = user_data(mms, mms->conn[s].mms_ctx, len);

	/* Give tokens, then data transfer: both empty. */
	*--p = 0x00;
	*--p = 0x01;
	*--p = 0x00;
	*--p = 0x01;
	transmit(mms, s, p, (size_t)(end - p));
}

/* A session length at *p, which moves past it. */
static bool session_len(const uint8_t **p, const uint8_t *end, size_t *len)
{
	const uint8_t *q = *p;

	if (end - q < 1) {
		return false;
	}
	*len = *q++;
	if (*len == 0xFF) {
		if (end - q < 2) {
			return false;
		}
		*len = (size_t)q[0] << 8 | q[1];
		q += 2;
	}
	if ((size_t)(end - q) < *len) {
		return false;
	}
	*p = q;
	return true;
}

/* The user data of the session message in buf: its parameter 193 or 194. */
static bool session_user_data(const uint8_t *buf, size_t have, struct mms_tlv *data)
{
	const uint8_t *p = buf + 1;
	const uint8_t *end = buf + have;
	size_t len;

	if (have < 2 || !session_len(&p, end, &len)) {
		return false;
	}
	end = p + len;
	while (p < end) {
		const uint8_t code = *p++;

		if (!session_len(&p, end, &len)) {
			return false;
		}
		if (code == SESSION_USER_DATA || code == SESSION_EXTENDED_USER_DATA) {
			data->v = p;
			data->len = len;
			return true;
		}
		p += len;
	}
	return false;
}

/* A presentation context identifier: one octet, below 128. */
static bool context_id(const struct mms_tlv *in, uint8_t *id)
{
	struct mms_tlv t;

	if (!mms_find(in, 0x02, &t) || t.len != 1 || t.v[0] >= 0x80) {
		return false;
	}
	*id = t.v[0];
	return true;
}

static bool is_syntax(const struct mms_tlv *t, const uint8_t *oid, size_t len)
{
	return t->len == len && memcmp(t->v, oid, len) == 0;
}

/*
 * The session CONNECT in buf: a presentation CP, in it an ACSE AARQ, in it an
 * MMS initiate-Request. Answer ACCEPT with CPA, AARE and initiate-Response.
 * False: not understood, or its PDU size is too small.
 */
static bool associate(struct zelos_mms_core *mms, int s)
{
	/* ACCEPT's own parameters: version 2, no extended concatenation; duplex. */
	static const uint8_t accept[] = {0x05, 0x06, 0x13, 0x01, 0x00, 0x16,
					 0x01, 0x02, 0x14, 0x02, 0x00, 0x02};
	struct zelos_mms_conn *conn = &mms->conn[s];
	struct mms_enc e = {.buf = &mms->out[ZELOS_MMS_HEAD], .cap = ZELOS_MMS_PDU_SIZE};
	struct mms_tlv data;
	struct mms_tlv cp;
	struct mms_tlv normal;
	struct mms_tlv contexts;
	struct mms_tlv selector;
	struct mms_tlv t;
	struct mms_tlv initiate;
	struct mms_tlv detail;
	const uint8_t *p;
	const uint8_t *end;
	uint8_t *q;
	int64_t pdu_size = ZELOS_MMS_PDU_SIZE;
	int64_t calling = 1;
	int64_t called = 1;
	int64_t nesting = NESTING;
	uint8_t cbb = PARAMETER_CBB;
	bool acse = false;
	bool mms_found = false;

	if (!session_user_data(conn->buf, conn->have, &data)) {
		return false;
	}
	p = data.v;
	if (!mms_next(&p, data.v + data.len, &cp) || cp.tag != 0x31 ||
	    !mms_find(&cp, 0xA2, &normal) || !mms_find(&normal, 0xA4, &contexts)) {
		return false;
	}

	/* CPA: normal mode, the called selector back, a result for each context. */
	mms_begin(&e, 0x31);
	mms_begin(&e, 0xA0);
	mms_u8(&e, 0x80, 1);
	mms_end(&e);
	mms_begin(&e, 0xA2);
	if (mms_find(&normal, 0x82, &selector)) {
		mms_tlv(&e, 0x83, selector.v, selector.len);
	}
	mms_begin(&e, 0xA5);
	p = contexts.v;
	end = contexts.v + contexts.len;
	while (p < end) {
		struct mms_tlv context;
		struct mms_tlv syntax;
		uint8_t id;

		if (!mms_next(&p, end, &context) || !context_id(&context, &id) ||
		    !mms_find(&context, 0x06, &syntax)) {
			return false;
		}
		mms_begin(&e, 0x30);
		if (is_syntax(&syntax, acse_syntax, sizeof(acse_syntax))) {
			acse = true;
			conn->acse_ctx = id;
		} else if (is_syntax(&syntax, mms_syntax, sizeof(mms_syntax))) {
			mms_found = true;
			conn->mms_ctx = id;
		} else {
			/* Provider rejection: abstract syntax not supported. */
			mms_u8(&e, 0x80, 2);
			mms_u8(&e, 0x82, 1);
			mms_end(&e);
			continue;
		}
		mms_u8(&e, 0x80, 0);
		mms_tlv(&e, 0x81, ber_syntax, sizeof(ber_syntax));
		mms_end(&e);
	}
	mms_end(&e);

	/* Down to the initiate-Request: user data, PDV list, AARQ, user information, EXTERNAL. */
	if (!acse || !mms_found || !mms_find(&normal, 0x61, &t) || !mms_find(&t, 0x30, &t) ||
	    !mms_find(&t, 0xA0, &t) || !mms_find(&t, 0x60, &t) || !mms_find(&t, 0xBE, &t) ||
	    !mms_find(&t, 0x28, &t) || !mms_find(&t, 0xA0, &t) ||
	    !mms_find(&t, INITIATE_REQUEST, &initiate)) {
		return false;
	}
	/* Each limit: the lesser of the client's and the server's. */
	if (mms_find(&initiate, 0x80, &t) &&
	    (!mms_get_int(&t, &pdu_size) || pdu_size < ZELOS_MMS_PDU_MIN)) {
		return false;
	}
	if (!mms_find(&initiate, 0x81, &t) || !mms_get_int(&t, &calling) ||
	    !mms_find(&initiate, 0x82, &t) || !mms_get_int(&t, &called) || calling < 1 ||
	    called < 0) {
		return false;
	}
	if (mms_find(&initiate, 0x83, &t) && (!mms_get_int(&t, &nesting) || nesting < 0)) {
		return false;
	}
	if (mms_find(&initiate, 0xA4, &detail) && mms_find(&detail, 0x81, &t) && t.len >= 2) {
		cbb &= t.v[1];
	}
	conn->pdu_size = (uint16_t)MMS_MIN(pdu_size, ZELOS_MMS_PDU_SIZE);

	mms_begin(&e, 0x61);
	mms_begin(&e, 0x30);
	mms_u8(&e, 0x02, conn->acse_ctx);
	mms_begin(&e, 0xA0);
	/* AARE: the MMS application context, accepted, no diagnostic. */
	mms_begin(&e, 0x61);
	mms_begin(&e, 0xA1);
	mms_tlv(&e, 0x06, mms_context, sizeof(mms_context));
	mms_end(&e);
	mms_begin(&e, 0xA2);
	mms_u8(&e, 0x02, 0);
	mms_end(&e);
	mms_begin(&e, 0xA3);
	mms_begin(&e, 0xA1);
	mms_u8(&e, 0x02, 0);
	mms_end(&e);
	mms_end(&e);
	mms_begin(&e, 0xBE);
	mms_begin(&e, 0x28);
	mms_u8(&e, 0x02, conn->mms_ctx);
	mms_begin(&e, 0xA0);
	mms_begin(&e, INITIATE_RESPONSE);
	mms_int(&e, 0x80, conn->pdu_size);
	mms_int(&e, 0x81, MMS_MIN(calling, 1));
	mms_int(&e, 0x82, MMS_MIN(called, 1));
	mms_int(&e, 0x83, MMS_MIN(nesting, NESTING));
	mms_begin(&e, 0xA4);
	/* Version 1. */
	mms_u8(&e, 0x80, 1);
	mms_tlv(&e, 0x81, (uint8_t[]){5, cbb, 0}, 3);
	mms_tlv(&e, 0x82, services, sizeof(services));
	while (e.depth > 0) {
		mms_end(&e);
	}
	if (e.overflow) {
		return false;
	}

	/* ACCEPT: its parameters, then all of the above as user data. */
	end = &mms->out[ZELOS_MMS_HEAD + e.len];
	q = session_wrap(&mms->out[ZELOS_MMS_HEAD], SESSION_USER_DATA, e.len);
	q -= sizeof(accept);
	memcpy(q, accept, sizeof(accept));
	q = session_wrap(q, SPDU_ACCEPT, (size_t)(end - q));
	conn->state = ZELOS_MMS_ASSOCIATED;
	transmit(mms, s, q, (size_t)(end - q));
	return true;
}

/* A whole session message in buf. False: close. */
static bool spdu(struct zelos_mms_core *mms, int s)
{
	static const uint8_t data_transfer[] = {0x01, 0x00, 0x01, 0x00};
	/* RLRE, reason normal. */
	static const uint8_t released[] = {0x63, 0x03, 0x80, 0x01, 0x00};
	struct zelos_mms_conn *conn = &mms->conn[s];
	struct mms_tlv t = {.v = &conn->buf[sizeof(data_transfer)]};
	uint8_t id;
	uint8_t *q;
	uint8_t *end;

	if (conn->have == 0) {
		return false;
	}
	if (conn->state == ZELOS_MMS_CONNECTED) {
		if (conn->buf[0] != SPDU_CONNECT) {
			return false;
		}
		if (zelos_mms_core_clients(mms) >= ZELOS_MMS_CLIENTS) {
			q = &mms->out[ZELOS_MMS_HEAD];
			q[0] = SPDU_REFUSE;
			q[1] = 3;
			/* Reason code. */
			q[2] = 0x32;
			q[3] = 1;
			q[4] = REFUSE_CONGESTION;
			transmit(mms, s, q, 5);
			return false;
		}
		return associate(mms, s);
	}
	if (conn->buf[0] == SPDU_FINISH) {
		/* DISCONNECT with the release response, then the connection goes. */
		memcpy(&mms->out[ZELOS_MMS_HEAD], released, sizeof(released));
		end = &mms->out[ZELOS_MMS_HEAD + sizeof(released)];
		q = user_data(mms, conn->acse_ctx, sizeof(released));
		q = session_wrap(q, SESSION_USER_DATA, (size_t)(end - q));
		q = session_wrap(q, SPDU_DISCONNECT, (size_t)(end - q));
		transmit(mms, s, q, (size_t)(end - q));
		return false;
	}
	/* Give tokens and data transfer, then presentation user data: a PDV list. */
	if (conn->have < sizeof(data_transfer) ||
	    memcmp(conn->buf, data_transfer, sizeof(data_transfer)) != 0) {
		/* ABORT, or anything else. */
		return false;
	}
	t.len = conn->have - sizeof(data_transfer);
	if (!mms_find(&t, 0x61, &t) || !mms_find(&t, 0x30, &t) || !context_id(&t, &id) ||
	    id != conn->mms_ctx || !mms_find(&t, 0xA0, &t)) {
		return false;
	}
	return mms_pdu(mms, s, t.v, t.len);
}

/*
 * A connection request in hdr. Answer the confirm, class 0: the peer's
 * reference, this socket's, a TPDU size no larger than the request's or 2048
 * (128 if it names none), and its TSAP identifiers back.
 */
static bool connection_request(struct zelos_mms_core *mms, int s)
{
	struct zelos_mms_conn *conn = &mms->conn[s];
	/* From the length indicator: code, references, class, then parameters to cr[li]. */
	const uint8_t *cr = &conn->hdr[TPKT];
	const size_t end = (size_t)cr[0] + 1;
	uint8_t *cc = mms->out;
	/* After the confirm's fixed part and its size parameter. */
	uint8_t *out = &cc[TPKT + 10];
	uint8_t code = TPDU_CODE_MIN;
	size_t n;

	if (conn->state != ZELOS_MMS_OPEN || end < 7 || conn->data_left != 0) {
		return false;
	}
	for (n = 7; n + 2 <= end && n + 2 + cr[n + 1] <= end; n += 2 + cr[n + 1]) {
		if (cr[n] == TPDU_SIZE && cr[n + 1] == 1) {
			code = cr[n + 2] < TPDU_CODE_MIN   ? TPDU_CODE_MIN
			       : cr[n + 2] > TPDU_CODE_MAX ? TPDU_CODE_MAX
							   : cr[n + 2];
		} else if (cr[n] == 0xC1 || cr[n] == 0xC2) {
			memcpy(out, &cr[n], 2 + cr[n + 1]);
			out += 2 + cr[n + 1];
		}
	}
	if (n != end) {
		return false;
	}
	n = (size_t)(out - cc);
	cc[0] = 3;
	cc[1] = 0;
	cc[2] = 0;
	cc[3] = (uint8_t)n;
	cc[TPKT] = (uint8_t)(n - TPKT - 1);
	cc[TPKT + 1] = TPDU_CC;
	cc[TPKT + 2] = cr[4];
	cc[TPKT + 3] = cr[5];
	cc[TPKT + 4] = 0;
	cc[TPKT + 5] = (uint8_t)(s + 1);
	cc[TPKT + 6] = 0;
	cc[TPKT + 7] = TPDU_SIZE;
	cc[TPKT + 8] = 1;
	cc[TPKT + 9] = code;
	conn->tpdu_size = (uint16_t)(1U << code);
	conn->state = ZELOS_MMS_CONNECTED;
	send(mms, s, cc, n);
	return true;
}

/* A TPDU's header is complete in hdr. False: close. */
static bool tpdu(struct zelos_mms_core *mms, int s)
{
	const struct zelos_mms_conn *conn = &mms->conn[s];

	switch (conn->hdr[TPKT + 1] & 0xF0) {
	case TPDU_DT:
		return conn->state >= ZELOS_MMS_CONNECTED && conn->hdr[TPKT] == 2 &&
		       conn->data_left <= sizeof(conn->buf) - conn->have;
	case TPDU_CR:
		return connection_request(mms, s);
	default:
		/* Disconnect, error, and what class 0 does not have. */
		return false;
	}
}

void zelos_mms_core_receive(struct zelos_mms_core *mms, int s, const uint8_t *data, size_t len,
			    int64_t now)
{
	struct zelos_mms_conn *conn = &mms->conn[s];

	mms->now = now;
	while (len > 0 && conn->state != ZELOS_MMS_FREE) {
		size_t n;

		if (conn->data_left == 0) {
			/* The TPKT header and the TPDU's length indicator, then its header. */
			const size_t want =
				conn->hdr_have <= TPKT ? TPKT + 1 : TPKT + 1 + conn->hdr[TPKT];
			size_t size;

			n = MMS_MIN(len, want - conn->hdr_have);
			memcpy(&conn->hdr[conn->hdr_have], data, n);
			conn->hdr_have += (uint8_t)n;
			data += n;
			len -= n;
			if (conn->hdr_have <= TPKT) {
				continue;
			}
			size = (size_t)conn->hdr[2] << 8 | conn->hdr[3];
			/* A length indicator covers at least a code and one octet more. */
			if (conn->hdr[0] != 3 || conn->hdr[TPKT] < 2 ||
			    conn->hdr[TPKT] > sizeof(conn->hdr) - TPKT - 1 ||
			    size < (size_t)TPKT + 1 + conn->hdr[TPKT]) {
				close_now(mms, s);
				return;
			}
			if (conn->hdr_have < TPKT + 1 + conn->hdr[TPKT]) {
				continue;
			}
			conn->data_left = (uint16_t)(size - TPKT - 1 - conn->hdr[TPKT]);
			if (!tpdu(mms, s)) {
				close_now(mms, s);
				return;
			}
		} else {
			n = MMS_MIN(len, conn->data_left);
			memcpy(&conn->buf[conn->have], data, n);
			conn->have += (uint16_t)n;
			conn->data_left -= (uint16_t)n;
			data += n;
			len -= n;
		}
		if (conn->data_left > 0) {
			continue;
		}
		conn->hdr_have = 0;
		if ((conn->hdr[TPKT + 1] & 0xF0) == TPDU_DT &&
		    (conn->hdr[TPKT + 2] & TPDU_EOT) != 0) {
			const bool ok = spdu(mms, s);

			conn->have = 0;
			if (!ok) {
				close_now(mms, s);
				return;
			}
		}
	}
	/* What a write set going: a general interrogation, the entries of a block enabled. */
	(void)mms_report_run(mms);
}

int64_t zelos_mms_core_tick(struct zelos_mms_core *mms, int64_t now)
{
	int64_t next = MMS_FOREVER;
	int64_t reports;

	mms->now = now;
	for (int i = 0; i < ZELOS_MMS_SOCKETS; i++) {
		const struct zelos_mms_conn *conn = &mms->conn[i];

		if (conn->state != ZELOS_MMS_OPEN && conn->state != ZELOS_MMS_CONNECTED) {
			continue;
		}
		if (now >= conn->deadline) {
			close_now(mms, i);
		} else {
			next = MMS_MIN(next, conn->deadline);
		}
	}
	if (mms->model->scan_ms > 0) {
		if (now >= mms->scan_at) {
			mms_scan(mms);
			mms->scan_at = now + mms->model->scan_ms;
		}
		next = MMS_MIN(next, mms->scan_at);
	}
	reports = mms_report_run(mms);
	return MMS_MIN(next, reports);
}

int64_t zelos_mms_core_poke(struct zelos_mms_core *mms, int64_t now)
{
	mms->now = now;
	mms_scan(mms);
	return zelos_mms_core_tick(mms, now);
}
