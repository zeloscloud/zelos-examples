/*
 * Report control blocks (IEC 61850-7-2, mapped by 8-1), no I/O: their
 * attributes, change detection over the model's values, the buffered blocks'
 * rings, and the report as an informationReport on the list RPT.
 */

#include "mms_internal.h"

/* TrgOps and the reason for inclusion, as their first octet; bit 0 is reserved. */
#define DCHG 0x40
#define QCHG 0x20
#define INTEGRITY 0x08
#define GI 0x04
#define TRG_OPS 0x7C

/* OptFlds, as its two octets; bit 0 is reserved, bit 9 (segmentation) is not kept. */
#define OPT_SEQ 0x4000
#define OPT_TIME 0x2000
#define OPT_REASON 0x1000
#define OPT_DATA_SET 0x0800
#define OPT_DATA_REF 0x0400
#define OPT_BUF_OVFL 0x0200
#define OPT_ENTRY_ID 0x0100
#define OPT_CONF_REV 0x0080
#define OPT_FLDS 0x7F80

#define URCB 1
#define BRCB 2
#define MSEC_PER_DAY 86400000
#define MSEC_PER_S 1000
/* 1970-01-01 to 1984-01-01. */
#define EPOCH_1984_MS (5113LL * MSEC_PER_DAY)

static const struct {
	const char *name;
	uint8_t kinds;
} attrs[MMS_RCB_ATTRS] = {
	[MMS_RPT_ID] = {"RptID", URCB | BRCB},
	[MMS_RPT_ENA] = {"RptEna", URCB | BRCB},
	[MMS_RESV] = {"Resv", URCB},
	[MMS_DAT_SET] = {"DatSet", URCB | BRCB},
	[MMS_CONF_REV] = {"ConfRev", URCB | BRCB},
	[MMS_OPT_FLDS] = {"OptFlds", URCB | BRCB},
	[MMS_BUF_TM] = {"BufTm", URCB | BRCB},
	[MMS_SQ_NUM] = {"SqNum", URCB | BRCB},
	[MMS_TRG_OPS] = {"TrgOps", URCB | BRCB},
	[MMS_INTG_PD] = {"IntgPd", URCB | BRCB},
	[MMS_GI] = {"GI", URCB | BRCB},
	[MMS_PURGE_BUF] = {"PurgeBuf", BRCB},
	[MMS_ENTRY_ID] = {"EntryID", BRCB},
	[MMS_TIME_OF_ENTRY] = {"TimeofEntry", BRCB},
	[MMS_RESV_TMS] = {"ResvTms", BRCB},
	[MMS_OWNER] = {"Owner", URCB | BRCB},
};

const char *mms_rcb_attr(uint8_t attr)
{
	return attrs[attr].name;
}

bool mms_rcb_has(const struct zelos_mms_rcb *rcb, uint8_t attr)
{
	return (attrs[attr].kinds & (rcb->buffered ? BRCB : URCB)) != 0;
}

/* The block's reference, "LD/LN$BR$name": its RptID unless one is written. */
static void block_ref(const struct zelos_mms_core *mms, uint8_t r, char *out)
{
	const struct zelos_mms_rcb *rcb = &mms->model->rcbs[r];
	char part[ZELOS_MMS_NAME_MAX + 1];
	char item[ZELOS_MMS_NAME_MAX + 1];

	mms_join(part, sizeof(part), rcb->ln, '$', rcb->buffered ? "BR" : "RP");
	mms_join(item, sizeof(item), part, '$', rcb->name);
	mms_join(out, ZELOS_MMS_REF_MAX + 1, mms->model->ld, '/', item);
}

/* DatSet: "LD/LN$name", or empty for none. */
static void data_set_ref(const struct zelos_mms_core *mms, uint8_t data_set, char *out)
{
	out[0] = 0;
	if (data_set != ZELOS_MMS_NO_DATA_SET) {
		mms_join(out, ZELOS_MMS_REF_MAX + 1, mms->model->ld, '/',
			 mms->model->data_sets[data_set].name);
	}
}

void mms_rcb_init(struct zelos_mms_core *mms, uint32_t boot)
{
	size_t rings = 0;

	for (uint8_t r = 0; r < mms->model->rcb_count; r++) {
		struct zelos_mms_rcb_state *st = &mms->rcb[r];

		block_ref(mms, r, st->rpt_id);
		st->data_set = mms->model->rcbs[r].data_set;
		st->conn = -1;
		st->trg_ops = DCHG | QCHG | GI;
		st->opt_flds = OPT_SEQ | OPT_TIME | OPT_REASON | OPT_DATA_SET;
		if (mms->model->rcbs[r].buffered) {
			st->opt_flds |= OPT_BUF_OVFL | OPT_ENTRY_ID;
			st->ring = &mms->ring[rings++];
			st->ring->last = (uint64_t)boot << 32;
			st->ring->lost = st->ring->last;
			st->ring->resync = -1;
		}
	}
}

