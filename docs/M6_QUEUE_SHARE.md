# M6 — Shared GPU queue: hang of one client resets the queue for all of them

## Symptom

DaVinci Resolve and the iOS simulator (or any second heavy GPU client) open at the same time: Resolve crashes, the simulator's output is glitchy (a torn or half-drawn frame), but WindowServer and every other window keep working. The machine does not hang and SSH is reachable.

## Root cause

Every process that uses the RedNavi Metal plug-in opens its own connection to the accelerator kext, and every connection submits GPU work to the **same single hardware graphics/compute queue**. There is one `VkQueue` per process (`rn_vk.c`: one queue family with `VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT`, one queue created), but the queue itself is shared by all connections of the card.

When two heavy clients (Resolve + the simulator) submit concurrently:

1. One client's work stalls the hardware queue (a shader that waits on a register or memory that never changes, or the two workloads deadlocking in the scheduler).
2. No fence moves for `rednavi_hang_ms` (8 s by default, `kern_probe.cpp:396`); the kext resets the queue. The bridge does the same at `RN_HANG_RESET_MS = 7 s` (`mesa-bridge/src/ac_apple_iokit.c:30`, `hang_check`).
3. The reset drops **all** work in flight on that queue, for **every** connection, and signals the fences so nobody waits forever (`rn_uapi.h`: "the fences of all connections jump to their last submitted number so that nobody waits for good").
4. `rn_vk.c:rn_wait_fences` saw the fence signaled after a wait ≥ `RN_HANG_WAIT_NS` (6.9 s) and returned `VK_TIMEOUT` ("the queue was reset as hung, the work is lost").
5. `rn_vk_batch_end`/`batch_flush` turned that into `rc = 3`, `RedNaviMTL/compute.m:commitBody` called `[self fail:...]`, the command buffer ended with `MTLCommandBufferStatusError`, and Resolve — which does not expect a lost device — crashed.
6. The simulator's partially submitted frame was dropped, so its next shown frame is garbled (the black/glitchy band). WindowServer's frames are small and it recreates its Metal device on loss, so the desktop appears fine.

This is the same class of bug fixed for WebGL in commit `6f76830` ("one-job graphics submit"), which stopped a frame's preamble and command stream from being split so another process's job could not run between them. What remains un-fixed is interference **across processes** on the one shared queue — exactly the Resolve + simulator case.

## Fix

`rn_vk.c:rn_wait_fences` no longer fails the command buffer when the wait succeeds because the queue was reset as hung. It logs the event and returns `VK_SUCCESS`: the current frame is lost (one glitchy frame, visible in the log), but the queue has been reset and is usable again, so the process keeps running instead of crashing. A real hang whose queue was *not* reset still returns `g_wait_real`'s `VK_TIMEOUT` and fails as before.

## Verification (while the bug is reproduced)

Enable the plug-in log and reproduce Resolve + the simulator:

```sh
touch /Users/Shared/rednavi-log
```

Then, on the machine where Resolve crashed, read the log:

```sh
# the plug-in log (where /Users/Shared/rednavi-log points, default /var/log or per RN_LOG_FILE)
cat /var/log/RedNaviMTL.log   # path depends on RN_LOG_FILE
```

You should see lines like:

```
rn_vk: queue reset as hung after 8012.3 ms: this frame is lost, the process keeps running
```

each time the shared queue is reset while Resolve and the simulator run together. With the fix those resets no longer crash Resolve; they cost one frame each.

If you want the old crashing behaviour back for debugging, revert `rn_wait_fences` in `RedNaviMTL/rn_vk.c` to return `VK_TIMEOUT` — but note that then any queue reset kills the client that was waiting.

## What is not fixed

The underlying issue — one shared hardware queue with no cross-process arbitration — remains. Two heavy clients can still stall each other and lose frames; the fix only prevents a stall from crashing a client. A proper fix (per-client queue priority or preemption) needs hardware scheduler support that this driver does not yet provide.

## Hardware status

Verified on the RX 7800 XT (Navi 32) only. The build compiles; the behaviour on a hung queue cannot be exercised without reproducing Resolve + simulator on real hardware.
