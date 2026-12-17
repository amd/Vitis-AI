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
# link_vitis_app.sh  (EDF flow — Vitis 2026.1, shared by every board)
#
# v++ link (HW_XSA -> LINK_XSA). Runs before create_pfm_sw.sh: IP link hooks may
# rewrite vitis_prj/package_ip/fpga_info_*.txt, which the rootfs then bakes.
#
# Requires: HW_XSA (from create_pfm_hw.sh)
# Exports : LINK_XSA
###############################################################################

BOARD_ROOT="${BOARD_ROOT:-$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)}"  # run only in script directory

PROJECT_NAME="${PROJECT_NAME:-example_design}"
VITIS_PRJ="${BOARD_ROOT}/vitis_prj"
LINK_XSA="${LINK_XSA:-${VITIS_PRJ}/link/${PROJECT_NAME}_link.xsa}"
HW_XSA="${HW_XSA:-${BOARD_ROOT}/hw/${PROJECT_NAME}_pfm.xsa}"

_lk_info() { printf '\033[0;34m[lnk]\033[0m %s\n' "$*"; }
_lk_ok()   { printf '\033[0;32m[lnk]\033[0m %s\n' "$*"; }
_lk_err()  { printf '\033[0;31m[lnk]\033[0m %s\n' "$*" >&2; }

_lk_check_inputs() {
    if [ -n "${HW_VITIS_SETTINGS:-}" ]; then
        [ -f "${HW_VITIS_SETTINGS}" ] || { _lk_err "HW_VITIS_SETTINGS not found: ${HW_VITIS_SETTINGS}"; return 1; }
    else
        command -v v++ >/dev/null 2>&1 || { _lk_err "v++ not on PATH — source <Vitis>/settings64.sh"; return 1; }
    fi
    [ -f "${HW_XSA}" ] || { _lk_err "HW_XSA missing: ${HW_XSA} — run create_pfm_hw.sh first"; return 1; }
    _lk_ok "HW_XSA = ${HW_XSA}"
}

_lk_build_link() {
    _lk_info "Running make link (v++ link) ..."
    if [ -n "${HW_VITIS_SETTINGS:-}" ]; then
        ( . "${HW_VITIS_SETTINGS}" && make -C "${VITIS_PRJ}" link )
    else
        make -C "${VITIS_PRJ}" link
    fi || { _lk_err "make link failed"; return 1; }
    [ -f "${LINK_XSA}" ] || { _lk_err "LINK_XSA not found after link: ${LINK_XSA}"; return 1; }
    _lk_ok "LINK_XSA = ${LINK_XSA}"
}

###############################################################################
main_link() {
    _lk_check_inputs || return 1
    _lk_build_link   || return 1
    export LINK_XSA
    _lk_ok "Vitis link stage complete."
}

main_link
