/*
 * IEC 61850-8-1 MMS server, Edition 2: one logical device served from a const
 * table on TCP 102 (RFC 1006 TPKT, ISO 8073 class 0, ISO 8327 session, ISO
 * 8823 presentation, ISO 8650 ACSE, ISO 9506 MMS). No TLS, no authentication.
 *
 * Services: initiate, conclude, status, identify, getNameList (the domain;
 * its named variables at every level, in the table's order; its named
 * variable lists), getVariableAccessAttributes and read at any level (logical node, functional
 * constraint, data object, attribute), read of several variables and of a
 * named variable list, getNamedVariableListAttributes, write of report control
 * block attributes, informationReport. A write to anything else answers
 * object-access-denied, to a name that does not exist object-non-existent.
 * Any other confirmed service is rejected (unrecognized-service). No controls,
 * files, setting groups, logs, GOOSE control block objects, dynamic data sets,
 * arrays, alternate access or specificationWithResult.
 *
 * Two clients at once. A third is answered a session REFUSE (congestion) and
 * closed; a fourth connection is not taken. A connection that has not
 * associated within 5 s is closed. Nothing times an associated client out:
 * TCP keepalive finds a dead one. Malformed or oversized input
 * closes that connection and no other. BER with definite lengths only.
 *
 * The MMS PDU is at most ZELOS_MMS_PDU_SIZE both ways, less if the client
 * proposes less; a client proposing under ZELOS_MMS_PDU_MIN is closed. A name
 * list that does not fit goes in pages (moreFollows, continueAfter; an unknown
 * continueAfter answers continuation-invalid). Any other response that does
 * not fit answers the service error pdu-size. Data TPDUs go out no larger
 * than the size the connection negotiated (2048 at most, 128 if the client
 * names none) and come in at any size, joined into one message.
 *
 * Values: the model's read() fills them; the core keeps the last copy, serves
 * reads from it and reports its changes. They are read when poked, every
 * scan_ms, and before a read is served. A quality leaf without a value is
 * always good. A time leaf is core-owned: when a value of its data object last
 * changed, by the clock as it was then (zelos_mms_clock()); 0 until the first
 * change. Without a clock it is time since boot from 1970-01-01 with the
 * quality "clock not synchronized".
 *
 * A data set lists data attributes or, with objects set, whole data objects
 * (functionally constrained data): such a member is named to its data object
 * and is the structure a read of it gives, t included.
 *
 * Report control blocks (IEC 61850-7-2), attributes in the order of 8-1:
 * RptID, RptEna, Resv (unbuffered only), DatSet, ConfRev, OptFlds, BufTm,
 * SqNum, TrgOps, IntgPd, GI, then PurgeBuf, EntryID, TimeofEntry and ResvTms
 * (buffered only), then Owner. At start: RptID the block's reference, TrgOps
 * data change, quality change and general interrogation, OptFlds sequence
 * number, time stamp, reason and data set name, for a buffered block buffer
 * overflow and entry ID too, BufTm 0, IntgPd 0.
 *   - A block belongs to the connection that reserved it (Resv, ResvTms above
 *     0) or enabled it; Owner is that client's address. Another connection's
 *     write answers temporarily-unavailable, as does any write but RptEna and
 *     GI while the block is enabled, and GI while it is not. ConfRev, SqNum,
 *     TimeofEntry and Owner are read-only (object-access-denied).
 *   - When its connection closes the block is disabled and released; a
 *     buffered one with ResvTms above 0 stays reserved that many seconds for
 *     a client of the same address. ResvTms -1 is not used.
 *   - Triggers: data change (a value leaf), quality change (a quality leaf),
 *     integrity every IntgPd ms, general interrogation. A data object is
 *     reported whole when a leaf of it triggers, with that leaf's reason, or
 *     both. Changes within BufTm
 *     ms of the first go in one report; a member changing twice sends the
 *     first report at once. SqNum starts at 0 when enabled and wraps at 8
 *     bits unbuffered, 16 buffered.
 *   - Every OptFlds bit but segmentation is honoured; that bit reads back
 *     clear. RptEna is refused (object-attribute-inconsistent) without a data
 *     set, or when the block's largest report would not fit the connection's
 *     PDU.
 *   - Buffered: entries are kept in a ring of ZELOS_MMS_ENTRIES, also while
 *     the block is disabled or no client is connected. Enabling sends every
 *     entry held, oldest first, ZELOS_MMS_BURST per tick, with BufOvfl on the
 *     first report. A client that first writes the EntryID of a report
 *     received is sent only what follows it, with BufOvfl on the first if
 *     one of those was overwritten. All zeros is the first entry held, as
 *     with none written; an EntryID no longer held, or of an earlier boot, is
 *     refused on that attribute (object-value-invalid), and the enable sends
 *     every entry held. General interrogation is never buffered and follows
 *     the entries waiting.
 *     Integrity reports are made only while the block is enabled: buffered
 *     without a client they would push the changes out of the ring.
 *   - Writing an attribute the value it has purges nothing. Changing RptID,
 *     DatSet, BufTm, TrgOps or IntgPd purges the buffer, as does PurgeBuf.
 *   - EntryID and TimeofEntry read the newest entry held or, while the block
 *     is enabled, the last one sent; all zeros when there is none. A general
 *     interrogation is no entry. TimeofEntry is a BINARY-TIME, which cannot
 *     hold a date before 1984: without a clock it is time since boot from
 *     1984-01-01.
 *
 * Test knob: UDS RoutineControl ZELOS_MMS_ROUTINE (extended session; with
 * lib/uds) sets the clock. Option record: the TimeQuality octet, then UTC in
 * ms since 1970-01-01 (6 bytes, big-endian), 0 for time since boot. Result:
 * the same two as the node has them.
 *
 * A send that fails closes that connection. The core never waits on a client;
 * the socket layer's send may, for half a second at most.
 */

