#!/usr/bin/env python3
"""Regression guard for WinDivert capture-time propagation into GameBubble."""
from pathlib import Path
import re

relay = Path("windivert_relay_core.c").read_text(encoding="utf-8")
relay_header = Path("windivert_relay_core.h").read_text(encoding="utf-8")
mt_runtime = Path("windivert_mt_runtime.c").read_text(encoding="utf-8")
np_header = Path("np-c/windivert_np.h").read_text(encoding="utf-8")
core_header = Path("np-c/windivert_np_core.h").read_text(encoding="utf-8")
np_entry = Path("np-c/windivert_np.c").read_text(encoding="utf-8")
core = Path("np-c/windivert_np_core.c").read_text(encoding="utf-8")
gb = Path("np-c/windivert_np_gamebubble.c").read_text(encoding="utf-8")
gb_header = Path("np-c/windivert_np_gamebubble.h").read_text(encoding="utf-8")
gb_rtt_header = Path("include/np/windivert_np_tcp_rtt.h").read_text(encoding="utf-8")
fingerprint = Path("np-c/windivert_np_fingerprint.c").read_text(encoding="utf-8")

def require(condition, message):
    if not condition:
        raise SystemExit("FAIL: " + message)

# Relay uses one NP decision helper for both immediate and QoS-deferred sends.
relay_helper_start = relay.rindex("static WDNP_PACKET_ACTION rly_np_process_packet(")
relay_helper_end = relay.index("/* Scheduler-deferred QoS packets", relay_helper_start)
relay_helper = relay[relay_helper_start:relay_helper_end]
require("WinDivertNpProcessL3DirMappedAt(" in relay_helper,
        "Relay must call the capture-time-aware NP entry")
require("addr->Timestamp" in relay_helper,
        "Relay must pass the original WinDivert capture timestamp")
require("WinDivertNpProcessL3DirMapped(" not in relay_helper,
        "Relay must not silently fall back to processing-time NP entry")

# The existing immediate IN/OUT and deferred callback paths all reuse the
# same helper; this preserves the original packet ownership/QoS decisions.
require(relay.count("rly_np_process_packet(pkt,") >= 2,
        "immediate Relay paths must continue to use the common NP helper")
require("rly_np_process_packet((UINT8 *)pkt, len, addr, wd)" in relay,
        "QoS-deferred send callback must continue to use the common NP helper")

# QPC conversion must use the same cached QueryPerformanceFrequency as NowUs.
convert_start = np_entry.index("static UINT64 WdnpQpcTicksToUs(")
convert_end = np_entry.index("/* ---- Flow key helpers", convert_start)
convert = np_entry[convert_start:convert_end]
require("InitOnceExecuteOnce(&g_qpc_once" in convert and
        "g_qpc_freq.QuadPart" in convert and
        "ticks / frequency" in convert,
        "capture timestamp must be converted in the WdnpNowUs QPC domain")
require("WinDivertNpProcessL3DirMappedAt" in np_header,
        "capture-time-aware NP API must be declared")
entry_start = np_entry.index("WDNP_PACKET_ACTION WinDivertNpProcessL3DirMappedAt(")
entry_end = np_entry.index("/* Backward-compatible API", entry_start)
entry = np_entry[entry_start:entry_end]
require("WdnpQpcTicksToUs(capture_qpc_ticks)" in entry and
        "WdnpCoreProcessL3DirMappedAt(" in entry,
        "NP entry must convert and forward capture time to Core")

# Both GameBubble observation sites use capture time when present, otherwise
# retain the legacy processing-time fallback.
require(core.count("capture_time_us ? capture_time_us : WdnpNowUs()") == 2,
        "both initial-game and fingerprint-upgrade samples must use capture time")
require(core.count("capture_time_us != 0") == 2,
        "both GameBubble paths must identify capture-timestamp observations")
require(core.count("WdnpGameBubbleOnCapturePacket(") == 3 and
        "WdnpGameBubbleOnCapturePacket" in gb_header and
        "WdnpGameBubbleWasCaptureObserved" in core and
        "WdnpGameBubbleWasCaptureObserved" in gb_header,
        "Core must skip post-QoS samples already owned by the pre-QoS observer")
require("WdnpCoreProcessL3DirMappedAt(" in core_header,
        "Core timestamp-aware API must be declared")

# Pre-QoS observer must run before WqeProcessBridge in both NAT directions,
# while the later NP decision path remains in place for all other modules.
in_pre = relay.index("rly_np_observe_gamebubble_capture(pkt, rlen, &addr, FALSE);")
in_qos = relay.index("WqeProcessBridge(pkt, &qos_len, &addr,", in_pre)
require(in_pre < in_qos,
        "IN observer-only GameBubble sample must precede QoS")