/*
 * BINARY-TIME with a date: ms of the day, then days since 1984-01-01. A time
 * before 1984 is one without a clock, since boot: taken from 1984 as it is.
 */
static void binary_time(struct mms_enc *e, int64_t utc_ms)
{
	const int64_t ms = utc_ms >= EPOCH_1984_MS ? utc_ms - EPOCH_1984_MS : utc_ms;
	const uint32_t of_day = (uint32_t)(ms % MSEC_PER_DAY);
	const uint16_t days = (uint16_t)(ms / MSEC_PER_DAY);

	mms_tlv(e, MMS_BINARY_TIME,
		(uint8_t[]){(uint8_t)(of_day >> 24), (uint8_t)(of_day >> 16),
			    (uint8_t)(of_day >> 8), (uint8_t)of_day, (uint8_t)(days >> 8),
			    (uint8_t)days},
		6);
}

static void entry_id(struct mms_enc *e, uint64_t id)
{
	uint8_t be[8];

	for (size_t i = 0; i < sizeof(be); i++) {
		be[i] = (uint8_t)(id >> (56 - 8 * i));
	}
	mms_tlv(e, MMS_OCTET_STRING, be, sizeof(be));
}

/*
 * The entry EntryID and TimeofEntry name: the newest one held or, while the
 * block is enabled, the last one sent. NULL: none.
 */
static const struct zelos_mms_entry *named_entry(const struct zelos_mms_rcb_state *st)
{
	const struct zelos_mms_ring *ring = st->ring;
	const uint8_t newer = st->enabled ? ring->unsent : 0;

	if (newer >= ring->count) {
		return NULL;
	}
	return &ring->entry[(ring->head + ZELOS_MMS_ENTRIES - 1 - newer) % ZELOS_MMS_ENTRIES];
}

void mms_rcb_value(const struct zelos_mms_core *mms, struct mms_enc *e, uint8_t rcb, uint8_t attr)
{
	const struct zelos_mms_rcb_state *st = &mms->rcb[rcb];
	const struct zelos_mms_entry *en;
	char ref[ZELOS_MMS_REF_MAX + 1];

	switch (attr) {
	case MMS_RPT_ID:
		mms_str(e, MMS_VISIBLE_STRING, st->rpt_id);
		break;
	case MMS_RPT_ENA:
		mms_bool(e, MMS_BOOL, st->enabled);
		break;
	case MMS_RESV:
		mms_bool(e, MMS_BOOL, st->resv);
		break;
	case MMS_DAT_SET:
		data_set_ref(mms, st->data_set, ref);
		mms_str(e, MMS_VISIBLE_STRING, ref);
		break;
	case MMS_CONF_REV:
		mms_int(e, MMS_UNSIGNED, mms->model->rcbs[rcb].conf_rev);
		break;
	case MMS_OPT_FLDS:
		mms_tlv(e, MMS_BIT_STRING,
			(uint8_t[]){6, (uint8_t)(st->opt_flds >> 8), (uint8_t)st->opt_flds}, 3);
		break;
	case MMS_BUF_TM:
		mms_int(e, MMS_UNSIGNED, st->buf_tm);
		break;
	case MMS_SQ_NUM:
		mms_int(e, MMS_UNSIGNED, st->sq_num);
		break;
	case MMS_TRG_OPS:
		mms_tlv(e, MMS_BIT_STRING, (uint8_t[]){2, st->trg_ops}, 2);
		break;
	case MMS_INTG_PD:
		mms_int(e, MMS_UNSIGNED, st->intg_pd);
		break;
	case MMS_GI:
		mms_bool(e, MMS_BOOL, st->gi);
		break;
	case MMS_PURGE_BUF:
		mms_bool(e, MMS_BOOL, false);
		break;
	case MMS_ENTRY_ID:
		en = named_entry(st);
		entry_id(e, en != NULL ? en->id : 0);
		break;
	case MMS_TIME_OF_ENTRY:
		en = named_entry(st);
		binary_time(e, en != NULL ? en->time : 0);
		break;
	case MMS_RESV_TMS:
		mms_int(e, MMS_INTEGER, st->resv_tms);
		break;
	default:
		mms_tlv(e, MMS_OCTET_STRING, st->owner, st->owner_len);
		break;
	}
}

