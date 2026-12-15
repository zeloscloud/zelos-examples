/*
 * MMS PDUs from an associated client (ISO 9506-2), no I/O: the confirmed
 * services, and the reject or error every other request gets.
 */

#include "mms_internal.h"

/* Confirmed services by their request tag, and other PDUs. */
#define STATUS 0x80
#define GET_NAME_LIST 0xA1
#define IDENTIFY 0x82
#define READ 0xA4
#define WRITE 0xA5
#define GET_VARIABLE_ACCESS_ATTRIBUTES 0xA6
#define GET_NAMED_VARIABLE_LIST_ATTRIBUTES 0xAC
#define CONFIRMED_REQUEST 0xA0
#define CONFIRMED_RESPONSE 0xA1
#define CONFIRMED_ERROR 0xA2
#define REJECT 0xA4
#define CANCEL_REQUEST 0x85
#define INITIATE_REQUEST 0xA8
#define CONCLUDE_REQUEST 0x8B
#define CONCLUDE_RESPONSE 0x8C

/* ServiceError: class, then code. */
#define ERROR_DEFINITION 2
#define OBJECT_UNDEFINED 1
#define ERROR_SERVICE 4
#define PDU_SIZE 3
#define CONTINUATION_INVALID 4
#define ERROR_ACCESS 7
#define OBJECT_ACCESS_UNSUPPORTED 1

/* RejectPDU: the PDU type rejected, then why. */
#define REJECT_CONFIRMED_REQUEST 0x81
#define UNRECOGNIZED_SERVICE 1
#define INVALID_ARGUMENT 4
#define REJECT_CANCEL_REQUEST 0x87
#define INVALID_INVOKE_ID 1

/* getNameList object classes. */
#define CLASS_NAMED_VARIABLE 0
#define CLASS_NAMED_VARIABLE_LIST 2
#define CLASS_DOMAIN 9

/* What a name list page keeps free for moreFollows and the lengths around it. */
#define LIST_TAIL 12

/* A response's start: the PDU tag, then the request's invokeID under id_tag. */
static void begin(struct zelos_mms_core *mms, int s, struct mms_enc *e, uint8_t pdu, uint8_t id_tag,
		  const struct mms_tlv *id)
{
	*e = (struct mms_enc){
		.buf = &mms->out[ZELOS_MMS_HEAD],
		.cap = mms->conn[s].pdu_size,
	};
	mms_begin(e, pdu);
	mms_tlv(e, id_tag, id->v, id->len);
}

static void error(struct zelos_mms_core *mms, int s, const struct mms_tlv *id, uint8_t kind,
		  uint8_t code)
{
	struct mms_enc e;

	begin(mms, s, &e, CONFIRMED_ERROR, 0x80, id);
	mms_begin(&e, 0xA2);
	mms_begin(&e, 0xA0);
	mms_u8(&e, 0x80 | kind, code);
	mms_end(&e);
	mms_end(&e);
	mms_end(&e);
	mms_send_pdu(mms, s, e.len);
}

static void reject(struct zelos_mms_core *mms, int s, const struct mms_tlv *id, uint8_t type,
		   uint8_t code)
{
	struct mms_enc e;

	begin(mms, s, &e, REJECT, 0x80, id);
	mms_u8(&e, type, code);
	mms_end(&e);
	mms_send_pdu(mms, s, e.len);
}

/* A confirmed response is complete: send it, or pdu-size if it did not fit. */
static void respond(struct zelos_mms_core *mms, int s, const struct mms_tlv *id, struct mms_enc *e)
{
	mms_end(e);
	if (e->overflow || e->depth != 0) {
		error(mms, s, id, ERROR_SERVICE, PDU_SIZE);
		return;
	}
	mms_send_pdu(mms, s, e->len);
}

static bool is(const struct mms_tlv *t, const char *name)
{
	return strlen(name) == t->len && memcmp(t->v, name, t->len) == 0;
}

