/*
 * The model as MMS objects, no I/O: the item names of a logical device
 * (IEC 61850-8-1: LN$FC$DO$DA...), and the value or type of the object a name
 * stands for at any level, built from the leaves below it without recursion.
 */

#include "mms_internal.h"

#include <errno.h>

#define MSEC_PER_S 1000

size_t mms_join(char *out, size_t cap, const char *a, char sep, const char *b)
{
	const size_t na = strlen(a);
	const size_t nb = strlen(b);
	size_t n = 0;

	for (size_t i = 0; i < na + 1 + nb; i++) {
		const char c = i < na ? a[i] : i == na ? sep : b[i - na - 1];

		if (n + 1 < cap) {
			out[n++] = c;
		}
	}
	out[n] = 0;
	return na + 1 + nb;
}

size_t mms_leaf_name(const struct zelos_mms_model *model, uint8_t leaf, char *out)
{
	const struct zelos_mms_leaf *l = &model->leaves[leaf];
	char part[ZELOS_MMS_NAME_MAX + 1];
	const size_t n = mms_join(part, sizeof(part), l->ln, '$', l->fc);

	/* Too long already: the caller sees it by the length. */
	return mms_join(out, sizeof(part), part, '$', l->path) + (n > ZELOS_MMS_NAME_MAX ? n : 0);
}

static bool same_node(const struct zelos_mms_model *model, uint8_t a, uint8_t b)
{
	return strcmp(model->leaves[a].ln, model->leaves[b].ln) == 0;
}

bool mms_iter_next(const struct zelos_mms_model *model, struct mms_iter *it)
{
	char part[ZELOS_MMS_NAME_MAX + 1];

	for (;;) {
		if (it->leaf >= model->leaf_count) {
			return false;
		}
		if (it->pass == 0) {
			it->at = (struct mms_object){.leaf = it->leaf};
			it->len = mms_leaf_name(model, it->leaf, it->name);
			if (it->leaf + 1 == model->leaf_count ||
			    !same_node(model, it->leaf, it->leaf + 1)) {
				/* The logical node's last leaf: its blocks follow. */
				it->pass = 1;
				it->rcb = 0;
				it->attr = 0;
			} else {
				it->leaf++;
			}
			return true;
		}
		for (; it->rcb < model->rcb_count; it->rcb++, it->attr = 0) {
			const struct zelos_mms_rcb *rcb = &model->rcbs[it->rcb];

			if (rcb->buffered != (it->pass == 2) ||
			    strcmp(rcb->ln, model->leaves[it->leaf].ln) != 0) {
				continue;
			}
			while (it->attr < MMS_RCB_ATTRS) {
				const uint8_t attr = it->attr++;

				if (!mms_rcb_has(rcb, attr)) {
					continue;
				}
				it->at = (struct mms_object){-1, it->rcb, attr};
				it->len = mms_join(part, sizeof(part), rcb->ln, '$',
						   rcb->buffered ? "BR" : "RP");
				if (it->len <= ZELOS_MMS_NAME_MAX) {
					it->len = mms_join(it->name, sizeof(it->name), part, '$',
							   rcb->name);
				}
				if (it->len <= ZELOS_MMS_NAME_MAX) {
					memcpy(part, it->name, it->len + 1);
					it->len = mms_join(it->name, sizeof(it->name), part, '$',
							   mms_rcb_attr(attr));
				}
				return true;
			}
		}
		it->rcb = 0;
		it->attr = 0;
		if (it->pass == 1) {
			it->pass = 2;
		} else {
			it->pass = 0;
			it->leaf++;
		}
	}
}

/* Components of a name: 0 if one is empty. */
static uint8_t depth_of(const char *name)
{
	uint8_t n = 1;

	for (size_t i = 0;; i++) {
		if (name[i] == '$' || name[i] == 0) {
			if (i == 0 || name[i - 1] == '$') {
				return 0;
			}
			if (name[i] == 0) {
				return n;
			}
			n++;
		}
	}
}

/* Leading components two names share. */
static uint8_t shared(const char *a, const char *b)
{
	uint8_t n = 0;

	for (size_t i = 0;; i++) {
		const bool end_a = a[i] == '$' || a[i] == 0;
		const bool end_b = b[i] == '$' || b[i] == 0;

		if (end_a && end_b) {
			n++;
			if (a[i] == 0 || b[i] == 0) {
				return n;
			}
		} else if (a[i] != b[i]) {
			return n;
		}
	}
}

