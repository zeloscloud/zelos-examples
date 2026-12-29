"""The combined image's IEC 61850 MMS server (lib/mms, nodes/full/src/mms.c) at
--eth-host, TCP 102, with an MMS client on the host.

What is tested, one visible behaviour per test: the model is the station file's
(nodes/full/zelosfull.cid), a data object reads with its quality and time, the
unbuffered block reports the DC-DC as it moves, the buffered block replays
a PDU change made while no client was connected, to a client that enables it
without resuming it sends everything it holds, and the block of whole data
objects reports a change with its quality and time, by the clock the node is
given over UDS.

The last three switch a PDU channel over CANopen, so they take the node from a
bench's own CANopen manager, as testing/suites/canopen does. On Renode, from
the repository root:

    just test-bench mms can-full/build/full.elf
"""

import contextlib
import dataclasses
import queue
import socket
import time
import xml.etree.ElementTree as ET
from pathlib import Path

import canopen
import pytest
from open61850.mms import MmsClient, ObjectName, decode_report, is_report, rcb
from open61850.mms.report import TrgOps

from zelos_testing.bench_plugin import eth_link
from zelos_testing.frames import bound
from zelos_testing.uds import DEFAULT, EXTENDED, UdsEcu

ROOT = Path(__file__).resolve().parents[3]
CID = ROOT / "nodes" / "full" / "zelosfull.cid"
EDS = ROOT / "nodes" / "pdu" / "od" / "pdu.eds"
SCL = {"scl": "http://www.iec.ch/61850/2003/SCL"}
PORT = 102
LD = "ZELOSFULL"
BRCB = ObjectName("LLN0$BR$brcb_pdu01", LD)
URCB = ObjectName("LLN0$RP$urcb_dcdc01", LD)
POS = ObjectName("LLN0$BR$brcb_pos01", LD)
# The clock knob (include/zelos/mms.h): a TimeQuality octet, then UTC ms. Synchronized to the
# millisecond, and the node's own: time since boot, not synchronized.
ROUTINE, SYNCHRONIZED, NO_CLOCK = 0x6186, 0x0A, 0x3F
# Reports on a change and on general interrogation, one asked for when enabling; no integrity
# period. The same settings every time: changing them empties a buffered block.
SETTINGS = rcb.RcbSettings(trg_ops=TrgOps(data_change=True, quality_change=True, general_interrogation=True), intg_pd_ms=0)
# The DC-DC's values are read every 100 ms (nodes/full/src/mms.c).
SCAN_S = 0.1
# Link up and the address probed after a boot, before the listener opens.
UP_S = 10.0
# The PDU's CANopen node, and channel 2's bit in its outputs (0x6200).
PDU_NODE = 0x20
CHANNEL_2 = 0b0000_0010
# ds_pdu's and ds_pos's member for channel 2: XSWI2.Pos.stVal, a Dbpos, and XSWI2.Pos.
XSWI2 = 1
DBPOS_OFF, DBPOS_ON = 0b01, 0b10


def item(*parts: str) -> ObjectName:
    return ObjectName("$".join(parts), LD)


def station() -> ET.Element:
    """The logical node LLN0 of the station file."""
    return ET.parse(CID).getroot().find(".//scl:LDevice/scl:LN0", SCL)


class Reports:
    """An association, its reports queued as they arrive."""

    def __init__(self, host: str):
        self.queue: queue.Queue = queue.Queue()
        self.client = MmsClient.connect(host, PORT, timeout=bound(5.0), on_information_report=self._on_message)

    def _on_message(self, message) -> None:
        if is_report(message):
            self.queue.put(decode_report(message))

    def next(self, node_s: float = 2.0):
        try:
            return self.queue.get(timeout=bound(node_s))
        except queue.Empty:
            pytest.fail(f"no report within {node_s} s")

    def until(self, done, node_s: float = 5.0):
        """Reports up to the first one done() accepts."""
        end = time.monotonic() + bound(node_s)
        got = []
        while not got or not done(got[-1]):
            assert time.monotonic() < end, f"not done within {node_s} s: {got}"
            got.append(self.next(node_s))
        return got


def is_gi(report) -> bool:
    return all(e.reason.general_interrogation for e in report.entries)


def dbpos(value) -> int:
    """A Dbpos bit string's two bits."""
    return value.value[0] >> 6


