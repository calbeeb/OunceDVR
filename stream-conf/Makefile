# SPDX-License-Identifier: MIT
ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment")
endif

TARGET := OunceDVR
BUILD  := build
PREFIX := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-
KAIHEN_DIR ?= ../kaihen-patched
include $(DEVKITPRO)/libounce/switch2_cpu.mk

APP_VERSION := 1.1.0
APP_TITLE   := OunceDVR Config
APP_AUTHOR  := rushinzz, calbeeb

MTP_FLAG := $(shell $(PREFIX)gcc -mtp=soft -x c -c /dev/null -o /dev/null 2>/dev/null && echo -mtp=soft)
ARCH     := $(SWITCH2_CPU) $(MTP_FLAG) -fPIE
CFLAGS   := $(ARCH) -std=gnu11 -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -D__SWITCH__ -D__SWITCH2__ \
    -I$(KAIHEN_DIR)/libkaihen/include -I$(DEVKITPRO)/portlibs/switch2/include -I$(DEVKITPRO)/libounce/include -Isource
LDFLAGS  := $(ARCH) -specs=$(DEVKITPRO)/libounce/switch.specs -Wl,--gc-sections
LIBS     := -L$(KAIHEN_DIR)/libkaihen/build -L$(DEVKITPRO)/portlibs/switch2/lib -L$(DEVKITPRO)/libounce/lib -lkaihen -lounce

OBJS := $(BUILD)/main.o
KAIHEN_LIB := $(wildcard $(KAIHEN_DIR)/libkaihen/build/libkaihen.a)

all: $(TARGET).nro

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: source/%.c | $(BUILD)
	$(PREFIX)gcc $(CFLAGS) -c $< -o $@

$(BUILD)/$(TARGET).elf: $(OBJS) $(KAIHEN_LIB)
	$(PREFIX)gcc $(LDFLAGS) $(OBJS) $(LIBS) -o $@

$(BUILD)/$(TARGET).nacp: | $(BUILD)
	$(DEVKITPRO)/tools/bin/nacptool --create "$(APP_TITLE)" "$(APP_AUTHOR)" "$(APP_VERSION)" $@

$(TARGET).nro: $(BUILD)/$(TARGET).elf $(BUILD)/$(TARGET).nacp
	$(DEVKITPRO)/tools/bin/elf2nro $< $@ --nacp=$(BUILD)/$(TARGET).nacp

clean:
	rm -rf $(BUILD) $(TARGET).nro

.PHONY: all clean
