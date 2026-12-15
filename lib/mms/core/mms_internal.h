/* What the MMS core's files share. Not an API: see include/zelos/mms.h. */

#ifndef ZELOS_MMS_INTERNAL_H_
#define ZELOS_MMS_INTERNAL_H_

#include <zelos/mms.h>

#include <string.h>

/* Evaluates both twice: no calls in its arguments. */
#define MMS_MIN(a, b) ((a) < (b) ? (a) : (b))
#define MMS_FOREVER INT64_MAX

/* DataAccessError (ISO 9506-2); MMS_SUCCESS is none. */
enum {
	MMS_SUCCESS = -1,
	MMS_TEMPORARILY_UNAVAILABLE = 2,
	MMS_ACCESS_DENIED = 3,
	MMS_TYPE_INCONSISTENT = 7,
	MMS_ATTRIBUTE_INCONSISTENT = 8,
	MMS_ACCESS_UNSUPPORTED = 9,
	MMS_NON_EXISTENT = 10,
	MMS_VALUE_INVALID = 11,
};

/* MMS Data and TypeSpecification tags. */
enum {
	MMS_STRUCTURE = 0xA2,
	MMS_BOOL = 0x83,
	MMS_BIT_STRING = 0x84,
	MMS_INTEGER = 0x85,
	MMS_UNSIGNED = 0x86,
	MMS_FLOAT = 0x87,
	MMS_OCTET_STRING = 0x89,
	MMS_VISIBLE_STRING = 0x8A,
	MMS_BINARY_TIME = 0x8C,
	MMS_UTC_TIME = 0x91,
};

/* A report control block's attributes, in the order of IEC 61850-8-1. */
enum {
	MMS_RPT_ID,
	MMS_RPT_ENA,
	MMS_RESV,
	MMS_DAT_SET,
	MMS_CONF_REV,
	MMS_OPT_FLDS,
	MMS_BUF_TM,
	MMS_SQ_NUM,
	MMS_TRG_OPS,
	MMS_INTG_PD,
	MMS_GI,
	MMS_PURGE_BUF,
	MMS_ENTRY_ID,
	MMS_TIME_OF_ENTRY,
	MMS_RESV_TMS,
	MMS_OWNER,
	MMS_RCB_ATTRS,
};

/*
 * A BER writer over a fixed buffer. A TLV whose length is not known yet is
 * opened and closed; closing moves its content to make room for a long length.
 * Past the buffer or the depth it sets overflow and writes no more.
 */
#define MMS_ENC_DEPTH 24

struct mms_enc {
	uint8_t *buf;
	size_t len;
	size_t cap;
	bool overflow;
	uint8_t depth;
	uint16_t open[MMS_ENC_DEPTH];
};

void mms_put(struct mms_enc *e, const void *src, size_t n);
void mms_tlv(struct mms_enc *e, uint8_t tag, const void *v, size_t n);
void mms_begin(struct mms_enc *e, uint8_t tag);
void mms_end(struct mms_enc *e);
void mms_u8(struct mms_enc *e, uint8_t tag, uint8_t v);
void mms_str(struct mms_enc *e, uint8_t tag, const char *s);
void mms_int(struct mms_enc *e, uint8_t tag, int64_t v);
void mms_bool(struct mms_enc *e, uint8_t tag, bool v);
/* A leaf's value as MMS Data; not for ZELOS_MMS_TIME. */
void mms_value(struct mms_enc *e, uint8_t type, union zelos_mms_value v);

/* One TLV of a definite length and a one-byte tag. */
struct mms_tlv {
	uint8_t tag;
	const uint8_t *v;
	size_t len;
};

/* The TLV at *p, which moves past it. False: malformed, or it passes end. */
bool mms_next(const uint8_t **p, const uint8_t *end, struct mms_tlv *t);
/* The first TLV with this tag inside in. */
bool mms_find(const struct mms_tlv *in, uint8_t tag, struct mms_tlv *t);
/* An INTEGER's value, of up to 8 bytes. */
bool mms_get_int(const struct mms_tlv *t, int64_t *v);

