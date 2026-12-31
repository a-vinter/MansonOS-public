# MansonOS driver readiness

Checkpoint date: **2026-09-07**
Active branch: **`feat/fat32`**
Accepted platform baseline: **`f4bb06b`** (`docs: finalize platform matrix runtime validation`)
Accepted merged block-publication baseline: **`23468b5`**
Accepted volume/GPT documentation baseline: **`405a75c`**
Pre-audit FAT32 runtime checkpoint: **`052a21c`** (`fat32: grow files across multiple clusters`)
Focused-audit FAT32 code checkpoint: **`9b5969b`** (`fat32: decouple file close from blocking I/O`)

## Summary

MansonOS has a coherent VM-first PCI/storage substrate with VirtIO block and AHCI under
one generic async block API, bounded block and volume registries, validated primary GPT,
and now a disk-backed FAT32 filesystem above published GPT volumes. FAT32 mounts through
the volume layer, not through a backend-specific driver, and is reachable from userspace
through the normal VFS/process-fd/syscall path.

The read-only FAT32 baseline passed canonical q35/KVM debug and release. The focused-audit
writable code at `9b5969b` is now also canonical debug+release q35/KVM accepted with
in-place writes, bounded tail growth, mirrored FAT allocation, one- and multi-cluster
extension, explicit FLUSH, interrupted tail-slack recovery and userspace reopen/readback.
The audit additionally fails closed after a partial mirror update, validates every mirrored
file-chain link, rejects mutation without FLUSH, and makes close/reap independent of a
blocking FAT I/O owner.

Supporting evidence includes the 16-test host suite, Python syntax validation, a real
host-linked FAT32 parser/read/write harness, focused GCC debug/release `-Werror` builds,
and final canonical Clang/LLD stack-check + q35/KVM debug/release runtime acceptance.

The driver question remains closed for the current VM-first scope. Filesystem work is now
above the driver boundary; remaining storage-driver debt is broader hardware coverage,
queueing/recovery depth and DMA capabilities beyond coherent identity mappings.

## Acceptance snapshot

The accepted driver substrate previously passed debug/release KVM integration, a
20/20 release stress run on the storage substrate, and the 1/2/4/8 vCPU release
matrix.

The completed cross-hypervisor milestone adds:

```text
QEMU debug:   TEST RESULT PASS failures=0 skipped=0; INTEGRATION PASS
QEMU release: TEST RESULT PASS failures=0 skipped=0; INTEGRATION PASS
VirtualBox:   TEST RESULT PASS failures=0 skipped=5; VIRTUALBOX INTEGRATION PASS
```

The five VirtualBox skips are exactly the allowed MSI-X/VirtIO group. Tagged AHCI,
PCI resource ownership, MSI, core, userspace, and integration evidence remain
mandatory.

Generic block / VirtIO accepted markers:

```text
TEST block.core PASS
TEST-DIAG driver.virtio_blk capacity=16384 reads=3 writes=1 flush=1 witnesses=ok readback=ok irq=1 reset=ok
TEST driver.virtio_blk PASS
TEST-DIAG block.virtio capacity=16384 sector=512 read=ok write=ok flush=ok readback=ok
TEST block.virtio PASS
```

AHCI accepted markers include:

```text
TEST driver.ahci PASS
TEST-DIAG block.ahci capacity=8192 sector=512 read=ok reads=2 write=ok writes=1 flush=ok flushes=1 readback=ok wait=ok poll=ok depth=1 bounded=ok ro=0 flush_supported=1 witnesses=ok irq=4 close=ok
TEST block.ahci PASS
```

Block-publication release q35/KVM acceptance:

```text
STACK-CHECK PASS functions=446 limit=1024
TEST block.registry PASS
TEST-DIAG block.publication live=2 virtio=1 ahci=1 handles=stable pins=drained
TEST block.publication PASS
published block devices: 2
block0:3 backend=virtio-blk capacity=16384 sector=512 rw flush=yes pci=0000:00:02.0
block1:2 backend=ahci-sata capacity=8192 sector=512 rw flush=yes pci=0000:00:06.0 target=0
TEST RESULT PASS failures=0 skipped=0
INTEGRATION PASS
```