/* The item of an ObjectName, if it is domain-specific and of this domain. */
static bool object_item(const struct zelos_mms_core *mms, const struct mms_tlv *name,
			struct mms_tlv *item)
{
	struct mms_tlv specific;
	struct mms_tlv domain;
	const uint8_t *p;

	if (!mms_find(name, 0xA1, &specific)) {
		return false;
	}
	p = specific.v;
	return mms_next(&p, specific.v + specific.len, &domain) && domain.tag == 0x1A &&
	       mms_next(&p, specific.v + specific.len, item) && item->tag == 0x1A &&
	       is(&domain, mms->model->ld);
}

/* A page of a name list, after the name continueAfter gives. */
struct list {
	struct mms_enc *e;
	const struct mms_tlv *after;
	bool started;
	bool more;
};

/* The list's next name. False: the page is full. */
static bool list_name(struct list *l, const char *name, size_t len)
{
	if (!l->started) {
		l->started = l->after->len == len && memcmp(l->after->v, name, len) == 0;
		return true;
	}
	if (l->e->cap - l->e->len < 2 + len + LIST_TAIL) {
		l->more = true;
		return false;
	}
	mms_tlv(l->e, 0x1A, name, len);
	return true;
}

/* Every level of every name once: "LN", "LN$FC", "LN$FC$DO"... */
static void list_variables(const struct zelos_mms_core *mms, struct list *l)
{
	struct mms_iter it = {0};
	char prev[ZELOS_MMS_NAME_MAX + 1] = "";

	while (mms_iter_next(mms->model, &it)) {
		for (size_t i = 1; i <= it.len; i++) {
			if (it.name[i] != '$' && it.name[i] != 0) {
				continue;
			}
			/* New unless the name before had it too. */
			if ((strncmp(prev, it.name, i) != 0 || (prev[i] != '$' && prev[i] != 0)) &&
			    !list_name(l, it.name, i)) {
				return;
			}
		}
		memcpy(prev, it.name, sizeof(prev));
	}
}

static void get_name_list(struct zelos_mms_core *mms, int s, const struct mms_tlv *id,
			  const struct mms_tlv *req)
{
	const struct zelos_mms_model *model = mms->model;
	struct mms_tlv t;
	struct mms_tlv kind;
	struct mms_tlv scope;
	struct mms_tlv after = {0};
	struct mms_enc e;
	struct list l = {.e = &e, .after = &after};
	const uint8_t *p;

	if (!mms_find(req, 0xA0, &t) || !mms_find(&t, 0x80, &kind) || kind.len != 1 ||
	    !mms_find(req, 0xA1, &t)) {
		reject(mms, s, id, REJECT_CONFIRMED_REQUEST, INVALID_ARGUMENT);
		return;
	}
	p = t.v;
	if (!mms_next(&p, t.v + t.len, &scope)) {
		reject(mms, s, id, REJECT_CONFIRMED_REQUEST, INVALID_ARGUMENT);
		return;
	}
	if (scope.tag == 0x81 && !is(&scope, model->ld)) {
		error(mms, s, id, ERROR_DEFINITION, OBJECT_UNDEFINED);
		return;
	}
	l.started = !mms_find(req, 0x82, &after);

	begin(mms, s, &e, CONFIRMED_RESPONSE, 0x02, id);
	mms_begin(&e, GET_NAME_LIST);
	mms_begin(&e, 0xA0);
	if (scope.tag == 0x80 && kind.v[0] == CLASS_DOMAIN) {
		/* VMD-specific: the one domain. */
		list_name(&l, model->ld, strlen(model->ld));
	} else if (scope.tag == 0x81 && kind.v[0] == CLASS_NAMED_VARIABLE) {
		list_variables(mms, &l);
	} else if (scope.tag == 0x81 && kind.v[0] == CLASS_NAMED_VARIABLE_LIST) {
		for (size_t i = 0; i < model->data_set_count; i++) {
			const char *name = model->data_sets[i].name;

			if (!list_name(&l, name, strlen(name))) {
				break;
			}
		}
	} else {
		/* Nothing of any other class or scope: an empty list. */
		l.started = l.started || after.len == 0;
	}
	if (!l.started) {
		error(mms, s, id, ERROR_SERVICE, CONTINUATION_INVALID);
		return;
	}
	mms_end(&e);
	mms_bool(&e, 0x81, l.more);
	mms_end(&e);
	respond(mms, s, id, &e);
}

