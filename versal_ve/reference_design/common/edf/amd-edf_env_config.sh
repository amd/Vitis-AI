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
# amd-edf_env_config.sh  (AMD-EDF — shared board layer generator)
#
# Generates the committed AMD-EDF BSP layer sw/yocto/meta-<board>/ (DT bbappend, u-boot
# SD bootcmd, kernel module autoload, 2-part MBR WKS).
#
# The AI stack (vart, x-plus-ml, vartml-sw, onnxruntime, mipso-udev) is NOT generated: it
# is the hand-maintained, board-independent ../common/edf/yocto/meta-vitis-ai/ layer.
#
# Board specifics vs. the Versal layers:
#   - the kernel load address is KERNEL_LOAD_ADDR from board.env
#   - the SD slot index is MMC_DEV from board.env (mmc 0 / /dev/mmcblk0 on VEK280, mmc 1 /
#     /dev/mmcblk1 on TE0950); it must match the root= in the board's NPU dtsi
#
# Run once to (re)generate; commit script + sw/yocto/ together.
#   ./amd-edf_env_config.sh
###############################################################################
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"   # the board directory
BOARD="$(basename "${SCRIPT_DIR}")"
PLATFORM_SW="${SCRIPT_DIR}/sw"
LAYER_DIR="${PLATFORM_SW}/yocto/meta-${BOARD}"

# Board-specific values: BOARD_MACHINE, SOC_MACHINE, NPU_DTSI, KERNEL_LOAD_ADDR, MMC_DEV.
[ -f "${SCRIPT_DIR}/board.env" ] || { echo "missing ${SCRIPT_DIR}/board.env" >&2; exit 1; }
# shellcheck source=/dev/null
source "${SCRIPT_DIR}/board.env"
: "${BOARD_MACHINE:?board.env must set BOARD_MACHINE}"
: "${NPU_DTSI:?board.env must set NPU_DTSI}"
: "${KERNEL_LOAD_ADDR:?board.env must set KERNEL_LOAD_ADDR}"
: "${MMC_DEV:?board.env must set MMC_DEV}"

info() { printf '\033[0;34m[INFO]\033[0m %s\n' "$*"; }
ok()   { printf '\033[0;32m[ OK ]\033[0m %s\n' "$*"; }
die()  { printf '\033[0;31m[FAIL]\033[0m %s\n' "$*" >&2; exit 1; }