#ifndef ZELOS_MMS_H_
#define ZELOS_MMS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ZELOS_MMS_PORT 102
/* Clients at once, and one more connection to refuse a third with. */
#define ZELOS_MMS_CLIENTS 2
#define ZELOS_MMS_SOCKETS (ZELOS_MMS_CLIENTS + 1)
/* Largest MMS PDU sent or taken, and the least a client may propose. */
#define ZELOS_MMS_PDU_SIZE 1024
#define ZELOS_MMS_PDU_MIN 256
/* Longest domain or item name (IEC 61850-8-1), and "domain/item". */
#define ZELOS_MMS_NAME_MAX 64
#define ZELOS_MMS_REF_MAX (2 * ZELOS_MMS_NAME_MAX + 1)
/* The model's limits: values, members of one data set, report control blocks. */
#define ZELOS_MMS_VALUES_MAX 32
#define ZELOS_MMS_MEMBERS_MAX 24
#define ZELOS_MMS_RCBS_MAX 4
#define ZELOS_MMS_BUFFERED_MAX 2
/* Entries a buffered block keeps, and how many it sends per tick. */
#define ZELOS_MMS_ENTRIES 32
#define ZELOS_MMS_BURST 8
/* A leaf without a value: a quality that is always good, or a time. */
#define ZELOS_MMS_NO_VALUE 0xFF
/* TimeQuality (IEC 61850-7-2): two of its flags, and the fraction's accuracy unspecified. */
#define ZELOS_MMS_CLOCK_FAILURE 0x40
#define ZELOS_MMS_CLOCK_NOT_SYNCHRONIZED 0x20
#define ZELOS_MMS_ACCURACY_UNSPECIFIED 0x1F
#define ZELOS_MMS_NO_CLOCK (ZELOS_MMS_CLOCK_NOT_SYNCHRONIZED | ZELOS_MMS_ACCURACY_UNSPECIFIED)
#define ZELOS_MMS_ROUTINE 0x6186
#define ZELOS_MMS_ROUTINE_OPTION 7
/* A report control block without a data set. */
#define ZELOS_MMS_NO_DATA_SET 0xFF

