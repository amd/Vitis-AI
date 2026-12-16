#******************************************************************************
# Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#******************************************************************************
#
# vitis_prj entry point. Rev-B supports only DDR_LAYOUT=x1x4 with GMIO weight
# delivery (link/aie_wts_dma/ config and AIE graph). No link configuration is
# generated at build time.
#
# All build targets (all, link, package, clean, ...) are defined below.
# build.cfg (rev-b/build.cfg) is the single source of truth.

-include ../build.cfg
DDR_LAYOUT ?= x1x4
NPU_FW ?= 0
MIPI ?= 0

# Rev-B supports only DDR_LAYOUT=x1x4. scripts/build_cfg_env.sh enforces the
# same check, but invoking this Makefile directly bypasses that script.
ifneq ($(DDR_LAYOUT),x1x4)
$(error build.cfg DDR_LAYOUT='$(DDR_LAYOUT)' is invalid (only 'x1x4' is supported))
endif

# x1x4 base platform: DDR_LAYOUT=x1x4 with MIPI=0. Worked out here from the
# build.cfg switches above, with the same rule as is_x1x4_base in
# hw/create_platform.tcl; it is not a build.cfg option and cannot be set from
# the command line.
#   X1X4_BASE=1 - the platform has no VCU2 video codec, so the codec fix-up of
#                 the overlay device tree (vcu2_dtbo) is skipped.
#   X1X4_BASE=0 - the MIPI=1 build; nothing changes.
ifeq ($(DDR_LAYOUT)/$(MIPI),x1x4/0)
override X1X4_BASE := 1
else
override X1X4_BASE := 0
endif

# ===========================================================================
# Build flow (GMIO weights, DDR layout x1x4).
# ===========================================================================

VPP          := v++
ABS_PATH     := $(shell pwd -P)
COMMON_DIR   := $(ABS_PATH)/common
PFM          ?= $(ABS_PATH)/../hw/example_design_pfm_extensible.xsa
TARGET       ?= hw
PROJECT_NAME ?= example_design
PRJ          := x_plus_ml
JOBS         ?= $(shell nproc)

XCXX_COMMON_OPTS := --vivado.synth.jobs 4 -s -t $(TARGET) -I .

LINK_DIR         := $(ABS_PATH)/link
LINK_OUTPUT      := $(LINK_DIR)/example_design_link.xsa
OVLY_INSTALL_DIR := $(ABS_PATH)/../artifacts/amd/boot_images

# image_processing preprocessing PL kernel (shared recipe: sources, 300 MHz
# flags, config generation). IP_PLATFORM is the extensible platform XSA.
IP_PLATFORM := $(PFM)
include $(COMMON_DIR)/image_processing.mk

# --- Weight delivery: GMIO ---------------------------------------------------
LIBADF      := $(ABS_PATH)/link/aie_wts_dma/aie/training-libadf.a
SYSCFG      := $(ABS_PATH)/link/aie_wts_dma/system_x1x4.cfg
LINK_INPUTS := $(LIBADF) $(IMAGE_PROCESSING_XO)

.PHONY: all help aie xo link package clean ultraclean

all: package

help:
	@echo "Targets:"
	@echo "  make all      - build + package the X+ML overlay"
	@echo "  make link     - build link/example_design_link.xsa"
	@echo "  make package  - package overlay and install to artifacts/"
	@echo "  make clean    - remove build outputs"
	@echo ""
	@echo "Driven by build.cfg: DDR_LAYOUT (x1x4), MIPI, NPU_FW."

# --- AIE graph -------------------------------------------------------------
# GMIO weights: 36-column AIE graph from link/aie_wts_dma/aie.
aie: $(LIBADF)
$(LIBADF): link/aie_wts_dma/aie/graph.cpp link/aie_wts_dma/aie/graph.h link/aie_wts_dma/aie/scan.h link/aie_wts_dma/aie/loop.cpp
	$(MAKE) -C link/aie_wts_dma/aie

