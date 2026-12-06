/*
 * The image's MMS server (lib/mms): the logical device its GOOSE publishes
 * from, ZELOSFULL, as zelosfull.cid describes it. Every data object has its
 * value, q and t.
 *
 *   LLN0: Beh (on); the data sets ds_pdu and ds_dcdc, GOOSE's own, members in
 *   the same order, and ds_pos, the channels' Pos as whole data objects;
 *   report control blocks brcb_pdu01 (buffered, ds_pdu), urcb_dcdc01
 *   (unbuffered, ds_dcdc) and brcb_pos01 (buffered, ds_pos).
 *   XSWI1-8 Pos (Dbpos), PTRC1-8 Tr, EmcyGGIO1 IntIn1: the PDU's channels
 *   powered, their trip latches, overcurrent EMCYs since boot. Read when the
 *   PDU says they changed.
 *   OutMMDC1 Vol and Amp, InMMDC1 Amp, STMP1 Tmp, CycGGIO1 CntVal1: the
 *   DC-DC's output V and A, input A, temperature degC and 50 ms cycles since
 *   start. Read every 100 ms, GOOSE's period for them.
 */

#include "mms.h"

#include <zelos/mms.h>

#include <zephyr/sys/util.h>

#include "../../dcdc/src/dcdc_node.h"
#include "../../pdu/src/pdu_node.h"

#define CHANNELS 8
#define SCAN_MS 100

enum {
	V_BEH,
	V_XSWI,
	V_PTRC = V_XSWI + CHANNELS,
	V_EMCY = V_PTRC + CHANNELS,
	V_OUT_VOL,
	V_OUT_AMP,
	V_IN_AMP,
	V_TMP,
	V_CYC,
	V_COUNT,
};

/* A data object: its value, then q and t. */
#define DO(ln, fc, object, attribute, type, value)                                                 \
	{ln, fc, object "$" attribute, type, value},                                               \
	{ln, fc, object "$q", ZELOS_MMS_QUALITY, ZELOS_MMS_NO_VALUE},                              \
	{ln, fc, object "$t", ZELOS_MMS_TIME, ZELOS_MMS_NO_VALUE}
#define XSWI(n) DO("XSWI" #n, "ST", "Pos", "stVal", ZELOS_MMS_DBPOS, V_XSWI + n - 1)
#define PTRC(n) DO("PTRC" #n, "ST", "Tr", "general", ZELOS_MMS_BOOLEAN, V_PTRC + n - 1)

static const struct zelos_mms_leaf leaves[] = {
	DO("LLN0", "ST", "Beh", "stVal", ZELOS_MMS_ENUM, V_BEH),
	XSWI(1), XSWI(2), XSWI(3), XSWI(4), XSWI(5), XSWI(6), XSWI(7), XSWI(8),
	PTRC(1), PTRC(2), PTRC(3), PTRC(4), PTRC(5), PTRC(6), PTRC(7), PTRC(8),
	DO("EmcyGGIO1", "ST", "IntIn1", "stVal", ZELOS_MMS_INT32, V_EMCY),
	DO("OutMMDC1", "MX", "Vol", "mag$f", ZELOS_MMS_FLOAT32, V_OUT_VOL),
	DO("OutMMDC1", "MX", "Amp", "mag$f", ZELOS_MMS_FLOAT32, V_OUT_AMP),
	DO("InMMDC1", "MX", "Amp", "mag$f", ZELOS_MMS_FLOAT32, V_IN_AMP),
	DO("STMP1", "MX", "Tmp", "mag$f", ZELOS_MMS_FLOAT32, V_TMP),
	DO("CycGGIO1", "ST", "CntVal1", "actVal", ZELOS_MMS_UINT32, V_CYC),
};

/* The value leaf of the nth data object above: three leaves each. */
#define LEAF(object) (3 * (object))
static const uint8_t ds_pdu[] = {
	LEAF(1),  LEAF(2),  LEAF(3),  LEAF(4),  LEAF(5),  LEAF(6),  LEAF(7),  LEAF(8), LEAF(9),
	LEAF(10), LEAF(11), LEAF(12), LEAF(13), LEAF(14), LEAF(15), LEAF(16), LEAF(17),
};
static const uint8_t ds_dcdc[] = {LEAF(18), LEAF(19), LEAF(20), LEAF(21), LEAF(22)};
/* XSWI1-8 Pos, each with its stVal, q and t. */
static const uint8_t ds_pos[] = {
	LEAF(1), LEAF(2), LEAF(3), LEAF(4), LEAF(5), LEAF(6), LEAF(7), LEAF(8),
};

static const struct zelos_mms_data_set data_sets[] = {
	{"LLN0$ds_pdu", ds_pdu, ARRAY_SIZE(ds_pdu)},
	{"LLN0$ds_dcdc", ds_dcdc, ARRAY_SIZE(ds_dcdc)},
	{"LLN0$ds_pos", ds_pos, ARRAY_SIZE(ds_pos), true},
};

static const struct zelos_mms_rcb rcbs[] = {
	{"LLN0", "brcb_pdu01", true, 0, 1},
	{"LLN0", "urcb_dcdc01", false, 1, 1},
	{"LLN0", "brcb_pos01", true, 2, 1},
};

static void read_values(union zelos_mms_value *v)
{
	struct dcdc_sample s;
	uint8_t powered;
	uint8_t tripped;
	int32_t emcy;

	pdu_status(&powered, &tripped, &emcy);
	dcdc_latest(&s);
	/* Beh: on. */
	v[V_BEH].i32 = 1;
	for (int ch = 0; ch < CHANNELS; ch++) {
		/* Dbpos: on 2 (closed), off 1 (open). */
		v[V_XSWI + ch].dbpos = (powered & BIT(ch)) != 0U ? 2 : 1;
		v[V_PTRC + ch].boolean = (tripped & BIT(ch)) != 0U;
	}
	v[V_EMCY].i32 = emcy;
	v[V_OUT_VOL].f32 = s.output_v;
	v[V_OUT_AMP].f32 = s.output_a;
	v[V_IN_AMP].f32 = s.input_a;
	v[V_TMP].f32 = s.temperature_c;
	v[V_CYC].u32 = s.cycles;
}

static const struct zelos_mms_model model = {
	.ld = "ZELOSFULL",
	.vendor = "Zelos",
	.name = "full",
	.revision = "1",
	.leaves = leaves,
	.leaf_count = ARRAY_SIZE(leaves),
	.data_sets = data_sets,
	.data_set_count = ARRAY_SIZE(data_sets),
	.rcbs = rcbs,
	.rcb_count = ARRAY_SIZE(rcbs),
	.value_count = V_COUNT,
	.read = read_values,
	.scan_ms = SCAN_MS,
};

int full_mms_start(void)
{
	return zelos_mms_start(&model);
}