/* TypeSpecification: a size below 0 is the most a variable-length one holds. */
void mms_rcb_type(struct mms_enc *e, const struct zelos_mms_rcb *rcb, uint8_t attr)
{
	switch (attr) {
	case MMS_RPT_ID:
	case MMS_DAT_SET:
		mms_int(e, MMS_VISIBLE_STRING, -ZELOS_MMS_REF_MAX);
		break;
	case MMS_CONF_REV:
	case MMS_BUF_TM:
	case MMS_INTG_PD:
		mms_int(e, MMS_UNSIGNED, 32);
		break;
	case MMS_OPT_FLDS:
		mms_int(e, MMS_BIT_STRING, -10);
		break;
	case MMS_SQ_NUM:
		mms_int(e, MMS_UNSIGNED, rcb->buffered ? 16 : 8);
		break;
	case MMS_TRG_OPS:
		mms_int(e, MMS_BIT_STRING, -6);
		break;
	case MMS_ENTRY_ID:
		mms_int(e, MMS_OCTET_STRING, 8);
		break;
	case MMS_TIME_OF_ENTRY:
		/* With a date: 6 octets. */
		mms_bool(e, MMS_BINARY_TIME, true);
		break;
	case MMS_RESV_TMS:
		mms_int(e, MMS_INTEGER, 16);
		break;
	case MMS_OWNER:
		mms_int(e, MMS_OCTET_STRING, -64);
		break;
	default:
		mms_tlv(e, MMS_BOOL, NULL, 0);
		break;
	}
}

static struct zelos_mms_hits all_members(const struct zelos_mms_data_set *ds)
{
	return (struct zelos_mms_hits){.dchg = (uint32_t)((1ULL << ds->count) - 1)};
}

static uint32_t members(struct zelos_mms_hits hits)
{
	return hits.dchg | hits.qchg;
}

/* The most a member's value takes as Data; for a data object an upper bound. */
static size_t member_max(const struct zelos_mms_model *model, const struct zelos_mms_data_set *ds,
			 size_t m)
{
	size_t n = 0;

	for (uint8_t i = ds->members[m]; i < mms_member_end(model, ds, m); i++) {
		const uint8_t type = model->leaves[i].type;

		n += type == ZELOS_MMS_BOOLEAN   ? 3
		     : type == ZELOS_MMS_DBPOS   ? 4
		     : type == ZELOS_MMS_QUALITY ? 5
		     : type == ZELOS_MMS_TIME    ? 10
						 : 7;
		/* A structure for every level above the leaf, its length in up to 3 bytes. */
		for (const char *p = model->leaves[i].path; ds->objects && *p != 0; p++) {
			n += *p == '$' ? 4 : 0;
		}
	}
	return n;
}

/* The block's largest report as an MMS PDU: every member, each value at its longest. */
static size_t report_max(const struct zelos_mms_core *mms, uint8_t r)
{
	const struct zelos_mms_model *model = mms->model;
	const struct zelos_mms_rcb_state *st = &mms->rcb[r];
	const struct zelos_mms_data_set *ds = &model->data_sets[st->data_set];
	const size_t ld = strlen(model->ld);
	char name[ZELOS_MMS_NAME_MAX + 1];
	/* The PDU down to the access results, RptID, OptFlds, the inclusion bits. */
	size_t n = 24 + 3 + strlen(st->rpt_id) + 5 + 3 + (ds->count + 7) / 8;

	n += (st->opt_flds & OPT_SEQ) != 0 ? 5 : 0;
	n += (st->opt_flds & OPT_TIME) != 0 ? 8 : 0;
	n += (st->opt_flds & OPT_DATA_SET) != 0 ? 3 + ld + 1 + strlen(ds->name) : 0;
	n += (st->opt_flds & OPT_BUF_OVFL) != 0 ? 3 : 0;
	n += (st->opt_flds & OPT_ENTRY_ID) != 0 ? 10 : 0;
	n += (st->opt_flds & OPT_CONF_REV) != 0 ? 7 : 0;
	for (size_t m = 0; m < ds->count; m++) {
		if ((st->opt_flds & OPT_DATA_REF) != 0) {
			n += 3 + ld + 1 + mms_member_name(model, ds, m, name);
		}
		n += member_max(model, ds, m);
		n += (st->opt_flds & OPT_REASON) != 0 ? 4 : 0;
	}
	return n;
}