Production AHCI additionally proves `0000:00:06.0 stage=ready result=ready` and a
clean `NO_DEVICE` for the secondary SATAPI controller after post-DMA classification
(`0000:00:1f.2 ... sig=eb140101`).

Volume/GPT canonical q35/KVM acceptance:

```text
QEMU debug:
  STACK-CHECK PASS
  TEST volume.registry PASS
  TEST gpt.parser PASS
  TEST block.publication PASS
  TEST RESULT PASS failures=0 skipped=0
  INTEGRATION PASS

QEMU release:
  STACK-CHECK PASS functions=485 limit=1024
  TEST volume.registry PASS
  TEST gpt.parser PASS
  TEST-DIAG block.publication live=2 virtio=1 ahci=1 handles=stable pins=drained volumes=4 whole=2 gpt=2
  TEST block.publication PASS
  published volumes: 4
  TEST RESULT PASS failures=0 skipped=0
  INTEGRATION PASS
```

Runtime inventory contains two whole-disk volumes and two deterministic GPT children
on the VirtIO parent. The AHCI parent has no protective MBR and cleanly remains a
whole-disk volume with zero GPT children.

Canonical QEMU runtime acceptance for substantive driver/storage milestones requires
both:

```text
TEST RESULT PASS failures=0 skipped=0
INTEGRATION PASS
```

in debug and release KVM runs. Host/static evidence remains supporting evidence only.

## FAT32 filesystem acceptance

Final focused-audit code checkpoint: `9b5969b`. Canonical q35/KVM acceptance:

```text
QEMU debug:
  STACK-CHECK PASS functions=923 limit=1024
    largest_dynamic=856:kernel/driver/ahci.c:3894:ahci_selftest
  TEST fat32.parser PASS
  TEST fat32.read PASS
  TEST-DIAG fat32.failure mirror_partial=fail-closed noflush=rejected flush_error=fail-closed holes=rejected overflow=rejected
  TEST fat32.write PASS
  TEST fat32.vfs PASS
  TEST RESULT PASS failures=0 skipped=0
  TEST userspace.fat32 PASS
  INTEGRATION PASS

QEMU release:
  STACK-CHECK PASS functions=530 limit=1024
    largest_dynamic=744:kernel/fs/fat32.c:1916:fat32_write_selftest
  TEST fat32.parser PASS
  TEST fat32.read PASS
  TEST-DIAG fat32.alloc free=10 mirrored=2 highbits=preserved full=bounded mismatch=rejected link=5->10
  TEST-DIAG fat32.recovery tail_slack=accepted reuse=10 no_realloc=ok
  TEST-DIAG fat32.failure mirror_partial=fail-closed noflush=rejected flush_error=fail-closed holes=rejected overflow=rejected
  TEST-DIAG fat32.write inplace=ok cross_cluster=ok tail_append=ok dirent_size=2049 allocation_extend=multi_cluster clusters=2 max_alloc=8 rmw=preserved flush=1 ro=rejected
  TEST fat32.write PASS
  TEST fat32.vfs PASS
  TEST RESULT PASS failures=0 skipped=0
  USERSPACE FAT32 multi-cluster allocation/reopen/readback ok
  TEST userspace.fat32 PASS
  INTEGRATION PASS
```

Filesystem lifetime remains layered: FAT mount pins a `volume_reference`; the volume pins
its parent block; teardown proceeds filesystem -> volume -> physical block. Blocking FAT32
I/O is never protected by a spinlock held by the process file table. Open-file accounting
is atomic so close/reap progress is independent of the blocking FAT I/O owner.

