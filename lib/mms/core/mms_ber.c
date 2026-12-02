/* BER for the MMS core (ITU-T X.690): definite lengths, one-byte tags. */

#include "mms_internal.h"

void mms_put(struct mms_enc *e, const void *src, size_t n)
{
	if (e->overflow || e->cap - e->len < n) {
		e->overflow = true;
		return;
	}
	if (n == 0) {
		return;
	}
	memcpy(&e->buf[e->len], src, n);
	e->len += n;
}

static void put_u8(struct mms_enc *e, uint8_t v)
{
	mms_put(e, &v, 1);
}

void mms_tlv(struct mms_enc *e, uint8_t tag, const void *v, size_t n)
{
	put_u8(e, tag);
	if (n >= 0x100) {
		put_u8(e, 0x82);
		put_u8(e, (uint8_t)(n >> 8));
	} else if (n >= 0x80) {
		put_u8(e, 0x81);
	}
	put_u8(e, (uint8_t)n);
	mms_put(e, v, n);
}

void mms_begin(struct mms_enc *e, uint8_t tag)
{
	if (e->depth == MMS_ENC_DEPTH) {
		e->overflow = true;
		return;
	}
	put_u8(e, tag);
	e->open[e->depth++] = (uint16_t)e->len;
	/* The length, once known. */
	put_u8(e, 0);
}

void mms_end(struct mms_enc *e)
{
	size_t at;
	size_t n;
	size_t extra;

	if (e->overflow || e->depth == 0) {
		e->overflow = true;
		return;
	}
	at = e->open[--e->depth];
	n = e->len - at - 1;
	extra = n < 0x80 ? 0 : n < 0x100 ? 1 : 2;
	if (e->cap - e->len < extra) {
		e->overflow = true;
		return;
	}
	memmove(&e->buf[at + 1 + extra], &e->buf[at + 1], n);
	e->len += extra;
	if (extra == 0) {
		e->buf[at] = (uint8_t)n;
	} else if (extra == 1) {
		e->buf[at] = 0x81;
		e->buf[at + 1] = (uint8_t)n;
	} else {
		e->buf[at] = 0x82;
		e->buf[at + 1] = (uint8_t)(n >> 8);
		e->buf[at + 2] = (uint8_t)n;
	}
}

void mms_u8(struct mms_enc *e, uint8_t tag, uint8_t v)
{
	mms_tlv(e, tag, &v, 1);
}

void mms_str(struct mms_enc *e, uint8_t tag, const char *s)
{
	mms_tlv(e, tag, s, strlen(s));
}

/* INTEGER, minimal two's complement: a leading byte that only repeats the sign goes. */
void mms_int(struct mms_enc *e, uint8_t tag, int64_t v)
{
	uint8_t be[8];
	size_t i = 0;

	for (size_t k = 0; k < sizeof(be); k++) {
		be[k] = (uint8_t)((uint64_t)v >> (56 - 8 * k));
	}
	while (i < sizeof(be) - 1 && ((be[i] == 0x00 && (be[i + 1] & 0x80) == 0) ||
				      (be[i] == 0xFF && (be[i + 1] & 0x80) != 0))) {
		i++;
	}
	mms_tlv(e, tag, be + i, sizeof(be) - i);
}

void mms_bool(struct mms_enc *e, uint8_t tag, bool v)
{
	mms_u8(e, tag, v ? 0xFF : 0x00);
}

void mms_value(struct mms_enc *e, uint8_t type, union zelos_mms_value v)
{
	uint32_t bits;

	switch (type) {
	case ZELOS_MMS_BOOLEAN:
		mms_bool(e, MMS_BOOL, v.boolean);
		break;
	case ZELOS_MMS_DBPOS:
		/* 2 bits, the first the most significant; 6 of the octet unused. */
		mms_tlv(e, MMS_BIT_STRING, (uint8_t[]){6, (uint8_t)((v.dbpos & 0x3) << 6)}, 2);
		break;
	case ZELOS_MMS_ENUM:
	case ZELOS_MMS_INT32:
		mms_int(e, MMS_INTEGER, v.i32);
		break;
	case ZELOS_MMS_UINT32:
		mms_int(e, MMS_UNSIGNED, v.u32);
		break;
	case ZELOS_MMS_FLOAT32:
		/* Exponent width 8, then IEEE 754 single, big-endian. */
		memcpy(&bits, &v.f32, sizeof(bits));
		mms_tlv(e, MMS_FLOAT,
			(uint8_t[]){8, (uint8_t)(bits >> 24), (uint8_t)(bits >> 16),
				    (uint8_t)(bits >> 8), (uint8_t)bits},
			5);
		break;
	case ZELOS_MMS_QUALITY:
		/* 13 bits; 3 of the second octet unused. */
		mms_tlv(e, MMS_BIT_STRING,
			(uint8_t[]){3, (uint8_t)(v.quality >> 8), (uint8_t)(v.quality & 0xF8)}, 3);
		break;
	default:
		e->overflow = true;
		break;
	}
}

bool mms_next(const uint8_t **p, const uint8_t *end, struct mms_tlv *t)
{
	const uint8_t *q = *p;
	size_t len;

	if (end - q < 2 || (q[0] & 0x1F) == 0x1F) {
		return false;
	}
	t->tag = q[0];
	len = q[1];
	q += 2;
	if (len == 0x81) {
		if (end - q < 1) {
			return false;
		}
		len = q[0];
		q += 1;
	} else if (len == 0x82) {
		if (end - q < 2) {
			return false;
		}
		len = (size_t)q[0] << 8 | q[1];
		q += 2;
	} else if (len >= 0x80) {
		/* Indefinite, or longer than any message taken. */
		return false;
	}
	if ((size_t)(end - q) < len) {
		return false;
	}
	t->v = q;
	t->len = len;
	*p = q + len;
	return true;
}

bool mms_find(const struct mms_tlv *in, uint8_t tag, struct mms_tlv *t)
{
	const uint8_t *p = in->v;
	const uint8_t *end = in->v + in->len;

	while (p < end && mms_next(&p, end, t)) {
		if (t->tag == tag) {
			return true;
		}
	}
	return false;
}

bool mms_get_int(const struct mms_tlv *t, int64_t *v)
{
	uint64_t u;

	if (t->len == 0 || t->len > 8) {
		return false;
	}
	u = (t->v[0] & 0x80) != 0 ? UINT64_MAX : 0;
	for (size_t i = 0; i < t->len; i++) {
		u = u << 8 | t->v[i];
	}
	*v = (int64_t)u;
	return true;
}
