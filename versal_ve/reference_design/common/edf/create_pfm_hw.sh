#!/bin/bash
set -euo pipefail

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
# Shared by every AMD-EDF board. The board directory name is derived below; everything
# else board-specific comes from board.env.
#
#   Stage order:
#     1. Copy fpga_info_*.txt from the NPU IP
#     2. Vivado XSA (make -C hw all) -> HW_XSA   — skipped if already present
#

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BOARD="$(basename "${SCRIPT_DIR}")"

# Neutral name for the later stages, plus the legacy <BOARD>_ROOT (ZCU104_ROOT, VEK280_ROOT,
# VRK160_ROOT) that the still-per-board scripts of the other families expect.
export BOARD_ROOT="${SCRIPT_DIR}"
export "${BOARD^^}_ROOT=${SCRIPT_DIR}"

# npu_ip/settings.sh normally exports VAISW_HOME; this is only the standalone fallback.
# Resolve <family>/npu_ip through its symlink (-P) and take the parent, so it lands on the
# family that actually holds the IP artifacts (versal_ve) rather than on the family the board
# lives under — zynq/npu_ip and versal_rf/npu_ip are symlinks into versal_ve/npu_ip.
VAISW_HOME="${VAISW_HOME:-$(dirname "$(cd "${SCRIPT_DIR}/../../npu_ip" && pwd -P)")}"
export VAISW_HOME
PROJECT_NAME="${PROJECT_NAME:-example_design}"
export PROJECT_NAME

_hw_info() { printf '\033[0;34m[hw ]\033[0m %s\n' "$*"; }
_hw_ok()   { printf '\033[0;32m[hw ]\033[0m %s\n' "$*"; }
_hw_err()  { printf '\033[0;31m[hw ]\033[0m %s\n' "$*" >&2; }

# Run make with the Vitis environment when board.env asked for it. The settings are sourced
# in a subshell so they never leak into the later stages; boards that leave
# HW_VITIS_SETTINGS unset get a plain make, exactly as before.
_hw_make() {
    if [ -n "${HW_VITIS_SETTINGS:-}" ]; then
        [ -f "${HW_VITIS_SETTINGS}" ] || { _hw_err "HW_VITIS_SETTINGS not found: ${HW_VITIS_SETTINGS}"; return 1; }
        ( . "${HW_VITIS_SETTINGS}" && make "$@" )
    else
        make "$@"
    fi
}

# main_hw() wraps the stages so `return` on error works whether this file is
# sourced (interactive / Makefile `source ./create_image.sh`) or executed as
# a subprocess (e.g. LSF `bsub bash create_image.sh`) — top-level `return`
# outside a function is a no-op in the latter case and silently keeps going.
main_hw() {
    # Board-specific values. HW_VITIS_SETTINGS is optional.
    [ -f "${SCRIPT_DIR}/board.env" ] || { _hw_err "missing ${SCRIPT_DIR}/board.env"; return 1; }
    # shellcheck source=/dev/null
    source "${SCRIPT_DIR}/board.env"

    # Step 1: NPU IP bitstream info
    # The NPU_IP2 block is a no-op on single-NPU boards, where NPU_IP2 is never set.
    if [ -n "${NPU_IP:-}" ]; then
        rm -f "${SCRIPT_DIR}"/fpga_info_*.txt
        \cp "${VAISW_HOME}/npu_ip/${NPU_IP}"/fpga_info_*.txt "${SCRIPT_DIR}/" \
            || { _hw_err "fpga_info copy failed for NPU_IP=${NPU_IP}"; return 1; }
        if [ -n "${NPU_IP2:-}" ]; then
            \cp "${VAISW_HOME}/npu_ip/${NPU_IP2}"/fpga_info_*.txt "${SCRIPT_DIR}/" \
                || { _hw_err "fpga_info copy failed for NPU_IP2=${NPU_IP2}"; return 1; }
        fi
        _hw_ok "fpga_info staged for NPU_IP=${NPU_IP}"
    else
        _hw_err "NPU_IP not set — source npu_ip/settings.sh before running this stage"; return 1
    fi

    # Step 2: Vivado XSA (make all)
    export HW_XSA="${SCRIPT_DIR}/hw/${PROJECT_NAME}_pfm.xsa"
    if [ -f "${HW_XSA}" ]; then
        _hw_ok "HW_XSA already present — skipping Vivado build."
        _hw_info "  HW_XSA = ${HW_XSA}"
    else
        _hw_info "Building platform XSA (Vivado)..."
        _hw_make -C "${SCRIPT_DIR}/hw" all || { _hw_err "Vivado XSA build failed"; return 1; }
        [ -f "${HW_XSA}" ] || { _hw_err "HW_XSA not found: ${HW_XSA}"; return 1; }
        _hw_ok "Vivado XSA complete."
        _hw_info "  HW_XSA = ${HW_XSA}"
    fi

    _hw_ok "HW stage complete."
}

main_hw