The write durability contract is fail-closed, not journaled: mutation requires explicit
FLUSH support before the first write, partial mirrored-FAT divergence poisons the mount,
and rollback failure leaves the mount failed rather than pretending the update completed.
No power-loss atomicity guarantee is claimed.

## Readiness matrix

| Area | Status | Current state |
|---|---|---|
| PCI discovery/config | READY | ECAM/MCFG with CF8/CFC fallback; serialized config access. |
| PCI claims | READY | Exclusive generation-tagged ownership with pinning. |
| BAR/resource model | READY | Header-aware decode and claimed sizing with full restore/readback. |
| MMIO | READY VM / PARTIAL real HW | Bounded ownership handles; wider PAT/platform quirk coverage remains. |
| Coherent DMA | READY VM / PARTIAL general | Contiguous aligned allocations and DMA masks; identity backend, no IOMMU. |
| Dynamic IRQ | READY | Alloc/register/unregister with in-flight drain. |
| MSI-X | READY current scope | Table/PBA validation, mask/program/teardown. |
| MSI | READY current scope | 32/64-bit layouts, one-message policy, mask-aware teardown. |
| Completion | READY | IRQ-safe completion and bounded timeout wait. |
| Modern virtio-pci | READY current scope | VERSION_1, split rings, reset-before-free. |
| virtio-rng | READY | Deterministic real IRQ + DMA witness. |
| virtio-blk | READY current scope | Async depth 2, batching, READ/WRITE/FLUSH, readback. |
| Generic block | READY | `add/kick/poll/wait`, normalized results, no hot allocation/copy. |
| Block registry | READY current q35/KVM | 16 fixed slots, generation handles, pinning and `LIVE -> DYING -> drain -> close -> reuse`; no I/O hot-path lookup. |
| Production publication | READY current q35/KVM | release q35/KVM publishes one virtio-blk and one AHCI SATA disk; monitor inventory confirms stable handles/capacity/sector/RW/FLUSH/topology. |
| Volume registry | READY current q35/KVM | 64 fixed slots; stable generation handles; each live volume pins its parent block lifetime; no registry lookup on open I/O path. |
| Whole-disk volume views | READY current q35/KVM | One whole-disk volume per production block backend; inherited sector/RW/FLUSH metadata; checked relative-LBA adapter. |
| Primary GPT discovery | READY current q35/KVM | 512-byte-sector v1: protective MBR, primary header/table CRC32, checked table arithmetic, usable/disk bounds, overlap and duplicate GUID rejection, all-or-nothing child publication. |
| GPT monitor inventory | READY current q35/KVM | `volumes` reports stable handles, parent block handles, exact start/length/sector, GUIDs, attributes and bounded names; host oracle validates deterministic fixture. |
| FAT32 mount/read | READY current q35/KVM | 512-byte-sector FAT32 over a published GPT volume; strict BPB/FAT geometry, bounded cluster traversal, short 8.3 lookup, subdirectories, multi-cluster read and cycle rejection. |
| FAT32 persistent write | READY current q35/KVM | In-place RMW, tail growth, mirrored FAT updates, bounded free-cluster scan, up to 8 new clusters per write, dirent-size update, explicit FLUSH and userspace reopen/readback; focused mirror/durability/lifetime fixes pass canonical debug+release KVM. |
| FAT32 recovery | READY bounded scope | Extra tail clusters left before dirent-size publication remain readable and reusable; not a journaling or general power-loss atomicity guarantee. |
| FAT32 namespace/VFS | READY current scope | `/disk` mounted separately from read-only initramfs; mount owns volume lifetime pin; ordinary userspace fds reach read/write/close through VFS. |
| AHCI controller | READY | Claim, ABAR, BOHC, reset, port discovery, reopen/close. |
| AHCI DMA/FIS | READY | CLB/FB/command table/PRDT and reset-before-free lifetime. |
| AHCI PCI BME | READY | Enabled while DMA children exist and restored to original state. |
| AHCI open rollback | READY | Early-failure ownership is initialized and unwound deterministically. |
| AHCI startup portability | READY current scope | PxSSTS/PxSIG/PxTFD readiness; replayed signature RFIS is diagnostic only; QEMU + VBox validated. |
| AHCI IDENTIFY | READY | LBA48, capabilities, and logical-sector parsing; active unclassified links may receive bounded IDENTIFY, while post-DMA ATAPI/SEMB/PM classification cleanly returns `NO_DEVICE`. |
| AHCI READ DMA EXT | READY | Polling substrate plus async/MSI path with deterministic witnesses. |
| AHCI WRITE DMA EXT | READY | Generic WRITE path and scratch-sector witness. |
| AHCI FLUSH CACHE EXT | READY | Advertised only when IDENTIFY reports support. |
| AHCI generic block | READY | READ/WRITE/FLUSH, depth 1, wait/poll completion. |
| Guest tri-state tests | READY | Core remains PASS/FAIL; hardware tests may SKIP only for explicit non-applicability. |
| Canonical QEMU oracle | READY | Debug/release q35/KVM pass with `failures=0 skipped=0` and host `INTEGRATION PASS`. |
| AHCI destructive authorization | READY current scope | Tagged media validated before destructive proof and re-read in-session before WRITE. |
| VirtualBox runner | READY current scope | Disposable ICH9/BIOS VM, UART-file, tagged IntelAhci VDI, strict profile, cleanup, host PASS. |
| Serial record atomicity | READY | Record-wide ownership prevents spliced protocol records; host oracles validate the stream. |
| AHCI NCQ / multi-slot | LATER | Baseline is deliberately non-NCQ / slot 0. |
| Hotplug / advanced recovery | LATER | Out of v1 static-controller scope. |
| IOMMU / streaming DMA / SG | LATER | Needed for broader hardware and higher-throughput drivers. |
| Bare-metal validation | LATER | Current canonical evidence is VM-based. |

