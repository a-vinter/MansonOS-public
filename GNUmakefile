.SUFFIXES:

PROFILE ?= release
CC := $(or $(shell command -v clang 2>/dev/null),$(shell command -v clang-18 2>/dev/null))
LD := $(or $(shell command -v ld.lld 2>/dev/null),$(shell command -v ld.lld-18 2>/dev/null))
PYTHON ?= python3
BUILD := build/$(PROFILE)
KERNEL := $(BUILD)/manson-kernel
ISO := $(BUILD)/mansonos.iso
DISK := $(BUILD)/disk.raw
DEPS := third_party/.deps-ready
USER_INIT_ELF := $(BUILD)/user/init.elf
USER_FAULT_PROBE_ELF := $(BUILD)/user/fault_probe.elf
USER_HELLO_ELF := $(BUILD)/user/hello.elf
USER_SHELL_ELF := $(BUILD)/user/sh.elf
USER_PREEMPT_PROBE_ELF := $(BUILD)/user/preempt_probe.elf
USER_INPUT_PROBE_ELF := $(BUILD)/user/input_probe.elf
USER_INPUT_EXIT_PROBE_ELF := $(BUILD)/user/input_exit_probe.elf
USER_DOOM_RUNTIME_PROBE_ELF := $(BUILD)/user/doom_runtime_probe.elf
USER_DISPLAY_PROBE_ELF := $(BUILD)/user/display_probe.elf
USER_DOOM_ELF := $(BUILD)/user/doom.elf
INITRAMFS := $(BUILD)/initramfs.cpio

CFLAGS_COMMON := -target x86_64-unknown-none-elf -std=c2x -ffreestanding \
    -fno-builtin -fno-stack-protector -fno-stack-check -fno-pic -fno-pie \
    -fno-lto -ffunction-sections -fdata-sections -fno-omit-frame-pointer \
    -m64 -march=x86-64 -mabi=sysv -mcmodel=kernel -mno-red-zone \
    -Wall -Wextra -Wpedantic -Werror -Iinclude \
    -Ithird_party/limine-protocol/include \
    -isystem third_party/freestanding-c-hdrs/include \
    -isystem third_party/font8x8 -MMD -MP

ifeq ($(PROFILE),debug)
    CFLAGS_PROFILE := -O0 -g3 -DMANSON_DEBUG=1
else ifeq ($(PROFILE),native-bench)
    CFLAGS_PROFILE := -O3 -g -march=native -DNDEBUG -DMANSON_NATIVE_BENCH=1
else ifeq ($(PROFILE),release)
    CFLAGS_PROFILE := -O2 -g -DNDEBUG
else
    $(error Unknown PROFILE '$(PROFILE)': use debug, release, or native-bench)
endif

STACK_FRAME_LIMIT ?= 1024

CFLAGS := $(CFLAGS_COMMON) $(CFLAGS_PROFILE) -mno-80387 -mno-mmx -mno-sse -mno-sse2 \
    -fstack-usage
USER_CFLAGS := -target x86_64-unknown-none-elf -std=c2x -ffreestanding \
    -fno-builtin -fno-stack-protector -fno-stack-check -fno-pic -fno-pie \
    -fno-lto -ffunction-sections -fdata-sections -fno-omit-frame-pointer \
    -m64 -march=x86-64 -mabi=sysv -mcmodel=small -mno-red-zone \
    -mno-80387 -mno-mmx -mno-sse -mno-sse2 -Wall -Wextra -Wpedantic \
    -Werror -Iuserspace/include -Iinclude \
    -isystem third_party/freestanding-c-hdrs/include -O2 -g
LDFLAGS := -m elf_x86_64 -nostdlib -static --gc-sections --fatal-warnings \
    -z max-page-size=0x1000 -z noexecstack -T linker.ld
