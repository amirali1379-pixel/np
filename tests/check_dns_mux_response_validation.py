#!/usr/bin/env python3
"""Static regression guards for DNS Mux response parsing and trust checks."""

from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PARSE = (ROOT / "DNSM-C/dns_mux/windivert_dns_mux_parse.c").read_text(encoding="utf-8")
RESOLVER = (ROOT / "DNSM-C/dns_mux/windivert_dns_mux_resolver.c").read_text(encoding="utf-8")


def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(f"FAIL: {message}")


response_start = PARSE.index("BOOL DnsMuxParseResponse(")
response_end = PARSE.index("/* ═", response_start + 1)
response_body = PARSE[response_start:response_end]
require("DnsMuxParseName(pkt, pkt_len, off, qname" in response_body,
        "response parser must decode each question from the current offset")
require("off = DnsMuxParseQuestion(pkt, pkt_len" not in response_body,
        "response parser must not restart every question at DNS byte 12")
require("off += 4; /* QTYPE + QCLASS */" in response_body,
        "response parser must advance past each QTYPE/QCLASS pair")

udp_start = RESOLVER.index("BOOL DnsMuxResolverUDP(")
udp_end = RESOLVER.index("/* ═", udp_start + 1)
udp_body = RESOLVER[udp_start:udp_end]
require("from.sin_addr.s_addr != htonl(server_ip)" in udp_body and
        "from.sin_port != htons(server_port)" in udp_body,
        "UDP resolver must validate both source address and source port")

resolve_start = RESOLVER.index("BOOL DnsMuxResolverResolve(")
resolve_end = RESOLVER.index("/* ═", resolve_start + 1)
resolve_body = RESOLVER[resolve_start:resolve_end]
checks = [
    "DnsMuxParseValidate(resp, resp_len)",
    "DnsMuxParseValidateMatch(query, qlen, resp, resp_len)",
    "DnsMuxParseValidateCompression(resp, resp_len)",
    "DnsMuxParseIsServerFailure(resp, resp_len)",
    "DnsMuxParseValidateNegative(resp, resp_len)",
]
positions = [resolve_body.find(item) for item in checks]
require(all(pos >= 0 for pos in positions),
        "resolver must apply structural, query-match, compression and negative-response validation")
require(positions == sorted(positions),
        "resolver validation must run before accepting/handling response data")
require("if (parsed.IPv4Count == 0) {\n            DnsMuxResolverMarkSuccess(idx, lat);\n            return FALSE;" in resolve_body,
        "valid responses without A records must not mark the upstream DNS as failed")
require("if (DnsMuxParseDetectPoisoning(&parsed))" in resolve_body,
        "poisoning detection must remain active for parsed A answers")


# Verify that DNSM-C's checked-in source/header layout matches its quoted
# includes and the Visual Studio project entries (no phantom config/ tree).
import re
import xml.etree.ElementTree as ET

def staged_include_candidates(source: Path, include: str):
    name = Path(include).name
    candidates = [source.parent / include, ROOT / include]
    if include.startswith("config/dns_mux/"):
        candidates.append(ROOT / "DNSM-C" / "dns_mux" / name)
    elif include.startswith("config/"):
        candidates.append(ROOT / "DNSM-C" / name)
    elif include.startswith("relay/qos_engine/"):
        candidates.append(ROOT / "QOS-c" / "qos_engine" / name)
    elif include.startswith("relay/"):
        candidates.append(ROOT / "QOS-c" / name)
    elif include.startswith("np/"):
        candidates.extend((ROOT / "np-c" / name, ROOT / "include" / "np" / name))
    else:
        candidates.extend((
            ROOT / "include" / name,
            ROOT / "include" / "np" / name,
            ROOT / "include" / "relay" / name,
            ROOT / "include" / "relay" / "qos_engine" / name,
        ))
    return candidates