require("rly_np_observe_gamebubble_capture(pkt, len, addr, FALSE);" not in relay,
        "OUT Relay hook must not duplicate the MT Reader-owned capture sample")
reader_start = mt_runtime.index("DWORD WINAPI wdmt_reader_thread(")
reader_parse = mt_runtime.index("if (!WinDivertParserParse(packet, len, &info))", reader_start)
reader_parse_fail_end = mt_runtime.index("/* Sole OUT capture-observation owner", reader_parse)
reader_parse_fail = mt_runtime[reader_parse:reader_parse_fail_end]
require("WinDivertRelayObserveGameBubbleCapturePreNat(" in reader_parse_fail and
        reader_parse_fail.index("WinDivertRelayObserveGameBubbleCapturePreNat(") <
        reader_parse_fail.index("wdmt_send_fallback("),
        "MT parse-failure fallback must still observe GameBubble before QoS")
reader_observe = mt_runtime.index("BOOL gamebubble_observed =", reader_start)
reader_promote = mt_runtime.index("WdnpGameBubblePromoteMtLane(", reader_observe)
reader_enqueue = mt_runtime.index("WdmLaneEnqueue(", reader_promote)
require(reader_parse < reader_observe < reader_promote < reader_enqueue,
        "MT must use the successful GameBubble observation to select its lane before enqueue")
relay_observer_start = relay.index("static BOOL rly_np_observe_gamebubble_capture(", relay.index("WinDivertRelayStart"))
relay_observer_end = relay.index("/* Public observer entry", relay_observer_start)
relay_observer = relay[relay_observer_start:relay_observer_end]
require("addr->Timestamp, pre_nat" in relay_observer and
        "return WinDivertNpObserveGameBubbleCaptureAt(" in relay_observer and
        "return FALSE;" in relay_observer,
        "Relay must return TRUE only when the timestamp-valid NP GameBubble observer accepted the flow")
require("INT64 capture_qpc_ticks,\n    BOOL pre_nat)" in np_entry and
        "BOOL pre_nat" not in np_entry[np_entry.index("WDNP_PACKET_ACTION WinDivertNpProcessL3DirMappedAt("):np_entry.index("/* Pre-QoS observer-only entry")],
        "pre-NAT flag must be confined to observer API, not NP packet processing")
core_internal_start = core.index("static WDNP_PACKET_ACTION wdnp_core_process_l3_internal(")
core_internal_sig = core[core_internal_start:core.index("{", core_internal_start)]
require("BOOL pre_nat" not in core_internal_sig,
        "pre-NAT observer mode must not alter the main NP processing signature")

# GameBubble deadline maintenance must have a dedicated lifecycle-managed
# worker; general NP housekeeping and ACK reinjection remain on their worker.
gb_tick_start = relay.index("static DWORD WINAPI rly_thread_gamebubble_tick(")
np_tick_marker = "/* ============================================================ */\n/*  rly_thread_np_tick_ack"
np_tick_boundary = relay.index(np_tick_marker, gb_tick_start)
gb_tick = relay[gb_tick_start:np_tick_boundary]
np_tick_start = relay.index("static DWORD WINAPI rly_thread_np_tick_ack(", np_tick_boundary)
np_tick_end = relay.index("/* ============================================================ */", np_tick_start)
np_tick = relay[np_tick_start:np_tick_end]
require("WinDivertNpGameBubbleTick();" in gb_tick and
        "WinDivertNpTick();" not in gb_tick and
        "WinDivertNpPopPendingAcks(" not in gb_tick,
        "dedicated GameBubble worker must only run GameBubble maintenance")
require("WinDivertNpGameBubbleTick();" not in np_tick and
        "WinDivertNpTick();" in np_tick and
        "WinDivertNpPopPendingAcks(" in np_tick,
        "NP housekeeping and ACK draining must remain on the existing worker")
require("ThreadGameBubbleTick" in relay and
        "GameBubbleTickStop" in relay and
        relay.index("InterlockedExchange(&g_rly.GameBubbleTickStop, 1);") <
        relay.index("WinDivertSetPolicyBypass(FALSE)"),
        "dedicated GameBubble worker must be joined before NP/Relay teardown completes")