SOURCES_C := $(shell find kernel tests -type f -name '*.c' | LC_ALL=C sort)
SOURCES_S := $(shell find kernel -type f -name '*.S' | LC_ALL=C sort)
OBJECTS := $(patsubst %.c,$(BUILD)/obj/%.c.o,$(SOURCES_C)) \
           $(patsubst %.S,$(BUILD)/obj/%.S.o,$(SOURCES_S))
DEPFILES := $(OBJECTS:.o=.d)
USER_INIT_SOURCES_C := $(shell find userspace/init -type f -name '*.c' | LC_ALL=C sort)
USER_INIT_SOURCES_S := $(shell find userspace/init -type f -name '*.S' | LC_ALL=C sort)
USER_FAULT_SOURCES_C := $(shell find userspace/fault_probe -type f -name '*.c' | LC_ALL=C sort)
USER_FAULT_SOURCES_S := $(shell find userspace/fault_probe -type f -name '*.S' | LC_ALL=C sort)
USER_HELLO_SOURCES_C := $(shell find userspace/hello -type f -name '*.c' | LC_ALL=C sort)
USER_HELLO_SOURCES_S := $(shell find userspace/hello -type f -name '*.S' | LC_ALL=C sort)
USER_SHELL_SOURCES_C := $(shell find userspace/sh -type f -name '*.c' | LC_ALL=C sort)
USER_SHELL_SOURCES_S := $(shell find userspace/sh -type f -name '*.S' | LC_ALL=C sort)
USER_PREEMPT_SOURCES_C := $(shell find userspace/preempt_probe -type f -name '*.c' | LC_ALL=C sort)
USER_PREEMPT_SOURCES_S := $(shell find userspace/preempt_probe -type f -name '*.S' | LC_ALL=C sort)
USER_INPUT_PROBE_SOURCES_C := $(shell find userspace/input_probe -type f -name '*.c' | LC_ALL=C sort)
USER_INPUT_PROBE_SOURCES_S := $(shell find userspace/input_probe -type f -name '*.S' | LC_ALL=C sort)
USER_INPUT_EXIT_PROBE_SOURCES_C := $(shell find userspace/input_exit_probe -type f -name '*.c' | LC_ALL=C sort)
USER_INPUT_EXIT_PROBE_SOURCES_S := $(shell find userspace/input_exit_probe -type f -name '*.S' | LC_ALL=C sort)
USER_DOOM_RUNTIME_PROBE_SOURCES_C := $(shell find userspace/doom_runtime_probe -type f -name '*.c' | LC_ALL=C sort)
USER_DOOM_RUNTIME_PROBE_SOURCES_S := $(shell find userspace/doom_runtime_probe -type f -name '*.S' | LC_ALL=C sort)
USER_DISPLAY_PROBE_SOURCES_C := $(shell find userspace/display_probe -type f -name '*.c' | LC_ALL=C sort)
USER_DISPLAY_PROBE_SOURCES_S := $(shell find userspace/display_probe -type f -name '*.S' | LC_ALL=C sort)
USER_DOOM_NATIVE_SOURCES_C := $(shell find userspace/doom -maxdepth 1 -type f -name '*.c' | LC_ALL=C sort)
USER_DOOM_NATIVE_SOURCES_S := $(shell find userspace/doom -maxdepth 1 -type f -name '*.S' | LC_ALL=C sort)
USER_DOOM_CORE_SOURCES_C := $(shell find third_party/doomgeneric/src -type f -name '*.c' | LC_ALL=C sort)
USER_INIT_OBJECTS := $(patsubst userspace/%.c,$(BUILD)/user/obj/%.c.o,$(USER_INIT_SOURCES_C)) \
                     $(patsubst userspace/%.S,$(BUILD)/user/obj/%.S.o,$(USER_INIT_SOURCES_S))
USER_FAULT_OBJECTS := $(patsubst userspace/%.c,$(BUILD)/user/obj/%.c.o,$(USER_FAULT_SOURCES_C)) \
                      $(patsubst userspace/%.S,$(BUILD)/user/obj/%.S.o,$(USER_FAULT_SOURCES_S))