for source in (ROOT / "DNSM-C").rglob("*"):
    if source.suffix.lower() not in {".c", ".h"}:
        continue
    source_text = source.read_text(encoding="utf-8")
    for include in re.findall(r'^\s*#include\s+"([^"]+)"', source_text, re.MULTILINE):
        require(any(candidate.exists() for candidate in staged_include_candidates(source, include)),
                f"{source.relative_to(ROOT)} has no local-layout staging target for {include}")

project = ET.parse(ROOT / "windivert.vcxproj").getroot()
project_items = {
    item.attrib.get("Include", "").replace("\\", "/")
    for item in project.iter()
    if item.tag.rsplit("}", 1)[-1] in {"ClCompile", "ClInclude"}
}
required_project_items = [
    "config/windivert_engine.c",
    "config/windivert_dispatch.c",
    "config/windivert_dns_mux.c",
    "config/dns_mux/windivert_dns_mux_core.c",
    "config/dns_mux/windivert_dns_mux_control.c",
    "config/dns_mux/windivert_dns_mux_parse.c",
    "config/dns_mux/windivert_dns_mux_cache.c",
    "config/dns_mux/windivert_dns_mux_policy.c",
    "config/dns_mux/windivert_dns_mux_resolver.c",
    "config/dns_mux/windivert_dns_mux_calibration.c",
    "config/windivert_control_center.c",
]
for item in required_project_items:
    require(item in project_items, f"Visual Studio project is missing {item}")

policy_source = (ROOT / "DNSM-C/dns_mux/windivert_dns_mux_policy.c").read_text(encoding="utf-8")
core_source = (ROOT / "DNSM-C/dns_mux/windivert_dns_mux_core.c").read_text(encoding="utf-8")
require('#include "config/dns_mux/windivert_dns_mux_domain_match.h"' in policy_source,
        "policy must use the shared domain-boundary matcher")
require("DnsMuxDomainMatches(domain," in policy_source,
        "whitelist, blacklist, game-domain and domain-DNS rules must use DNS suffix semantics")
require("return DnsMuxPolicyIsGameDomain(domain);" in core_source,
        "public core game-domain query must honor the policy capability and matching semantics")
require("strstr(domain" not in core_source,
        "core game-domain query must not use unsafe substring matching")

relay_source = (ROOT / "windivert_relay_core.c").read_text(encoding="utf-8")
relay_dns_start = relay_source.index("/* DNS-Mux cache miss: enqueue a bounded cache-warm task")
relay_dns_end = relay_source.index("dns_mux_done:", relay_dns_start)
relay_dns_block = relay_source[relay_dns_start:relay_dns_end]
require("rly_dns_async_enqueue(qdomain)" in relay_dns_block,
        "DNS cache misses must enqueue work without resolving in the packet hook")
require("DnsMuxResolveDomain" not in relay_dns_block and
        "DnsMuxCacheTryLock" not in relay_dns_block and
        "WinDivertSend" not in relay_dns_block and
        "WDMT_HOOK_DROP" not in relay_dns_block,
        "packet hook must not wait for DNS resolution or inject a competing local reply")

worker_start = relay_source.index("static DWORD WINAPI rly_thread_dns_resolver(LPVOID context)")
worker_end = relay_source.index("static BOOL rly_dns_async_start(VOID)", worker_start)
dns_worker = relay_source[worker_start:worker_end]
require(dns_worker.index("DnsMuxCacheTryLock(query.Domain)") <
        dns_worker.index("DnsMuxCacheLookup(query.Domain") <
        dns_worker.index("DnsMuxResolveDomain(") <
        dns_worker.index("DnsMuxCacheInsert(") <
        dns_worker.index("DnsMuxCacheUnlock(query.Domain)"),
        "worker must hold the per-domain lock through resolve and cache insertion")
require("DnsMuxCacheNoteCoalesced();" in dns_worker,
        "worker lock contention must remain counted as coalesced")

async_queue = (ROOT / "windivert_relay_dns_async.h").read_text(encoding="utf-8")
require("RLY_DNS_ASYNC_QUEUE_CAPACITY       128u" in async_queue and
        "RLY_DNS_ASYNC_QUEUE_MAX_AGE_MS     5000u" in async_queue,
        "async DNS queue must be bounded and expire stale queued work")
