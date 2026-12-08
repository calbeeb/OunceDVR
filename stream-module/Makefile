# SPDX-License-Identifier: MIT
ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment")
endif

TARGET   := OunceDVR
BUILD    := build
PREFIX   := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-
HOST_CC  ?= /usr/bin/clang

include $(DEVKITPRO)/libounce/switch2_cpu.mk

MTP_FLAG := $(shell $(PREFIX)gcc -mtp=soft -x c -c /dev/null -o /dev/null 2>/dev/null && echo -mtp=soft)
STDATOMIC_SHADOWED := $(shell $(PREFIX)gcc -std=gnu11 -dM -E -include stdatomic.h -x c /dev/null 2>/dev/null | grep -q '_STDATOMIC_H_' && echo yes)
ifeq ($(STDATOMIC_SHADOWED),yes)
GCC_BUILTIN_INC := $(shell $(PREFIX)gcc -print-file-name=include)
STDATOMIC_FIX := -nostdinc -I$(GCC_BUILTIN_INC) -I$(GCC_BUILTIN_INC)-fixed
endif

KAIHEN_DIR ?= ../kaihen-patched

ARCH    := $(SWITCH2_CPU) $(MTP_FLAG) -fPIE
CFLAGS  := $(ARCH) -std=gnu11 -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
           -D__SWITCH__ -D__SWITCH2__ $(STDATOMIC_FIX) \
           -I$(KAIHEN_DIR)/libkaihen/include -I$(DEVKITPRO)/portlibs/switch2/include -I$(DEVKITPRO)/libounce/include -Isource
LDFLAGS := $(ARCH) -specs=$(DEVKITPRO)/libounce/switch.specs -Wl,--gc-sections
LIBS    := -L$(KAIHEN_DIR)/libkaihen/build -L$(DEVKITPRO)/portlibs/switch2/lib -L$(DEVKITPRO)/libounce/lib \
           -lkaihen_plugin -lounce_core

OBJS := $(BUILD)/main.o
KAIHEN_PLUGIN_LIB := $(wildcard $(KAIHEN_DIR)/libkaihen/build/libkaihen_plugin.a)

all: $(TARGET).nso

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: source/%.c source/poc_tipc.h | $(BUILD)
	$(PREFIX)gcc $(CFLAGS) -c $< -o $@

$(BUILD)/$(TARGET).elf: $(OBJS) $(KAIHEN_PLUGIN_LIB)
	$(PREFIX)gcc $(LDFLAGS) $(OBJS) $(LIBS) -o $@

$(TARGET).nso: $(BUILD)/$(TARGET).elf
	$(DEVKITPRO)/tools/bin/elf2nso $< $@

host-check: source/poc_tipc.h
	$(HOST_CC) -std=c11 -Wall -Wextra -Werror -fsyntax-only -include source/poc_tipc.h -x c /dev/null

clean:
	rm -rf $(BUILD) $(TARGET).nso

.PHONY: all host-check clean
