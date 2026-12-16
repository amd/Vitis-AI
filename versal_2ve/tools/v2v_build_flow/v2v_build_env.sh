#!/bin/bash
#
# Copyright (C) 2026, Advanced Micro Devices, Inc. All rights reserved.
#
# SPDX-License-Identifier: Apache-2.0
#
# Source this before running the VMA scripts.
# Leave VITIS_PRJ_PATH and SW_DIR_PATH unset to keep the default, one folder outside the XSA directory.

source /path/to/Vitis/settings64.sh
# VIVADO patches path, colon-separated (AR000040517 and AR000040616).
#export XILINX_PATH=
# YOCTO_TMP_DIR path needs to be set to local path, if you are building from NFS mounted path. Otherwise, leave it unset.
#export YOCTO_TMP_DIR=
# Set when Vivado or Vitis needs a license file or a license server. Leave it unset to use the one already in your shell.
#export XILINXD_LICENSE_FILE=

# VITIS_PRJ path
export VITIS_PRJ_PATH=
# SW_DIR path
export SW_DIR_PATH=