require("RLY_DNS_ASYNC_REJECTED" in async_queue and
        "ShutdownDropped" in async_queue,
        "queue-full and shutdown discards must be explicitly counted")

cache_lock_source = (ROOT / "DNSM-C/dns_mux/windivert_dns_mux_cache.c").read_text(encoding="utf-8")
trylock_body = cache_lock_source[cache_lock_source.index("BOOL DnsMuxCacheTryLock"):
                                 cache_lock_source.index("VOID DnsMuxCacheUnlock")]
require("e = cache_alloc_locked(domain);" in trylock_body,
        "stampede locks must use the bounded free/expired/LFU cache allocator")
resolver_source = (ROOT / "DNSM-C/dns_mux/windivert_dns_mux_resolver.c").read_text(encoding="utf-8")
require("domain, idx, srv->Name, lat, parsed.IPv4Count);" in resolver_source,
        "resolver success telemetry must report the parsed IPv4 answer count")
recovery_fn = resolver_source[resolver_source.index("VOID DnsMuxResolverMarkSuccess"):
                             resolver_source.index("BOOL DnsMuxResolverIsCoolingDown")]
require("previous_state == 2" in recovery_fn and "CAP_HIT(CAP_RECOVERY_DETECTION)" in recovery_fn,
        "DNS recovery detection must record a transition from BAD to GOOD")
require("(UINT64)s->PingMs < latency_ms" not in recovery_fn,
        "DNS recovery detection must not compare a latency value after overwriting it")

require("domain, idx, srv->Name, lat, ic);" not in resolver_source,
        "resolver must not reference an undeclared answer-count identifier")

cache_source = (ROOT / "DNSM-C/dns_mux/windivert_dns_mux_cache.c").read_text(encoding="utf-8")
require("return (h ^ (h >> 16)) % g_cache_size;" in cache_source,
        "DNS cache hash must use the configured capacity, not the compile-time maximum")
require("i < DNSMUX_CACHE_MAX_ENTRIES" not in cache_source and
        "j < DNSMUX_CACHE_MAX_ENTRIES" not in cache_source,
        "DNS cache scans must stay within the configured capacity")
require(cache_source.count("probe_count = g_cache_size < 16 ? g_cache_size : 16;") >= 2,
        "DNS cache probing must be bounded by both configured capacity and probe limit")
require("if (!e) {\n        e = cache_alloc_locked(domain);\n        if (!e) {\n            LeaveCriticalSection(&g_cache_lock);\n            return FALSE;" in cache_source,
        "stampede protection must not claim success when cache allocation fails")

require('"config/dns_mux/windivert_dns_mux_persist_time.h"' in cache_source,
        "DNS cache must use portable reboot-safe persistence time helpers")
require("DNSMUX_CACHE_PERSIST_VERSION 0x00030000u" in cache_source and
        "DNSMUX_CACHE_PERSIST_VERSION_V2 0x00020000u" in cache_source and
        "DNSMUX_CACHE_PERSIST_VERSION_V1 0x00010000u" in cache_source,
        "DNS cache persistence must version payload CRC and retain v1/v2 migration")
require("DnsMuxPersistCrc32Update" in cache_source and
        "DnsMuxPersistCrc32Finalize" in cache_source and
        "DnsMuxPersistCrc32(" in cache_source,
        "DNS cache persistence must checksum serialized entry payloads")
require("(UINT64)fsize > max_file_size" in cache_source,
        "DNS cache loader must reject oversized files before allocation")
require("DnsMuxPersistCaptureRemaining" in cache_source and
        "DnsMuxPersistRestoreRemaining" in cache_source,
        "DNS cache persistence must save and rebase remaining monotonic lifetimes")
require("DnsMuxCacheLoadFromDisk(path);" in cache_source,
        "persistent DNS cache must be loaded automatically during cache initialization")
require("DnsMuxCacheValidatePersist(data, (UINT32)fsize)" in cache_source,
        "versioned DNS cache files must use the persistence validator when enabled")

