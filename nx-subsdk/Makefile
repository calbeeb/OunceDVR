# SPDX-License-Identifier: MIT
# Hookless 64-bit Switch 1 (0100...) RAM-only Hardware H.264 Global Subsdk
# Zero hard nnSdk imports, zero DT_INIT IPC, zero hooks, zero bsd
# (003a PULL_NV12 -> borrowed 0081 NVENC H.264 -> 003a SUBMIT_H264)
DEVKITPRO ?= /opt/devkitpro
LIBOUNCE ?= $(DEVKITPRO)/libounce
include $(LIBOUNCE)/switch2_cpu.mk
PREFIX := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-
OUT := build
ARCH := $(SWITCH2_CPU) -mtp=soft -fPIC
CFLAGS := $(ARCH) -std=gnu11 -O2 -Wall -Wextra -Werror -fvisibility=hidden \
    -ffunction-sections -fno-stack-protector -MMD -MP \
    -D__SWITCH__ -D__SWITCH2__ -I$(LIBOUNCE)/include -I../kaihen-patched/libkaihen/include

all: $(OUT)/ouncedvr-NX_subsdk.nso

$(OUT):
	mkdir -p $@

$(OUT)/%.o: source/%.c | $(OUT)
	$(PREFIX)gcc $(CFLAGS) -c $< -o $@

$(OUT)/%.o: source/%.s | $(OUT)
	$(PREFIX)gcc $(ARCH) -c $< -o $@

$(OUT)/ouncedvr-NX_subsdk.elf: $(OUT)/crt0.o $(OUT)/s2_universal.o attach.ld
	$(PREFIX)gcc $(ARCH) -nostartfiles -shared -Wl,-T,attach.ld -Wl,--gc-sections \
	    -Wl,-z,text -Wl,--build-id=sha1 -Wl,--hash-style=sysv -Wl,-init=s2UniversalInit \
	    -Wl,-Bsymbolic -Wl,--exclude-libs=ALL \
	    $(OUT)/crt0.o $(OUT)/s2_universal.o -L$(LIBOUNCE)/lib -lounce_core -lc -lgcc -o $@

$(OUT)/ouncedvr-NX_subsdk.nso: $(OUT)/ouncedvr-NX_subsdk.elf
	$(DEVKITPRO)/tools/bin/elf2nso $< $@

clean:
	rm -rf $(OUT)

-include $(OUT)/*.d

.PHONY: all clean