/* One report to the block's client. */
static void send_report(struct zelos_mms_core *mms, uint8_t r, const struct zelos_mms_entry *en)
{
	const struct zelos_mms_model *model = mms->model;
	struct zelos_mms_rcb_state *st = &mms->rcb[r];
	struct zelos_mms_ring *ring = st->ring;
	const struct zelos_mms_data_set *ds = &model->data_sets[st->data_set];
	/* An unbuffered block has no BufOvfl and no EntryID. */
	const uint16_t opt = st->opt_flds &
			     (ring != NULL ? OPT_FLDS : OPT_FLDS & ~(OPT_BUF_OVFL | OPT_ENTRY_ID));
	struct mms_enc e = {.buf = &mms->out[ZELOS_MMS_HEAD], .cap = mms->conn[st->conn].pdu_size};
	uint8_t bits[1 + (ZELOS_MMS_MEMBERS_MAX + 7) / 8] = {(uint8_t)((8 - ds->count % 8) % 8)};
	const uint32_t inclusion = members(en->hits);
	char ref[ZELOS_MMS_REF_MAX + 1];
	char name[ZELOS_MMS_NAME_MAX + 1];

	/* unconfirmed-PDU, informationReport, variableListName RPT (vmd-specific). */
	mms_begin(&e, 0xA3);
	mms_begin(&e, 0xA0);
	mms_begin(&e, 0xA1);
	mms_tlv(&e, 0x80, "RPT", 3);
	mms_end(&e);
	mms_begin(&e, 0xA0);
	mms_str(&e, MMS_VISIBLE_STRING, st->rpt_id);
	mms_tlv(&e, MMS_BIT_STRING, (uint8_t[]){6, (uint8_t)(opt >> 8), (uint8_t)opt}, 3);
	if ((opt & OPT_SEQ) != 0) {
		mms_int(&e, MMS_UNSIGNED, st->sq_num);
	}
	if ((opt & OPT_TIME) != 0) {
		binary_time(&e, en->time);
	}
	if ((opt & OPT_DATA_SET) != 0) {
		data_set_ref(mms, st->data_set, ref);
		mms_str(&e, MMS_VISIBLE_STRING, ref);
	}
	if ((opt & OPT_BUF_OVFL) != 0) {
		mms_bool(&e, MMS_BOOL, ring->overflow);
	}
	if ((opt & OPT_ENTRY_ID) != 0) {
		entry_id(&e, en->id);
	}
	if ((opt & OPT_CONF_REV) != 0) {
		mms_int(&e, MMS_UNSIGNED, model->rcbs[r].conf_rev);
	}
	for (size_t m = 0; m < ds->count; m++) {
		if ((inclusion >> m & 1) != 0) {
			bits[1 + m / 8] |= (uint8_t)(0x80 >> (m % 8));
		}
	}
	mms_tlv(&e, MMS_BIT_STRING, bits, 1 + (ds->count + 7) / 8);
	for (size_t m = 0; m < ds->count && (opt & OPT_DATA_REF) != 0; m++) {
		if ((inclusion >> m & 1) != 0) {
			mms_member_name(model, ds, m, name);
			mms_join(ref, sizeof(ref), model->ld, '/', name);
			mms_str(&e, MMS_VISIBLE_STRING, ref);
		}
	}
	for (size_t m = 0; m < ds->count; m++) {
		if ((inclusion >> m & 1) != 0) {
			mms_member_value(mms, &e, ds, m, &en->at);
		}
	}
	for (size_t m = 0; m < ds->count && (opt & OPT_REASON) != 0; m++) {
		uint8_t reason = en->reason;

		if (reason == 0) {
			reason = ((en->hits.dchg >> m & 1) != 0 ? DCHG : 0) |
				 ((en->hits.qchg >> m & 1) != 0 ? QCHG : 0);
		}
		if ((inclusion >> m & 1) != 0) {
			mms_tlv(&e, MMS_BIT_STRING, (uint8_t[]){1, reason}, 2);
		}
	}
	mms_end(&e);
	mms_end(&e);
	mms_end(&e);

	if (ring != NULL) {
		ring->overflow = false;
	}
	st->sq_num = (st->sq_num + 1) & (ring != NULL ? 0xFFFF : 0xFF);
	/* RptEna was refused unless the largest report fits: it does. */
	if (!e.overflow) {
		mms_send_pdu(mms, st->conn, e.len);
	}
}

