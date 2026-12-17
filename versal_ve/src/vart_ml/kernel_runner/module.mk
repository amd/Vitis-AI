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


# Build rules for kernel_runner/, which produces libkernel_runner.so: the
# CPU (NEON) kernels that replace ONNX Runtime for nodes whose snapshot
# carries a neon_kernel.json sidecar.  Built and linked like onnx_runner:
# vart_ml_runner links against it with -lkernel_runner.
#
# kernel_runner/ is always compiled when building via this Makefile: the
# Embedded Makefile system runs exclusively inside the ARM Docker container,
# so there is no need to guard against non-ARM hosts here.  The CMake build
# used for the x86 SW stack has its own arch guard in CMakeLists.txt.
#
# Each kernel subfolder ships its own module.mk that appends its sources to
# KERNEL_CXX_SRCS / KERNEL_C_SRCS and declares its own per-target compiler
# flags (e.g. -O3 -mcpu=cortex-a72 for NEON kernels).  Object lists are
# derived after all subfolder module.mks have been included, so the common
# flag rules at the bottom of this file apply to every object.

KERNEL_LIB    := libkernel_runner.so
KERNEL_TARGET := kernel_runner/$(KERNEL_LIB)
TARGETS       += $(KERNEL_TARGET)

KERNEL_DIR := kernel_runner

# Top-level sources, shared by all kernels: kernel_runner.cpp (the public C
# API of kernel_runner.h, dispatching to kernels by sidecar name) and
# neon_json.cpp (sidecar reader for the C kernels; C++ wrapping nlohmann
# behind an extern "C" API).
KERNEL_CXX_SRCS := $(wildcard $(KERNEL_DIR)/*.cpp)
KERNEL_C_SRCS   := $(wildcard $(KERNEL_DIR)/*.c)

# ---- per-kernel subfolders ------------------------------------------------
# Every kernel_runner/kernels/<kernel>/module.mk; kernels register themselves with
# REGISTER_KERNEL (kernel_plugin.h), so adding one touches no shared file.
include $(wildcard kernel_runner/kernels/*/module.mk)
# ---------------------------------------------------------------------------

# Derive object lists after all subfolders have contributed their sources.
KERNEL_CXX_OBJS := $(patsubst %.cpp,%.o,$(KERNEL_CXX_SRCS))
KERNEL_C_OBJS   := $(patsubst %.c,%.o,$(KERNEL_C_SRCS))
KERNEL_OBJS     := $(KERNEL_CXX_OBJS) $(KERNEL_C_OBJS)

KERNEL_DEPS := $(KERNEL_OBJS:.o=.d)
-include $(KERNEL_DEPS)

# Common flags for all kernel objects. Kernel-specific optimisation flags
# are added by the individual subfolder module.mks above.
# kernel_runner.h takes vart::NpuTensorInfo from vart_ml_runner/ (header
# only; nothing from libvart_ml_runner is linked, which --no-undefined enforces).
$(KERNEL_CXX_OBJS): CXXFLAGS += -fPIC
$(KERNEL_C_OBJS):   CFLAGS   += -fPIC

# --no-undefined is passed in the recipe, not as a target-specific LDFLAGS:
# those are inherited by prerequisites, and libutils.so (built as one) is
# meant to leave vart_ml_vprintf undefined.
$(KERNEL_TARGET): LDFLAGS += -shared
$(KERNEL_TARGET): LDLIBS  := -lutils -lm -lpthread
$(KERNEL_TARGET): $(utils_TARGET)
$(KERNEL_TARGET): $(KERNEL_OBJS)
	$(CXX) $(LDFLAGS) -Wl,--no-undefined $(KERNEL_OBJS) $(LDLIBS) -o $@

install: install-kernel-lib

install-kernel-lib:
	install -D $(KERNEL_TARGET) $(DESTDIR)$(PREFIX)/lib/$(KERNEL_LIB)
