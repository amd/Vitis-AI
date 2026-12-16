#!/bin/bash

#
# Copyright (C) 2025, Advanced Micro Devices, Inc. All rights reserved.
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
# Description:
#   Builds the complete reference design in a single step by running the
#   three build stages below, in order. The build stops at the first stage
#   that fails.
#
#   Stage 1: create_pfm_hw.sh (Vivado)
#     - Creates the Vivado design, then runs synthesis and implementation.
#     - Output (in the hw/ folder):
#         Fixed XSA       - contains boot.pdi; used by Yocto in stage 2.
#         Extensible XSA  - exposes platform ports; used by Vitis in stage 3.
#         System Device Tree (SDT)
#
#   Stage 2: create_pfm_sw.sh (Yocto)
#     - Builds the Linux software using the fixed XSA from stage 1.
#     - Output (in artifacts/amd/boot_images):
#         BOOT.bin        - boot image for the board.
#         Image           - Linux kernel image.
#         Root filesystem
#         sdk.sh          - cross-compilation SDK installer.
#     - These files boot Linux on the Arm A78 cores. They do not contain
#       the PL or AI Engine configuration, which is loaded at runtime
#       from the stage 3 overlay.
#
#   Stage 3: create_vitis_app.sh (Vitis)
#     - Builds the PL and AI Engine application using the extensible XSA
#       from stage 1 (Vitis linker, segmented configuration).
#     - Output (in artifacts/amd/boot_images/overlay):
#         PL and AI Engine PDI
#         Device tree overlay (DTBO)
#
# Usage:
#   source ./create_all_images.sh
#

# Directory containing this script. All stage scripts live next to it.
script_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd) || {
  return 1 2>/dev/null || exit 1
}

# Run each stage from the script directory. Stop immediately if a stage fails
for stage in create_pfm_hw.sh create_pfm_sw.sh create_vitis_app.sh; do
  (cd -- "$script_dir" && source "./$stage") || {
    rc=$?
    printf '%s failed (exit %d)\n' "$stage" "$rc" >&2
    return "$rc" 2>/dev/null || exit "$rc"
  }
done