USER_HELLO_OBJECTS := $(patsubst userspace/%.c,$(BUILD)/user/obj/%.c.o,$(USER_HELLO_SOURCES_C)) \
                      $(patsubst userspace/%.S,$(BUILD)/user/obj/%.S.o,$(USER_HELLO_SOURCES_S))
USER_SHELL_OBJECTS := $(patsubst userspace/%.c,$(BUILD)/user/obj/%.c.o,$(USER_SHELL_SOURCES_C)) \
                      $(patsubst userspace/%.S,$(BUILD)/user/obj/%.S.o,$(USER_SHELL_SOURCES_S))
USER_PREEMPT_OBJECTS := $(patsubst userspace/%.c,$(BUILD)/user/obj/%.c.o,$(USER_PREEMPT_SOURCES_C)) \
                        $(patsubst userspace/%.S,$(BUILD)/user/obj/%.S.o,$(USER_PREEMPT_SOURCES_S))
USER_INPUT_PROBE_OBJECTS := $(patsubst userspace/%.c,$(BUILD)/user/obj/%.c.o,$(USER_INPUT_PROBE_SOURCES_C)) \
                            $(patsubst userspace/%.S,$(BUILD)/user/obj/%.S.o,$(USER_INPUT_PROBE_SOURCES_S))
USER_INPUT_EXIT_PROBE_OBJECTS := $(patsubst userspace/%.c,$(BUILD)/user/obj/%.c.o,$(USER_INPUT_EXIT_PROBE_SOURCES_C)) \
                                 $(patsubst userspace/%.S,$(BUILD)/user/obj/%.S.o,$(USER_INPUT_EXIT_PROBE_SOURCES_S))
USER_DOOM_RUNTIME_PROBE_OBJECTS := $(patsubst userspace/%.c,$(BUILD)/user/obj/%.c.o,$(USER_DOOM_RUNTIME_PROBE_SOURCES_C)) \
                                  $(patsubst userspace/%.S,$(BUILD)/user/obj/%.S.o,$(USER_DOOM_RUNTIME_PROBE_SOURCES_S))
USER_DISPLAY_PROBE_OBJECTS := $(patsubst userspace/%.c,$(BUILD)/user/obj/%.c.o,$(USER_DISPLAY_PROBE_SOURCES_C)) \
                              $(patsubst userspace/%.S,$(BUILD)/user/obj/%.S.o,$(USER_DISPLAY_PROBE_SOURCES_S))
USER_DOOM_NATIVE_OBJECTS := $(patsubst userspace/doom/%.c,$(BUILD)/user/doom-native/%.c.o,$(USER_DOOM_NATIVE_SOURCES_C)) \
                            $(patsubst userspace/doom/%.S,$(BUILD)/user/doom-native/%.S.o,$(USER_DOOM_NATIVE_SOURCES_S))
USER_DOOM_CORE_OBJECTS := $(patsubst third_party/doomgeneric/src/%.c,$(BUILD)/user/doom-core/%.c.o,$(USER_DOOM_CORE_SOURCES_C))
USER_DOOM_OBJECTS := $(USER_DOOM_NATIVE_OBJECTS) $(USER_DOOM_CORE_OBJECTS)
USER_DEPFILES := $(USER_INIT_OBJECTS:.o=.d) $(USER_FAULT_OBJECTS:.o=.d) \
                 $(USER_HELLO_OBJECTS:.o=.d) $(USER_SHELL_OBJECTS:.o=.d) \
                 $(USER_PREEMPT_OBJECTS:.o=.d) $(USER_INPUT_PROBE_OBJECTS:.o=.d) \
                 $(USER_INPUT_EXIT_PROBE_OBJECTS:.o=.d) \
                 $(USER_DOOM_RUNTIME_PROBE_OBJECTS:.o=.d) \
                 $(USER_DISPLAY_PROBE_OBJECTS:.o=.d) \
                 $(USER_DOOM_OBJECTS:.o=.d)
