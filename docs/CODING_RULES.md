<!-- SPDX-License-Identifier: GPL-3.0-only -->
<!-- Copyright (c) 2026 szaaamerik and RedNavi contributors -->

# Coding rules

Invariants for the kexts, each with the bug it prevents. They are not a recipe: work out how the code at hand keeps them, and when one makes the code worse, say so and change the rule. Older code breaks some of them; do not add to that, and do not take it as a precedent.

The types named here are in `compat/include/rn/core.h`, and a register wait that keeps the rules is in `compat/include/rn/wait.h`. The driver does not use them yet: new code does, old code when it is changed anyway.

## Hardware

- **A register is only touched when its block is known to have power and a clock.** Unknown means no.
  Why: one read of a gated block hangs the machine, and nothing is left to debug.
- **Registers and VRAM go through one accessor that checks the range.**
  Why: an offset past the BAR is a panic in one accessor and a valid indirect access in another.
- **Every barrier or read-back says what it orders.** Uncached registers keep their order on x86; write-combined memory needs a real fence before the GPU is told; only a read from the same device proves a write arrived.
  Why: `OSSynchronizeIO()` is empty here and the compat `wmb()` emits no instruction, so a barrier can look right and do nothing.
- **`0xffffffff` is a missing device until proven otherwise, and 0 from an ID register is a block without power.**
  Why: "the value changed" and "the bit is set" are both true of a card that fell off the bus.
- **Every wait ends at a point in time, and the operation around it has a bound too.**
  Why: a thousand `IOSleep(1)` is not a second, and eight bounded waits in a row are a stuck desktop.
- **A delay is not proof that something is ready.** Wait for the state itself, and set "ready" only after the work is finished.
  Why: 1 ms was enough on most boots, and on the others the bring-up used a display pipe that did not exist yet.
- **A timeout changes what happens next.** The block is in an unknown state until its owner has recovered it.
  Why: the next command lands on top of the one the firmware has not finished.
- **Nobody spins for longer than a sleep would cost, least of all with a lock held.**
  Why: one stuck ring takes a CPU and every thread behind the lock with it.
- **A mailbox or an index/data pair has one owner and one lock.**
  Why: two threads interleave, and a value goes to the wrong address.
- **The GPU has stopped using memory before the memory is freed.**
  Why: DMA into a page that belongs to somebody else shows up as a panic in unrelated code.
- **A register value says where it came from and whether it ran on hardware.**
  Why: a guess looks exactly like a fact a month later.
- **An offset, a field width or a constant belongs to one version of one block.** Other cards get their own, or a refusal.
  Why: the memory hub registers moved between GC 11.0.0 and 11.0.3, and a wrong offset reads as a plausible 0.
- **Unknown is a value of its own, never 0, a wildcard or the usual card. Nothing is written to a card before it is identified.**
  Why: a register base nobody had filled in was 0 and sent every access to the wrong register, and a memory size of 0 matched the first board in the table.
- **A size handed to hardware or a framework is the one the other side works with, not the size of our buffer.**
  Why: the video firmware read the padding as packets and hung, and the MES wrote past a log area that was too small.

## State and lifetime

- **What can be derived is not stored.** A copy that has to exist, such as of a register that cannot be read back, has one owner and one place where it is thrown away.
  Why: the copy nobody invalidated is the one that gets used after a mode set or a reset.
- **One state machine is one enum.**
  Why: four bools have sixteen states, and the code handles five.
- **Shared state lives inside its lock (`Locked<T>`), hardware included.** State that cannot move in is annotated with the lock that guards it; what is read without the lock is atomic.
  Why: a comment that says "lock held" does not stop the caller that does not hold it.
- **No reference to locked state outlives the guard.**
  Why: the lock is released and the pointer still works, most of the time.
- **Locks nest in one written order: `modeLock` before `smuLock`. A lock that joins the nesting joins this line.**
  Why: two threads that take two locks in opposite orders stop for good.
- **A wait does not hold a lock that the awaited work needs. After a lock was dropped, everything read under it is looked up again.**
  Why: the submit that would end the wait is behind the same lock; and once it is not, the object can be destroyed during the wait.