# QPC telemetry measures actual start-to-start cadence and execution duration;
# the 1ms wait is only a scheduling target, never reported as measured truth.
require("QueryPerformanceFrequency(&frequency)" in gb_tick and
        "QueryPerformanceCounter(&tick_start)" in gb_tick and
        "QueryPerformanceCounter(&tick_end)" in gb_tick and
        "rly_qpc_delta_us(" in gb_tick and
        "GameBubbleTickIntervalMaxUs" in relay and
        "GameBubbleTickDurationMaxUs" in relay and
        "GameBubbleTickLateCount" in relay and
        "late_gt_2ms" in gb_tick,
        "GameBubble worker must expose QPC-measured cadence, duration and >2ms lateness")
require("interval_avg_us" in gb_tick and "duration_avg_us" in gb_tick and
        "duration_count" in gb_tick and
        "duration_count > 0 ? duration_sum / duration_count : 0" in gb_tick and
        "ZeroMemory(&tick_start, sizeof(tick_start));" in gb_tick and
        "QueryPerformanceFrequency" in relay,
        "GameBubble tick telemetry must report measured averages over valid QPC samples")

require("WinDivertNpObserveGameBubbleCaptureAt(" in relay and
        "INT64 capture_qpc_ticks,\n    BOOL pre_nat)" in np_entry and
        "INT64 capture_qpc_ticks)" in np_entry and
        "WinDivertNpProcessL3DirMappedAt(" in np_entry and
        "BOOL pre_nat" not in np_entry[np_entry.index("WDNP_PACKET_ACTION WinDivertNpProcessL3DirMappedAt("):np_entry.index("/* Pre-QoS observer-only entry") ] and
        "WinDivertRelayObserveGameBubbleCapturePreNat" in relay_header and
        "BOOL gamebubble_observed =" in mt_runtime and
        "WinDivertRelayObserveGameBubbleCapturePreNat(packet, len, &addr);" in mt_runtime and
        mt_runtime.index("BOOL gamebubble_observed =") < mt_runtime.index("WdnpGameBubblePromoteMtLane(") and
        mt_runtime.index("WdnpGameBubblePromoteMtLane(") < mt_runtime.index("WdmLaneEnqueue(") and
        "BOOL pre_nat" in np_header and "BOOL pre_nat" in core_header and
        "if (pre_nat && direction == 0u && ipv4 && relay_fake_ip != 0" in core and
        "key.SrcIP[0] == relay_fake_ip" in core and
        "WdnpCoreObserveGameBubbleCaptureAt(" in core and
        "WdnpCoreObserveGameBubbleCaptureAt" in core_header,
        "pre-QoS observer must use additive observer-only NP/Core APIs")
observer_start = core.index("BOOL WdnpCoreObserveGameBubbleCaptureAt(")
observer_end = core.index("/* Compatibility API", observer_start)
require("WdnpFingerprintOnPacket" not in core[observer_start:observer_end],
        "pre-QoS observer must not mutate Fingerprint learning")
observer = core[observer_start:observer_end]
require("WdnpFlowLookupOrCreate" not in observer and
        "WdnpFingerprintGetType" in observer and
        "WdnpFingerprintGetConfidence" in observer and
        "WdnpFingerprintGetRateStats" in observer and
        "if (!known_game ||" in observer and
        "direction == 0u && !c->Cfg.GameBubble.EnableOutbound" in observer and
        "direction == 1u && !c->Cfg.GameBubble.EnableInbound" in observer,
        "observer must only query existing flow classification and reject unknown flows")
for threshold in ("rate_pps >= 15", "rate_pps <= 30",
                  "rate_pps >= 48", "rate_pps <= 80",
                  "rate_pps >= 80", "rate_pps <= 160",
                  "rate_pps >= 180", "rate_pps <= 300",
                  "avg_size >= 40", "avg_size <= 400"):
    require(threshold in observer,
            "observer UDP rate/size gates must match production thresholds: " + threshold)
rate_stats_start = fingerprint.index("BOOL WdnpFingerprintGetRateStats(")
rate_stats_end = fingerprint.index("BOOL WdnpFingerprintGetFull(", rate_stats_start)
rate_stats = fingerprint[rate_stats_start:rate_stats_end]
require("now_ms >= f->FlowStartMs + 1000ULL" in rate_stats and
        "f->SizeCount >= WDNP_FP_MIN_SAMPLES" in rate_stats and
        "f->IntervalCount >= 4" in rate_stats,
        "rate/size promotion must retain the established minimum learning age and sample counts")