@pytest.fixture(scope="session")
def host(pytestconfig) -> str:
    link = eth_link(pytestconfig)
    if link is None:
        pytest.skip(f"no host interface on {pytestconfig.getoption('eth_host')}'s subnet (--eth-iface)")
    end = time.monotonic() + bound(UP_S)
    while True:
        try:
            socket.create_connection((link[1], PORT), timeout=1.0).close()
            return link[1]
        except OSError:
            assert time.monotonic() < end, f"nothing listens on {link[1]}:{PORT}"
            time.sleep(0.2)


@pytest.fixture
def reports(host):
    r = Reports(host)
    yield r
    r.client.close()


@pytest.fixture
def pdu(bus, canopen_takeover):
    """The PDU's outputs over SDO: all off before and after."""
    network = canopen.Network(bus)
    node = network.add_node(PDU_NODE, str(EDS))
    node.sdo.RESPONSE_TIMEOUT = bound(node.sdo.RESPONSE_TIMEOUT)
    network.connect()
    outputs = node.sdo[0x6200][1]
    outputs.raw = 0
    try:
        yield outputs
    finally:
        outputs.raw = 0
        # The bus belongs to its fixture; only stop listening on it.
        network.notifier.stop()


def test_model_is_the_station_file(reports):
    client = reports.client
    ln0 = station()
    for data_set in ln0.findall("scl:DataSet", SCL):
        # A member without daName is the data object whole.
        want = [
            item(f"{m.get('prefix')}{m.get('lnClass')}{m.get('lnInst')}", m.get("fc"), m.get("doName"), *(m.get("daName").split(".") if m.get("daName") else ()))
            for m in data_set.findall("scl:FCDA", SCL)
        ]
        assert client.get_data_set_members(item("LLN0", data_set.get("name"))) == want
    for block in ln0.findall("scl:ReportControl", SCL):
        # One instance each (RptEnabled max 1): the name, then 01.
        name = item("LLN0", "BR" if block.get("buffered") == "true" else "RP", f"{block.get('name')}01")
        status = rcb.read_status(client, name)
        assert (status.rpt_id, status.dat_set) == (block.get("rptID"), f"{LD}/LLN0${block.get('datSet')}")
        assert not status.rpt_ena


def test_data_object_reads_with_quality_and_time(reports):
    client = reports.client
    # A measured value: mag.f, then q (good) and t.
    mag, q, t = client.read(item("OutMMDC1", "MX", "Vol")).members
    (f,) = mag.members
    assert 0.0 <= f.value < 100.0, f
    assert not any(q.value), q
    # No clock on the node: time since boot, flagged "clock not synchronized".
    assert t.quality & 0x20, t
    assert dbpos(client.read(item("XSWI1", "ST", "Pos", "stVal"))) in (DBPOS_OFF, DBPOS_ON)
    # Beh: on.
    assert client.read(item("LLN0", "ST", "Beh", "stVal")).value == 1


def test_unbuffered_block_reports_the_dcdc(reports):
    rcb.enable(reports.client, URCB, SETTINGS)
    try:
        # The general interrogation's every member, then the members that moved, each scan.
        got = reports.until(is_gi)
        first = got[-1]
        assert (first.data_set, len(first.entries)) == (f"{LD}/LLN0$ds_dcdc", 5)
        started = time.monotonic()
        changes = [reports.next() for _ in range(10)]
        took = time.monotonic() - started
    finally:
        rcb.disable(reports.client, URCB)
    assert all(e.reason.data_change for r in changes for e in r.entries)
    # Counted from 0 at the enable.
    assert got[0].seq_num == 0
    assert [r.seq_num for r in changes] == [(first.seq_num + 1 + k) % 256 for k in range(10)]
    # The cycle counter (member 4) moves every scan.
    assert all(any(e.index == 4 for e in r.entries) for r in changes)
    assert took < bound(10 * SCAN_S * 2), took