static void failure(struct mms_enc *e, int code)
{
	mms_u8(e, 0x80, (uint8_t)code);
}

static void read_variables(struct zelos_mms_core *mms, int s, const struct mms_tlv *id,
			   const struct mms_tlv *req)
{
	const struct zelos_mms_model *model = mms->model;
	struct mms_tlv t;
	struct mms_tlv spec;
	struct mms_tlv item;
	struct mms_enc e;
	const uint8_t *p;
	int ds;

	if (mms_find(req, 0x80, &t) && (t.len != 1 || t.v[0] != 0)) {
		/* specificationWithResult. */
		error(mms, s, id, ERROR_ACCESS, OBJECT_ACCESS_UNSUPPORTED);
		return;
	}
	if (!mms_find(req, 0xA1, &t)) {
		reject(mms, s, id, REJECT_CONFIRMED_REQUEST, INVALID_ARGUMENT);
		return;
	}
	p = t.v;
	if (!mms_next(&p, t.v + t.len, &spec) || (spec.tag != 0xA0 && spec.tag != 0xA1)) {
		reject(mms, s, id, REJECT_CONFIRMED_REQUEST, INVALID_ARGUMENT);
		return;
	}
	/* Before the response is begun: a change found may send a report. */
	mms_scan(mms);

	begin(mms, s, &e, CONFIRMED_RESPONSE, 0x02, id);
	mms_begin(&e, READ);
	mms_begin(&e, 0xA1);
	if (spec.tag == 0xA1) {
		/* A named variable list: its members in order. */
		ds = object_item(mms, &spec, &item) ? mms_data_set(model, item.v, item.len) : -1;
		if (ds < 0) {
			error(mms, s, id, ERROR_DEFINITION, OBJECT_UNDEFINED);
			return;
		}
		for (size_t m = 0; m < model->data_sets[ds].count; m++) {
			mms_member_value(mms, &e, &model->data_sets[ds], m, &mms->last);
		}
	}
	for (p = spec.v; spec.tag == 0xA0 && p < spec.v + spec.len;) {
		struct mms_tlv variable;
		struct mms_tlv name;

		if (!mms_next(&p, spec.v + spec.len, &variable) || variable.tag != 0x30 ||
		    !mms_find(&variable, 0xA0, &name)) {
			reject(mms, s, id, REJECT_CONFIRMED_REQUEST, INVALID_ARGUMENT);
			return;
		}
		if (mms_find(&variable, 0xA5, &t)) {
			/* Alternate access. */
			failure(&e, MMS_ACCESS_UNSUPPORTED);
		} else if (!object_item(mms, &name, &item) ||
			   mms_object(mms, &e, item.v, item.len, false, &mms->last) == MMS_NONE) {
			failure(&e, MMS_NON_EXISTENT);
		}
	}
	mms_end(&e);
	mms_end(&e);
	respond(mms, s, id, &e);
}

/* How many TLVs in is made of, or -1: malformed. */
static int count(const struct mms_tlv *in)
{
	const uint8_t *p = in->v;
	struct mms_tlv t;
	int n = 0;

	while (p < in->v + in->len) {
		if (!mms_next(&p, in->v + in->len, &t)) {
			return -1;
		}
		n++;
	}
	return n;
}

