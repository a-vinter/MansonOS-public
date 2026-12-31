# Native userspace substrate

This document describes the current MansonOS native userspace/process ABI. It is
intentionally native, bounded and not POSIX-compatible. The ABI is still evolving;
current architecture context after the Doom bring-up is recorded in
[`architecture-status-2026-09-09.md`](architecture-status-2026-09-09.md).

The original userspace milestone has grown into a real application substrate:
private address spaces, guarded user and kernel stacks, process lifetime/reaping,
per-process file tables, spawn/wait, CPL3 fault isolation, targeted TLB shootdowns,
persistent FAT32-backed VFS access, monotonic time, bounded anonymous VM, native
semantic input and process-owned display scanout are all present on current `master`.
The native syscall namespace currently contains 25 calls (`0..24`).

## Process and thread boundary

`struct process` owns one `vmm_space`, executable/user mappings, a bounded file table,
PID/name, entry point, user stack, termination status/reason, captured fault metadata,
thread count and process state. `struct thread` remains the scheduler execution object
and optionally references a process. Kernel threads have no process and use the
adopted kernel address space.

Current process states are:

```text
PROCESS_LOADING
PROCESS_RUNNABLE
PROCESS_EXITED
PROCESS_FAULTED
```

Termination records distinguish normal exit from CPL3 fault termination. Fault
metadata records the exception vector, error code, RIP and an address when the
exception supplies one.

The scheduler keeps one owner runqueue per CPU. Process creation/ELF loading are
control paths. During a user-thread switch the scheduler updates the address space,
TSS.RSP0 and the per-CPU syscall kernel-stack pointer. Kernel code remains
deliberately non-preemptible; CPL3 work is preemptible.

A terminating userspace thread is not freed on its own stack. The scheduler switches
away first, publishes the process termination state and performs deferred reaping
from a safe execution context. Process lifetime tracks the remaining thread count so
fault/exit cleanup does not race a still-running thread.

The thread record reserves FPU state pointer/size fields, but x87/SSE/AVX ownership
is still deliberately unavailable. Kernel and userspace builds avoid SIMD until a
real XSAVE/XRSTOR ownership protocol exists.

## Address spaces and TLB ownership

A user `vmm_space` receives a private PML4. Lower-half user mappings are process
private. Higher-half kernel/HHDM mappings are shared supervisor-only so syscall and
interrupt entry do not require a second kernel page table.

Every userspace mapping establishes U/S permissions through all required page-table
levels. ELF permissions are tightened after load and enforce NX plus W^X.

Each address space tracks the CPUs currently executing it. Targeted TLB invalidation
can shoot down only CPUs that currently own translations for the affected address
space rather than relying on a global flush protocol.

PCID is not yet part of the userspace contract; normal CR3 switching still provides
the baseline translation flush behavior where required.

Process executable/data mappings are tracked separately from page-table ownership so
failed loads and terminated processes can reclaim both. User stacks are guarded;
kernel stacks use guarded/recycled virtual stack slots as well.

The native VM API also exposes bounded anonymous userspace allocation through
`vm_alloc`/`vm_release`. This is a deliberately small runtime primitive, not a POSIX
`mmap` compatibility surface: there is no file mapping, shared-memory contract,
demand paging or COW policy yet.

## Privilege transition

Every CPU has its own GDT and 64-bit TSS:

| Selector | Segment |
|---:|---|
| `0x08` | ring-0 64-bit code |
| `0x10` | ring-0 data |
| `0x1b` | ring-3 data |
| `0x23` | ring-3 64-bit code |
| `0x28` | per-CPU TSS |

The scheduler publishes the selected user thread's kernel-stack top to TSS.RSP0 and
the per-CPU syscall stack pointer. Interrupt stubs conditionally `SWAPGS` from CPL3.
The initial user entry uses `IRETQ`; native syscalls use `SYSCALL/SYSRET`.

Per-CPU TSS state also provides IST stacks for double fault, NMI and machine check
handling, so those exceptions do not depend on the currently active ordinary kernel
stack.

## Native syscall ABI

The ABI uses the efficient x86-64 syscall register convention without adopting the
Linux/POSIX syscall namespace:

| Purpose | Register |
|---|---|
| number / return value | `RAX` |
| arguments 0..5 | `RDI`, `RSI`, `RDX`, `R10`, `R8`, `R9` |
| hardware-clobbered | `RCX`, `R11` |

The authoritative numeric assignments live in `include/manson/syscall_abi.h`.
Current calls are:

