# SPDX-License-Identifier: MIT
# Builds all Switch 2 components of OunceDVR (everything except client/).
# All paths are resolved relative to this Makefile; only DEVKITPRO is external.
#
# Targets:
#   make               Build all Switch 2 components and stage into dist/sdcard/
#   make sdcard        Same as default target
#   make clean         Clean all Switch 2 build outputs and dist/
#   make kaihen        Build kaihen-patched (libkaihen, hen, ro, bootstrap, attach)
#   make hbloader      Build hbloader-patched (kaihen/bin/game/main)
#   make plugin        Build stream-module (OunceDVR.nso)
#   make conf          Build stream-conf (OunceDVR.nro)
#   make ounce-subsdk  Build Switch 2 native subsdk (ouncedvr-Native_subsdk.nso)
#   make nx-subsdk     Build Switch 1 BC subsdk (ouncedvr-NX_subsdk.nso)

DEVKITPRO ?= /opt/devkitpro

ROOT_DIR   := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
KAIHEN_DIR := $(ROOT_DIR)/kaihen-patched
DIST_SD    := $(ROOT_DIR)/dist/sdcard

all: sdcard

kaihen:
	$(MAKE) -C "$(KAIHEN_DIR)" DEVKITPRO="$(DEVKITPRO)"

hbloader: kaihen
	$(MAKE) -C "$(ROOT_DIR)/hbloader-patched/switch2" -f Makefile.clean \
		DEVKITPRO="$(DEVKITPRO)" \
		KAIHEN_INCLUDE="$(KAIHEN_DIR)/libkaihen/include"

plugin: kaihen
	$(MAKE) -C "$(ROOT_DIR)/stream-module" \
		DEVKITPRO="$(DEVKITPRO)" \
		KAIHEN_DIR="$(KAIHEN_DIR)"

conf: kaihen
	$(MAKE) -C "$(ROOT_DIR)/stream-conf" \
		DEVKITPRO="$(DEVKITPRO)" \
		KAIHEN_DIR="$(KAIHEN_DIR)"

ounce-subsdk: kaihen
	$(MAKE) -C "$(ROOT_DIR)/ounce-subsdk" \
		DEVKITPRO="$(DEVKITPRO)" \
		C_FLAGS="-I$(KAIHEN_DIR)/libkaihen/include"

nx-subsdk: kaihen
	$(MAKE) -C "$(ROOT_DIR)/nx-subsdk" DEVKITPRO="$(DEVKITPRO)"

sdcard: kaihen hbloader plugin conf ounce-subsdk nx-subsdk
	rm -rf "$(DIST_SD)"
	mkdir -p "$(DIST_SD)/kaihen/bin/hen" \
		"$(DIST_SD)/kaihen/bin/ro" \
		"$(DIST_SD)/kaihen/bin/game" \
		"$(DIST_SD)/kaihen/bin/attach" \
		"$(DIST_SD)/kaihen/plugins" \
		"$(DIST_SD)/kaihen/subsdks" \
		"$(DIST_SD)/kaihen/subsdks-sw1" \
		"$(DIST_SD)/switch/OunceDVR"
	cp "$(KAIHEN_DIR)/hen/build/main" "$(DIST_SD)/kaihen/bin/hen/main"
	cp "$(KAIHEN_DIR)/ro/build/main" "$(DIST_SD)/kaihen/bin/ro/main"
	cp "$(KAIHEN_DIR)/attach/build/subsdk" "$(DIST_SD)/kaihen/bin/attach/subsdk"
	cp "$(KAIHEN_DIR)/bootstrap/build/bootstrap.bin" "$(DIST_SD)/kaihen/bin/bootstrap.bin"
	cp "$(ROOT_DIR)/hbloader-patched/build/clean/main" "$(DIST_SD)/kaihen/bin/game/main"
	cp "$(ROOT_DIR)/stream-module/OunceDVR.nso" "$(DIST_SD)/kaihen/plugins/OunceDVR.nso"
	cp "$(ROOT_DIR)/ounce-subsdk/deploy/ouncedvr-Native_subsdk.nso" "$(DIST_SD)/kaihen/subsdks/ouncedvr-Native_subsdk.nso"
	cp "$(ROOT_DIR)/nx-subsdk/build/ouncedvr-NX_subsdk.nso" "$(DIST_SD)/kaihen/subsdks-sw1/ouncedvr-NX_subsdk.nso"
	cp "$(ROOT_DIR)/stream-conf/OunceDVR.nro" "$(DIST_SD)/switch/OunceDVR/OunceDVR.nro"
	@echo "Staged Switch 2 SD card layout in $(DIST_SD)/"

clean:
	$(MAKE) -C "$(KAIHEN_DIR)" DEVKITPRO="$(DEVKITPRO)" clean
	rm -rf "$(ROOT_DIR)/hbloader-patched/build"
	$(MAKE) -C "$(ROOT_DIR)/stream-module" DEVKITPRO="$(DEVKITPRO)" clean
	$(MAKE) -C "$(ROOT_DIR)/stream-conf" DEVKITPRO="$(DEVKITPRO)" clean
	$(MAKE) -C "$(ROOT_DIR)/ounce-subsdk" DEVKITPRO="$(DEVKITPRO)" clean
	rm -rf "$(ROOT_DIR)/ounce-subsdk/deploy"
	$(MAKE) -C "$(ROOT_DIR)/nx-subsdk" DEVKITPRO="$(DEVKITPRO)" clean
	rm -rf "$(ROOT_DIR)/dist"

.PHONY: all kaihen hbloader plugin conf ounce-subsdk nx-subsdk sdcard clean