static void write_variables(struct zelos_mms_core *mms, int s, const struct mms_tlv *id,
			    const struct mms_tlv *req)
{
	const uint8_t *p = req->v;
	const uint8_t *v;
	const uint8_t *d;
	struct mms_tlv spec;
	struct mms_tlv data;
	struct mms_enc e;
	int values;

	if (!mms_next(&p, req->v + req->len, &spec) || !mms_next(&p, req->v + req->len, &data) ||
	    data.tag != 0xA0 || (spec.tag != 0xA0 && spec.tag != 0xA1)) {
		reject(mms, s, id, REJECT_CONFIRMED_REQUEST, INVALID_ARGUMENT);
		return;
	}
	values = count(&data);
	/* A value for each variable, checked before any is written. */
	if (values <= 0 || (spec.tag == 0xA0 && count(&spec) != values)) {
		reject(mms, s, id, REJECT_CONFIRMED_REQUEST, INVALID_ARGUMENT);
		return;
	}

	begin(mms, s, &e, CONFIRMED_RESPONSE, 0x02, id);
	mms_begin(&e, WRITE);
	v = spec.v;
	d = data.v;
	for (int i = 0; i < values; i++) {
		struct mms_tlv variable;
		struct mms_tlv name;
		struct mms_tlv item;
		struct mms_tlv value;
		struct mms_object at;
		/* A named variable list holds nothing that can be written. */
		int code = MMS_ACCESS_DENIED;

		(void)mms_next(&d, data.v + data.len, &value);
		if (spec.tag == 0xA0) {
			(void)mms_next(&v, spec.v + spec.len, &variable);
			if (!mms_find(&variable, 0xA0, &name) || !object_item(mms, &name, &item)) {
				code = MMS_NON_EXISTENT;
			} else {
				switch (mms_lookup(mms, item.v, item.len, &at)) {
				case MMS_NONE:
					code = MMS_NON_EXISTENT;
					break;
				case MMS_LEAF:
					if (at.leaf < 0) {
						code = mms_rcb_write(mms, at.rcb, at.attr, &value,
								     s);
					}
					break;
				default:
					break;
				}
			}
		}
		if (code == MMS_SUCCESS) {
			mms_tlv(&e, 0x81, NULL, 0);
		} else {
			failure(&e, code);
		}
	}
	mms_end(&e);
	respond(mms, s, id, &e);
}

static void get_variable_access_attributes(struct zelos_mms_core *mms, int s,
					   const struct mms_tlv *id, const struct mms_tlv *req)
{
	struct mms_tlv name;
	struct mms_tlv item;
	struct mms_enc e;

	begin(mms, s, &e, CONFIRMED_RESPONSE, 0x02, id);
	mms_begin(&e, GET_VARIABLE_ACCESS_ATTRIBUTES);
	/* mmsDeletable: no. */
	mms_bool(&e, 0x80, false);
	mms_begin(&e, 0xA2);
	if (!mms_find(req, 0xA0, &name) || !object_item(mms, &name, &item) ||
	    mms_object(mms, &e, item.v, item.len, true, NULL) == MMS_NONE) {
		error(mms, s, id, ERROR_DEFINITION, OBJECT_UNDEFINED);
		return;
	}
	mms_end(&e);
	mms_end(&e);
	respond(mms, s, id, &e);
}

static void get_named_variable_list_attributes(struct zelos_mms_core *mms, int s,
					       const struct mms_tlv *id, const struct mms_tlv *req)
{
	const struct zelos_mms_model *model = mms->model;
	struct mms_tlv item;
	struct mms_enc e;
	char name[ZELOS_MMS_NAME_MAX + 1];
	const int ds = object_item(mms, req, &item) ? mms_data_set(model, item.v, item.len) : -1;

	if (ds < 0) {
		error(mms, s, id, ERROR_DEFINITION, OBJECT_UNDEFINED);
		return;
	}
	begin(mms, s, &e, CONFIRMED_RESPONSE, 0x02, id);
	mms_begin(&e, GET_NAMED_VARIABLE_LIST_ATTRIBUTES);
	mms_bool(&e, 0x80, false);
	mms_begin(&e, 0xA1);
	for (size_t m = 0; m < model->data_sets[ds].count; m++) {
		mms_member_name(model, &model->data_sets[ds], m, name);
		mms_begin(&e, 0x30);
		mms_begin(&e, 0xA0);
		mms_begin(&e, 0xA1);
		mms_str(&e, 0x1A, model->ld);
		mms_str(&e, 0x1A, name);
		mms_end(&e);
		mms_end(&e);
		mms_end(&e);
	}
	mms_end(&e);
	mms_end(&e);
	respond(mms, s, id, &e);
}