| Number | Native name | Current contract |
|---:|---|---|
| 0 | `debug_write` | copy a bounded userspace diagnostic string into kernel logging |
| 1 | `exit` | terminate the current userspace execution context with signed status |
| 2 | `yield` | voluntarily yield the current CPU |
| 3 | `open` | resolve a VFS path into a per-process descriptor; flags are currently zero |
| 4 | `read` | read fd 0 from console or advance a process file descriptor |
| 5 | `close` | close a process file descriptor |
| 6 | `spawn` | load/spawn an ELF child; flags are currently zero |
| 7 | `waitpid` | wait for one child and optionally copy its signed status to userspace |
| 8 | `write` | write fd 1/2 to console or write a writable process file descriptor |
| 9 | `console_release` | PID 1 releases userspace ownership of the interactive console |
| 10 | `readdir` | enumerate VFS paths by stable index into a caller buffer |
| 11 | `sleep_ns` | block the current thread for a nanosecond duration |
| 12 | `input_acquire` | exclusively acquire native semantic input for the current process |
| 13 | `input_read` | blocking bounded batch read of semantic input events |
| 14 | `input_release` | release native input ownership |
| 15 | `time_monotonic_ns` | return the monotonic nanosecond clock |
| 16 | `file_size` | query the current size of an open process file descriptor |
| 17 | `file_read_at` | positional read without mutating the descriptor offset |
| 18 | `vm_alloc` | allocate bounded anonymous userspace pages |
| 19 | `vm_release` | release a previously owned anonymous userspace range |
| 20 | `display_acquire` | exclusively acquire the userspace display endpoint |
| 21 | `display_info` | return logical display geometry/format |
| 22 | `display_present` | present one XRGB8888 frame through the owned display endpoint |
| 23 | `display_release` | release display ownership |
| 24 | `input_poll` | nonblocking bounded batch read of semantic input events |

`waitpid` reports a normal exit status directly. Fault termination is represented as
`-256-vector`, preserving a deterministic userspace-visible distinction without
introducing POSIX signals.

Current path strings are bounded to 128 bytes including the terminator. File tables
are bounded per process. Console/file transfer calls and input batches reject
oversized single requests rather than allocating unbounded temporary buffers. The
native input syscall batch limit is currently 8 events.

The syscall entry path switches GS and stack before calling C. FMASK clears IF, TF,
DF, NT and AC. User copies translate/validate through the owning process address
space instead of directly dereferencing untrusted user pointers. Invalid pointers
return `-EFAULT` where the call can recover; invalid return state or a real CPL3
exception terminates the offending process rather than the kernel.

High-frequency interfaces are expected to remain explicit and native. Shared
submission/completion mappings and doorbell-style calls may be appropriate for
future workloads; the project does not intend to turn every device operation into a
POSIX-like descriptor syscall stream.

## VFS and process file model

The VFS now combines a deterministic read-only `newc` initramfs with a disk-backed
FAT32 mount at `/disk`. `open` resolves either namespace to a VFS object and allocates
a per-process descriptor with its own offset. `read` advances that descriptor;
`file_read_at` performs positional access without changing it; `file_size` exposes
the current object size. Writable FAT32 descriptors can also be used through the
native `write` path.

The persistent storage path is layered:

```text
VirtIO/AHCI
  -> generic async block device
  -> block publication
  -> volume publication
  -> GPT partition
  -> FAT32
  -> VFS /disk
  -> per-process descriptor
  -> native read/write/file_size/file_read_at
```

The filesystem layer does not know whether the backing device is VirtIO or AHCI, and
the userspace ABI does not expose either driver.

Representative userspace programs now include:

```text
/init
/bin/sh
/bin/hello
/bin/fault_probe
/bin/input_probe
/bin/input_exit_probe
/bin/display_probe
/bin/doom_runtime_probe
/bin/doom
```

`/init` is PID 1 and owns the initial console handoff. The shell exercises native
spawn/wait/file and console paths rather than a POSIX libc layer. The probe programs
act as focused ABI witnesses; `/bin/doom` composes the file, VM, timing, input and
display contracts in one real application.

## Native input ABI

Native input is semantic and transport-neutral at the userspace boundary. The ABI
record is `struct manson_input_event`; current event classes are:

```text
INPUT_EVENT_KEY
INPUT_EVENT_POINTER_MOTION
INPUT_EVENT_POINTER_BUTTON
```

