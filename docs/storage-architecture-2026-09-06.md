# Storage architecture checkpoint — 2026-09-06

This document records the accepted MansonOS storage architecture and the completed
cross-hypervisor validation contract for destructive storage tests.

The AHCI v1 storage milestone was accepted at `0616052`; the subsequent portable
startup/platform-matrix work was finalized at `f4bb06b`, and production block
publication is merged through `23468b5`. The current volume/GPT implementation is
`5482898` (`test: verify GPT volume inventory`) and is accepted in canonical q35/KVM
debug and release profiles. The earlier VirtualBox platform acceptance remains the
portability baseline for the unchanged AHCI/PCI substrate.

## Current storage stack

```text
caller / future filesystem
        |
        v
+------------------------------+
| published volume             |
| whole disk / GPT partition   |
| stable index:generation      |
+------------------------------+
        |
        v
+------------------------------+
| primary GPT discovery        |
| PMBR + header/table CRC32    |
+------------------------------+
        |
        v
+------------------------------+
| block publication registry   |
| stable index:generation      |
+------------------------------+
        |
        v
+------------------------------+
| generic async block_device   |
| READ / WRITE / FLUSH         |
| add -> kick -> poll/wait     |
| caller token + result        |
+------------------------------+
        |
        +-----------------------------+
        |                             |
        v                             v
+----------------------+      +-----------------------+
| virtio-blk adapter   |      | AHCI block adapter    |
| depth 2              |      | depth 1               |
| MSI-X                |      | MSI                   |
+----------------------+      +-----------------------+
        |                             |
        v                             v
modern virtio-pci             AHCI 1.x / ATA LBA48
split virtqueue               READ/WRITE DMA EXT
                              FLUSH CACHE EXT
```

Both backends are runtime-proven through the same generic block API on the canonical
q35/KVM fixture. AHCI is additionally runtime-proven on VirtualBox IntelAhci using
the same guest driver path and tagged-media authorization policy. Production
publication is separately runtime-proven on release q35/KVM with `live=2 virtio=1
ahci=1` and exact monitor inventory for both backends.

## Generic async block contract

`include/manson/block.h` is hardware-independent. A `block_device` publishes:

- capacity in logical blocks;
- logical block size;
- read-only state;
- FLUSH capability;
- opaque driver context;
- async `add`, `kick`, `poll`, and `wait` operations.

Requests carry `READ`, `WRITE`, or `FLUSH`, an LBA, device-visible payload address,
payload byte count, and an opaque caller token. Completion returns the token, byte
count, and a normalized result (`OK`, `IOERR`, `UNSUPPORTED`, `TRANSPORT`).

The core performs no hot-path allocation and no payload copy. Queue depth, command
layout, batching, and completion identity are driver-private. Caller payload
ownership lasts until completion or a successful reset/close establishes the
alternative DMA barrier.

## Production publication contract

The registry is a bounded control plane with 16 static slots and stable
`index + uint64 generation` handles. `open` pins backend storage and returns the direct
`block_device`, so registry lookup/locking is absent from the per-I/O hot path. An
unpublish operation hides `LIVE -> DYING` before draining existing pins; only after
backend quiesce/close can the slot return to `FREE`, and reuse increments generation so
stale handles fail closed. Snapshot backend/type/topology metadata is for enumeration
and never authorizes destructive AHCI I/O.

Canonical release q35/KVM publication evidence:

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

## Volume layer contract

`include/manson/volume.h` and `kernel/block/volume.c` add a bounded 64-slot registry
above published physical block devices.

A volume has:

- stable `index + uint64 generation` identity;
- kind `whole` or `gpt`;
- parent `block_handle`;
- `first_lba` and `block_count`;
- inherited logical sector size, read-only state and FLUSH support;
- for GPT partitions, fixed metadata for type GUID, unique GUID, attributes and
  36 UTF-16 name units.

Publication opens and retains one parent `block_reference`, so the physical backend
object cannot disappear while any volume exists. Volume open/pin lifetime is separate
from the parent's documented single-owner submission contract; it does not make an
AHCI or VirtIO request engine magically multi-owner.

The per-I/O path performs no volume-registry lookup and no heap allocation. The
embedded adapter translates relative LBA to parent LBA with checked arithmetic, then
delegates `add/kick/poll/wait` while preserving the caller token.

Teardown ordering is explicit:

