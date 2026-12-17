#!/bin/bash

#
# Copyright (C) 2024, Advanced Micro Devices, Inc. All rights reserved.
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
#   Top-level build orchestrator for the AMD-EDF 2026.1 image (shared by every board;
#   board specifics come from board.env).
#
#   Stage order:
#     0. ResNet50 snapshot generation via docker (skippable with SKIP_SNAPSHOT=1)
#     1. create_pfm_hw.sh     — Vivado XSA
#     2. link_vitis_app.sh    — v++ link -> LINK_XSA (+ post-link fpga_info)
#     3. create_pfm_sw.sh     — EDF/Yocto: device-tree, BOOT assets, WIC
#     4. package_vitis_app.sh — package -> mem-patched xclbin + BOOT.BIN
#        (segmented designs: `make package` -> xclbin + overlay PDI + DTBO instead)
#     5. image_assemble.sh    — wic cp onto the WIC -> OUTPUT_WIC
#
# Required env:
#   NPU_IP         — from npu_ip/settings.sh (sourced below if present)
#   XILINX_VITIS   — Vitis installation path (segmented designs)
#

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Source NPU IP settings (sets NPU_IP, NPU_IP2, NB_DDRS, ENABLE_NPU_TAIL, NPU_TAIL).
# <family>/npu_ip is a symlink into versal_ve/npu_ip; settings.sh derives the IP family
# from the *logical* path, so sourcing it through the board's own family selects its IPs.
NPU_SETTINGS="${SCRIPT_DIR}/../../npu_ip/settings.sh"
[ -f "${NPU_SETTINGS}" ] && source "${NPU_SETTINGS}"

# main_image() wraps all stages so `return` on error works whether this file
# is sourced (interactive / Makefile `source ./create_image.sh`) or executed
# as a subprocess (e.g. LSF `bsub bash create_image.sh`) — top-level `return`
# outside a function is a no-op in the latter case and silently keeps going,
# which is how a failed stage was previously masked all the way through to a
# "successful" but broken image_assemble.sh run.
main_image() {
    # Stage 0: ResNet50 TF2 snapshot generation (docker) — one per NPU target
    VITISAI_ROOT="${VITISAI_ROOT:-$(cd "${SCRIPT_DIR}/../.." && pwd)}"
    if [ -n "${SKIP_SNAPSHOT:-}" ]; then
        echo "[image] SKIP_SNAPSHOT set — skipping ResNet50 snapshot generation"
    fi
    for _npu_target in ${NPU_IP:-} ${NPU_IP2:-}; do
        [ -n "${SKIP_SNAPSHOT:-}" ] && continue
        [ -z "${_npu_target}" ] && continue
        _snapshot_dir="${SCRIPT_DIR}/snapshot.${_npu_target}.resnet50.TF"
        if [ -d "${_snapshot_dir}" ]; then
            echo "[image] ResNet50 snapshot already exists for ${_npu_target}: ${_snapshot_dir}"
            continue
        fi
        echo "[image] Generating ResNet50 TF2 snapshot for ${_npu_target} ..."
        (
            cd "${VITISAI_ROOT}"
            ./docker/run.bash --acceptLicense -- /bin/bash -c \
                "source npu_ip/settings.sh ${_npu_target} && \
                 cd examples/python_examples/batcher && \
                 VAISW_SNAPSHOT_DIRECTORY=${_snapshot_dir} \
                 ./run_classification.sh -f tensorflow2 -n resnet50 --batchSizePerCore 1"
        ) || { echo "[image] ERROR: ResNet50 snapshot generation failed for ${_npu_target}"; return 1; }
        echo "[image] ResNet50 snapshot done: ${_snapshot_dir}"
    done

    # Stage 1: Vivado XSA
    source "${SCRIPT_DIR}/create_pfm_hw.sh" || return 1

    # Stage 2: v++ link, before SW so the rootfs bakes the post-link fpga_info
    source "${SCRIPT_DIR}/link_vitis_app.sh" || return 1

    # Stage 3: EDF/Yocto SW — device-tree (ZOCL_DTB), BOOT assets, WIC (+ ZOCL_DTSI, segmented)
    source "${SCRIPT_DIR}/create_pfm_sw.sh" || return 1

    # Stage 4: package -> mem-patched xclbin + BOOT.BIN (segmented: xclbin + PDI + DTBO)
    if [ -n "${SEGMENTED_FLOW:-}" ]; then
        [ -n "${ZOCL_DTSI:-}" ] || { echo "[image] ERROR: ZOCL_DTSI not set after create_pfm_sw.sh"; return 1; }
        [ -f "${ZOCL_DTSI}" ]   || { echo "[image] ERROR: ZOCL_DTSI missing: ${ZOCL_DTSI}"; return 1; }
        echo "[image] Running v++ package..."
        ( . "${HW_VITIS_SETTINGS}" && make -C "${SCRIPT_DIR}/vitis_prj" package ZOCL_DTSI="${ZOCL_DTSI}" ) \
            || { echo "[image] ERROR: v++ package failed"; return 1; }
        echo "[image] v++ package complete."
    else
        source "${SCRIPT_DIR}/package_vitis_app.sh" || return 1
    fi

    # Stage 5: Assemble — wic cp the boot artifacts + snapshots -> OUTPUT_WIC
    source "${SCRIPT_DIR}/image_assemble.sh" || return 1
}

main_image