/* Component i of a name, its length in *len. */
static const char *component(const char *name, uint8_t i, size_t *len)
{
	while (i > 0) {
		if (*name++ == '$') {
			i--;
		}
	}
	*len = strcspn(name, "$");
	return name;
}

static bool is(const uint8_t *item, size_t len, const char *name)
{
	return strlen(name) == len && memcmp(item, name, len) == 0;
}

int mms_data_set(const struct zelos_mms_model *model, const uint8_t *item, size_t len)
{
	for (int i = 0; i < model->data_set_count; i++) {
		if (is(item, len, model->data_sets[i].name)) {
			return i;
		}
	}
	return -1;
}

/* Are two leaves of one data object? */
static bool same_object(const struct zelos_mms_model *model, size_t a, size_t b)
{
	const struct zelos_mms_leaf *x = &model->leaves[a];
	const struct zelos_mms_leaf *y = &model->leaves[b];
	const size_t object = strcspn(x->path, "$");

	return strcmp(x->ln, y->ln) == 0 && strcmp(x->fc, y->fc) == 0 &&
	       strcspn(y->path, "$") == object && memcmp(x->path, y->path, object) == 0;
}

uint8_t mms_member_end(const struct zelos_mms_model *model, const struct zelos_mms_data_set *ds,
		       size_t m)
{
	uint8_t end = ds->members[m] + 1;

	while (ds->objects && end < model->leaf_count && same_object(model, ds->members[m], end)) {
		end++;
	}
	return end;
}

size_t mms_member_name(const struct zelos_mms_model *model, const struct zelos_mms_data_set *ds,
		       size_t m, char *out)
{
	const struct zelos_mms_leaf *l = &model->leaves[ds->members[m]];
	size_t n = mms_leaf_name(model, ds->members[m], out);

	if (ds->objects) {
		n = strlen(l->ln) + 1 + strlen(l->fc) + 1 + strcspn(l->path, "$");
		out[n] = 0;
	}
	return n;
}

int mms_model_check(const struct zelos_mms_model *model)
{
	struct mms_iter a = {0};
	size_t buffered = 0;

	if (model->vendor == NULL || model->name == NULL || model->revision == NULL ||
	    model->ld[0] == 0 || strlen(model->ld) > ZELOS_MMS_NAME_MAX || model->leaf_count == 0 ||
	    model->value_count > ZELOS_MMS_VALUES_MAX || model->rcb_count > ZELOS_MMS_RCBS_MAX ||
	    model->data_set_count >= ZELOS_MMS_NO_DATA_SET) {
		return -EINVAL;
	}
	for (size_t i = 0; i < model->leaf_count; i++) {
		const struct zelos_mms_leaf *l = &model->leaves[i];

		if (l->type > ZELOS_MMS_TIME ||
		    (l->value >= model->value_count &&
		     (l->value != ZELOS_MMS_NO_VALUE || l->type < ZELOS_MMS_QUALITY)) ||
		    (l->type == ZELOS_MMS_TIME && l->value != ZELOS_MMS_NO_VALUE)) {
			return -EINVAL;
		}
	}
	for (size_t i = 0; i < model->data_set_count; i++) {
		const struct zelos_mms_data_set *ds = &model->data_sets[i];

		if (depth_of(ds->name) != 2 || strlen(ds->name) > ZELOS_MMS_NAME_MAX ||
		    ds->count == 0 || ds->count > ZELOS_MMS_MEMBERS_MAX) {
			return -EINVAL;
		}
		for (size_t m = 0; m < ds->count; m++) {
			const uint8_t leaf = ds->members[m];

			/* A data attribute, no time; or a data object from its first leaf. */
			if (leaf >= model->leaf_count ||
			    (ds->objects ? leaf > 0 && same_object(model, leaf - 1, leaf)
					 : model->leaves[leaf].type == ZELOS_MMS_TIME)) {
				return -EINVAL;
			}
		}
	}
	for (size_t i = 0; i < model->rcb_count; i++) {
		const struct zelos_mms_rcb *rcb = &model->rcbs[i];
		bool node = false;

		for (size_t l = 0; l < model->leaf_count; l++) {
			node = node || strcmp(model->leaves[l].ln, rcb->ln) == 0;
		}
		if (!node || rcb->data_set >= model->data_set_count) {
			return -EINVAL;
		}
		buffered += rcb->buffered;
	}
	if (buffered > ZELOS_MMS_BUFFERED_MAX) {
		return -EINVAL;
	}
	/* Depth first: further down the list, a name shares no more with this one. */
	while (mms_iter_next(model, &a)) {
		struct mms_iter b = a;
		const uint8_t depth = depth_of(a.name);
		uint8_t most = depth;

		if (a.len > ZELOS_MMS_NAME_MAX || depth == 0) {
			return -EINVAL;
		}
		while (mms_iter_next(model, &b)) {
			const uint8_t n =
				b.len > ZELOS_MMS_NAME_MAX ? most : shared(a.name, b.name);

			/* The same name, a leaf above another, or a branch left and entered again.
			 */
			if (n >= depth || n == depth_of(b.name) || n > most) {
				return -EINVAL;
			}
			most = n;
		}
	}
	return 0;
}

