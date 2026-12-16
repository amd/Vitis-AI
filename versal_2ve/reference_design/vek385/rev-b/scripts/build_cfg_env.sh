#!/bin/bash
#
# Copyright (C) 2026, Advanced Micro Devices, Inc. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#
# build_cfg_env.sh - shared build-configuration resolver and validator for the
# vek385 rev-b reference design.
#
# SOURCE this file (do not execute it) from shell build entry points:
#     source "<design_root>/scripts/build_cfg_env.sh"
#
# It reads build.cfg, applies defaults, VALIDATES the selected combination, and
# exports the resolved switches (FMC_CARD, NPU_FW, MIPI, DDR_LAYOUT) so the
# whole flow (hw platform, vitis_prj, sw) sees one consistent configuration.
#
# build.cfg is the single source of truth: its values win over the inherited
# environment; the hard-coded defaults here apply only when build.cfg is missing
# or omits a key. Callers may preset BUILD_CFG to point at a specific build.cfg;
# otherwise it defaults to build.cfg in the design root (one level up from here).

# Resolve build.cfg location (caller may preset BUILD_CFG).
: "${BUILD_CFG:=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/build.cfg}"
if [ -f "$BUILD_CFG" ]; then
  # shellcheck disable=SC1090
  source "$BUILD_CFG"
fi

# Defaults (only used when build.cfg omits the key).
export FMC_CARD=${FMC_CARD:-96716A}
export NPU_FW=${NPU_FW:-0}
export MIPI=${MIPI:-0}
export DDR_LAYOUT=${DDR_LAYOUT:-x1x4}

# _bcfg_fail: print an error message. The caller then aborts at script scope
# (a 'return' inside this helper would only unwind the helper, not the script).
_bcfg_fail() { echo "ERROR: [build.cfg] $*" >&2; }

# Validate DDR_LAYOUT. Rev-B supports only x1x4. The 'return 1 2>/dev/null ||
# exit 1' runs at script scope so a bad config aborts the sourcing caller
# (return when sourced, exit when run).
if [ "$DDR_LAYOUT" != "x1x4" ]; then
  _bcfg_fail "DDR_LAYOUT='$DDR_LAYOUT' is invalid (only 'x1x4' is supported)"
  return 1 2>/dev/null || exit 1
fi

echo "INFO: [build.cfg] DDR_LAYOUT=${DDR_LAYOUT} MIPI=${MIPI} NPU_FW=${NPU_FW} FMC_CARD=${FMC_CARD}"
