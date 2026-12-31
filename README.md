# MansonOS

An experimental x86-64 operating system. It boots with Limine and uses its own userspace ABI rather than POSIX.

## Features

- SMP with per-CPU scheduling and allocators
- Native ELF64 userspace, syscalls and process isolation
- PCI, ACPI, APIC, VirtIO and AHCI drivers
- GPT volumes and writable FAT32
- Keyboard, mouse and framebuffer output
- DoomGeneric userspace port

## Build and run

On Linux, install Clang/LLD, GNU Make, Python 3, QEMU, OVMF, xorriso, Git and a host C compiler.

```sh
make
make run
```

Use `make run-kvm` for KVM or `make run-tcg` for software emulation. `make test` runs VM integration tests; `make host-test` runs host-side tests.

Doom requires a separate WAD from your own copy of the game; game data is not included.

The OS is VM-first. Networking, audio, POSIX applications and a general GPU stack are not implemented. FAT32 supports basic reads and writes but not general filesystem mutation or journaling.

See [userspace ABI](docs/userspace.md), [storage](docs/storage-architecture-2026-09-06.md) and [drivers](DRIVER_READINESS.md).

MansonOS is MIT-licensed. The bundled DoomGeneric source retains its GPL license in `third_party/doomgeneric/LICENSE`.

## Contributing

PRs, fixes and improvements are welcome. Interested in maintaining this project? Open an issue.