/* A report of the members in hits, made at `time`, the values as last read. */
static void fill(const struct zelos_mms_core *mms, struct zelos_mms_entry *en,
		 struct zelos_mms_hits hits, uint8_t reason, int64_t time)
{
	en->id = 0;
	en->time = time + mms->ahead;
	en->hits = hits;
	en->reason = reason;
	en->at = mms->last;
}

/* Buffered: into the ring, the oldest entry making room. Unbuffered: to the client now. */
static void emit(struct zelos_mms_core *mms, uint8_t r, const struct zelos_mms_entry *en)
{
	struct zelos_mms_rcb_state *st = &mms->rcb[r];
	struct zelos_mms_ring *ring = st->ring;

	if (ring == NULL) {
		if (st->enabled) {
			send_report(mms, r, en);
		}
		return;
	}
	if (ring->count == ZELOS_MMS_ENTRIES) {
		ring->lost = ring->entry[ring->head].id;
		if (ring->unsent == ring->count) {
			ring->unsent--;
			ring->overflow = true;
		}
		ring->count--;
	}
	ring->entry[ring->head] = *en;
	ring->entry[ring->head].id = ++ring->last;
	ring->head = (uint8_t)((ring->head + 1) % ZELOS_MMS_ENTRIES);
	ring->count++;
	ring->unsent++;
}

/* The changes waiting on BufTm, as one report. */
static void flush(struct zelos_mms_core *mms, uint8_t r)
{
	struct zelos_mms_rcb_state *st = &mms->rcb[r];
	struct zelos_mms_entry *en = &mms->entry;

	if (members(st->pending) == 0) {
		return;
	}
	fill(mms, en, st->pending, 0, st->pending_since);
	st->pending = (struct zelos_mms_hits){0};
	emit(mms, r, en);
}

static void purge(struct zelos_mms_rcb_state *st)
{
	st->pending = (struct zelos_mms_hits){0};
	if (st->ring != NULL) {
		st->ring->count = 0;
		st->ring->unsent = 0;
		st->ring->overflow = false;
		st->ring->lost = st->ring->last;
	}
}

static void take(const struct zelos_mms_core *mms, struct zelos_mms_rcb_state *st, int s)
{
	const struct zelos_mms_conn *conn = &mms->conn[s];

	st->conn = (int8_t)s;
	st->hold_until = 0;
	memcpy(st->owner, conn->peer, conn->peer_len);
	st->owner_len = conn->peer_len;
}

static void release(struct zelos_mms_rcb_state *st)
{
	st->conn = -1;
	st->hold_until = 0;
	st->owner_len = 0;
	st->resv = false;
	st->resv_tms = 0;
}

static void disable(struct zelos_mms_rcb_state *st)
{
	st->enabled = false;
	st->gi = false;
	if (st->ring == NULL) {
		st->pending = (struct zelos_mms_hits){0};
	}
}

/* Another connection holds the block, or it is kept for another address. */
static bool held(const struct zelos_mms_core *mms, const struct zelos_mms_rcb_state *st, int s)
{
	const struct zelos_mms_conn *conn = &mms->conn[s];

	if (st->conn >= 0) {
		return st->conn != s;
	}
	return mms->now < st->hold_until && (conn->peer_len != st->owner_len ||
					     memcmp(conn->peer, st->owner, st->owner_len) != 0);
}

static bool get_number(const struct mms_tlv *d, int64_t *v)
{
	return (d->tag == MMS_INTEGER || d->tag == MMS_UNSIGNED) && d->len <= 5 &&
	       mms_get_int(d, v);
}

/* A bit string's first 16 bits, those past its length clear. */
static bool get_bits(const struct mms_tlv *d, uint16_t *v)
{
	const size_t n = d->len - 1;
	uint8_t b[2] = {0, 0};

	if (d->tag != MMS_BIT_STRING || d->len < 1 || d->v[0] > (n == 0 ? 0 : 7)) {
		return false;
	}
	for (size_t i = 0; i < MMS_MIN(n, sizeof(b)); i++) {
		b[i] = d->v[1 + i];
	}
	if (n >= 1 && n <= sizeof(b)) {
		b[n - 1] &= (uint8_t)(0xFF << d->v[0]);
	}
	*v = (uint16_t)(b[0] << 8 | b[1]);
	return true;
}

/*
 * An EntryID a client read from a report: the entries after it are the unsent
 * ones when that client enables. All zeros is the first entry held, which is
 * where an enable starts anyway: that, or one refused, leaves none written.
 */