###############################################################################
# meta-${BOARD}: conf/layer.conf
###############################################################################
gen_layer_conf() {
    info "meta-${BOARD}: conf/layer.conf"
    mkdir -p "${LAYER_DIR}/conf"
    cat > "${LAYER_DIR}/conf/layer.conf" <<LAYERCONF
BBPATH .= ":\${LAYERDIR}"

BBFILES += "\${LAYERDIR}/recipes-*/*/*.bb \\
            \${LAYERDIR}/recipes-*/*/*.bbappend"

BBFILE_COLLECTIONS += "meta-${BOARD}"
BBFILE_PATTERN_meta-${BOARD} = "^\${LAYERDIR}/"
BBFILE_PRIORITY_meta-${BOARD} = "6"

LAYERDEPENDS_meta-${BOARD} = "core"
LAYERSERIES_COMPAT_meta-${BOARD} = "scarthgap"
LAYERCONF
    ok "meta-${BOARD}: layer.conf"
}

###############################################################################
# meta-${BOARD}: recipes-bsp/device-tree/device-tree.bbappend
#   Declares \${NPU_DTSI} inclusion. The actual file is placed by
#   create_pfm_sw.sh::_sw_place_dtsi() at build time.
###############################################################################
gen_device_tree() {
    info "meta-${BOARD}: recipes-bsp/device-tree/device-tree.bbappend"
    local d="${LAYER_DIR}/recipes-bsp/device-tree"
    mkdir -p "${d}/files"

    cat > "${d}/device-tree.bbappend" <<BBAPPEND
FILESEXTRAPATHS:prepend := "\${THISDIR}/files:"
EXTRA_DT_INCLUDE_FILES:linux += "${NPU_DTSI}"
BBAPPEND
    ok "meta-${BOARD}: device-tree.bbappend"
}

###############################################################################
# meta-${BOARD}: recipes-bsp/u-boot/
#   The SD slot enumerates as mmc ${MMC_DEV} in u-boot and /dev/mmcblk${MMC_DEV} in Linux —
#   the root device (root=/dev/mmcblk${MMC_DEV}p2). MMC_DEV comes from board.env.
#
#   bootcmd reads the kernel command line back out of /chosen (where
#   the NPU dtsi put it: console, cma=512M, cpuidle.off=1,
#   uio_pdrv_genirq.of_id=generic-uio) and only appends the root= device, so the
#   dtsi stays the single source of truth for the other arguments.
#   KERNEL_LOAD_ADDR comes from board.env (UBOOT_LOADADDRESS for the machine).
###############################################################################
gen_uboot() {
    info "meta-${BOARD}: recipes-bsp/u-boot/"
    local d="${LAYER_DIR}/recipes-bsp/u-boot/files"
    mkdir -p "${d}"

    cat > "${LAYER_DIR}/recipes-bsp/u-boot/u-boot-xlnx_%.bbappend" <<UBOOTBB
FILESEXTRAPATHS:prepend:${BOARD_MACHINE} := "\${THISDIR}/files:"
SRC_URI:append:${BOARD_MACHINE} = " file://bootcmd-${BOARD}-sd.cfg"
UBOOTBB

    cat > "${d}/bootcmd-${BOARD}-sd.cfg" <<BOOTCMD
CONFIG_BOOTCOMMAND="fdt addr \$fdtcontroladdr; fdt get value bootargs /chosen bootargs; setenv bootargs \$bootargs root=/dev/mmcblk${MMC_DEV}p2 rw rootwait; fatload mmc ${MMC_DEV}:1 ${KERNEL_LOAD_ADDR} Image; booti ${KERNEL_LOAD_ADDR} - \$fdtcontroladdr"
BOOTCMD
    ok "meta-${BOARD}: u-boot-xlnx_%.bbappend + bootcmd-${BOARD}-sd.cfg"
}

###############################################################################
# meta-${BOARD}: recipes-kernel/linux/linux-xlnx_%.bbappend
#   MODULE_DEVICE_TABLE was removed from uio_pdrv_genirq.c in linux-xlnx 6.18.0
#   (commit 47625846727b) — the module no longer auto-loads via udev aliases.
#   KERNEL_MODULE_AUTOLOAD writes /etc/modules-load.d/uio_pdrv_genirq.conf
#   into the rootfs during linux-xlnx do_package (kernel-module-split.bbclass).
###############################################################################
gen_kernel() {
    info "meta-${BOARD}: recipes-kernel/linux/linux-xlnx_%.bbappend"
    local d="${LAYER_DIR}/recipes-kernel/linux"
    mkdir -p "${d}"

    cat > "${d}/linux-xlnx_%.bbappend" <<KERNELBB
KERNEL_MODULE_AUTOLOAD:append:${BOARD_MACHINE} = " uio_pdrv_genirq"
KERNELBB
    ok "meta-${BOARD}: linux-xlnx_%.bbappend"
}

###############################################################################
# meta-${BOARD}: recipes-core/uio-npu-conf
#   modprobe option + modules-load entry for uio_pdrv_genirq (generic-uio).
###############################################################################
gen_uio_conf() {
    info "meta-${BOARD}: recipes-core/uio-npu-conf"
    local d="${LAYER_DIR}/recipes-core/uio-npu-conf"
    mkdir -p "${d}/files"

    cat > "${d}/files/uio-npu.conf" <<'UIOCONF'
options uio_pdrv_genirq of_id=generic-uio
UIOCONF

    cat > "${d}/files/uio-npu-load.conf" <<'UIOLOAD'
uio_pdrv_genirq
UIOLOAD

    cat > "${d}/uio-npu-conf_1.0.bb" <<'UIOBB'
SUMMARY = "Configure uio_pdrv_genirq for NPU UIO devices"
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/MIT;md5=0835ade698e0bcf8506ecda2f7b4f302"

SRC_URI = "file://uio-npu.conf \
           file://uio-npu-load.conf"

S = "${WORKDIR}"

do_install() {
    install -d ${D}${sysconfdir}/modprobe.d
    install -m 0644 ${WORKDIR}/uio-npu.conf ${D}${sysconfdir}/modprobe.d/uio-npu.conf

    install -d ${D}${sysconfdir}/modules-load.d
    install -m 0644 ${WORKDIR}/uio-npu-load.conf ${D}${sysconfdir}/modules-load.d/uio-npu.conf
}

FILES:${PN} = "${sysconfdir}/modprobe.d/uio-npu.conf \
               ${sysconfdir}/modules-load.d/uio-npu.conf"
UIOBB
    ok "meta-${BOARD}: uio-npu-conf_1.0.bb"
}

###############################################################################
# meta-${BOARD}: wic/${BOARD}-sd.wks — 2-part MBR
#   The ZynqMP BootROM loads BOOT.BIN from the first FAT partition of an MBR
#   (not GPT) disk. The SD slot shows up as mmcblk${MMC_DEV} on the target.
###############################################################################
gen_wks() {
    info "meta-${BOARD}: wic/${BOARD}-sd.wks"
    mkdir -p "${LAYER_DIR}/wic"
    cat > "${LAYER_DIR}/wic/${BOARD}-sd.wks" <<WKS
part /run/media/mmcblk${MMC_DEV}p1 --source rootfs --change-directory=boot --fixed-size=512M --fstype=vfat --use-label --label boot --active --align 4
part /                    --source rootfs --exclude-path=boot/   --fstype=ext4 --use-label --label root           --align 4
bootloader --ptable msdos
WKS
    ok "meta-${BOARD}: ${BOARD}-sd.wks"
}

###############################################################################
main() {
    info "Generating BSP layer -> ${LAYER_DIR}"

    gen_layer_conf
    gen_device_tree
    gen_uboot
    gen_kernel
    gen_uio_conf
    gen_wks

    echo ""
    ok "Done. Generated files:"
    find "${LAYER_DIR}" -type f | sort | sed -e "s|${PLATFORM_SW}/yocto/|  |"
}

main
