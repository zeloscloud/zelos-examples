# The CAN bench with protocols on it

can-bench's VCU and BMS plus one image carrying every protocol real vehicle
networks put on top of CAN: XCP for measurement and calibration, UDS for
diagnostics and AUTOSAR PDUs on the DC-DC, J1939 for the engine, CANopen for a
power distribution unit. One MCU hosts the three as logical ECUs, as one board does
on the hardware bench; the same image is the bench's default and fallback.

```
 ┌───────┐ ┌───────┐ ┌──────────────────────────────────┐
 │  VCU  │ │  BMS  │ │ full: DC-DC   genset    PDU      │   Zephyr on STM32H753, in Renode
 │       │ │       │ │       XCP+UDS J1939     CANopen  │
 │       │ │       │ │       AUTOSAR                    │
 └───┬───┘ └───┬───┘ └────────────────┬─────────────────┘
     └─────────┴──────── vcan0 ───────┘
                           │
                  agent :2300  ·  tester (pytest)
```

Each protocol is checked by an independent implementation of it: pyxcp as the
XCP master, can-isotp and udsoncan as the UDS tester, cantools reading the
AUTOSAR system description, python-can-j1939 reassembling J1939 transport,
python `canopen` as the CANopen master. A bug shared by the node and the tool cannot hide that way.

## What you need