```text
hide volume(s)
-> drain volume references
-> deactivate volume adapter
-> release parent block lifetime pin
-> free/reuse volume slot with new generation
-> only then unpublish/quiesce physical block backend
```

Canonical runtime publishes one whole-disk volume for each production block device.

## Primary GPT discovery

`include/manson/gpt.h` and `kernel/block/gpt.c` implement read-only primary-GPT
discovery over the generic block/volume path. The parser has no AHCI/VirtIO-specific
access.

Current v1 scope is 512-byte logical sectors. Validation is fail-closed and includes:

- PMBR `0x55aa` signature, protective `0xee` entry and coverage;
- hybrid-MBR rejection;
- primary header signature/revision/size/current-LBA checks;
- standard IEEE CRC32 for the header;
- backup-LBA, first/last usable LBA and disk-capacity bounds;
- checked entry count/size multiplication and array extent, bounded to 64 KiB;
- entry-array CRC32;
- unused zero-type entries ignored;
- nonzero unique GUID for used entries;
- partition range inside usable range and disk capacity;
- overlap rejection;
- duplicate unique-GUID rejection;
- bounded candidate count fitting the volume registry.

No GPT child is published until the entire primary header and entry table have
validated. If GPT is absent, unsupported or malformed, the whole-disk volume remains
usable and GPT children remain zero. Internal ownership/lifetime failures remain fatal
rather than being disguised as malformed media.

Backup GPT location is sanity-checked, but backup-header/table recovery is not
implemented in this milestone.

## VirtIO block baseline

The current VirtIO block backend uses modern virtio-pci only, requires VERSION_1,
uses split rings and direct descriptor chains, and owns two preallocated request
slots. Multiple requests can be added before one kick. READ/WRITE/FLUSH, caller-token
completion, request recycling, and reset-before-free teardown are all proven.

Canonical markers:

```text
TEST-DIAG driver.virtio_blk capacity=16384 reads=3 writes=1 flush=1 witnesses=ok readback=ok irq=1 reset=ok
TEST driver.virtio_blk PASS
TEST-DIAG block.virtio capacity=16384 sector=512 read=ok write=ok flush=ok readback=ok
TEST block.virtio PASS
```

## AHCI v1 baseline

The first AHCI storage baseline is complete for the declared scope.

Implemented:

- PCI class/subclass/prog-if `01/06/01` discovery;
- exclusive PCI function claim;
- BAR5/ABAR validation and bounded MMIO mapping;
- CAP/GHC/PI/VS/CAP2 validation;
- BIOS/OS handoff when advertised;
- bounded HBA reset and implemented-port enumeration;
- command-list DMA;
- Received-FIS DMA;
- command-table DMA and one PRDT entry;
- explicit PCI bus-master ownership/restoration;
- standard PCI MSI lifecycle and real command-completion interrupts;
- IDENTIFY DEVICE;
- LBA48/capability/logical-sector parsing;
- READ DMA EXT;
- WRITE DMA EXT;
- FLUSH CACHE EXT when advertised;
- async single-slot request engine;
- generic `block_device` publication;
- fixture-independent production SATA discovery and persistent registry publication;
- deterministic READ witnesses;
- deterministic WRITE -> FLUSH -> READBACK proof;
- reset/quiesce-before-free teardown.

Canonical low-level marker:

```text
TEST-DIAG driver.ahci ... fixture=tagged ... identify=ok ... read=ok ... async=ok ... msi=1 msix=0 irq=ok ... close=ok
TEST driver.ahci PASS
```

Canonical generic marker:

```text
TEST-DIAG block.ahci capacity=8192 sector=512 read=ok reads=2 write=ok writes=1 flush=ok flushes=1 readback=ok wait=ok poll=ok depth=1 bounded=ok ro=0 flush_supported=1 witnesses=ok irq=4 fixture=tagged tag_version=1 scratch=10+1 close=ok
TEST block.ahci PASS
```

The write proof is end-to-end: the guest writes a deterministic pattern to the
fixture scratch LBA, executes FLUSH CACHE EXT, destroys the CPU-side witness, then
reads the sector back through the generic block API and verifies all 512 bytes.

## AHCI ownership model

Controller ownership:

1. claim PCI function;
2. establish BIOS/OS ownership where required;
3. validate/probe/map ABAR;
4. reset and discover ports;
5. refuse controller close while DMA/IRQ children exist;
6. restore original PCI command and release the claim last.