/* status: state changes allowed, operational. identify: the model's three names. */
static void vmd(struct zelos_mms_core *mms, int s, const struct mms_tlv *id, uint8_t service)
{
	const struct zelos_mms_model *model = mms->model;
	struct mms_enc e;

	begin(mms, s, &e, CONFIRMED_RESPONSE, 0x02, id);
	mms_begin(&e, 0x20 | service);
	if (service == STATUS) {
		mms_u8(&e, 0x80, 0);
		mms_u8(&e, 0x81, 0);
	} else {
		mms_str(&e, 0x80, model->vendor);
		mms_str(&e, 0x81, model->name);
		mms_str(&e, 0x82, model->revision);
	}
	mms_end(&e);
	respond(mms, s, id, &e);
}

bool mms_pdu(struct zelos_mms_core *mms, int s, const uint8_t *p, size_t len)
{
	const uint8_t *end = p + len;
	struct mms_tlv top;
	struct mms_tlv id;
	struct mms_tlv req;

	if (len < 2) {
		return false;
	}
	switch (p[0]) {
	case CONFIRMED_REQUEST:
		break;
	case CONCLUDE_REQUEST:
		mms->out[ZELOS_MMS_HEAD] = CONCLUDE_RESPONSE;
		mms->out[ZELOS_MMS_HEAD + 1] = 0;
		mms_send_pdu(mms, s, 2);
		return true;
	case CANCEL_REQUEST:
		/* Requests are answered as they come: none is ever outstanding. */
		if (!mms_next(&p, end, &id)) {
			return false;
		}
		reject(mms, s, &id, REJECT_CANCEL_REQUEST, INVALID_INVOKE_ID);
		return true;
	case INITIATE_REQUEST:
		return false;
	default:
		/* Responses, errors, rejects, unconfirmed: nothing to answer. */
		return true;
	}
	if (!mms_next(&p, end, &top)) {
		return false;
	}
	p = top.v;
	end = top.v + top.len;
	if (!mms_next(&p, end, &id) || id.tag != 0x02 || id.len == 0 || id.len > 5 || p == end) {
		return false;
	}
	switch (p[0]) {
	case STATUS:
	case IDENTIFY:
		vmd(mms, s, &id, p[0]);
		return true;
	case GET_NAME_LIST:
	case READ:
	case WRITE:
	case GET_VARIABLE_ACCESS_ATTRIBUTES:
	case GET_NAMED_VARIABLE_LIST_ATTRIBUTES:
		break;
	default:
		reject(mms, s, &id, REJECT_CONFIRMED_REQUEST, UNRECOGNIZED_SERVICE);
		return true;
	}
	if (!mms_next(&p, end, &req)) {
		return false;
	}
	switch (req.tag) {
	case GET_NAME_LIST:
		get_name_list(mms, s, &id, &req);
		break;
	case READ:
		read_variables(mms, s, &id, &req);
		break;
	case WRITE:
		write_variables(mms, s, &id, &req);
		break;
	case GET_VARIABLE_ACCESS_ATTRIBUTES:
		get_variable_access_attributes(mms, s, &id, &req);
		break;
	default:
		get_named_variable_list_attributes(mms, s, &id, &req);
		break;
	}
	return true;
}
