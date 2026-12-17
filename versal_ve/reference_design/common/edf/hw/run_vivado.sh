#!/bin/bash

# ===========================================================
# Copyright(C) 2025-2026 Advanced Micro Devices Inc.  All Rights Reserved.
# ===========================================================

# Generate the platform XSA. CHIP_PART and BOARD_PART come from the board's board.env.
set -o pipefail
ABS_PATH=$(pwd)
# shellcheck source=/dev/null
source "$(dirname "${BASH_SOURCE[0]}")/../board.env" || exit 1
: "${CHIP_PART:?board.env must set CHIP_PART}"
: "${BOARD_PART:?board.env must set BOARD_PART}"
export PROJECT_NAME="${PROJECT_NAME:-example_design}" CHIP_PART BOARD_PART

echo '# Hardware platform generation is started...'
vivado -mode tcl -source create_platform.tcl >> $ABS_PATH/cmd.log
if [ $? != 0 ]; then tail $ABS_PATH/cmd.log && exit 1; fi
echo '# Hardware platform generation is completed...'