Port-DMA ownership:

1. allocate command list, Received-FIS, and command table;
2. enable/verify PCI bus mastering before publishing DMA addresses;
3. establish FIS receive and command-engine ownership only after DMA ownership exists;
4. stop engines or reset before clearing device-visible addresses;
5. restore the original BME state before freeing the last DMA child.

Interrupt ownership:

1. open reusable standard MSI on the claimed function;
2. register a dynamic IRQ vector;
3. enable PxIE/GHC.IE only after the handler exists;
4. ISR latches observed PxIS, acknowledges hardware, and signals a per-port
   completion token;
5. quiesce the hardware source before vector teardown and PCI-state restore.

Request ownership:

```text
IDLE -> QUEUED -> IN_FLIGHT -> completion consumed -> IDLE
```

`add()` builds CFIS/header/PRDT but does not issue `PxCI`. `kick()` establishes the
DMA barrier and issues slot 0. `poll()` and `wait()` share completion validation,
combine hardware and software-latched interrupt state, validate TFD/PxIS/SERR/RFIS
and PRDBC, then return caller token/result/bytes. The slot is not reusable before
completion consumption.

## Portable AHCI startup contract

The original implementation required a replayed signature Register FIS in the newly
installed receive buffer before starting the command engine. QEMU ich9-ahci provided
this witness; VirtualBox IntelAhci could leave the new RFIS area zero-filled even
though the SATA link and ATA device were valid.

That requirement was not portable. Current cold-open readiness is bounded and based
on architectural state:

- `PxSSTS.DET == 3`;
- `PxSSTS.IPM == active`;
- `PxSIG == ATA`;
- `PxTFD.BSY == 0` and `PxTFD.DRQ == 0`;
- FIS receive ownership is established before command-engine start.

The initial RFIS byte remains diagnostic. Command completion has not been weakened:
IDENTIFY/READ/WRITE/FLUSH still require their own PxCI completion, PxIS/TFES, PxTFD,
SERR, PRDBC, interrupt, and command-specific FIS evidence.

QEMU can report the pre-command signature witness as `rfis=34`; VirtualBox can report
`rfis=00`. Both now pass the same real datapath without a hypervisor-specific driver
branch.

Production discovery also handles a later signature transition. An active link may be
unclassified before receive-FIS DMA, so only a bounded safe IDENTIFY probe is admitted;
READ/WRITE/FLUSH remain blocked. After DMA/FIS startup `PxSIG` is re-read: ATA proceeds,
known ATAPI/SEMB/port-multiplier signatures return clean `NO_DEVICE`, and only a still-
unclassified signature retains the IDENTIFY probe. Canonical q35 runtime proves
`00:06.0 stage=ready result=ready` and cleanly skips secondary `00:1f.2` after it
becomes `sig=eb140101` (SATAPI).

## Current AHCI limits

These are follow-up milestones, not blockers for the accepted baseline:

- one command slot / queue depth 1;
- non-NCQ operation (`PxSACT` remains zero);
- no READ/WRITE FPDMA QUEUED;
- no hotplug;
- no advanced retry/recovery policy;
- no ATAPI;
- no TRIM/DSM;
- logical-sector geometry is parsed, but the published backend currently accepts
  only 512-byte logical sectors;
- no IOMMU, streaming DMA, or scatter/gather mapping;
- production publication currently exposes at most one SATA disk per AHCI HBA.

## Destructive fixture authorization

The kernel does not authorize a write from PCI BDF, ATA model/serial, or geometry.
The dedicated 4 MiB medium carries a versioned 512-byte record in LBA 1:

| Field | Contract |
|---|---|
| bytes 0..31 | `MANSONOS-AHCI-DISPOSABLE-V1` padded with zeroes |
| bytes 32..47 | fixed 128-bit fixture identity |
| version/header/flags | v1, 120 bytes, explicit destructive-write bit only |
| geometry | 512-byte logical sector and 8192 sectors |
| scratch | LBA 10, one sector |
| witnesses | LBA 8 seed `0x51`, LBA 9 seed `0xa6` |
| checksum | FNV-1a 64 over bytes 0..111 |
| reserved | all zero |