Keyboard codes use transport-neutral HID-style usage values. Switch state reports
released, pressed or repeat. Modifier bits are carried separately. Pointer motion is
relative; pointer button codes currently cover left, right and middle buttons.

The kernel input path owns a bounded semantic queue. A process explicitly acquires
native input before reading or polling it. Blocking `input_read` and nonblocking
`input_poll` share the same semantic event format. Ownership is tied to process
lifetime: when the owner exits, native ownership is withdrawn and legacy input
routing is restored instead of leaving the console permanently detached.

Current physical producers include normalized PS/2 keyboard input and a PS/2 mouse
path that decodes 3-byte relative-motion/button packets. Device transport details are
not exposed in the native ABI.

## Native display ABI

The current display API is a deliberately narrow exclusive-scanout contract, not a
window system or GPU API.

A process performs:

```text
display_acquire
  -> display_info
  -> display_present ...
  -> display_release
```

The logical application surface is currently fixed at 320x200 XRGB8888. Presentation
is mediated by the kernel framebuffer backend. When the physical framebuffer is
larger, the scanout path selects an integer scale and centers the logical surface.
The application therefore does not own raw console/framebuffer lifetime directly.

Only one process owns the display endpoint at a time. There is no compositor,
windowing protocol, GPU command interface, page-flip queue or stable graphics ABI yet.

## Runtime primitives and Doom integration

The initial Doom bring-up required a minimal native runtime rather than a POSIX
compatibility layer. The important substrate now includes:

- monotonic nanosecond time;
- file size and positional reads;
- bounded anonymous VM allocation/release;
- process-owned display scanout;
- process-owned semantic keyboard/mouse input;
- bounded nonblocking input polling for event-loop/game workloads.

The accepted application path is:

```text
shell
  -> /bin/doom
  -> ELF/process address space
  -> /disk/DOOM1.WAD
  -> FAT32/VFS random-access reads
  -> anonymous runtime memory
  -> monotonic clock
  -> semantic keyboard/mouse events
  -> process-owned display
  -> scaled framebuffer scanout
```

The Doom engine is pinned as third-party source while its MansonOS platform/runtime
layer uses the native ABI above. Runtime acceptance uses the real WAD and measures
uncapped render FPS. Performance fixes discovered during bring-up belong in reusable
substrate layers: for example, FAT32 positional traversal was amortized in the
filesystem rather than hidden behind a Doom-only WAD cache.

## ELF64 policy

Userspace images are static little-endian x86-64 `ET_EXEC` binaries. The loader
validates ELF/program-header bounds, loads `PT_LOAD` segments, rejects invalid user
ranges/alignment, zero-fills newly allocated pages before copying file bytes and then
tightens permissions to the final W^X/NX policy.

The entry point must resolve to executable user memory. The user stack is mapped
below an unmapped guard page. Failed loads reclaim mappings and page-table ownership
rather than publishing a partial process.

The validation suite covers BSS zero-fill, bad-pointer rejection, unknown syscall
handling, spawn/wait behavior, userspace preemption, process-fault isolation, safe
reaping, guarded stack behavior, address-space/TLB lifetime, file persistence,
native input ownership/restoration, display ownership and Doom runtime acceptance.

## Fault isolation

CPL3 exceptions do not enter the kernel diagnostic panic path by default. The
exception path records fault metadata on the owning process, terminates that process
and leaves the kernel and unrelated processes alive. The dedicated `fault_probe`
program is used as a deterministic runtime witness for this contract.

Kernel-mode faults remain kernel faults. MansonOS does not currently expose POSIX
signals, user exception handlers or a debugger return ABI.

## Deliberate next boundaries

The current userspace substrate is sufficient for a native shell and a real game
engine, but it is not yet a general application platform. Major boundaries still
include:

- no stable third-party userspace SDK/libc-equivalent contract;
- no dynamic linker/shared libraries;
- no COW, demand paging, general `mmap`, shared-memory ABI or PCID policy;
- no socket/networking API;
- no compositor/window server or general GPU API;
- no audio API;
- no XSAVE/XRSTOR state ownership;
- no POSIX signals, process groups, permissions/users or POSIX compatibility layer;
- FAT32 metadata support is still narrow: no general create/unlink/mkdir/rmdir/
  truncate/free-chain/LFN surface and no journaling/general power-loss atomicity.

Future native application work should extend explicit ownership, lifetime and
performance contracts instead of importing Linux/POSIX semantics as shortcuts.