enum zelos_mms_type {
	ZELOS_MMS_BOOLEAN,
	/* Dbpos (IEC 61850-7-3): a 2-bit BIT STRING, intermediate 0, off 1, on 2, bad 3. */
	ZELOS_MMS_DBPOS,
	/* An enumeration such as Beh: INTEGER, 8 bits. */
	ZELOS_MMS_ENUM,
	ZELOS_MMS_INT32,
	ZELOS_MMS_UINT32,
	ZELOS_MMS_FLOAT32,
	/* Quality (IEC 61850-7-3): a 13-bit BIT STRING. */
	ZELOS_MMS_QUALITY,
	/* The data object's time stamp, kept by the core. */
	ZELOS_MMS_TIME,
};

/* One value, of its leaf's type. Zeroed before read() fills it. */
union zelos_mms_value {
	bool boolean;
	uint8_t dbpos;
	/* ZELOS_MMS_ENUM and ZELOS_MMS_INT32. */
	int32_t i32;
	uint32_t u32;
	float f32;
	/* The 13 bits from bit 15 down: 0 good, 0x4000 invalid, 0xC000 questionable. */
	uint16_t quality;
};

/* A data attribute: "XSWI1", "ST", "Pos$stVal". */
struct zelos_mms_leaf {
	const char *ln;
	const char *fc;
	const char *path;
	uint8_t type;
	/* Its place in the values read() fills, or ZELOS_MMS_NO_VALUE. */
	uint8_t value;
};

/*
 * A data set: "LLN0$ds", its members as indices into the leaves. With objects,
 * each is the first leaf of a data object, and the member is that object.
 */
struct zelos_mms_data_set {
	const char *name;
	const uint8_t *members;
	uint8_t count;
	bool objects;
};

/* A report control block: "LLN0", "brcb01". Its logical node must have a leaf. */
struct zelos_mms_rcb {
	const char *ln;
	const char *name;
	bool buffered;
	/* Index into the data sets: DatSet at start. */
	uint8_t data_set;
	uint32_t conf_rev;
};

/*
 * The server's model: one logical device. The leaves go depth first: those of
 * one logical node together, of one functional constraint within it together,
 * and so on down the path. A time leaf stamps the values of its own data
 * object (the path's first part). A data attribute listed in a data set is
 * not a time leaf.
 */
struct zelos_mms_model {
	/* The logical device: the MMS domain. */
	const char *ld;
	/* What identify answers. */
	const char *vendor;
	const char *name;
	const char *revision;
	const struct zelos_mms_leaf *leaves;
	uint8_t leaf_count;
	const struct zelos_mms_data_set *data_sets;
	uint8_t data_set_count;
	const struct zelos_mms_rcb *rcbs;
	uint8_t rcb_count;
	/* Fill value_count values; any not written stays 0. */
	uint8_t value_count;
	void (*read)(union zelos_mms_value *values);
	/* Read the values at least this often, ms; 0: only when poked or read. */
	uint16_t scan_ms;
};

#if defined(CONFIG_ZELOS_MMS)

/**
 * Serve the model once lib/eth's address is up. Call once; the model must
 * outlive the node. 0, or -errno: -EINVAL for a model the core refuses.
 */
int zelos_mms_start(const struct zelos_mms_model *model);

/* A value may have changed: read them within 10 ms and report what did. Any context. */
void zelos_mms_poke(void);

/*
 * The node's clock: UTC now in ms since 1970-01-01, and its TimeQuality.
 * Changes from here on are stamped by it. Any context.
 */
void zelos_mms_clock(int64_t utc_ms, uint8_t quality);

