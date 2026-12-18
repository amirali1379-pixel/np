#!/usr/bin/env python3
"""Guard the Relay NP dequeue worker's event-driven idle and shutdown wakeup."""
from pathlib import Path
s = Path("windivert_relay_core.c").read_text(encoding="utf-8")
worker = s.split("static DWORD WINAPI rly_thread_np_dequeue", 1)[1].split("static const char *rly_diag_source", 1)[0]
assert "WaitForSingleObject(g_rly.NpDequeueEvent, INFINITE)" in worker
assert "Sleep(1)" not in worker.split("if (n == 0)", 1)[1].split("idle_after_stop = 0", 1)[0] or "event-creation failure fallback" in worker
assert "CreateEventW(NULL, FALSE, FALSE, NULL)" in s
assert "SetEvent(g_rly.NpDequeueEvent)" in s
assert "if (g_rly.NpDequeueEvent) SetEvent(g_rly.NpDequeueEvent);" in s
assert "CloseHandle(g_rly.NpDequeueEvent)" in s
assert "idle_after_stop >= 50" in worker
print("PASS: dequeue worker blocks on enqueue event while idle and wakes/drains on shutdown.")