static int resume(struct zelos_mms_ring *ring, const uint8_t *v, int s)
{
	uint64_t id = 0;
	uint8_t unsent = 0;

	for (size_t i = 0; i < 8; i++) {
		id = id << 8 | v[i];
	}
	ring->resync = -1;
	if (id == 0) {
		return MMS_SUCCESS;
	}
	if (id < ring->lost || id > ring->last) {
		return MMS_VALUE_INVALID;
	}
	while (unsent < ring->count &&
	       ring->entry[(ring->head + ZELOS_MMS_ENTRIES - 1 - unsent) % ZELOS_MMS_ENTRIES].id >
		       id) {
		unsent++;
	}
	ring->unsent = unsent;
	ring->overflow = false;
	ring->resync = (int8_t)s;
	return MMS_SUCCESS;
}

int mms_rcb_write(struct zelos_mms_core *mms, uint8_t rcb, uint8_t attr, const struct mms_tlv *d,
		  int s)
{
	const struct zelos_mms_model *model = mms->model;
	struct zelos_mms_rcb_state *st = &mms->rcb[rcb];
	const size_t ld = strlen(model->ld);
	char ref[ZELOS_MMS_REF_MAX + 1];
	int64_t n = 0;
	uint16_t bits = 0;
	bool on = false;
	int ds = ZELOS_MMS_NO_DATA_SET;

	if (held(mms, st, s)) {
		return MMS_TEMPORARILY_UNAVAILABLE;
	}
	switch (attr) {
	case MMS_CONF_REV:
	case MMS_SQ_NUM:
	case MMS_TIME_OF_ENTRY:
	case MMS_OWNER:
		return MMS_ACCESS_DENIED;
	case MMS_RPT_ENA:
	case MMS_RESV:
	case MMS_GI:
	case MMS_PURGE_BUF:
		if (d->tag != MMS_BOOL || d->len != 1) {
			return MMS_TYPE_INCONSISTENT;
		}
		on = d->v[0] != 0;
		break;
	case MMS_OPT_FLDS:
	case MMS_TRG_OPS:
		if (!get_bits(d, &bits)) {
			return MMS_TYPE_INCONSISTENT;
		}
		break;
	case MMS_BUF_TM:
	case MMS_INTG_PD:
	case MMS_RESV_TMS:
		if (!get_number(d, &n)) {
			return MMS_TYPE_INCONSISTENT;
		}
		if (n < 0 || n > (attr == MMS_RESV_TMS ? INT16_MAX : UINT32_MAX)) {
			return MMS_VALUE_INVALID;
		}
		break;
	case MMS_ENTRY_ID:
		if (d->tag != MMS_OCTET_STRING || d->len != 8) {
			return MMS_TYPE_INCONSISTENT;
		}
		break;
	default:
		if (d->tag != MMS_VISIBLE_STRING) {
			return MMS_TYPE_INCONSISTENT;
		}
		break;
	}
	if (st->enabled && attr != MMS_RPT_ENA && attr != MMS_GI) {
		return MMS_TEMPORARILY_UNAVAILABLE;
	}

	switch (attr) {
	case MMS_RPT_ENA:
		if (on == st->enabled) {
			break;
		}
		if (!on) {
			disable(st);
			if (!st->resv && st->resv_tms == 0) {
				release(st);
			}
			break;
		}
		if (st->data_set == ZELOS_MMS_NO_DATA_SET ||
		    report_max(mms, rcb) > mms->conn[s].pdu_size) {
			return MMS_ATTRIBUTE_INCONSISTENT;
		}
		take(mms, st, s);
		st->enabled = true;
		st->sq_num = 0;
		st->integrity_at = mms->now + st->intg_pd;
		if (st->ring != NULL) {
			/* No EntryID written by this client: all that is held, and BufOvfl. */
			if (st->ring->resync != s) {
				st->ring->unsent = st->ring->count;
				st->ring->overflow = true;
			}
			st->ring->resync = -1;
		}
		break;
	case MMS_GI:
		if (on && !st->enabled) {
			return MMS_TEMPORARILY_UNAVAILABLE;
		}
		st->gi = st->gi || (on && (st->trg_ops & GI) != 0);
		break;
	case MMS_RESV:
		if (on) {
			take(mms, st, s);
			st->resv = true;
		} else {
			release(st);
		}
		break;
	case MMS_RESV_TMS:
		if (n > 0) {
			take(mms, st, s);
			st->resv_tms = (int16_t)n;
		} else {
			release(st);
		}
		break;
	case MMS_RPT_ID:
		if (d->len > ZELOS_MMS_REF_MAX) {
			return MMS_VALUE_INVALID;
		}
		for (size_t i = 0; i < d->len; i++) {
			if (d->v[i] < 0x20 || d->v[i] > 0x7E) {
				return MMS_VALUE_INVALID;
			}
		}
		memcpy(ref, d->v, d->len);
		ref[d->len] = 0;
		if (d->len == 0) {
			block_ref(mms, rcb, ref);
		}
		if (strcmp(ref, st->rpt_id) != 0) {
			memcpy(st->rpt_id, ref, sizeof(ref));
			purge(st);
		}
		break;
	case MMS_DAT_SET:
		if (d->len > 0) {
			if (d->len <= ld + 1 || memcmp(d->v, model->ld, ld) != 0 ||
			    d->v[ld] != '/') {
				return MMS_VALUE_INVALID;
			}
			ds = mms_data_set(model, &d->v[ld + 1], d->len - ld - 1);
			if (ds < 0) {
				return MMS_VALUE_INVALID;
			}
		}
		if (ds != st->data_set) {
			st->data_set = (uint8_t)ds;
			purge(st);
		}
		break;
	case MMS_OPT_FLDS:
		st->opt_flds = bits & OPT_FLDS;
		break;
	case MMS_TRG_OPS:
		if ((bits >> 8 & TRG_OPS) != st->trg_ops) {
			st->trg_ops = bits >> 8 & TRG_OPS;
			purge(st);
		}
		break;
	case MMS_BUF_TM:
		if (n != st->buf_tm) {
			st->buf_tm = (uint32_t)n;
			purge(st);
		}
		break;
	case MMS_INTG_PD:
		if (n != st->intg_pd) {
			st->intg_pd = (uint32_t)n;
			purge(st);
		}
		break;
	case MMS_PURGE_BUF:
		if (on) {
			purge(st);
		}
		break;
	default:
		return resume(st->ring, d->v, s);
	}
	return MMS_SUCCESS;
}