## Key invariants

PCI/resource ownership:

- one control-plane owner per PCI function;
- BAR sizing is an explicit claimed transaction, not a read-only enumeration side
  effect;
- decode/BME suppression is restored and read back before claim release;
- MMIO handles own mappings and reject invalid lifetime operations.

DMA ownership:

- CPU, physical, and device addresses remain distinct concepts;
- allocations must satisfy alignment and DMA mask;
- device-visible memory is released only after quiesce/reset and interrupt detach;
- current coherent allocator is for cold/control allocations, not per-I/O malloc/free.

IRQ ownership:

- device source is quiesced before vector unregister;
- unregister drains in-flight handlers before context/DMA can disappear;
- AHCI uses the same reusable MSI/IRQ substrate rather than a private interrupt path.

Generic block ownership:

- caller payload lives until completion or confirmed reset/close;
- caller token is opaque and returned unchanged;
- generic core validates operation, range, block size, DMA wrap, RO, and FLUSH shape
  before backend submission;
- queue depth and command format remain backend-private;
- registry `open` pins backend storage and returns the direct generic device;
- unpublish hides `DYING` before draining pins; backend close/reset precedes slot reuse;
- slot reuse increments generation so stale handles fail closed;
- topology metadata is enumeration/control-plane evidence, never destructive-write authorization.

FAT32 ownership and mutation:

- mount owns one `volume_reference` for its entire lifetime;
- open files prevent unmount and file handles are single-owner;
- the resolved volume device is reused on I/O; no registry lookup is added per sector;
- shared filesystem scratch/DMA state has bounded contention and never spins behind blocking I/O;
- mirrored FAT copies are compared/preflighted before mutation; mismatched copies fail closed;
- every existing file-chain link is compared across enabled mirrors before write/growth;
- once any FAT copy is modified, a later mirror failure poisons the mount rather than
  returning a recoverable mismatch;