/* The UDS routine ZELOS_MMS_ROUTINE: option as above; returns the result's length. */
uint8_t zelos_mms_routine(const uint8_t *option, uint8_t *result);

#endif /* CONFIG_ZELOS_MMS */

/*
 * The protocol core, free of I/O: bytes in, TPKTs out through ops. `now` is
 * milliseconds on any monotonic clock that starts near 0 at boot. One thread
 * drives it. Only zelos_mms_core_tick() says when it next has something to do:
 * call it after every accept, receive and close, and again by the time it
 * returns.
 */

struct zelos_mms_ops {
	/*
	 * Send one TPKT on socket s, all of it. The bytes are the core's and
	 * change once send returns. Every client waits while it does, so it
	 * bounds its wait. False: it failed, and the core closes s.
	 */
	bool (*send)(void *ctx, int s, const uint8_t *data, size_t len);
	/* Close socket s. */
	void (*close)(void *ctx, int s);
};

/* Headers before an MMS PDU: TPKT and data TPDU, session, presentation. */
#define ZELOS_MMS_HEAD 32
#define ZELOS_MMS_FRAME_MAX (ZELOS_MMS_HEAD + ZELOS_MMS_PDU_SIZE)
/* Largest session message taken: its headers, then an MMS PDU. */
#define ZELOS_MMS_SPDU_MAX (24 + ZELOS_MMS_PDU_SIZE)
/* TPKT header and the longest TPDU header taken. */
#define ZELOS_MMS_TPDU_HEADER_MAX 64

enum zelos_mms_state {
	ZELOS_MMS_FREE,
	/* TCP only. */
	ZELOS_MMS_OPEN,
	/* Transport connected. */
	ZELOS_MMS_CONNECTED,
	ZELOS_MMS_ASSOCIATED,
};

struct zelos_mms_conn {
	uint8_t state;
	/* The client's address, for Owner. */
	uint8_t peer[16];
	uint8_t peer_len;
	/* Closed at this time unless associated. */
	int64_t deadline;
	/* Negotiated: the largest TPDU and MMS PDU. */
	uint16_t tpdu_size;
	uint16_t pdu_size;
	/* The presentation context identifiers the client chose. */
	uint8_t acse_ctx;
	uint8_t mms_ctx;
	/* The TPDU being received: header bytes so far, user data bytes to come. */
	uint8_t hdr_have;
	uint16_t data_left;
	uint8_t hdr[ZELOS_MMS_TPDU_HEADER_MAX];
	/* The session message being reassembled. */
	uint16_t have;
	uint8_t buf[ZELOS_MMS_SPDU_MAX];
};

/* The values as read; when each last changed, UTC ms, and the clock's quality then. */
struct zelos_mms_values {
	union zelos_mms_value value[ZELOS_MMS_VALUES_MAX];
	int64_t changed[ZELOS_MMS_VALUES_MAX];
	uint8_t quality[ZELOS_MMS_VALUES_MAX];
};

/* Members of a data set, by their place in it: those a value's change includes, a quality's. */
struct zelos_mms_hits {
	uint32_t dchg;
	uint32_t qchg;
};

/* One report as a buffered block keeps it: its members and the values as they were. */
struct zelos_mms_entry {
	uint64_t id;
	/* UTC ms. */
	int64_t time;
	struct zelos_mms_hits hits;
	/* Every member's reason for inclusion, or 0: each one's own change. */
	uint8_t reason;
	struct zelos_mms_values at;
};

struct zelos_mms_ring {
	struct zelos_mms_entry entry[ZELOS_MMS_ENTRIES];
	/* Where the next entry goes; entries held; the newest of them not sent yet. */
	uint8_t head;
	uint8_t count;
	uint8_t unsent;
	/* BufOvfl on the next report: an unsent entry was overwritten, or no EntryID was written. */
	bool overflow;
	/* The socket whose EntryID unsent counts from, until it enables or closes, or -1. */
	int8_t resync;
	/* The last EntryID given, and the newest one no longer held. */
	uint64_t last;
	uint64_t lost;
};