INIT_BLOB_OBJECT := $(BUILD)/obj/kernel/user/init_blob.S.o

.PHONY: all image deps check-tools stack-check host-test run run-kvm run-tcg \
        test doom-test test-vbox bench debug clean distclean
all: image
image: $(ISO) $(DISK)

check-tools:
	@if test -z "$(CC)"; then echo "error: Clang is required"; exit 1; fi
	@if test -z "$(LD)"; then echo "error: LLD is required"; exit 1; fi

deps: $(DEPS)
$(DEPS): tools/fetch_deps.py
	$(PYTHON) tools/fetch_deps.py

third_party/limine/limine: $(DEPS)
	$(MAKE) -C third_party/limine CC=cc CFLAGS='-O2 -g'

$(BUILD)/obj/%.c.o: %.c GNUmakefile $(DEPS) | check-tools
	mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/obj/%.S.o: %.S GNUmakefile $(DEPS) | check-tools
	mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/user/obj/%.c.o: userspace/%.c GNUmakefile $(DEPS) | check-tools
	mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/user/obj/%.S.o: userspace/%.S GNUmakefile $(DEPS) | check-tools
	mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) -MMD -MP -c $< -o $@

DOOM_CPPFLAGS := -DMANSONOS=1 -DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200 \
    -Iuserspace/doom/include -Ithird_party/doomgeneric/src
DOOM_CFLAGS := $(USER_CFLAGS) $(DOOM_CPPFLAGS)
DOOM_UPSTREAM_CFLAGS := $(filter-out -std=c2x -Werror -Wpedantic,$(USER_CFLAGS)) \
    -std=gnu11 -w $(DOOM_CPPFLAGS)