core_init = core_source[core_source.index("BOOL DnsMuxCoreInit("):core_source.index("VOID DnsMuxCoreShutdown(")]
for failure_text in [
    "cannot find dll dir",
    "WSAStartup failed",
]:
    failure_at = core_init.index(failure_text)
    cleanup_at = core_init.find("DeleteCriticalSection(&g_core_lock);", failure_at)
    reset_at = core_init.find("InterlockedExchange(&g_core_init, 0);", failure_at)
    require(cleanup_at >= 0 and reset_at > cleanup_at,
            f"core init failure '{failure_text}' must release the initialized critical section before resetting state")


PACKET_TEST = (ROOT / "tests/dns_cache_bridge_packet_test.c").read_text(encoding="utf-8")
require("put32(response + 12, 0x09090909u);" in PACKET_TEST,
        "packet test must reject a forged upstream DNS server address")
require("put16(response + 20, 5353);" in PACKET_TEST,
        "packet test must reject an upstream source port other than 53")
require("WaitForMultipleObjects" in PACKET_TEST and
        "DNS_RACE_THREADS 16" in PACKET_TEST and
        "InterlockedIncrement(&g_insert_calls)" in PACKET_TEST,
        "packet test must exercise concurrent pending coalescing and one-shot response consumption")
require("malformed DNS answer does not consume pending transaction" in PACKET_TEST,
        "packet test must preserve pending state when an answer RR is malformed")

print("PASS: DNS Mux multi-question offsets, upstream endpoint validation, response matching, and negative-answer handling")


# Uploaded DNS cache bridge integration guards.
BRIDGE = (ROOT / "windivert_dns_cache.c").read_text(encoding="utf-8")
RELAY = (ROOT / "windivert_relay_core.c").read_text(encoding="utf-8")
PROJECT = ET.parse(ROOT / "windivert.vcxproj").getroot()
for include in (
    '#include "config/dns_mux/windivert_dns_mux_core.h"',
    '#include "config/dns_mux/windivert_dns_mux_cache.h"',
    '#include "config/dns_mux/windivert_dns_mux_parse.h"',
    '#include "config/windivert_control_center.h"',
):
    require(include in BRIDGE, f"DNS bridge must use checked-in include: {include}")

reply_start = BRIDGE.index("static BOOL dns_build_reply(")
reply_end = BRIDGE.index("static BOOL dns_build_nxdomain(", reply_start)
reply_body = BRIDGE[reply_start:reply_end]
require("CopyMemory(out_pkt + 12, out_pkt + 16" in reply_body and
        "CopyMemory(out_pkt + 16, address" in reply_body,
        "synthesized IPv4 reply must reverse source/destination addresses")

lookup_start = BRIDGE.index("BOOL WinDivertDnsLookupAndBuildReply(")
lookup_end = BRIDGE.index("void WinDivertDnsInsertResponse(", lookup_start)
lookup_body = BRIDGE[lookup_start:lookup_end]
require("query_pkt[9] != IPPROTO_UDP" in lookup_body and
        "(fragment & 0x3FFF) != 0" in lookup_body and
        "udp_len != ip_total_len - ihl" in lookup_body,
        "DNS cache lookup must reject malformed, fragmented, or non-UDP packets")
require("qclass != 1" in lookup_body and "if (ip_count == 0) {" in lookup_body,
        "only positive IN/A cache entries may be synthesized")

learn_start = BRIDGE.index("void WinDivertDnsInsertResponse(")
learn_end = BRIDGE.index("BOOL WinDivertDnsGetStats(", learn_start)
learn_body = BRIDGE[learn_start:learn_end]
require("resp_pkt[9] != IPPROTO_UDP" in learn_body and
        "src_port != 53" in learn_body and
        "DnsMuxParseValidateCompression" in learn_body,
        "cache learning must validate IPv4/UDP framing and DNS compression")

flow_hit = RELAY.index("InterlockedIncrement64(&g_rly.InTableHitCount);")
learn_call = RELAY.index("WinDivertDnsInsertResponse(pkt, rlen);")
require(learn_call > flow_hit,
        "DNS response learning must follow reverse-NAT flow-table validation")

