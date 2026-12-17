#!/usr/bin/env bash
# ===========================================================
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
# ===========================================================
###############################################################################
# package_vitis_app.sh  (EDF flow — Vitis 2026.1, shared by every non-segmented board)
#
# Package stage (make package), after link_vitis_app.sh and create_pfm_sw.sh:
#  1. check inputs (LINK_XSA, ZOCL_DTB, EDF_UBOOT, EDF_ATF; + EDF_FSBL, EDF_PMUFW on ZynqMP)
#  2. package (LINK_XSA -> XCLBIN, BOOT.BIN):
#       Versal : v++ -p
#       ZynqMP : xclbinutil mem-patch + bootgen (v++ -p cannot package a raw XSA there,
#                see vitis_prj/README.md)
#  3. validate artifacts (XCLBIN, BOOT.BIN)
#
# Requires (from link_vitis_app.sh):
#   LINK_XSA — linked XSA
# Requires (from create_pfm_sw.sh or env):
#   ZOCL_DTB, EDF_UBOOT, EDF_ATF   (+ EDF_FSBL, EDF_PMUFW when ZYNQMP=1 in board.env)
#
# Exports: XCLBIN, BOOT_BIN
###############################################################################

BOARD_ROOT="${BOARD_ROOT:-$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)}"  # run only in script directory
VITIS_SETTINGS="${VITIS_SETTINGS:-}"

PROJECT_NAME="${PROJECT_NAME:-example_design}"
VITIS_PRJ="${BOARD_ROOT}/vitis_prj"
PACKAGE_DIR="${VITIS_PRJ}/package"
LINK_DIR="${VITIS_PRJ}/link"
LINK_XSA="${LINK_XSA:-${LINK_DIR}/${PROJECT_NAME}_link.xsa}"
XCLBIN="${PACKAGE_DIR}/hw_outputs/x_plus_ml.xclbin"
BOOT_BIN="${PACKAGE_DIR}/hw_outputs/BOOT.BIN"

# ZYNQMP (board.env): bootgen BIF needs FSBL + PMU firmware on top of ATF / u-boot / dtb.
[ -f "${BOARD_ROOT}/board.env" ] && source "${BOARD_ROOT}/board.env"
BOOT_VARS="ZOCL_DTB EDF_UBOOT EDF_ATF${ZYNQMP:+ EDF_FSBL EDF_PMUFW}"

_va_info() { printf '\033[0;34m[app]\033[0m %s\n' "$*"; }
_va_ok()   { printf '\033[0;32m[app]\033[0m %s\n' "$*"; }
_va_warn() { printf '\033[1;33m[app]\033[0m %s\n' "$*"; }
_va_err()  { printf '\033[0;31m[app]\033[0m %s\n' "$*" >&2; }

_va_check_inputs() {
    if ! command -v v++ >/dev/null 2>&1 || ! command -v xclbinutil >/dev/null 2>&1; then
        if [ -n "${VITIS_SETTINGS}" ]; then
            [ -f "${VITIS_SETTINGS}" ] || { _va_err "Vitis settings not found: ${VITIS_SETTINGS}"; return 1; }
            source "${VITIS_SETTINGS}"
        fi
    fi
    command -v v++ >/dev/null 2>&1        || { _va_err "v++ not on PATH — source <Vitis>/settings64.sh"; return 1; }
    command -v xclbinutil >/dev/null 2>&1 || { _va_err "xclbinutil not on PATH — source <Vitis>/settings64.sh"; return 1; }

    [ -f "${LINK_XSA}" ] || { _va_err "LINK_XSA missing: ${LINK_XSA} — run link_vitis_app.sh first"; return 1; }

    if [ -n "${ZYNQMP:-}" ]; then
        command -v bootgen >/dev/null 2>&1 || { _va_err "bootgen not on PATH — source <Vitis>/settings64.sh"; return 1; }
    fi

    local _v
    for _v in ${BOOT_VARS}; do
        [ -n "${!_v:-}" ] || { _va_err "${_v} not set — run create_pfm_sw.sh first"; return 1; }
        [ -f "${!_v}" ]   || { _va_err "${_v} missing: ${!_v}"; return 1; }
    done
    _va_ok "inputs OK (LINK_XSA, ZOCL_DTB, EDF boot assets)"
}


_va_build_package() {
    _va_info "Running make package (EDF package) ..."
    local _zynqmp_args=()
    [ -z "${ZYNQMP:-}" ] || _zynqmp_args=(EDF_FSBL="${EDF_FSBL}" EDF_PMUFW="${EDF_PMUFW}")
    make -C "${VITIS_PRJ}" package \
        ZOCL_DTB="${ZOCL_DTB}" \
        "${_zynqmp_args[@]}" \
        EDF_UBOOT="${EDF_UBOOT}" \
        EDF_ATF="${EDF_ATF}" \
        || { _va_err "make package failed"; return 1; }
    _va_ok "make package completed successfully"
}

# Verify all artifacts exist
_va_validate_artifacts() {
    _va_info "Validating build artifacts ..."
    [ -f "${XCLBIN}" ]   && _va_ok " XCLBIN     = ${XCLBIN}"   || { _va_err "XCLBIN not found: ${XCLBIN}"; return 1; }
    [ -f "${BOOT_BIN}" ] && _va_ok " BOOT.BIN   = ${BOOT_BIN}" || { _va_err "BOOT.BIN not found: ${BOOT_BIN}"; return 1; }
}

###############################################################################
main_app() {
    _va_check_inputs      || return 1
    _va_build_package     || return 1
    _va_validate_artifacts || return 1

    export XCLBIN BOOT_BIN
    _va_ok "Vitis package stage complete."
}

main_app
