#!/usr/bin/env python3
"""Guard Relay metadata release when CAKE drops an already-owned packet."""
from pathlib import Path
cake = Path("np-c/windivert_np_cake.c").read_text(encoding="utf-8")
core = Path("np-c/windivert_np_core.c").read_text(encoding="utf-8")
core_h = Path("np-c/windivert_np_core.h").read_text(encoding="utf-8")
api = Path("dll/np/windivert_np.c").read_text(encoding="utf-8")
api_h = Path("np-c/windivert_np.h").read_text(encoding="utf-8")
relay = Path("windivert_relay_core.c").read_text(encoding="utf-8")
drop = cake.split("if (should_drop)", 1)[1].split("/* Compute pacing delay */", 1)[0]
assert "*out_context_id = node->ContextId" in drop
assert "return 2;" in drop
assert "rc == 2 && context_id != 0" in core
assert "out[n].Dropped = TRUE" in core
assert "Dropped" in core_h and "Dropped" in api_h
assert "out[total].Dropped = tmp[i].Dropped" in api
assert "static VOID rly_np_track_release" in relay
worker = relay.split("static DWORD WINAPI rly_thread_np_dequeue", 1)[1].split("static const char *rly_diag_source", 1)[0]
assert "if (q->Dropped)" in worker and "rly_np_track_release(q->ContextId)" in worker
assert "t->State == 2 && t->Token == context_id" in relay
assert "InterlockedIncrement64(&g_rly.OutDropped)" in relay
assert "InterlockedIncrement64(&g_rly.InDropped)" in relay
print("PASS: COBALT drops return the context cookie and Relay releases the owned metadata slot.")