require(any(item.attrib.get("Include", "").replace("\\\\", "/") ==
            "../include/windivert_dns_cache.h"
            for item in PROJECT.iter()
            if item.tag.rsplit("}", 1)[-1] == "ClInclude"),
        "Visual Studio project must include DNS bridge header from repository root")


# DNS bridge cache-hit control flow and pending transaction correlation.
bridge_lookup = BRIDGE[lookup_start:lookup_end]
require("if (!DnsMuxCacheLookup(domain, ips, &ip_count, &ttl))" in bridge_lookup,
        "a true DNS cache miss must be the only branch that returns immediately")
require("if (ip_count == 0) {" in bridge_lookup and
        "negative cache hit" in bridge_lookup,
        "negative cache entries must fail open instead of becoming empty NOERROR replies")
require(bridge_lookup.index("if (!DnsMuxCacheLookup") <
        bridge_lookup.index("if (ip_count == 0)") <
        bridge_lookup.index("dns_build_reply("),
        "positive cache hits must reach reply construction after miss/negative checks")

pending_start = BRIDGE.index("BOOL WinDivertDnsTrackQuery(")
pending_end = BRIDGE.index("/* ═", pending_start)
pending_body = BRIDGE[pending_start:pending_end]
require("#define DNS_PENDING_TIMEOUT_MS     10000" in BRIDGE,
        "pending DNS transactions must have a bounded 10-second lifetime")
for token in (
    "DNS_PENDING_CAPACITY", "DNS_PENDING_TIMEOUT_MS",
    "memcmp(entry->Query, pending.Query, pending.QueryLength) == 0",
    "pending.ServerIp = dns_be32(query_pkt + 16)",
    "pending.ClientIp = translated_client_ip",
    "pending.ClientPort = (UINT16)client_port",
    "pending.QueryLength = (UINT16)question_end",
    "qtype != 1 || qclass != 1",
):
    require(token in pending_body, f"pending query tracking must enforce/store {token}")

match_start = BRIDGE.index("static BOOL dns_pending_match_response(")
match_end = BRIDGE.index("/* ═", match_start)
match_body = BRIDGE[match_start:match_end]
for token in (
    "entry->ServerIp != server_ip",
    "entry->ClientIp != client_ip",
    "entry->ClientPort != response_client_port",
    "query_id != response_id",
    "query_type != response_type",
    "query_class != response_class",
    "dns_domain_equal(query_domain, response_domain)",
    "entry->Valid = FALSE",
):
    require(token in match_body, f"DNS response correlation must check {token}")
require("ExpiresAtMs <= now" in match_body,
        "expired pending DNS transactions must never authorize cache learning")

require("dns_pending_match_response(resp_pkt, ihl, dns_off, dns_len)" in learn_body,
        "DNS cache learning must require a matching pending transaction")
require(learn_body.index("DnsMuxParseResponse") <
        learn_body.index("dns_pending_match_response"),
        "malformed DNS answers must be parsed before consuming one-shot pending state")

require("WinDivertDnsTrackQuery(pkt, len, g_rly.Cfg.RealIP)" in RELAY,
        "Relay must register the original DNS query with its post-NAT client address")
track_call = RELAY.index("WinDivertDnsTrackQuery(pkt, len, g_rly.Cfg.RealIP)")
nat_rewrite = RELAY.index("rly_rewrite_src(pkt, &p, g_rly.Cfg.RealIP)", track_call)
require(track_call < nat_rewrite,
        "pending DNS query must be registered on the upstream path before source NAT rewrite")
require("InitializeCriticalSection(&g_dns_pending_lock)" in BRIDGE and
        "DeleteCriticalSection(&g_dns_pending_lock)" in BRIDGE,
        "pending-query synchronization must follow bridge init/shutdown lifecycle")
require("BOOL WinDivertDnsTrackQuery(" in (ROOT / "windivert_dns_cache.h").read_text(encoding="utf-8"),
        "pending-query tracking API must be declared for Relay")