/*
 * The model as the names MMS serves: every leaf, then after a logical node's
 * last leaf its unbuffered and its buffered blocks' attributes.
 */
struct mms_object {
	/* A model leaf, or -1: attribute attr of block rcb. */
	int16_t leaf;
	uint8_t rcb;
	uint8_t attr;
};

struct mms_iter {
	uint8_t leaf;
	uint8_t pass;
	uint8_t rcb;
	uint8_t attr;
	struct mms_object at;
	/* The item name, "LN$FC$..."; its untruncated length. */
	size_t len;
	char name[ZELOS_MMS_NAME_MAX + 1];
};

/* The next name, from a zeroed iterator. False: no more. */
bool mms_iter_next(const struct zelos_mms_model *model, struct mms_iter *it);
int mms_model_check(const struct zelos_mms_model *model);
/* a + sep + b into out (cap bytes, NUL included); the length it needs. */
size_t mms_join(char *out, size_t cap, const char *a, char sep, const char *b);
/* A leaf's item name; its length. */
size_t mms_leaf_name(const struct zelos_mms_model *model, uint8_t leaf, char *out);
/* The data set named item, or -1. */
int mms_data_set(const struct zelos_mms_model *model, const uint8_t *item, size_t len);
/* One past the last leaf of a data set's member m: its one leaf, or its data object's. */
uint8_t mms_member_end(const struct zelos_mms_model *model, const struct zelos_mms_data_set *ds,
		       size_t m);
/* The member's item name, a data object's without its attributes; its length. */
size_t mms_member_name(const struct zelos_mms_model *model, const struct zelos_mms_data_set *ds,
		       size_t m, char *out);

enum {
	MMS_NONE,
	MMS_LEAF,
	MMS_BRANCH,
};

/* What item names: MMS_LEAF fills *at. */
int mms_lookup(const struct zelos_mms_core *mms, const uint8_t *item, size_t len,
	       struct mms_object *at);
/*
 * The object item names, as a TypeSpecification or as Data from the values at.
 * MMS_NONE writes nothing.
 */
int mms_object(const struct zelos_mms_core *mms, struct mms_enc *e, const uint8_t *item, size_t len,
	       bool type, const struct zelos_mms_values *at);
/* A data set member's value as Data, from the values at. */
void mms_member_value(const struct zelos_mms_core *mms, struct mms_enc *e,
		      const struct zelos_mms_data_set *ds, size_t m,
		      const struct zelos_mms_values *at);

const char *mms_rcb_attr(uint8_t attr);
bool mms_rcb_has(const struct zelos_mms_rcb *rcb, uint8_t attr);
void mms_rcb_init(struct zelos_mms_core *mms, uint32_t boot);
void mms_rcb_value(const struct zelos_mms_core *mms, struct mms_enc *e, uint8_t rcb, uint8_t attr);
void mms_rcb_type(struct mms_enc *e, const struct zelos_mms_rcb *rcb, uint8_t attr);
/* Write an attribute from socket s. MMS_SUCCESS or a DataAccessError. */
int mms_rcb_write(struct zelos_mms_core *mms, uint8_t rcb, uint8_t attr, const struct mms_tlv *data,
		  int s);
/* Socket s closed: its blocks are disabled and released or held. */
void mms_rcb_closed(struct zelos_mms_core *mms, int s);
/* Read the values and note what changed. */
void mms_scan(struct zelos_mms_core *mms);
/* Send the reports due. When to run again at the latest. */
int64_t mms_report_run(struct zelos_mms_core *mms);

/* One MMS PDU from an associated client. False: malformed, close. */
bool mms_pdu(struct zelos_mms_core *mms, int s, const uint8_t *p, size_t len);
/* Send the MMS PDU of len bytes at &mms->out[ZELOS_MMS_HEAD] on socket s. */
void mms_send_pdu(struct zelos_mms_core *mms, int s, size_t len);

#endif /* ZELOS_MMS_INTERNAL_H_ */