# --- Link -----------------------------------------------------------------
link: $(LINK_OUTPUT)
$(LINK_OUTPUT): $(LINK_INPUTS) $(SYSCFG)
	@mkdir -p $(LINK_DIR)
	$(VPP) $(XCXX_COMMON_OPTS) --platform $(PFM) --config $(SYSCFG) \
	       -l $(LINK_INPUTS) -o $@

# ==========================================================================
# Packaging (x1x4)
# ==========================================================================
PLAIN_PDI   := $(ABS_PATH)/_x/link/int/vpl_gen_fixed_pld.pdi
COMBINED_BIF := $(ABS_PATH)/_x/link/int/x_plus_ml_grouped.bif

ifeq ($(NPU_FW),1)
NPU_FW_ELF ?=  
endif

# Which dtbo post-processing applies, based on MIPI/NPU_FW. When both are 1,
# npu_fw_dtbo must run after mipi_dtbo (it appends onto mipi_dtbo's pl.dtsi).
DTBO_DEPS :=
ifeq ($(MIPI),1)
DTBO_DEPS += mipi_dtbo
endif
ifeq ($(NPU_FW),1)
DTBO_DEPS += npu_fw_dtbo
endif
# Every x1x4 platform with the video codec, i.e. all but the x1x4 base
# platform: the codec nodes need their DMA translation. Listed last, and
# vcu2_dtbo depends on both steps above, so it transforms whatever pl.dtsi
# they leave behind instead of being overwritten by them. The x1x4 base
# platform has no codec nodes to fix up, and its overlay ships as packaged.
ifneq ($(X1X4_BASE),1)
DTBO_DEPS += vcu2_dtbo
endif
NPU_FW_DTBO_DEPS := _package
ifeq ($(MIPI),1)
NPU_FW_DTBO_DEPS += mipi_dtbo
endif

VCU2_DTBO_DEPS := _package
ifeq ($(MIPI),1)
VCU2_DTBO_DEPS += mipi_dtbo
endif
ifeq ($(NPU_FW),1)
VCU2_DTBO_DEPS += npu_fw_dtbo
endif

.PHONY: _package mipi_dtbo npu_fw_dtbo vcu2_dtbo

_package: $(LINK_OUTPUT)
	@echo "INFO: Packaging X+ML overlay (x1x4)..."
	rm -rf $(ABS_PATH)/sdtgen_output $(ABS_PATH)/lopper_output $(ABS_PATH)/package.hw
	mkdir -p ./lopper_output ./overlay
	$(VPP) -p -s -f $(LINK_OUTPUT) --package.pl_metadata_only -o x_plus_ml.xclbin \
	       --package.out_dir ./package.hw/
ifeq ($(NPU_FW),1)
	@echo "INFO: NPU_FW=1 -- embedding npu_fw.elf into overlay/x_plus_ml.pdi..."
	@test -f "$(NPU_FW_ELF)" || { echo "ERROR: NPU_FW_ELF not found: $(NPU_FW_ELF)"; exit 1; }
	@test -f "$(PLAIN_PDI)" || { echo "ERROR: $(PLAIN_PDI) not found -- v++ packaging didn't run as expected"; exit 1; }
	@echo "all:" > "$(COMBINED_BIF)"
	@echo "{" >> "$(COMBINED_BIF)"
	@echo "  image" >> "$(COMBINED_BIF)"
	@echo "  {" >> "$(COMBINED_BIF)"
	@echo "    { type=bootimage, file=$(PLAIN_PDI) }" >> "$(COMBINED_BIF)"
	@echo "    { core=r52-0, cluster=0, file=$(NPU_FW_ELF) }" >> "$(COMBINED_BIF)"
	@echo "  }" >> "$(COMBINED_BIF)"
	@echo "}" >> "$(COMBINED_BIF)"
	bootgen -arch versal_2ve_2vm -image "$(COMBINED_BIF)" -o "$(ABS_PATH)/overlay/x_plus_ml.pdi" -w on
else
	@cp -f $(PLAIN_PDI) ./overlay/x_plus_ml.pdi