struct zelos_mms_rcb_state {
	char rpt_id[ZELOS_MMS_REF_MAX + 1];
	uint8_t data_set;
	bool enabled;
	bool resv;
	int16_t resv_tms;
	/* The socket that reserved or enabled it, or -1; its address. */
	int8_t conn;
	uint8_t owner[16];
	uint8_t owner_len;
	/* Buffered, its connection gone: reserved for the owner's address until then. */
	int64_t hold_until;
	uint8_t trg_ops;
	uint16_t opt_flds;
	uint32_t buf_tm;
	uint32_t intg_pd;
	uint16_t sq_num;
	/* A general interrogation is due. */
	bool gi;
	/* Members changed and not reported yet, since when, and when BufTm ends. */
	struct zelos_mms_hits pending;
	int64_t pending_since;
	int64_t pending_until;
	int64_t integrity_at;
	/* A buffered block's ring, or NULL. */
	struct zelos_mms_ring *ring;
};

struct zelos_mms_core {
	const struct zelos_mms_model *model;
	const struct zelos_mms_ops *ops;
	void *ctx;
	/* The time of the call being served. */
	int64_t now;
	int64_t scan_at;
	struct zelos_mms_conn conn[ZELOS_MMS_SOCKETS];
	struct zelos_mms_rcb_state rcb[ZELOS_MMS_RCBS_MAX];
	struct zelos_mms_ring ring[ZELOS_MMS_BUFFERED_MAX];
	/* UTC less now, ms, and the TimeQuality of a change stamped now. */
	int64_t ahead;
	uint8_t time_quality;
	/* The values as last read. */
	struct zelos_mms_values last;
	/* The report being made: kept off the stack. */
	struct zelos_mms_entry entry;
	uint8_t out[ZELOS_MMS_FRAME_MAX];
};

/**
 * Check the model, read its values once and set every block to its start
 * state. boot: a number that differs from boot to boot (a random one), the
 * upper half of every EntryID, so that an EntryID of an earlier boot is not
 * taken for one of this boot. 0, or -EINVAL: a limit above is exceeded, a name
 * is too long or empty, the leaves are not depth first, an index is out of
 * range.
 */
int zelos_mms_core_init(struct zelos_mms_core *mms, const struct zelos_mms_model *model,
			uint32_t boot, const struct zelos_mms_ops *ops, void *ctx);

/**
 * A TCP connection came in from peer (4 or 16 address bytes).
 * @return its socket index, or -1: none free, close it.
 */
int zelos_mms_core_accept(struct zelos_mms_core *mms, const uint8_t *peer, size_t peer_len,
			  int64_t now);

/** Bytes received on socket s, any split. */
void zelos_mms_core_receive(struct zelos_mms_core *mms, int s, const uint8_t *data, size_t len,
			    int64_t now);

/** Close socket s (the peer closed it, the link went down): ops->close, then free. */
void zelos_mms_core_close(struct zelos_mms_core *mms, int s, int64_t now);

/** Run the timers and send the reports due. @return When to call again at the latest. */
int64_t zelos_mms_core_tick(struct zelos_mms_core *mms, int64_t now);

/** A value may have changed: read them now, then as zelos_mms_core_tick(). */
int64_t zelos_mms_core_poke(struct zelos_mms_core *mms, int64_t now);

/** The clock: UTC is `ahead` ms ahead of `now`, with this TimeQuality. */
void zelos_mms_core_clock(struct zelos_mms_core *mms, int64_t ahead, uint8_t quality);

/* Associated clients. */
uint8_t zelos_mms_core_clients(const struct zelos_mms_core *mms);

#endif /* ZELOS_MMS_H_ */
