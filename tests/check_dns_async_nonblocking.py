from pathlib import Path

root = Path(__file__).resolve().parents[1]
relay = (root / "windivert_relay_core.c").read_text(encoding="utf-8")
queue_header = (root / "windivert_relay_dns_async.h").read_text(encoding="utf-8")

hook_start = relay.index("/* DNS-Mux cache miss: enqueue a bounded cache-warm task")
hook_end = relay.index("dns_mux_done:", hook_start)
hook = relay[hook_start:hook_end]
assert "rly_dns_async_enqueue(qdomain)" in hook
assert "DnsMuxResolveDomain" not in hook
assert "DnsMuxCacheTryLock" not in hook
assert "WinDivertSend" not in hook
assert "WDMT_HOOK_DROP" not in hook

worker_start = relay.index("static DWORD WINAPI rly_thread_dns_resolver(LPVOID context)\n{")
worker_end = relay.index("static BOOL rly_dns_async_start(VOID)", worker_start)
worker = relay[worker_start:worker_end]
assert "DnsMuxCacheTryLock(query.Domain)" in worker
assert "DnsMuxCacheLookup(query.Domain" in worker
assert worker.index("DnsMuxCacheTryLock(query.Domain)") < worker.index("DnsMuxCacheLookup(query.Domain") < worker.index("DnsMuxResolveDomain(")
assert "DnsMuxCacheInsert(" in worker
assert "DnsMuxCacheUnlock(query.Domain)" in worker
assert "RlyDnsAsyncQueueComplete" in worker

mux_init_at = relay.index("DnsMuxCoreInit(mux_path")
start_at = relay.index("if (!rly_dns_async_start())")
mt_init_at = relay.index("if (!WinDivertMtInit())")
assert mux_init_at < start_at < mt_init_at

stop_at = relay.index("rly_dns_async_stop();")
shutdown_at = relay.index("DnsMuxCoreShutdown();", stop_at)
assert stop_at < shutdown_at

assert "RLY_DNS_ASYNC_QUEUE_CAPACITY       128u" in queue_header
assert "RLY_DNS_ASYNC_QUEUE_MAX_AGE_MS     5000u" in queue_header
assert "RLY_DNS_ASYNC_REJECTED" in queue_header
assert "ActiveDomain" in queue_header
assert "ShutdownDropped" in queue_header
query_decl = queue_header[queue_header.index("typedef struct _RLY_DNS_ASYNC_QUERY"):queue_header.index("} RLY_DNS_ASYNC_QUERY;")]
assert "WINDIVERT_ADDRESS" not in query_decl and "HANDLE" not in query_decl and "PktData" not in query_decl
print("DNS async Relay integration guard: PASS")