$(BUILD)/user/doom-native/%.c.o: userspace/doom/%.c GNUmakefile $(DEPS) | check-tools
	mkdir -p $(dir $@)
	$(CC) $(DOOM_CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/user/doom-native/%.S.o: userspace/doom/%.S GNUmakefile $(DEPS) | check-tools
	mkdir -p $(dir $@)
	$(CC) $(DOOM_CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/user/doom-core/%.c.o: third_party/doomgeneric/src/%.c GNUmakefile $(DEPS) | check-tools
	mkdir -p $(dir $@)
	$(CC) $(DOOM_UPSTREAM_CFLAGS) -MMD -MP -c $< -o $@

$(USER_INIT_ELF): userspace/linker.ld $(USER_INIT_OBJECTS) | check-tools
	mkdir -p $(dir $@)
	$(LD) -m elf_x86_64 -nostdlib -static --gc-sections --fatal-warnings \
	    -z max-page-size=0x1000 -z noexecstack -T userspace/linker.ld \
	    $(USER_INIT_OBJECTS) -o $@

$(USER_FAULT_PROBE_ELF): userspace/linker.ld $(USER_FAULT_OBJECTS) | check-tools
	mkdir -p $(dir $@)
	$(LD) -m elf_x86_64 -nostdlib -static --gc-sections --fatal-warnings \
	    -z max-page-size=0x1000 -z noexecstack -T userspace/linker.ld \
	    $(USER_FAULT_OBJECTS) -o $@

$(USER_HELLO_ELF): userspace/linker.ld $(USER_HELLO_OBJECTS) | check-tools
	mkdir -p $(dir $@)
	$(LD) -m elf_x86_64 -nostdlib -static --gc-sections --fatal-warnings \
	    -z max-page-size=0x1000 -z noexecstack -T userspace/linker.ld \
	    $(USER_HELLO_OBJECTS) -o $@

$(USER_SHELL_ELF): userspace/linker.ld $(USER_SHELL_OBJECTS) | check-tools
	mkdir -p $(dir $@)
	$(LD) -m elf_x86_64 -nostdlib -static --gc-sections --fatal-warnings \
	    -z max-page-size=0x1000 -z noexecstack -T userspace/linker.ld \
	    $(USER_SHELL_OBJECTS) -o $@

$(USER_PREEMPT_PROBE_ELF): userspace/linker.ld $(USER_PREEMPT_OBJECTS) | check-tools
	mkdir -p $(dir $@)
	$(LD) -m elf_x86_64 -nostdlib -static --gc-sections --fatal-warnings \
	    -z max-page-size=0x1000 -z noexecstack -T userspace/linker.ld \
	    $(USER_PREEMPT_OBJECTS) -o $@

$(USER_INPUT_PROBE_ELF): userspace/linker.ld $(USER_INPUT_PROBE_OBJECTS) | check-tools
	mkdir -p $(dir $@)
	$(LD) -m elf_x86_64 -nostdlib -static --gc-sections --fatal-warnings \
	    -z max-page-size=0x1000 -z noexecstack -T userspace/linker.ld \
	    $(USER_INPUT_PROBE_OBJECTS) -o $@

$(USER_INPUT_EXIT_PROBE_ELF): userspace/linker.ld $(USER_INPUT_EXIT_PROBE_OBJECTS) | check-tools
	mkdir -p $(dir $@)
	$(LD) -m elf_x86_64 -nostdlib -static --gc-sections --fatal-warnings \
	    -z max-page-size=0x1000 -z noexecstack -T userspace/linker.ld \
	    $(USER_INPUT_EXIT_PROBE_OBJECTS) -o $@

$(USER_DOOM_RUNTIME_PROBE_ELF): userspace/linker.ld $(USER_DOOM_RUNTIME_PROBE_OBJECTS) | check-tools
	mkdir -p $(dir $@)
	$(LD) -m elf_x86_64 -nostdlib -static --gc-sections --fatal-warnings \
	    -z max-page-size=0x1000 -z noexecstack -T userspace/linker.ld \
	    $(USER_DOOM_RUNTIME_PROBE_OBJECTS) -o $@

$(USER_DISPLAY_PROBE_ELF): userspace/linker.ld $(USER_DISPLAY_PROBE_OBJECTS) | check-tools
	mkdir -p $(dir $@)
	$(LD) -m elf_x86_64 -nostdlib -static --gc-sections --fatal-warnings \
	    -z max-page-size=0x1000 -z noexecstack -T userspace/linker.ld \
	    $(USER_DISPLAY_PROBE_OBJECTS) -o $@

$(USER_DOOM_ELF): userspace/linker.ld $(USER_DOOM_OBJECTS) | check-tools
	mkdir -p $(dir $@)
	$(LD) -m elf_x86_64 -nostdlib -static --gc-sections --fatal-warnings \
	    -z max-page-size=0x1000 -z noexecstack -T userspace/linker.ld \
	    $(USER_DOOM_OBJECTS) -o $@

$(INITRAMFS): tools/mkinitramfs.py $(USER_INIT_ELF) $(USER_FAULT_PROBE_ELF) $(USER_HELLO_ELF) $(USER_SHELL_ELF) $(USER_PREEMPT_PROBE_ELF) $(USER_INPUT_PROBE_ELF) $(USER_INPUT_EXIT_PROBE_ELF) $(USER_DOOM_RUNTIME_PROBE_ELF) $(USER_DISPLAY_PROBE_ELF) $(USER_DOOM_ELF)
	mkdir -p $(dir $@)
	$(PYTHON) tools/mkinitramfs.py $@ \
	    init=$(USER_INIT_ELF) bin/fault_probe=$(USER_FAULT_PROBE_ELF) \
	    bin/hello=$(USER_HELLO_ELF) bin/sh=$(USER_SHELL_ELF) \
	    bin/spin_probe=$(USER_PREEMPT_PROBE_ELF) \
	    bin/input_probe=$(USER_INPUT_PROBE_ELF) \
	    bin/input_exit_probe=$(USER_INPUT_EXIT_PROBE_ELF) \
	    bin/doom_runtime_probe=$(USER_DOOM_RUNTIME_PROBE_ELF) \
	    bin/display_probe=$(USER_DISPLAY_PROBE_ELF) \
	    bin/doom=$(USER_DOOM_ELF)

$(INIT_BLOB_OBJECT): kernel/user/init_blob.S GNUmakefile $(DEPS) $(INITRAMFS) | check-tools
	mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DMANSON_INITRAMFS='"$(abspath $(INITRAMFS))"' -c $< -o $@

$(KERNEL): linker.ld tools/check_stack_usage.py $(OBJECTS)
	mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) $(OBJECTS) -o $@
	$(PYTHON) tools/check_stack_usage.py --root $(BUILD)/obj --limit $(STACK_FRAME_LIMIT)

stack-check: $(KERNEL)
	$(PYTHON) tools/check_stack_usage.py --root $(BUILD)/obj --limit $(STACK_FRAME_LIMIT)

host-test:
	$(PYTHON) tools/test_platform_validation.py

$(ISO): $(KERNEL) limine.conf third_party/limine/limine
	rm -rf $(BUILD)/iso_root
	mkdir -p $(BUILD)/iso_root/boot/limine $(BUILD)/iso_root/EFI/BOOT
	cp $(KERNEL) $(BUILD)/iso_root/boot/manson-kernel
	cp limine.conf $(BUILD)/iso_root/boot/limine/limine.conf
	cp third_party/limine/limine-bios.sys third_party/limine/limine-bios-cd.bin \
	   third_party/limine/limine-uefi-cd.bin $(BUILD)/iso_root/boot/limine/
	cp third_party/limine/BOOTX64.EFI $(BUILD)/iso_root/EFI/BOOT/
	xorriso -as mkisofs -R -r -J -b boot/limine/limine-bios-cd.bin \
	   -no-emul-boot -boot-load-size 4 -boot-info-table -hfsplus \
	   -apm-block-size 2048 --efi-boot boot/limine/limine-uefi-cd.bin \
	   -efi-boot-part --efi-boot-image --protective-msdos-label \
	   $(BUILD)/iso_root -o $@
	third_party/limine/limine bios-install $@

$(DISK):
	mkdir -p $(dir $@)
	truncate -s 8M $@

run: image
	@$(PYTHON) tools/qemu.py --profile $(PROFILE) --accel auto; rc=$$?; \
	    if test $$rc -ne 0 -a $$rc -ne 33; then exit $$rc; fi
run-kvm: image
	@$(PYTHON) tools/qemu.py --profile $(PROFILE) --accel kvm; rc=$$?; \
	    if test $$rc -ne 0 -a $$rc -ne 33; then exit $$rc; fi
run-tcg: image
	@$(PYTHON) tools/qemu.py --profile $(PROFILE) --accel tcg; rc=$$?; \
	    if test $$rc -ne 0 -a $$rc -ne 33; then exit $$rc; fi
test: image
	$(PYTHON) tools/test.py --profile $(PROFILE) --accel $${ACCEL:-tcg}
doom-test: image
	@test -n "$(DOOM_WAD)" || { echo "error: DOOM_WAD=/path/to/doom1.wad is required"; exit 2; }
	$(PYTHON) tools/doom_test.py --profile $(PROFILE) --accel $${ACCEL:-kvm} \
	    --wad "$(DOOM_WAD)"
test-vbox: image
	$(PYTHON) tools/vbox_test.py --profile $(PROFILE)
bench: image
	$(PYTHON) tools/bench.py --profile $(PROFILE) --accel $${ACCEL:-auto}
debug:
	$(MAKE) PROFILE=debug image
	$(PYTHON) tools/qemu.py --profile debug --accel auto --debug

clean:
	rm -rf build
distclean: clean
	rm -rf third_party/limine third_party/limine-protocol \
	        third_party/freestanding-c-hdrs third_party/font8x8 third_party/.deps-ready

-include $(DEPFILES) $(USER_DEPFILES)