- FAT writes preserve the high four reserved bits of each 32-bit entry;
- allocation scan is bounded by cluster count and reports full explicitly;
- one write may allocate at most eight clusters;
- data/chain mutation precedes file-size publication, and bounded tail slack is recoverable;
- mutation requires explicit parent FLUSH support, and close/reap does not contend on
  the blocking FAT I/O owner;
- no journaling or full crash-transaction claim is made.

AHCI request state:

```text
IDLE -> QUEUED -> IN_FLIGHT -> completion consumed -> IDLE
```

`add()` prepares CFIS/header/PRDT without issuing `PxCI`; `kick()` publishes DMA and
issues slot 0; `poll()`/`wait()` validate returned hardware ownership and interrupt
evidence before recycling the slot.

## AHCI startup portability contract

The earlier implementation required a replayed signature Register FIS in a newly
installed receive buffer before the command engine could start. QEMU ich9-ahci
provided that witness; VirtualBox IntelAhci could leave the new RFIS area zeroed even
with a valid active ATA device.

Current cold-open readiness instead uses architectural controller state:

- `PxSSTS.DET == 3`;
- `PxSSTS.IPM == active`;
- `PxSIG == ATA`;
- `PxTFD.BSY == 0` and `PxTFD.DRQ == 0`;
- FIS receive is established before command-engine start.

The initial RFIS byte remains diagnostic. Actual IDENTIFY/READ/WRITE/FLUSH completion
still requires command-specific PxCI/PxIS/TFD/SERR/PRDBC/FIS evidence.

VirtualBox reports pre-command `rfis=00` yet passes the full tagged datapath,
including IDENTIFY, READ/WRITE/FLUSH, MSI, reset/reopen/close. QEMU may still report
`rfis=34`; neither value is used as the sole device-readiness contract.

## Destructive media authorization

The kernel never authorizes WRITE based on PCI BDF, model, serial, or geometry. A
dedicated versioned tag in LBA 1 carries fixed identity, geometry, read witnesses,
explicit scratch range, destructive-write permission, and checksum.

Discovery and initial validation use IDENTIFY/READ only. The tag is re-read and
compared inside the same live DMA/IRQ/controller ownership session immediately before
the generic block WRITE proof. QEMU's pinned BDF remains only a deterministic host
fixture/topology assertion.

## Cross-hypervisor status

A release ISO boots under VirtualBox 7.2 / ICH9 BIOS and reaches 4/4 SMP, framebuffer
status, LAPIC one-shot timing, initramfs/userspace, userspace preemption, and the
interactive `manson$` shell.

The platform-matrix milestone is merged and accepted on `master`. It provides:

- `PASS/FAIL/SKIP` with separate `failures` and `skipped` counters;
- VirtIO group SKIP only when no VirtIO PCI functions exist;
- generic MSI-X capability discovery with programming restricted to safe fixtures;
- vendor-independent PCI MMIO claim/probe/release witness;
- tagged-media AHCI discovery on enumerated AHCI controllers/active ports;
- repeat tag validation before the first destructive WRITE;
- strict `qemu` and `virtualbox` host profiles;
- `tools/vbox_test.py` with a dedicated disposable VM, disk, timeout, and cleanup.

## Remaining architectural debt

- IOMMU / streaming DMA / scatter-gather mapping;
- backup GPT recovery and broader partition compatibility;
- block/volume cancellation and richer topology policy;
- publish more than one SATA disk per AHCI HBA;
- AHCI NCQ / multi-slot queueing;
- hotplug, ATAPI, TRIM/DSM, and deeper recovery;
- wider controller/firmware/bare-metal coverage;
- FAT32 create/unlink/mkdir/truncate/free-chain support;
- FAT32 empty-file first-cluster allocation;
- FAT32 LFN, FSInfo maintenance and stronger crash-consistency semantics.

The persistent filesystem path itself now exists and is canonical debug+release
q35/KVM proven. The remaining FAT32 items are filesystem completeness/recovery work,
not blockers in the underlying PCI/block/volume driver substrate.