void mms_rcb_closed(struct zelos_mms_core *mms, int s)
{
	for (uint8_t r = 0; r < mms->model->rcb_count; r++) {
		struct zelos_mms_rcb_state *st = &mms->rcb[r];

		/* An EntryID it wrote and did not enable with is no other client's. */
		if (st->ring != NULL && st->ring->resync == s) {
			st->ring->resync = -1;
		}
		if (st->conn != s) {
			continue;
		}
		disable(st);
		if (st->resv_tms > 0) {
			st->conn = -1;
			st->hold_until = mms->now + (int64_t)st->resv_tms * MSEC_PER_S;
		} else {
			release(st);
		}
	}
}

/* v with nothing set but its type's own bits, so that two compare by their bytes. */
static union zelos_mms_value clean(uint8_t type, union zelos_mms_value v)
{
	union zelos_mms_value out;

	memset(&out, 0, sizeof(out));
	switch (type) {
	case ZELOS_MMS_BOOLEAN:
		out.boolean = v.boolean;
		break;
	case ZELOS_MMS_DBPOS:
		out.dbpos = v.dbpos & 0x3;
		break;
	case ZELOS_MMS_FLOAT32:
		out.f32 = v.f32;
		break;
	case ZELOS_MMS_QUALITY:
		out.quality = v.quality & 0xFFF8;
		break;
	default:
		out.u32 = v.u32;
		break;
	}
	return out;
}

/* The block's members among the values that changed, by its trigger options. */
static struct zelos_mms_hits triggered(const struct zelos_mms_core *mms, uint8_t r,
				       const bool *changed)
{
	const struct zelos_mms_model *model = mms->model;
	const struct zelos_mms_rcb_state *st = &mms->rcb[r];
	const struct zelos_mms_data_set *ds;
	struct zelos_mms_hits hits = {0};

	/* An unbuffered block that is not enabled notes nothing. */
	if (st->data_set == ZELOS_MMS_NO_DATA_SET || (st->ring == NULL && !st->enabled)) {
		return hits;
	}
	ds = &model->data_sets[st->data_set];
	for (size_t m = 0; m < ds->count; m++) {
		for (uint8_t i = ds->members[m]; i < mms_member_end(model, ds, m); i++) {
			const struct zelos_mms_leaf *l = &model->leaves[i];

			if (l->value >= model->value_count || !changed[l->value]) {
				continue;
			}
			if (l->type == ZELOS_MMS_QUALITY) {
				hits.qchg |= (st->trg_ops & QCHG) != 0 ? 1U << m : 0;
			} else {
				hits.dchg |= (st->trg_ops & DCHG) != 0 ? 1U << m : 0;
			}
		}
	}
	return hits;
}