The parser verifies checksum, exact version/flags, IDENTIFY geometry, every range,
integer bounds, and non-overlap between tag, witnesses, and scratch. Discovery scans
enumerated AHCI controllers/active ports with IDENTIFY and READ only. Missing,
partial, or malformed tags never authorize WRITE. `block.ahci` then re-reads and
compares the tag in the same DMA/IRQ/controller ownership session immediately before
building the generic block WRITE request.

QEMU retains BDF `0000:00:06.0` as a deterministic host-oracle topology check, not
as kernel authorization. VirtualBox exposes a different topology without requiring a
kernel-specific code path.

## Volume/GPT runtime evidence

Canonical q35/KVM:

```text
Debug:
  STACK-CHECK PASS
  TEST volume.registry PASS
  TEST gpt.parser PASS
  TEST block.publication PASS
  TEST RESULT PASS failures=0 skipped=0
  INTEGRATION PASS

Release:
  STACK-CHECK PASS functions=485 limit=1024
  TEST volume.registry PASS
  TEST gpt.parser PASS
  TEST-DIAG block.publication live=2 virtio=1 ahci=1 handles=stable pins=drained volumes=4 whole=2 gpt=2
  TEST block.publication PASS
  TEST RESULT PASS failures=0 skipped=0
  INTEGRATION PASS
```

The deterministic VirtIO fixture contains two GPT partitions:

```text
MansonDataA start=2048 length=2048
MansonDataB start=4096 length=2048
```

The AHCI production disk has no protective MBR in this fixture. Discovery reports
`not-present/no-protective-mbr`, publishes no GPT children for that parent, and leaves
its whole-disk volume live. The host runner invokes `volumes` and validates exact
parent handles, ranges, sector sizes, GUIDs, names and nonzero generations.

## Cross-hypervisor evidence

The accepted platform milestone is now on `master`.

QEMU q35/KVM:

```text
Debug:   TEST RESULT PASS failures=0 skipped=0
         INTEGRATION PASS
Release: TEST RESULT PASS failures=0 skipped=0
         INTEGRATION PASS
```

VirtualBox 7.2 / ICH9 BIOS / IntelAhci:

```text
TEST RESULT PASS failures=0 skipped=5
VIRTUALBOX INTEGRATION PASS
```

Block-publication focused release q35/KVM follow-up:

```text
TEST block.registry PASS
TEST-DIAG block.publication live=2 virtio=1 ahci=1 handles=stable pins=drained
TEST block.publication PASS
TEST RESULT PASS failures=0 skipped=0
INTEGRATION PASS
```

The five VirtualBox skips are exactly the permitted MSI-X/VirtIO group. Tagged
`driver.ahci` and `block.ahci` remain mandatory PASS. The VirtualBox run also reaches
4/4 SMP, framebuffer status, LAPIC one-shot timing, initramfs/userspace, userspace
preemption, and the interactive `manson$` shell.

## Validation policy

Canonical storage/driver runtime acceptance remains:

```sh
git diff --check
make clean
env ACCEL=kvm make PROFILE=debug test
make clean
env ACCEL=kvm make PROFILE=release test
```

Required in both QEMU profiles:

```text
TEST RESULT PASS failures=0 skipped=0
INTEGRATION PASS
```

Guest and host gates are separate. Host-only builds, static analysis, and surrogate
links are supporting evidence only.

Canonical QEMU requires every expected hardware-dependent test to PASS and
`skipped=0`. VirtualBox permits only `pci.msix` and the all-or-nothing VirtIO group
to SKIP, while tagged AHCI, PCI resource ownership, and MSI remain mandatory.

## Next storage boundaries

The accepted block/volume/GPT baseline is infrastructure rather than an active merge
branch. FAT32 now consumes a pinned GPT volume through the generic block adapter, with
no AHCI/VirtIO-specific I/O path. Its bounded existing-file write contract publishes
chain/data before directory size, compares enabled FAT mirrors, preserves reserved entry
bits, requires explicit FLUSH support, and never performs registry lookup per sector.
It does not claim journaling or power-loss atomicity.

Follow-up storage work can proceed as independent milestones:

- FAT32 create/truncate/free-chain, FSInfo maintenance, LFN, and stronger crash policy;
- backup-GPT recovery and broader partition compatibility;
- AHCI NCQ/multi-slot queueing;
- IOMMU, streaming DMA, and scatter/gather mapping;
- hotplug, TRIM/DSM, ATAPI, and deeper recovery;
- wider hypervisor and bare-metal controller coverage.