# A late packet delivered out of capture order must not trigger predictor reset.
gb_start = gb.index("VOID WdnpGameBubbleOnCapturePacket(")
gb_end = gb.index("\n}\n", gb_start) + 3
gb_entry = gb[gb_start:gb_end]
guard = gb_entry.find("if (capture_timestamp && now_us != 0 && key && dir <= 1u)")
dispatch = gb_entry.find("WdnpGameBubbleOnPacket(gb, core, key, rtt_key, dir, pkt_len, now_us)")
require(guard >= 0 and dispatch > guard,
        "capture-order guard must run before the established GameBubble observer")
require("if (last_arrival != 0 && now_us <= last_arrival) {\n            LeaveCriticalSection(&gb->Lock);\n            return;" in gb_entry,
        "stale capture observations must be skipped before model rollback/reset")
require("BOOL capture_timestamp" in gb_header,
        "GameBubble capture wrapper flag must be declared")

# Passive GameBubble RTT is TCP ACK-correlated, direction-correct and fail-closed.
gb_rtt_header = Path("include/np/windivert_np_tcp_rtt.h").read_text(encoding="utf-8")
rtt_observer_start = gb.index("static VOID npgb_observe_tcp_rtt(")
rtt_observer_end = gb.index("/* Capture-time Relay wrapper.", rtt_observer_start)
rtt_observer = gb[rtt_observer_start:rtt_observer_end]
require("WDNP_TCP_RTT_PENDING TcpRttPending[2]" in gb_header and
        "../include/np/windivert_np_tcp_rtt.h" in gb_header and
        "WdnpTcpRttProcessAck(" in gb_rtt_header and
        "WdnpTcpRttTrackSegment(" in gb_rtt_header,
        "GameBubble must retain bounded per-flow, per-direction TCP RTT correlation state")
require("flags & 0x10u" in rtt_observer and
        "WdnpTcpRttProcessAck(" in rtt_observer and
        "sample_ms <= 10000.0" in rtt_observer,
        "RTT samples require an exact ACK of a non-ambiguous pending sequence boundary")
require("payload_len != 0u" in rtt_observer and
        "WdnpTcpRttTrackSegment(" in rtt_observer and
        "pending->ambiguous = 1" in gb_rtt_header,
        "pipelined data, retransmission and stale pending segments must fail closed")
require("WdnpRttOnSample(&core->Rtt, &sample_key" in rtt_observer and
        "sample_key.SrcPort = rtt_key->DstPort" in rtt_observer and
        "sample_key.DstPort = rtt_key->SrcPort" in rtt_observer,
        "RTT must be stored against the acknowledged data direction, not the ACK packet direction")
require("frag_field & 0x3FFFu" in rtt_observer and "key->Family == 4u" in rtt_observer,
        "fragmented IPv4 packets must never be interpreted as TCP sequence/ACK samples")
require("key->Protocol != WDNP_IPPROTO_TCP" in rtt_observer and
        "WdnpRttOnSample" in rtt_observer and
        "WDNP_IPPROTO_UDP" not in rtt_observer,
        "the passive estimator must be TCP-only; UDP inter-arrival must never become RTT")
rtt_wrapper_start = gb.index("VOID WdnpGameBubbleOnCapturePacket(")
rtt_wrapper = gb[rtt_wrapper_start:gb.index("/* Fast post-QoS duplicate check.", rtt_wrapper_start)]
require(rtt_wrapper.index("if (last_arrival != 0 && now_us <= last_arrival)") < rtt_wrapper.index("npgb_observe_tcp_rtt(gb, core, key, rtt_key"),
        "stale capture timestamps must be rejected before they can affect TCP RTT correlation")
require("const UINT8 *raw, UINT l4_off" in gb_header and
        "raw, l4_off, len" in core and
        "npgb_observe_tcp_rtt(gb, core, key, rtt_key" in gb,
        "capture packet bytes and L4 offset must reach the GameBubble RTT observer")

print("PASS: MT reader samples GameBubble before lane enqueue using the post-NAT-equivalent flow key.")
print("PASS: pre-QoS GameBubble observation is observer-only and precedes QoS in both directions.")
print("PASS: duplicate post-QoS delivery of the same capture timestamp is suppressed.")
print("PASS: original WinDivert QPC timestamp reaches both immediate and deferred NP processing.")
print("PASS: GameBubble receives capture-time microseconds for both initial and upgraded game flows.")
print("PASS: late out-of-order capture samples are ignored without resetting predictor state.")

require("BOOL WdnpGameBubbleWasCaptureObserved(" in gb and
        "last_arrival >= now_us" in gb,
        "post-QoS Core must use the pre-QoS timestamp owner rather than run the predictor twice")
