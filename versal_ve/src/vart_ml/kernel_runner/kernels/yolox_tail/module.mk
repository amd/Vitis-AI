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

# Build rules for the YOLOX detection tail kernel (decode + NMS).  Included by
# kernel_runner/module.mk, which sets up the common -fPIC flag for all kernel
# objects and derives the final object lists.
#
# This file appends its sources to the KERNEL_{CXX,C}_SRCS lists and then
# adds kernel-specific flags on top of the common ones:
#
#   C kernel objects (plugin, decode, nms, parallel, common)
#                                              → -O3 -mcpu=cortex-a72

YOLOX_TAIL_DIR := kernel_runner/kernels/yolox_tail

YOLOX_TAIL_CXX_SRCS := $(wildcard $(YOLOX_TAIL_DIR)/*.cpp)
YOLOX_TAIL_C_SRCS   := $(wildcard $(YOLOX_TAIL_DIR)/*.c)

KERNEL_CXX_SRCS += $(YOLOX_TAIL_CXX_SRCS)
KERNEL_C_SRCS   += $(YOLOX_TAIL_C_SRCS)

$(patsubst %.c,%.o,$(YOLOX_TAIL_C_SRCS)): CFLAGS += -O3 -mcpu=cortex-a72