def test_buffered_block_replays_a_change_made_while_away(host, pdu):
    entry_id = item("LLN0", "BR", "brcb_pdu01", "EntryID")
    # Channel 2 on: a report of that one member, with an entry identifier.
    first = Reports(host)
    try:
        rcb.enable(first.client, BRCB, dataclasses.replace(SETTINGS, purge_buf=True))
        first.until(is_gi)
        # Emptied: the block names no entry. A general interrogation is none.
        assert first.client.read(entry_id).value == bytes(8)
        pdu.raw = CHANNEL_2
        on = first.until(lambda r: any(e.reason.data_change for e in r.entries))[-1]
        assert [(e.index, dbpos(e.value), e.reason.data_change) for e in on.entries] == [(XSWI2, DBPOS_ON, True)]
        # Enabled: the last entry sent.
        assert first.client.read(entry_id).value == on.entry_id
    finally:
        # Gone without disabling the block, as a client that lost its link.
        first.client.close()

    # Off again while no client is connected.
    pdu.raw = 0
    time.sleep(bound(0.5))

    # Resumed after the last entry received: the missed change, as it was made, then the present state.
    second = Reports(host)
    try:
        # Not enabled: the newest entry held, the change this client missed.
        newest = second.client.read(entry_id).value
        rcb.enable(second.client, BRCB, dataclasses.replace(SETTINGS, entry_id=on.entry_id))
        replayed, *_, now = second.until(is_gi)
        assert replayed.entry_id == newest
        assert [(e.index, dbpos(e.value), e.reason.data_change) for e in replayed.entries] == [(XSWI2, DBPOS_OFF, True)]
        assert replayed.entry_id != on.entry_id and replayed.time_of_entry > on.time_of_entry
        # Counted from 0 at the enable; nothing after the entry resumed from was lost.
        assert (replayed.seq_num, replayed.buf_ovfl) == (0, False)
        assert dbpos(now.entries[XSWI2].value) == DBPOS_OFF
    finally:
        rcb.disable(second.client, BRCB)
        second.client.close()


def test_buffered_block_sends_all_it_holds_to_a_client_that_does_not_resume(host, pdu):
    # Emptied, then enabled with no entry identifier written: the first report says entries may be missing.
    first = Reports(host)
    try:
        rcb.enable(first.client, BRCB, dataclasses.replace(SETTINGS, purge_buf=True))
        started = first.until(is_gi)
        pdu.raw = CHANNEL_2
        on = first.until(lambda r: any(e.reason.data_change for e in r.entries))[-1]
    finally:
        # Gone without disabling the block, as a client that lost its link.
        first.client.close()
    assert (started[0].seq_num, started[0].buf_ovfl) == (0, True)

    # Off again while no client is connected.
    pdu.raw = 0
    time.sleep(bound(0.5))

    # Enabled the same way: the change already received, then the one missed, then the present state.
    second = Reports(host)
    try:
        rcb.enable(second.client, BRCB, SETTINGS)
        *held, now = second.until(is_gi)
    finally:
        rcb.disable(second.client, BRCB)
        second.client.close()
    changes = [[(e.index, dbpos(e.value), e.reason.data_change) for e in r.entries] for r in held]
    assert changes == [[(XSWI2, DBPOS_ON, True)], [(XSWI2, DBPOS_OFF, True)]], changes
    assert held[0].entry_id == on.entry_id < held[1].entry_id
    assert [(r.seq_num, r.buf_ovfl) for r in held] == [(0, True), (1, False)]
    assert (now.seq_num, dbpos(now.entries[XSWI2].value)) == (2, DBPOS_OFF)


def test_data_objects_report_with_the_time_of_the_change(host, pdu, pytestconfig):
    interface = pytestconfig.getoption("interface")
    interface = "zelos-socketcan" if interface == "socketcan" else interface
    with UdsEcu(interface, pytestconfig.getoption("channel"), timeout_s=bound(2.0)) as ecu:

        def clock(quality: int, utc_ms: int) -> None:
            ecu.client.start_routine(ROUTINE, bytes([quality]) + utc_ms.to_bytes(6, "big"))

        reports = Reports(host)
        try:
            rcb.enable(reports.client, POS, dataclasses.replace(SETTINGS, purge_buf=True))
            reports.until(is_gi)
            # The host's clock, synchronized: the node counts on from it.
            ecu.enter(EXTENDED)
            before = time.time()
            clock(SYNCHRONIZED, int(before * 1000))
            pdu.raw = CHANNEL_2
            on = reports.until(lambda r: any(e.reason.data_change for e in r.entries))[-1]
            after = time.time()
        finally:
            with contextlib.suppress(Exception):
                clock(NO_CLOCK, 0)
                ecu.client.change_session(DEFAULT)
            with contextlib.suppress(Exception):
                rcb.disable(reports.client, POS)
            reports.client.close()
    # Channel 2's Pos alone: stVal, q (good) and t, when it switched.
    (entry,) = on.entries
    st_val, q, t = entry.value.members
    assert (entry.index, dbpos(st_val), any(q.value)) == (XSWI2, DBPOS_ON, False)
    assert t.quality == SYNCHRONIZED and before - 0.001 <= t.value.timestamp() <= after, t