The same as [can-bench](../can-bench/#what-you-need): Linux with Docker, and
[just](https://just.systems). The first `just build` also pulls the
toolchain and the Zephyr workspace.

## Running it

```bash
just build      # build vcu, bms and full, and full's A2L, into build/
just up         # bus, Renode, agent
just test       # the core suites against the running bench
just test-all   # every suite, about three times as long under Renode
just down
```

`just bus` tails the raw bus. The agent decodes `../dbc/full.dbc` (every
classic and J1939 message; the PDU's CANopen frames come from its EDS) and listens on 2300, or on `BENCH_PORT`; can-bench uses the
same default, so run one bench at a time or move one.

## The nodes

| Node | Built from | Protocol | Identifiers |
|---|---|---|---|
| VCU | `../nodes/vcu` | | `0x101` |
| BMS | `../nodes/bms` | | `0x200`-`0x202` |
| DC-DC | `../nodes/full` (`../nodes/dcdc`, XCP, UDS, AUTOSAR, Ethernet, GOOSE and MMS) | XCP on CAN, UDS on ISO-TP, AUTOSAR PDUs; IPv4, GOOSE and MMS on Ethernet | `0x300`; AUTOSAR `0x310`-`0x315`; CRO `0x6F0`, DTO `0x6F1`; UDS `0x7E0`, functional `0x7DF`, responses `0x7E8`; `10.1.1.75/24`; GOOSE APPIDs `0x0001`, `0x0002`; MMS on TCP 102 |
| Signal generator | `../nodes/full/src/waveform.c` | Classic CAN | `0x7F0` `Waveform` every 2 ms: sine, square and sawtooth of one phase, chirped 1 to 100 Hz over 20 s; the lowest-priority id, for plots |
| genset | `../nodes/full` (`../nodes/genset`) | J1939 | 29-bit, source address `0x80` |
| PDU | `../nodes/full` (`../nodes/pdu`) | CANopen, node-id `0x20` | NMT `0x000`, SYNC `0x080`, TIME `0x100`, EMCY `0x0A0`, TPDO1 `0x1A0`, RPDO1 `0x220`, TPDO2 `0x2A0`, RPDO2 `0x320`, TPDO3 `0x3A0`, SDO `0x5A0`/`0x620`, heartbeat `0x720` |

The first three are can-bench's, unchanged except that the DC-DC runs XCP, UDS
and AUTOSAR PDUs, and has Ethernet. On this bench every node sits on one
Renode Ethernet switch, bridged to `tap0` (10.1.1.1/24) where the tester runs; on
hardware the board's RJ45 port joins the bench's LAN, and nothing waits for the
cable: CAN starts at the same time without one. The address is usable about 7 s
after a reset (link up at about 1.7 s, then RFC 5227 conflict detection), so a
tester reconnecting over Ethernet after an ECUReset waits that long. The
DC-DC is a DoIP entity there (logical address `0x1001`, functional `0xE400`,
testers `0x0E00`-`0x0FFF`), with the same UDS server CAN reaches: while one
tester holds a non-default session, the other transport's gets 0x21, except for
OBD requests. It is also a SOME/IP service, DcdcService `0x5A00` instance 1 on
UDP 30509, offered by SD on 224.224.224.245:30490: the event DcdcStatus every
100 ms to subscribers, carrying the DCDC_Status Counter of the same sample, and
the field Setpoint (DID `0x0200`), read-only. `../arxml/can-full.arxml`
describes it. Over XCP its demand and slew rate become calibration parameters, its
setpoint, current, temperature and allowance measurements, all described by
`build/full.a2l`, which the build fills with that ELF's addresses.
Over UDS (ISO 14229-1) it is a diagnostic server as an OEM baseline ECU carries
one: sessions, two security levels, DTCs raised by its model, an output voltage
setpoint the model follows, and download into RAM. On the same identifiers it
is an OBD-II responder (SAE J1979 and J1979-2): live PIDs, DTCs as a scan tool
lists them, a freeze frame, the VIN. Its DTCs follow US OBD-II: pending in the
first failing cycle, confirmed with the MIL in the second, the MIL off after
three passing cycles, permanent DTCs kept in flash. An ECUReset ends a cycle. The contract, which the UDS
extension's demo ECU mirrors, is `../nodes/dcdc/src/uds.c`. The UDS server is
the DC-DC's: CommunicationControl and ControlDTCSetting act on it alone, and
ECUReset reboots the MCU, so all three restart. CANopen's NMT reset-node resets
the PDU alone, without a reboot. Every protocol sends through one queue in
`../lib/can`, lowest identifier first, as an ECU's CAN driver does.

XCP writes the calibration without seed and key while UDS asks level 0x01 for
the same memory: this is a development ECU.

The image also publishes IEC 61850-8-1 GOOSE on the same port (`../lib/goose`,
logical device `ZELOSFULL`, `../nodes/full/src/goose.c`): EtherType `0x88B8`, no
VLAN tag, confRev 1.

| Control block | APPID | Destination | Sent | Data set |
|---|---|---|---|---|
| `gcb_pdu` | `0x0001` | `01:0C:CD:01:00:01` | on change | the PDU's channels 1-8 powered (Dbpos), their trip latches (BOOLEAN), overcurrent EMCYs since boot (INT32) |
| `gcb_dcdc` | `0x0002` | `01:0C:CD:01:00:02` | every 100 ms | the DC-DC's output V and A, input A, temperature (FLOAT32), its cycles since start (UNSIGNED) |

A change to `gcb_pdu` goes out at once, then again 4 ms later, the interval
doubling to 512 ms, then every second; timeAllowedtoLive is twice the time to
the next frame. `gcb_dcdc` keeps its 100 ms period, timeAllowedtoLive 200 ms;
its members move between frames, so every frame is a new state (stNum + 1, sqNum
0). The board's user button (B1) toggles PDU channel 1, so `gcb_pdu` bursts. UDS
routine `0x6185`, in the extended session, takes one option byte and acts on
both control blocks: `0x01` toggles simulation, `0x02` toggles ndsCom, `0x03`
adds one to confRev. Any capture tool on a host on the same switch shows them,
e.g. `tcpdump -i <iface> ether proto 0x88b8`, or Wireshark's GOOSE dissector.

The same logical device is served over IEC 61850-8-1 MMS on TCP 102 (`../lib/mms`,
`../nodes/full/src/mms.c`), to two clients at once, without TLS or
authentication. `../nodes/full/zelosfull.cid` is its station file. Each data
object reads with its value, quality and time: `XSWI1`-`XSWI8` `Pos`,
`PTRC1`-`PTRC8` `Tr`, `EmcyGGIO1` `IntIn1` for the PDU; `OutMMDC1` `Vol` and
`Amp`, `InMMDC1` `Amp`, `STMP1` `Tmp`, `CycGGIO1` `CntVal1` for the DC-DC. The
data sets `ds_pdu` and `ds_dcdc` are GOOSE's own; `ds_pos` lists the channels'
`Pos` as whole data objects. One report control block each:

| Report control block | Kind | Data set | Reports |
|---|---|---|---|
| `LLN0$BR$brcb_pdu01` | buffered | `ds_pdu` | a PDU change as it happens; the last 32 kept while no client is connected and replayed to one that resumes from its last EntryID |
| `LLN0$RP$urcb_dcdc01` | unbuffered | `ds_dcdc` | the DC-DC's members that moved, every 100 ms |
| `LLN0$BR$brcb_pos01` | buffered | `ds_pos` | a channel's `Pos` with its quality and time when it switches; kept and replayed as `brcb_pdu01`'s |

All start with data change, quality change and general interrogation as
triggers and no integrity period; a client sets its own. The node has no clock:
time stamps are time since boot, flagged clock not synchronized. UDS routine
`0x6186`, in the extended session, gives it one for a test: the TimeQuality
octet, then UTC in ms since 1970 (6 bytes, big-endian), 0 for time since boot
again. No controls, files or setting groups.

As an AUTOSAR ECU it sends what `../arxml/can-full.arxml` (an AUTOSAR R19-11
System Template of this bench, `bench.dbc` included) describes: E2E profiles 1,
2 and 5, a container with short headers, a multiplexed PDU and a SecOC profile 1
secured PDU, each carrying the model's values. Its tables are generated from the
ARXML (`just arxml` at the root); the SecOC key is RFC 4493's example key. The
ARXML is the node's description for host tools too: Zelos decodes the bench from
it as from the DBC, each AUTOSAR PDU by name with its E2E status.

The DC-DC and PDU single-node images still build, for focused work: `just build
dcdc-xcp-uds pdu`. The genset runs only in `full`.

The VCU's command sits at `0x101`, not CANopen's TIME id `0x100`: CiA 301 keeps
CANopen devices out of `0x101`-`0x180`, so no CANopen node can collide with it.

The genset follows the VCU's mode: rated speed under load while driving, idle
in standby, stopped while charging. It is an engine and a generator set on
J1939: ten engine PGs of J1939-71 (EEC1, EEC2, ET1, EFL/P1, VEP1, HOURS, LFC,
LFE, AMB, IC1, EEC3, CCVS1) and seven generator PGs of J1939-75 (average and per-phase AC
quantities, total real, apparent and reactive power, power factor, energy), all
from one model, so frequency follows speed, P = 3 V I pf, and energy, fuel and
hours integrate; about 111 frames a second, every layout from `../dbc/genset.dbc`.
Under load its coolant runs hot: DM1 carries SPN 110 in one frame with the
amber lamp, then SPN 100 (oil pressure) joins it with the red lamp and DM1
goes by BAM; cooled, DM1 is empty and DM2, on request, lists what was active.
EEC1 and EEC2 carry their status fields (torque and starter mode, the
controlling device, the pedal switches), EEC3 the governor's target and
CCVS1 the brake, PTO and cruise states, so the decoder's sub-byte fields see
real values; a controller's TSC1 to the genset overrides the governor and is
named in EEC1. Asked for DM2, its software (SOFT) or component identification
(CI), it answers the requester by RTS/CTS, or everyone by BAM; a request for a
PGN it lacks gets a NACK. A service tool gets the rest of J1939-73 from it:
see [J1939 diagnostics](#j1939-diagnostics). The
PDU switches eight outputs on command, reports inputs and per-channel current,
and trips channel 8, which is shorted.

## J1939 diagnostics

The genset answers a Request (PGN 59904, three bytes: the PGN asked for, low
byte first) sent to its address or to `0xFF`, from any tool that sends a PG
by PGN. A PDU2 answer to a global request goes
to everyone, by BAM when over 8 bytes; an answer to a request addressed to the
genset, and every PDU1 answer, goes to the requester, by RTS/CTS when over 8
bytes. A PGN it lacks gets a NACK.

Its two DTCs are SPN 110 FMI 0 (coolant temperature, amber lamp, the only
emission-related one) and SPN 100 FMI 1 (oil pressure, red lamp). The engine
model sets and heals them; the node has no MIL.

| DM | PGN | Ask with | Answer |
|---|---|---|---|
| DM1 | 65226 | sent every second; Request | active DTCs |
| DM2 | 65227 | Request | previously active DTCs |
| DM6 | 65231 | Request | pending and emission-related |
| DM12 | 65236 | Request | active and emission-related |
| DM23 | 64949 | Request | previously active and emission-related |
| DM27 | 64898 | Request | pending: coolant from 100 degC, oil pressure below 240 kPa, so before each is active |
| DM28 | 64896 | Request | permanent: both, whatever a tool clears |
| DM5 | 65230 | Request | counts of DM1 and DM2, OBD compliance 17, the monitors the node has: complete, but for boost pressure control |
| DM29 | 40448 | Request | counts of DM6, DM27, DM12, DM23, DM28 |
| DM21 | 49408 | Request | distances and MIL time 0, minutes since a tool cleared DTCs |
| DM26 | 64952 | Request | seconds since engine start, warm-ups since DTCs were cleared, monitors as DM5 |
| DM19 | 54016 | Request | one calibration: CVN `0x0A11CA1B`, id `ZELOS-GENSET`, zero-padded to 16 bytes |
| DM20 | 49664 | Request | 120 ignition cycles, 100 with monitoring conditions; ratios SPN 110 95/100, SPN 100 98/100, SPN 190 not supported |
| DM24 | 64950 | Request | SPNs 190, 110, 100, 92 (freeze frame and data stream; 110 and 100 also test results), 175, 183 (data stream), with lengths |
| DM25 | 64951 | Request | while a DTC is active, the freeze frame taken when the first one set: the DTC, then SPNs 190, 110, 100, 92 as their PGs carry them; otherwise `00 00 00 00 00 FF FF FF` |
| DM31 | 41728 | Request | each DTC that is or was active with its lamp |
| DM33 | 41216 | Request | timer 1: minutes derated; its second timer not available |
| DM34 | 40960 | Request | NOx and PM control areas: inside under load, outside otherwise |
| DM56 | 64711 | Request | `2026E-MYZELOS GENSET*` |
| DM35, DM42 | 40704, 64862 | Request | the active DTCs, as DM1 |
| DM4 | 65229 | Request | one freeze frame, 13 bytes: `0C`, the DTC, then speed, coolant, oil pressure and load as their PGs carry them and `FF FF FF`; from boot the coolant fault's of the node's history, then that of the first DTC to set |
| DM58 | 64475 | DM7 with test identifier 245 | the SPN's data as its PG carries it (engine speed 190, coolant 110), `FF` past it |
| DM11 | 65235 | Request | clears the active DTCs and their counts; a positive Acknowledgment (to `0xFF`, byte 5 the requester) if asked of the genset, nothing if asked of everyone |
| DM3 | 65228 | Request | the same for the previously active DTCs |
| DM22 | 49920 | DM22 to the genset: control byte 1 (previously active) or 17 (active), `FF FF FF FF`, SPN and FMI | DM22 to the sender: control byte + 1 cleared, + 2 refused with byte 2 the reason (2 unknown DTC, 3 not previously active, 4 not active) |
| DM13 | 57088 | DM13 to the genset or to everyone: byte 1 bits 1-2 (this network) or bits 7-8 (this data link) 0 to stop, 1 to start | no answer: every periodic PG stops, requests are still answered, and they resume on a start or 6 s after the last stop |
| DM7 | 58112 | DM7 to the genset: test 247, SPN and FMI, `FF FF FF FF` | DM30 (41984) to the sender: SPN 110 or 100 as its PG carries it, with the limit its DTC sets at; any other test "cannot be performed" (`0xFB01`). The SLOT identifier is `0xFFFF` |
| DM14, DM16 | 55552, 55040 | see below | DM15 (55296), DM16 |

A fault a tool clears while its cause persists is active again within 50 ms,
counted from one. Previously active DTCs a tool clears stay out of DM2 until
the engine has run hot and cooled again; DM28 keeps both.

The node handles commands once every 50 ms and keeps one answer per kind: of two DM22, DM7 or DM14 commands inside one such pass, only the last is answered.

Memory access (DM14, DM15, DM16) reaches 64 simulated bytes at pointer
`0x000000`, pointer extension 0; byte n starts as `0xA0 + n` and a write lasts
until reset. The length counts bytes.

1. DM14 with command 1 (read) or 2 (write), pointer and length; the key field
   carries a user level, which the genset ignores. DM15 answers "proceed" with
   length 0 and a 16-bit seed: nothing is granted yet.
2. The same DM14 again with the key, `seed XOR 0x1939`. DM15 answers "proceed"
   with the length and seed `0xFFFF`.
3. A read: the genset sends DM16, then DM15 "operation completed". A write:
   the tool sends DM16, and DM15 "operation completed" follows.
4. The tool closes with DM14 command 4.

A read is at most 63 bytes, a write at most 7: the genset receives single
frames only. DM16's first byte counts the data bytes up to 7, in a frame
padded with `0xFF`; above 7 it is `0xFF` and DM16 goes by RTS/CTS, as
python-can-j1939 sends it. A request that cannot be granted gets DM15
"operation failed" with EDCP extension 7 and an error indicator: `0x100` for a
pointer outside the memory, `0x102` for a length of 0, past its end or over the
limit, `0x1003` for a wrong key, `0x1` for any other command.

## What the suites prove

| Suite | Against | Proves |
|---|---|---|
| `../testing/suites/xcp` | DC-DC | Used as a bench uses its ECU: zelos-can opens the bus, pyxcp is the master, the A2L names everything, and `check` asserts on the Zelos trace. The EPK matches the A2L's; a measurement read over XCP matches the broadcast frame; DAQ on the A2L's event at its period, by the ECU's own timestamps; the node follows the BMS allowance; a calibration takes effect and is restored; measurements are read-only. Protocol conformance is covered by the ztests in `../tests/lib/xcp` |
| `../testing/suites/uds` | DC-DC | A conformance suite for any UDS server on any python-can bus: this node, or the UDS extension's demo ECU in-process. Used as a tester uses an ECU: zelos-can opens the bus, can-isotp carries, udsoncan asks. Every Tier A service with its NRCs and their ISO 14229-1 order, physical and functional; sessions, S3, P2; both security levels, lockout and power-up delay; memory by address; erase, download, check, upload of 64 KiB. `test_dcdc_node.py`, against the node itself: 0x28 stops DCDC_Status, the setpoint drives the output, DTCs follow the model through operation cycles, a reset is a fresh boot, XCP and UDS share the ECU. Core conformance: ztests in `../tests/lib/uds` |
| `../testing/suites/obd` | DC-DC | A scan tool's view of the same server, SAE J1979 on 0x7DF: supported PIDs walked from the bitmaps; PIDs against DCDC_Status; MIL and DTC count; a lost BMS pending in its first cycle and confirmed in its second, the MIL off after three passing cycles, the freeze frame stored with the pending code; a permanent DTC surviving 0x04 and gone after one passing cycle; J1979-2 protocol identification, multi-DID subsets, no 0x13 to OBD requests; the VIN (multi-frame) and ECU identity; J1979-2 (OBDonUDS) DIDs and 0x19 0x42/0x55/0x56 equal to the legacy services; silence to unsupported requests. Runs alone in CI (`just test-bench obd`) too, so its fault tests can play the BMS |
| `../testing/suites/autosar` | DC-DC | Decoded as a bench decodes an AUTOSAR ECU, from the ARXML alone: ids, lengths and cycles as described; E2E profile 1 (by hand), 2 and 5 (cantools) CRCs and counters; the container's PDUs in turn; the multiplexed PDU's alternatives; the SecOC MAC verified with the key; every value equal to DCDC_Status's of the same sample; UDS on the CanTp addresses the ARXML gives, its flow control as described; 0x28 silences the PDUs. The ARXML carries `bench.dbc` unchanged. Core: ztests in `../tests/lib/autosar` with the PRS E2E examples |
| `../testing/suites/j1939` | genset | Address claim on request; defending against a higher NAME and yielding to a lower one; every slow PG answered on request, a NACK for one the node lacks; every PG at its period; values agreeing across PGs (frequency and voltage from speed, P = 3 V I pf, S and Q, balanced phases, fuel only while turning) and the counters integrating speed, fuel rate and power; the status fields following the mode; TSC1 speed control and a speed limit honoured and reported in EEC1, dropped on its timeout; DM1 with one DTC in a frame, then two by BAM, lamps and occurrence counts as they should be, reassembled by python-can-j1939; DM2 by BAM to a global request and by RTS/CTS to ours, python-can-j1939 granting the windows; SOFT by RTS/CTS and by BAM, CI by BAM; the J1939-73 messages above: each answered on request, a PDU1 answer to the requester, every DTC list against DM5's and DM29's counts idle and hot, DM22, DM3 and DM11 clearing and acknowledged, the freeze frame laid out as DM24 says, DM7 answered by DM30, memory read and written behind the seed and key and each refusal's error indicator, DM13 stopping every periodic PG while requests are still answered, starting them again, and a stop ending by itself. Originator conformance (windows, retransmit, abort, T3/T4): ztests in `../tests/lib/j1939` |
| `../testing/suites/canopen` | PDU | Boot-up and heartbeat; NMT start, stop and pre-operational; SDO identity and downloads; RPDO commands reflected in TPDOs; an overcurrent trip raises EMCY and recovers; SYNC answered by the synchronous TPDO |
| `../testing/suites/eth` | DC-DC | The board's Ethernet (`../lib/eth`): link 100 Mb/s full duplex, the static address up after conflict detection, ping, the host's neighbour entry equal to the node's MAC, and the node's counters (UDS DID `0x0111`, read over CAN). The host end is whichever interface is on the node's subnet: the bench's `tap0`, or the hardware bench's own |
| `../testing/suites/doip` | DC-DC | Its UDS server as a DoIP entity (ISO 13400-2, `../lib/doip`), checked with a client written from the standard and with zelos-can's (doipclient), as the UDS and OBD extensions connect: vehicle identification by plain request, EID and VIN, answered within 500 ms, and one responder to a broadcast; entity status, power mode, header NACKs; routing activation's codes (0x10, 0x00, 0x02, 0x03 and 0x01 decided by alive checks, 0x06), initial inactivity; diagnostic messages acknowledged, NACKed (0x02, 0x03, 0x04 above MDS) or answered; three announcements 500 ms apart after a reset. The UDS conformance suite, unchanged, over DoIP. One server, two transports: a CAN tester's session gives the DoIP tester 0x21 and only OBD, and S3 still ends it; a closed DoIP owner's output returns at once; a pending routine answers its own tester. Core: ztests in `../tests/lib/doip` |
| `../testing/suites/someip` | DC-DC | Its SOME/IP service (DcdcService `0x5A00`, `../lib/someip`) and its SD, checked with a client written from the PRS: offers every second with TTL 3 and the service's UDP endpoint (where the SD group reaches the host: on this bench, not on the hardware bench, whose switch forwards it to IGMPv2 members only); FindService answered unicast within 100 ms; a subscription acknowledged, the Setpoint field's value at once, then DcdcStatus every 100 ms with none missing, each equal, within the frame's resolution, to the DCDC_Status of the same Counter; the getter equal to DID `0x0200`, and the notifier within 150 ms of a write over UDS; 0x28 stops the events, not SD or the getter; error codes; StopOffer at a reset, and the Reboot flag after it. Core: ztests in `../tests/lib/someip` |
| `../testing/suites/goose` | DC-DC, PDU | Its GOOSE (`../lib/goose`) captured raw on the host interface on the node's subnet and decoded by a BER walk written from IEC 61850-8-1 Annex A: both control blocks with their destinations, references, goID and data set sizes; timeAllowedtoLive twice the period, or one of the on-change ladder's; stNum and sqNum in sequence, none missed; `gcb_dcdc` every 100 ms (within 5 % on hardware). Needs CAP_NET_RAW, which the bench's tester has. Core: ztests in `../tests/lib/goose` |
| `../testing/suites/mms` | DC-DC, PDU | Its MMS server (`../lib/mms`) with an MMS client on the host: the data sets and report control blocks the station file declares; a data object read with its quality and time; the unbuffered block reporting the DC-DC every 100 ms, none missed; a PDU channel switched over CANopen reported by the buffered block, a change made while no client was connected replayed to the client that resumes, and everything held sent again to one that enables without resuming; a channel's `Pos` reported whole, its time by the clock set over UDS. Core: ztests in `../tests/lib/mms` |
| `../testing/suites/full` | all three | Every protocol at once for `--soak-s` (120 s here, 10 s on hardware): XCP DAQ, a UDS 64 KiB download and upload loop, CANopen operational with SYNC every 10 ms and RPDO1, J1939 and DCDC_Status. No EMCY, no DAQ sample lost, periods kept, and the node's counters (UDS DID `0x0110`) show no TX queue overflow, TX error or RX FIFO overrun |

The suites drive the other nodes' roles themselves when those nodes are absent,
so the same suites run here, with every node present, and against one board.
Every test sets its own preconditions over the bus rather than assuming a fresh
boot.

`just test`, and CI on every change, run the core: xcp, j1939, canopen, autosar,
eth, the DoIP entity, goose, mms and the coexistence suite, one boot and each protocol
touched once. The rest (UDS conformance on CAN and over DoIP, DTCs and resets,
DoIP arbitration, SOME/IP, OBD) run with `just test-all`, on hardware with
`just hil`, and on CI for a pull request labelled `ci-full`, on demand, and
weekly.

The raw-CAN DC-DC suite, `../testing/suites/can_raw`, plays the BMS, so it runs
only where there is none: on hardware, or on a bench of its own, which CI runs
too. From the repository root:

```bash
just test-bench can_raw can-full/build/full.elf
```

## Timing under Renode

The nodes keep time with Renode's clock, and Renode keeps its clock to the
host's as long as the host can run the bench's three machines at full speed;
a slower host slows every node together. So the suites assert timing relative to the nodes' own frames: ten EEC1 per ET1,
one DAQ sample per DC-DC cycle, heartbeats never faster than declared. Waits
end on frames counted in the node's time; host seconds only bound them, scaled
by pytest's `--time-scale`: 1 on a physical channel, 10 on vcan, twice what a
host that runs the bench at a fifth of real time needs. Absolute periods and
latencies are asserted on hardware only: a host timestamp can lead or trail
the node's clock by tens of milliseconds while Renode catches up after a pause.

## On hardware

The same firmware runs on a NUCLEO-H753ZI. With the board on a SocketCAN
adapter at 500 kbit/s, and probe-rs and uv installed:

```bash
just hil full can0   # flash, then every suite, raw-CAN DC-DC included
```

On a physical channel every test also checks that the controller stays
error-active and counts no new errors.

## What this bench cannot show you

- Everything in [can-bench's list](../can-bench/#what-this-bench-cannot-show-you):
  no acknowledgement, arbitration, error frames or bus load in Renode.
- **Protocol timing in real time.** J1939's 250 ms claim delay and BAM packet
  spacing, CANopen heartbeat periods, XCP response times and UDS P2, S3 and
  security delays are checked on
  hardware; here only their order and ratios are.
- **J1939 decode after a move.** The agent decodes the genset by its full
  29-bit identifier. The J1939 suite makes the genset yield its address, so
  after `just test` its frames carry a new source address the DBC does not
  name, until `just down && just up`.
