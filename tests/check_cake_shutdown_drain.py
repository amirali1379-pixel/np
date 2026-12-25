#!/usr/bin/env python3
"""Guard the two-phase CAKE shutdown: stop enqueue, drain, then stop dequeue."""
from pathlib import Path
np = Path("dll/np/windivert_np.c").read_text(encoding="utf-8")
np_h = Path("np-c/windivert_np.h").read_text(encoding="utf-8")
relay = Path("windivert_relay_core.c").read_text(encoding="utf-8")
assert "static volatile LONG    g_np_dequeue_enabled = 0" in np
enter = np.split("static BOOL NpEnterDequeueCall", 1)[1].split("static VOID NpWaitDequeueCalls", 1)[0]
assert "g_np_dequeue_enabled" in enter and "WinDivertNpQueueConsumerEnabled" not in enter
ownership = np.split("BOOL WinDivertNpSetQueueConsumerEnabled", 1)[1].split("BOOL WinDivertNpSetDequeueEnabled", 1)[0]
assert "NpWaitCoreCalls()" in ownership and "NpWaitDequeueCalls" not in ownership
dequeue = np.split("BOOL WinDivertNpSetDequeueEnabled", 1)[1].split("BOOL WinDivertNpQueueConsumerEnabled", 1)[0]
assert "NpWaitDequeueCalls()" in dequeue
assert "WinDivertNpSetDequeueEnabled" in np_h
start = relay.split("g_rly.ThreadNpDequeue = CreateThread", 1)[1].split("WinDivertNpSetQueueConsumerEnabled(TRUE)", 1)[0]
assert "WinDivertNpSetDequeueEnabled(TRUE)" in start
stop = relay.split("VOID WinDivertRelayStop", 1)[1]
assert stop.index("WinDivertNpSetQueueConsumerEnabled(FALSE)") < stop.index("g_rly.NpDequeueStop = 1")
assert stop.index("WaitForSingleObject(g_rly.ThreadNpDequeue, INFINITE)") < stop.index("WinDivertNpSetDequeueEnabled(FALSE)")
assert "SetEvent(g_rly.NpDequeueEvent)" in stop
print("PASS: enqueue closes first; dequeue stays live through drain and closes after worker join.")
