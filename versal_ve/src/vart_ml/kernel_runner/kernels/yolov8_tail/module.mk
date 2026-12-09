#
# Copyright 2026 Advanced Micro Devices Inc.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

# Build rules for the YOLOv8 detection tail kernel.  Included by
# kernel_runner/module.mk, which sets up the common -fPIC flag for all kernel
# objects and derives the final object lists.
#
# This file appends its sources to the KERNEL_{CXX,C}_SRCS lists and then
# adds kernel-specific flags on top of the common ones:
#
#   C kernel objects (plugin, neon, nms, parallel, common, profile)
#                                              → -O3 -mcpu=cortex-a72

YOLOV8_TAIL_DIR := kernel_runner/kernels/yolov8_tail

YOLOV8_TAIL_CXX_SRCS := $(wildcard $(YOLOV8_TAIL_DIR)/*.cpp)
YOLOV8_TAIL_C_SRCS   := $(wildcard $(YOLOV8_TAIL_DIR)/*.c)

KERNEL_CXX_SRCS += $(YOLOV8_TAIL_CXX_SRCS)
KERNEL_C_SRCS   += $(YOLOV8_TAIL_C_SRCS)

$(patsubst %.c,%.o,$(YOLOV8_TAIL_C_SRCS)): CFLAGS += -O3 -mcpu=cortex-a72