endif
	@cp -f ./x_plus_ml.xclbin ./overlay
	@cp -f ./package.hw/x_plus_ml.dtbo ./overlay
	@cp -f $(IMAGE_PROCESSING_CFG) ./overlay

# Update MIPI DTSI and regenerate the device-tree blob overlay.
mipi_dtbo: _package
	@echo "INFO: Compiling updated DTSI to overlay/x_plus_ml.dtbo..."
	cp -f $(ABS_PATH)/_x/package/lopper_out_dtbo/pl.dtsi ./lopper_output/pl.dtsi
	python3 $(COMMON_DIR)/update_mipi_dtsi.py ./lopper_output/pl.dtsi --xsa $(LINK_OUTPUT) --ddr-layout x1x4
	dtc -@ -O dtb -o ./overlay/x_plus_ml.dtbo ./lopper_output/pl.dtsi

# Bake the amdxdna-shmem fragment (sentry mode) into overlay/x_plus_ml.dtbo,
# reusing mipi_dtbo's modified pl.dtsi when MIPI=1 or seeding fresh otherwise.
npu_fw_dtbo: $(NPU_FW_DTBO_DEPS)
	@echo "INFO: Baking amdxdna-shmem fragment into overlay/x_plus_ml.dtbo..."
	@test -f ./lopper_output/pl.dtsi || cp -f $(ABS_PATH)/_x/package/lopper_out_dtbo/pl.dtsi ./lopper_output/pl.dtsi
	cat $(COMMON_DIR)/amdxdna_shmem_fragment.dtsi >> ./lopper_output/pl.dtsi
	dtc -@ -O dtb -o ./overlay/x_plus_ml.dtbo ./lopper_output/pl.dtsi

# Give the codec its DMA translation, then recompile the overlay. Seeds
# pl.dtsi the same way npu_fw_dtbo does, since at MIPI=0 nothing has copied it
# yet. The script is idempotent, so pl.dtsi surviving between builds needs no
# guard here.
vcu2_dtbo: $(VCU2_DTBO_DEPS)
	@echo "INFO: Adding VCU2 dma-ranges to the overlay device tree..."
	@test -f ./lopper_output/pl.dtsi || cp -f $(ABS_PATH)/_x/package/lopper_out_dtbo/pl.dtsi ./lopper_output/pl.dtsi
	python3 $(COMMON_DIR)/update_vcu2_dtsi.py ./lopper_output/pl.dtsi --ddr-layout x1x4
	dtc -@ -O dtb -o ./overlay/x_plus_ml.dtbo ./lopper_output/pl.dtsi

package: _package $(DTBO_DEPS)
	mkdir -p $(OVLY_INSTALL_DIR)
	@echo "Installing overlay/ to $(OVLY_INSTALL_DIR) ..."
	cp -r $(ABS_PATH)/overlay $(OVLY_INSTALL_DIR)/

# ==========================================================================
# Clean
#
# IMAGE_PROCESSING_CFG is deliberately not removed. It is generated from
# image_processing_config.h, but it is also tracked, and it is the only
# tracked file this target would otherwise touch -- deleting it leaves the
# working tree reporting a file that was never edited. Its rule rebuilds it
# whenever the header is newer, so keeping it costs nothing.
# ==========================================================================
clean:
	rm -f $(IMAGE_PROCESSING_XO) \
	      $(ABS_PATH)/link/aie_wts_dma/aie/training-libadf.a
	rm -rf $(ABS_PATH)/_x $(ABS_PATH)/overlay $(ABS_PATH)/lopper_output \
	      $(ABS_PATH)/package.hw $(ABS_PATH)/sdtgen_output \
	      *.log *_summary analyzer_input .Xil .ipcache *.xclbin *.dtbo \
	      baremetal_metadata_link_ai_engine_0.cpp
	rm -rf $(LINK_DIR)/_x $(LINK_DIR)/*.log $(LINK_DIR)/.Xil $(LINK_DIR)/.ipcache \
	      $(LINK_OUTPUT) $(LINK_DIR)/*.summary

ultraclean: clean
	-$(MAKE) -C link/aie_wts_dma/aie clean