- **`volatile` is not synchronisation.**
  Why: it orders nothing between two CPUs and makes no increment atomic.
- **Resources belong to an owner (`Ref`, `Buffer`), actions are undone by a guard (`Defer`).**
  Why: the early return somebody adds later skips the cleanup at the end.
- **Teardown runs backwards: callbacks stop and drain first, what they use goes last.** Owners do not know about timers or the GPU; `stop()` does.
  Why: a timer fires into a freed lock.
- **A number or an address that can be given out again does not identify anything on its own.** Its key includes a generation, or the entry dies with the object.
  Why: macOS reused the ID of a freed IOSurface, and one screen showed the other one's frame.
- **Memory that changes hands is empty, and its last owner can no longer reach it.** That covers CPU mappings as well as the GPU's.
  Why: otherwise one program reads or overwrites what belongs to another.
- **No mutable `static` inside a function.**
  Why: it saves stack by sharing the buffer between every caller at once.

## Data from outside

- **Where a number comes from decides what a bad one does.** Our own index panics (`Span[]`); one from user space, firmware, a monitor or a register, or computed from one, returns an error (`at()`, `slice()`). Debug and Release behave the same.
  Why: a silent overrun corrupts the kernel, and a panic on a bad EDID lets a monitor stop the boot.
- **Memory user space can write is read once, into a copy.**
  Why: the value that was checked is not the value that is used.
- **What we implement for Apple's frameworks has its contract written next to it: what may be null, what each return value means, what is set on every path.** What is only observed is marked as observed.
  Why: a stub that returned 0 meant "failed" to the family and panicked, and an error pointer left unset crashed WindowServer.
- **`Span` is for ordinary memory.** Device memory needs an accessor that says width and order.
  Why: plain loads and stores may be merged, split or reordered, and the hardware notices.
- **A layout shared with hardware, firmware or user space has a `static_assert` on its size and offsets.**
  Why: a padding byte moves every field behind it, and the firmware just stops answering.

## Functions and memory

- **What can fail returns `Result<T>`, and the caller handles it.** Other error styles are translated once, at the edge; signatures fixed by I/O Kit or by C stay as they are.
  Why: `bool` loses the reason, and an ignored one loses the failure.
- **What must exist is a `T &`; a pointer means "or nothing".** The check happens once, where the pointer enters.
  Why: `*find(x)` makes a reference out of null, and it crashes somewhere else.
- **A stack frame stays under 1 KB in Release, and recursion has a small fixed depth.**
  Why: 16 KB hold the whole call chain, and an overflow leaves no message.
- **A full table grows or refuses, and says so. It never drops an entry.**
  Why: the VRAM allocator forgot freed ranges once its list was full, and a 1 GB buffer failed with 13 GB free.
- **Submit, flip and interrupt paths do not allocate.**
  Why: the allocator may block, and does so when memory is short and the desktop is already slow.

## Language and build

- **No C-style casts. Casts from a raw address or a `void *` stay in accessors and mapping code**, whichever cast they use; bytes become a struct with `memcpy`.
  Why: a cast silences the compiler exactly where it was about to help.
- **No exceptions, no RTTI, no floating point, no global constructors besides the `OSMetaClass` ones.**
  Why: the kernel has nothing to catch a throw, floating point there has a cost Apple advises against, and a constructor that fails at load has nobody to tell.
- **An `extern` declaration lives in a header its definition includes.**
  Why: a symbol that is only declared links fine and stops the next boot.
- **New code compiles without warnings, and an exception to that is local and says why.** The build does not enforce it yet.
  Why: the ninety-first warning is the bug, and nobody reads it.

## Licence

- **Respect the project's license.** New files are GPL-3.0-only with their author's name, existing headers stay as they are, and nothing is copied from code whose licence does not allow it. `CONTRIBUTING.md` has the details.
  Why: code we had no right to use has to come out again, along with everything built on it.

## Deliberately not rules

Two assertions per function, no allocation after start, no function pointers, a hard function length, full MISRA. They fit flight software; here they cost clarity and catch nothing. A function is too long when it cannot be reasoned about, not at line 61.