/* Does the name start with the object item names, at a component's end? */
static bool below(const char *name, const uint8_t *item, size_t len)
{
	return strlen(name) >= len && memcmp(name, item, len) == 0 &&
	       (name[len] == '$' || name[len] == 0);
}

int mms_lookup(const struct zelos_mms_core *mms, const uint8_t *item, size_t len,
	       struct mms_object *at)
{
	struct mms_iter it = {0};

	if (len == 0 || len > ZELOS_MMS_NAME_MAX) {
		return MMS_NONE;
	}
	while (mms_iter_next(mms->model, &it)) {
		if (below(it.name, item, len)) {
			*at = it.at;
			return it.name[len] == 0 ? MMS_LEAF : MMS_BRANCH;
		}
	}
	return MMS_NONE;
}

/* A time leaf: when a value of its data object last changed, by the clock as it was then. */
static void stamp(const struct zelos_mms_core *mms, struct mms_enc *e, uint8_t leaf,
		  const struct zelos_mms_values *at)
{
	int64_t ms = 0;
	uint8_t quality = mms->time_quality;
	uint32_t s;
	uint32_t frac;

	for (size_t i = 0; i < mms->model->leaf_count; i++) {
		const uint8_t value = mms->model->leaves[i].value;

		if (value < mms->model->value_count && same_object(mms->model, leaf, i) &&
		    at->changed[value] > ms) {
			ms = at->changed[value];
			quality = at->quality[value];
		}
	}
	s = (uint32_t)(ms / MSEC_PER_S);
	/* The fraction of a second in 24 bits. */
	frac = (uint32_t)(((uint64_t)(ms % MSEC_PER_S) << 24) / MSEC_PER_S);
	mms_tlv(e, MMS_UTC_TIME,
		(uint8_t[]){(uint8_t)(s >> 24), (uint8_t)(s >> 16), (uint8_t)(s >> 8), (uint8_t)s,
			    (uint8_t)(frac >> 16), (uint8_t)(frac >> 8), (uint8_t)frac, quality},
		8);
}

/* A model leaf's value as Data, from the values at. */
static void leaf_value(const struct zelos_mms_core *mms, struct mms_enc *e, uint8_t leaf,
		       const struct zelos_mms_values *at)
{
	const struct zelos_mms_leaf *l = &mms->model->leaves[leaf];
	union zelos_mms_value v = {0};

	if (l->type == ZELOS_MMS_TIME) {
		stamp(mms, e, leaf, at);
		return;
	}
	if (l->value != ZELOS_MMS_NO_VALUE) {
		v = at->value[l->value];
	}
	mms_value(e, l->type, v);
}

/* A leaf's TypeSpecification (ISO 9506-2); a bit string's negative size is its most. */
static void leaf_type(struct mms_enc *e, uint8_t type)
{
	switch (type) {
	case ZELOS_MMS_BOOLEAN:
		mms_tlv(e, MMS_BOOL, NULL, 0);
		break;
	case ZELOS_MMS_DBPOS:
		mms_int(e, MMS_BIT_STRING, 2);
		break;
	case ZELOS_MMS_ENUM:
		mms_int(e, MMS_INTEGER, 8);
		break;
	case ZELOS_MMS_INT32:
		mms_int(e, MMS_INTEGER, 32);
		break;
	case ZELOS_MMS_UINT32:
		mms_int(e, MMS_UNSIGNED, 32);
		break;
	case ZELOS_MMS_FLOAT32:
		/* Format width 32, exponent width 8. */
		mms_begin(e, 0xA7);
		mms_int(e, 0x02, 32);
		mms_int(e, 0x02, 8);
		mms_end(e);
		break;
	case ZELOS_MMS_QUALITY:
		mms_int(e, MMS_BIT_STRING, -13);
		break;
	default:
		mms_tlv(e, MMS_UTC_TIME, NULL, 0);
		break;
	}
}