void mms_scan(struct zelos_mms_core *mms)
{
	const struct zelos_mms_model *model = mms->model;
	union zelos_mms_value now[ZELOS_MMS_VALUES_MAX];
	bool changed[ZELOS_MMS_VALUES_MAX] = {false};
	bool any = false;

	memset(now, 0, sizeof(now));
	model->read(now);
	for (size_t i = 0; i < model->leaf_count; i++) {
		const struct zelos_mms_leaf *l = &model->leaves[i];

		if (l->value < model->value_count) {
			now[l->value] = clean(l->type, now[l->value]);
			/* By its bytes: a NaN that stays is no change. */
			changed[l->value] = memcmp(&now[l->value], &mms->last.value[l->value],
						   sizeof(now[0])) != 0;
			any = any || changed[l->value];
		}
	}
	if (!any) {
		return;
	}
	/* A member that changes again while its first change waits: that report goes first. */
	for (uint8_t r = 0; r < model->rcb_count; r++) {
		if ((members(triggered(mms, r, changed)) & members(mms->rcb[r].pending)) != 0) {
			flush(mms, r);
		}
	}
	for (size_t i = 0; i < model->value_count; i++) {
		if (changed[i]) {
			mms->last.value[i] = now[i];
			mms->last.changed[i] = mms->now + mms->ahead;
			mms->last.quality[i] = mms->time_quality;
		}
	}
	for (uint8_t r = 0; r < model->rcb_count; r++) {
		struct zelos_mms_rcb_state *st = &mms->rcb[r];
		const struct zelos_mms_hits hits = triggered(mms, r, changed);

		if (members(hits) != 0 && members(st->pending) == 0) {
			st->pending_since = mms->now;
			st->pending_until = mms->now + st->buf_tm;
		}
		st->pending.dchg |= hits.dchg;
		st->pending.qchg |= hits.qchg;
	}
}

int64_t mms_report_run(struct zelos_mms_core *mms)
{
	const int64_t now = mms->now;
	int64_t next = MMS_FOREVER;

	for (uint8_t r = 0; r < mms->model->rcb_count; r++) {
		struct zelos_mms_rcb_state *st = &mms->rcb[r];
		struct zelos_mms_ring *ring = st->ring;
		struct zelos_mms_entry *en = &mms->entry;
		bool integrity;

		if (st->conn < 0 && st->hold_until != 0 && now >= st->hold_until) {
			release(st);
		}
		integrity = st->enabled && (st->trg_ops & INTEGRITY) != 0 && st->intg_pd > 0;
		/* What changed goes before an integrity report or a general interrogation. */
		if (now >= st->pending_until || st->gi || (integrity && now >= st->integrity_at)) {
			flush(mms, r);
		}
		if (integrity && st->enabled && now >= st->integrity_at) {
			fill(mms, en, all_members(&mms->model->data_sets[st->data_set]), INTEGRITY,
			     now);
			emit(mms, r, en);
			st->integrity_at += st->intg_pd;
			/* Late: on from now, no catch-up burst. */
			if (st->integrity_at <= now) {
				st->integrity_at = now + st->intg_pd;
			}
		}
		for (int i = 0;
		     i < ZELOS_MMS_BURST && ring != NULL && st->enabled && ring->unsent > 0; i++) {
			const size_t at =
				(ring->head + ZELOS_MMS_ENTRIES - ring->unsent) % ZELOS_MMS_ENTRIES;

			ring->unsent--;
			send_report(mms, r, &ring->entry[at]);
		}
		if (st->enabled && st->gi && (ring == NULL || ring->unsent == 0)) {
			fill(mms, en, all_members(&mms->model->data_sets[st->data_set]), GI, now);
			if (ring != NULL) {
				en->id = ++ring->last;
			}
			st->gi = false;
			send_report(mms, r, en);
		}

		if (st->conn < 0 && st->hold_until != 0) {
			next = MMS_MIN(next, st->hold_until);
		}
		if (members(st->pending) != 0) {
			next = MMS_MIN(next, st->pending_until);
		}
		if (st->enabled && (st->trg_ops & INTEGRITY) != 0 && st->intg_pd > 0) {
			next = MMS_MIN(next, st->integrity_at);
		}
		if (st->enabled && (st->gi || (ring != NULL && ring->unsent > 0))) {
			next = now;
		}
	}
	return next;
}
