#******************************************************************************
# Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#******************************************************************************
#
# Shared image_processing preprocessing PL-kernel recipe, included by the
# unified vitis_prj/Makefile (GMIO weight-delivery path).
# Keeping the kernel sources, the 300 MHz compile flags and the
# config-generation step in one place stops them from drifting (they build the
# identical .xo from the identical shared vitis_kernels source).
#
# The including flow MUST define these variables before `include`:
#   ABS_PATH    - vitis_prj/ root ($(shell pwd -P) from the Makefile)
#   TARGET      - v++ target (hw / hw_emu)
#   IP_PLATFORM - extensible platform XSA ($(PFM))
#
# It provides IMAGE_PROCESSING_XO / _CFG / _SRCS / _FLAGS and the rules to
# build them.

VITIS_KERNELS_PATH        := $(ABS_PATH)/../../../../../vitis_kernels/pl
VITIS_KERNELS_CONFIG_PATH := $(ABS_PATH)/vitis_kernels_config
IMAGE_PROCESSING_XO  := $(VITIS_KERNELS_CONFIG_PATH)/image_processing/image_processing.xo
IMAGE_PROCESSING_CFG := $(VITIS_KERNELS_CONFIG_PATH)/image_processing/image_processing.cfg
IMAGE_PROCESSING_SRCS := $(VITIS_KERNELS_PATH)/image_processing/src/image_processing.cpp \
	$(VITIS_KERNELS_PATH)/image_processing/src/v_hresampler.cpp \
	$(VITIS_KERNELS_PATH)/image_processing/src/v_hscaler.cpp \
	$(VITIS_KERNELS_PATH)/image_processing/src/v_dma.cpp \
	$(VITIS_KERNELS_PATH)/image_processing/src/v_csc.cpp \
	$(VITIS_KERNELS_PATH)/image_processing/src/v_vresampler.cpp \
	$(VITIS_KERNELS_PATH)/image_processing/src/v_vscaler.cpp
IMAGE_PROCESSING_FLAGS := --kernel image_processing \
	-I$(VITIS_KERNELS_CONFIG_PATH)/image_processing \
	-I$(VITIS_KERNELS_PATH)/image_processing/src/hls

$(IMAGE_PROCESSING_XO): $(IMAGE_PROCESSING_SRCS) | $(IMAGE_PROCESSING_CFG)
	@echo "Building image_processing.xo"
	v++ --platform $(IP_PLATFORM) -t $(TARGET) -s $(IMAGE_PROCESSING_FLAGS) -c -o $@ $^ --freqhz 300MHz

$(IMAGE_PROCESSING_CFG): $(VITIS_KERNELS_CONFIG_PATH)/image_processing/image_processing_config.h
	bash $(VITIS_KERNELS_PATH)/image_processing/create_imgproc_config.sh $^
	mv image_processing.cfg $@