static void leaf(const struct zelos_mms_core *mms, struct mms_enc *e, const struct mms_object *at,
		 bool type, const struct zelos_mms_values *values)
{
	if (at->leaf < 0) {
		if (type) {
			mms_rcb_type(e, &mms->model->rcbs[at->rcb], at->attr);
		} else {
			mms_rcb_value(mms, e, at->rcb, at->attr);
		}
	} else if (type) {
		leaf_type(e, mms->model->leaves[at->leaf].type);
	} else {
		leaf_value(mms, e, (uint8_t)at->leaf, values);
	}
}

/*
 * A structure opens. As a type it is a component of the one above: a name and
 * a type, the type a structure with a list of components.
 */
static void open_structure(struct mms_enc *e, const char *name, size_t len, bool type)
{
	if (type && name != NULL) {
		mms_begin(e, 0x30);
		mms_tlv(e, 0x80, name, len);
		mms_begin(e, 0xA1);
	}
	mms_begin(e, MMS_STRUCTURE);
	if (type) {
		mms_begin(e, 0xA1);
	}
}

static void close_structure(struct mms_enc *e, bool named, bool type)
{
	mms_end(e);
	if (type) {
		mms_end(e);
	}
	if (type && named) {
		mms_end(e);
		mms_end(e);
	}
}

void mms_member_value(const struct zelos_mms_core *mms, struct mms_enc *e,
		      const struct zelos_mms_data_set *ds, size_t m,
		      const struct zelos_mms_values *at)
{
	char name[ZELOS_MMS_NAME_MAX + 1];

	if (ds->objects) {
		const size_t n = mms_member_name(mms->model, ds, m, name);

		(void)mms_object(mms, e, (const uint8_t *)name, n, false, at);
	} else {
		leaf_value(mms, e, ds->members[m], at);
	}
}

int mms_object(const struct zelos_mms_core *mms, struct mms_enc *e, const uint8_t *item, size_t len,
	       bool type, const struct zelos_mms_values *at)
{
	struct mms_iter it = {0};
	char prev[ZELOS_MMS_NAME_MAX + 1];
	/* The item's depth, and the structures open below it. */
	uint8_t base = 0;
	uint8_t opened = 0;
	bool found = false;

	if (len == 0 || len > ZELOS_MMS_NAME_MAX) {
		return MMS_NONE;
	}
	while (mms_iter_next(mms->model, &it)) {
		const uint8_t depth = depth_of(it.name);
		uint8_t keep;
		size_t n;
		const char *name;

		if (!below(it.name, item, len)) {
			if (found) {
				break;
			}
			continue;
		}
		if (it.name[len] == 0) {
			leaf(mms, e, &it.at, type, at);
			return MMS_LEAF;
		}
		if (!found) {
			found = true;
			base = depth - depth_of(&it.name[len + 1]);
			open_structure(e, NULL, 0, type);
			keep = 0;
		} else {
			keep = shared(prev, it.name) - base;
		}
		for (; opened > keep; opened--) {
			close_structure(e, true, type);
		}
		for (; base + opened < depth - 1; opened++) {
			name = component(it.name, base + opened, &n);
			open_structure(e, name, n, type);
		}
		if (type) {
			name = component(it.name, depth - 1, &n);
			mms_begin(e, 0x30);
			mms_tlv(e, 0x80, name, n);
			mms_begin(e, 0xA1);
		}
		leaf(mms, e, &it.at, type, at);
		if (type) {
			mms_end(e);
			mms_end(e);
		}
		memcpy(prev, it.name, sizeof(prev));
	}
	if (!found) {
		return MMS_NONE;
	}
	for (; opened > 0; opened--) {
		close_structure(e, true, type);
	}
	close_structure(e, false, type);
	return MMS_BRANCH;
}
