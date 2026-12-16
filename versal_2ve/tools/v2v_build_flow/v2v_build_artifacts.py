#!/usr/bin/env python3
# Copyright (C) 2026 Advanced Micro Devices, Inc.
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

"""python3 v2v_build_artifacts.py [-h] [-y] <hw_vma>"""

from __future__ import annotations

import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zipfile
from collections import deque
from pathlib import Path

# File in hw_vma that holds the XSA directory v2v_package.py used. Same name in both scripts.
XSA_DIR_RECORD = "v2v_xsa_dir.txt"

# Exit status of the boot script when BOOT_VMA.bin was built and the OSPI image was not.
OSPI_FAILED_STATUS = 20
# One progress stage covers both Yocto builds. The bar gives BOOT_VMA.bin this share of
# it and OSPI_VMA.bin the rest. The split is a guess: the OSPI build was never timed.
BOOT_STAGE = "Boot images"
BOOT_SHARE = 75

_ANSI = {"bold": "1", "dim": "2", "red": "31", "green": "32", "yellow": "33", "cyan": "36"}


def style(text: str, *names: str, stream=None) -> str:
    """Wrap text in ANSI styles when the stream is a terminal.

    Colour is off for pipes and files, when NO_COLOR is set, and for TERM=dumb.
    """
    stream = sys.stdout if stream is None else stream
    if (
        not names
        or not stream.isatty()
        or os.environ.get("NO_COLOR")
        or os.environ.get("TERM") == "dumb"
    ):
        return text
    return f"\033[{';'.join(_ANSI[name] for name in names)}m{text}\033[0m"


def print_error(message: str) -> None:
    print(style("ERROR:", "bold", "red", stream=sys.stderr), message, file=sys.stderr)


# Written to vitis_prj/vma_package.mk when the script runs, which is where make reads it.
VMA_PACKAGE_MK_TEXT = r"""#******************************************************************************
# Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#******************************************************************************
#
# VMA package target for vek385. Read after vitis_prj/Makefile:
#
#   make -C vitis_prj -f Makefile -f vma_package.mk vma_package
#
# The tool copies this file to vitis_prj/vma_package.mk. The upstream Makefile
# is not modified. This file adds targets. It does not replace an existing
# recipe, and it does not change `all` or `clean`.

VMA_FIXED_XSA ?= $(ABS_PATH)/../hw_vma/example_design_pfm_fixed_vma.xsa
VMA_PLAIN_PDI := $(ABS_PATH)/vma_pld.pdi
VMA_COMBINED_BIF := $(ABS_PATH)/vma_grouped.bif
VMA_OVERLAY_DIR := $(ABS_PATH)/overlay_vma

.PHONY: vma_package vma_check_fixed_xsa

vma_check_fixed_xsa:
	@test -f "$(VMA_FIXED_XSA)" || { echo "ERROR: $(VMA_FIXED_XSA) not found -- implement ../hw_vma/hw_vma.xpr and export the fixed XSA to that path first"; exit 1; }
	@top=$$(unzip -p "$(VMA_FIXED_XSA)" xsa.json | sed -n 's/.*"topModuleName": *"\([^"]*\)".*/\1/p'); \
	test "$$top" = bd_wrapper || { echo "ERROR: $(VMA_FIXED_XSA) has top '$$top', expected bd_wrapper -- the VMA was not imported"; exit 1; }

# Package overlay_vma from the fixed XSA only. `package` is .PHONY, so
# depending on it would rebuild the original overlay. That overlay is
# already produced by `make package` (create_vitis_app.sh). Do not override
# LINK_OUTPUT: the upstream link rule is $(LINK_OUTPUT), so a command-line
# value would make that rule build the fixed XSA. The v++ -p lines have no
# slot for the board dts.
# On x1x2x2 the original package tree is pkg/overlay, and the fixed-XSA
# recipe cleans pkg. Copy it to vitis_prj/overlay once before that clean.
# A later run must not replace that copy: pkg/overlay is then the VMA tree.
vma_package: vma_check_fixed_xsa
ifeq ($(DDR_LAYOUT),x1x2x2)
ifeq ($(WTS_STREAM_PLIO),1)
	@unzip -l "$(VMA_FIXED_XSA)" aiearchive.aieprj >/dev/null || { echo "ERROR: $(VMA_FIXED_XSA) has no aiearchive.aieprj, which pl2plio needs for WTS_STREAM_PLIO=1"; exit 1; }
endif
	@if [ ! -e "$(ABS_PATH)/overlay" ] && [ -d pkg/overlay ]; then \
	  cp -r pkg/overlay "$(ABS_PATH)/overlay"; \
	fi
	MAKEFLAGS= $(MAKE) -C pkg clean
	MAKEFLAGS= $(MAKE) -C pkg -f Makefile PRJ=$(PRJ) XSA=$(VMA_FIXED_XSA) WTS_STREAM_PLIO=$(WTS_STREAM_PLIO)
ifeq ($(MIPI),1)
	python3 $(COMMON_DIR)/update_mipi_dtsi.py \
		pkg/overlay/lopper_out_dtbo/pl.dtsi --xsa $(VMA_FIXED_XSA) --ddr-layout x1x2x2
	dtc -@ -O dtb -o pkg/overlay/$(PRJ).dtbo pkg/overlay/lopper_out_dtbo/pl.dtsi
endif
# After MIPI, same order as vitis_prj/Makefile vcu2_dtbo. The codec nodes
# need dma-ranges or the driver leaves DMA untranslated. Recompiling here
# keeps that change in the dtbo that is copied below.
	python3 $(COMMON_DIR)/update_vcu2_dtsi.py \
		pkg/overlay/lopper_out_dtbo/pl.dtsi --ddr-layout x1x2x2
	dtc -@ -O dtb -o pkg/overlay/$(PRJ).dtbo pkg/overlay/lopper_out_dtbo/pl.dtsi
	mkdir -p $(OVLY_INSTALL_DIR)
	rm -rf $(VMA_OVERLAY_DIR) $(OVLY_INSTALL_DIR)/overlay_vma
	cp -r pkg/overlay $(VMA_OVERLAY_DIR)
	cp -r $(VMA_OVERLAY_DIR) $(OVLY_INSTALL_DIR)/
else
	@n=$$(unzip -Z -1 "$(VMA_FIXED_XSA)" '*_pld.pdi' | grep -c '_pld\.pdi$$' || true); \
	test "$$n" -eq 1 || { echo "ERROR: $(VMA_FIXED_XSA) has $$n *_pld.pdi members, expected 1"; exit 1; }
	unzip -p "$(VMA_FIXED_XSA)" '*_pld.pdi' > "$(VMA_PLAIN_PDI)"
	rm -rf $(ABS_PATH)/sdtgen_output $(ABS_PATH)/lopper_output $(ABS_PATH)/package.hw
	mkdir -p $(ABS_PATH)/lopper_output $(VMA_OVERLAY_DIR)
	$(VPP) -p -s -f $(VMA_FIXED_XSA) --package.pl_metadata_only -o $(ABS_PATH)/x_plus_ml.xclbin \
	       --package.out_dir $(ABS_PATH)/package.hw/
ifeq ($(WTS_STREAM_PLIO),1)
# x1x4 PLIO is legal when MIPI=0 and NPU_FW=0. pl2plio has to read the
# fixed XSA: the link XSA does not contain the VMA design.
	@unzip -l "$(VMA_FIXED_XSA)" aiearchive.aieprj >/dev/null || { echo "ERROR: $(VMA_FIXED_XSA) has no aiearchive.aieprj, which pl2plio needs for WTS_STREAM_PLIO=1"; exit 1; }
	./pkg/pl2plio $(VMA_FIXED_XSA) $(ABS_PATH)/x_plus_ml.xclbin -o $(VMA_OVERLAY_DIR)/plip_info.json
	cp -f $(VMA_PLAIN_PDI) $(VMA_OVERLAY_DIR)/x_plus_ml.pdi
else ifeq ($(NPU_FW),1)
	@test -f "$(NPU_FW_ELF)" || { echo "ERROR: NPU_FW_ELF not found: $(NPU_FW_ELF)"; exit 1; }
	@test -f "$(VMA_PLAIN_PDI)" || { echo "ERROR: $(VMA_PLAIN_PDI) not found"; exit 1; }
	@echo "all:" > "$(VMA_COMBINED_BIF)"
	@echo "{" >> "$(VMA_COMBINED_BIF)"
	@echo "  image" >> "$(VMA_COMBINED_BIF)"
	@echo "  {" >> "$(VMA_COMBINED_BIF)"
	@echo "    { type=bootimage, file=$(VMA_PLAIN_PDI) }" >> "$(VMA_COMBINED_BIF)"
	@echo "    { core=r52-0, cluster=0, file=$(NPU_FW_ELF) }" >> "$(VMA_COMBINED_BIF)"
	@echo "  }" >> "$(VMA_COMBINED_BIF)"
	@echo "}" >> "$(VMA_COMBINED_BIF)"
	bootgen -arch versal_2ve_2vm -image "$(VMA_COMBINED_BIF)" -o "$(VMA_OVERLAY_DIR)/x_plus_ml.pdi" -w on
else
	cp -f $(VMA_PLAIN_PDI) $(VMA_OVERLAY_DIR)/x_plus_ml.pdi
endif
	cp -f $(ABS_PATH)/x_plus_ml.xclbin $(VMA_OVERLAY_DIR)
	cp -f $(ABS_PATH)/package.hw/x_plus_ml.dtbo $(VMA_OVERLAY_DIR)
__OVERLAY_SIDECARS__
ifeq ($(MIPI),1)
	cp -f $(ABS_PATH)/_x/package/lopper_out_dtbo/pl.dtsi $(ABS_PATH)/lopper_output/pl.dtsi
	python3 $(COMMON_DIR)/update_mipi_dtsi.py $(ABS_PATH)/lopper_output/pl.dtsi --xsa $(VMA_FIXED_XSA) --ddr-layout x1x4
	dtc -@ -O dtb -o $(VMA_OVERLAY_DIR)/x_plus_ml.dtbo $(ABS_PATH)/lopper_output/pl.dtsi
endif
ifeq ($(NPU_FW),1)
	@test -f $(ABS_PATH)/lopper_output/pl.dtsi || cp -f $(ABS_PATH)/_x/package/lopper_out_dtbo/pl.dtsi $(ABS_PATH)/lopper_output/pl.dtsi
	cat $(COMMON_DIR)/amdxdna_shmem_fragment.dtsi >> $(ABS_PATH)/lopper_output/pl.dtsi
	dtc -@ -O dtb -o $(VMA_OVERLAY_DIR)/x_plus_ml.dtbo $(ABS_PATH)/lopper_output/pl.dtsi
endif
# Last, after MIPI and NPU_FW, matching vcu2_dtbo. Those steps rewrite
# pl.dtsi; compiling before this would ship a dtbo without dma-ranges.
# At MIPI=0 the lopper dtsi has not been copied yet.
# Skipped for the x1x4 base platform (X1X4_BASE, worked out by
# vitis_prj/Makefile from the build.cfg switches), which has no codec nodes
# to fix up.
ifneq ($(X1X4_BASE),1)
	@test -f $(ABS_PATH)/lopper_output/pl.dtsi || cp -f $(ABS_PATH)/_x/package/lopper_out_dtbo/pl.dtsi $(ABS_PATH)/lopper_output/pl.dtsi
	python3 $(COMMON_DIR)/update_vcu2_dtsi.py $(ABS_PATH)/lopper_output/pl.dtsi --ddr-layout x1x4
	dtc -@ -O dtb -o $(VMA_OVERLAY_DIR)/x_plus_ml.dtbo $(ABS_PATH)/lopper_output/pl.dtsi
endif
	mkdir -p $(OVLY_INSTALL_DIR)
	rm -rf $(OVLY_INSTALL_DIR)/overlay_vma
	cp -r $(VMA_OVERLAY_DIR) $(OVLY_INSTALL_DIR)/
endif
"""

# Sourced as bash. edf-init-build-env has to run in a shell.
BOOT_SH = r"""#!/bin/bash
# Copyright (C) 2026, Advanced Micro Devices, Inc. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
# Build BOOT_VMA.bin and OSPI_VMA.bin from the overlay fixed XSA into that same directory.
# sdtgen writes <overlay>/sdt_outdir. The Yocto machine configuration is
# regenerated from it for the build, then restored from <XSA dir>/sdt_outdir on exit,
# so later bitbake runs in this checkout use the base design again. Image and
# rootfs are not built.

set -eo pipefail

if [[ $# -ne 6 ]]; then
  echo "ERROR: boot build expected overlay, checkout, sw directory, MACHINE, BOARD_DTS, and XSA directory" >&2
  exit 1
fi

overlay=$(readlink -f "$1")
checkout=$(readlink -f "$2")
sw=$(readlink -f "$3")
MACHINE=$4
BOARD_DTS=$5
xsa_dir=$(readlink -f "$6")
xsa=$overlay/example_design_pfm_fixed_vma.xsa
sdt=$overlay/sdt_outdir
base_sdt=$xsa_dir/sdt_outdir
sdtgen_tcl=$xsa_dir/sdtgen.tcl
yocto=$sw/yocto
machine_yaml=$yocto/sources/meta-amd-adaptive-socs/meta-amd-adaptive-socs-bsp/conf/machineyaml/${MACHINE}.yaml
alias_fix=$checkout/fix_lopper_dts_aliases.sh
dts=$yocto/build/conf/dts/${MACHINE}/cortexa78-linux.dts
gen_machineconf_dir=
for candidate in \
  "$yocto/sources/meta-xilinx/meta-xilinx-core/gen-machine-conf" \
  "$yocto/sources/meta-xilinx/gen-machine-conf"
do
  if [[ -x $candidate/gen-machineconf ]]; then
    gen_machineconf_dir=$candidate
    break
  fi
done

if ! command -v sdtgen >/dev/null 2>&1; then
  echo "ERROR: sdtgen is not on PATH. Source the Vitis settings64.sh first."
  exit 1
fi
if ! command -v gen-machineconf >/dev/null 2>&1; then
  if [[ -z $gen_machineconf_dir ]]; then
    echo "ERROR: gen-machineconf is not on PATH and was not found under $yocto/sources/meta-xilinx."
    exit 1
  fi
  export PATH="$gen_machineconf_dir:$PATH"
fi
if [[ ! -f $xsa ]]; then
  echo "ERROR: $xsa not found. Export the fixed VMA XSA from the overlay project first."
  exit 1
fi
if [[ ! -f $sdtgen_tcl || ! -f $yocto/edf-init-build-env || ! -f $machine_yaml || ! -f $alias_fix ]]; then
  echo "ERROR: $sw has no initialized Yocto build. Run create_pfm_sw.sh once before this script."
  exit 1
fi
if [[ ! -d $base_sdt ]]; then
  echo "ERROR: $base_sdt not found. It is needed to restore the Yocto machine configuration after this build. Run create_pfm_sw.sh once first." >&2
  exit 1
fi
if [[ -e $sdt ]]; then
  echo "Removing the previous $sdt"
  rm -rf -- "$sdt"
fi

# Runs on every exit once the machine configuration was changed, including a failed
# build, so a failure does not leave the checkout building against the VMA device tree.
machine_conf_changed=0
restore_machine_conf() {
  local status=$?
  trap - EXIT
  if [[ $machine_conf_changed -eq 1 ]]; then
    echo "Restoring the Yocto machine configuration from $base_sdt"
    if ! { gen-machineconf parse-sdt --hw-description "$base_sdt" --template "$machine_yaml" \
           && bash "$alias_fix" --dts-file "$dts"; }; then
      echo "ERROR: could not restore the Yocto machine configuration. Later bitbake runs in this checkout build against the VMA device tree. Restore it with:" >&2
      echo "  gen-machineconf parse-sdt --hw-description $base_sdt --template $machine_yaml" >&2
      echo "  bash $alias_fix --dts-file $dts" >&2
      if [[ $status -eq 0 ]]; then
        status=1
      fi
    fi
  fi
  exit "$status"
}
trap restore_machine_conf EXIT

echo "Generating $sdt from $xsa"
sdtgen "$sdtgen_tcl" -xsa_path "$xsa" -sdt_path "$sdt" -board_dts "$BOARD_DTS"

mapfile -t boot_pdis < <(find "$sdt" -maxdepth 1 -name '*_boot.pdi' | sort)
mapfile -t pld_pdis < <(find "$sdt" -maxdepth 1 -name '*_pld.pdi' | sort)
if [[ ${#boot_pdis[@]} -ne 1 || ${#pld_pdis[@]} -ne 1 ]]; then
  echo "ERROR: $sdt has ${#boot_pdis[@]} *_boot.pdi and ${#pld_pdis[@]} *_pld.pdi members, expected 1 of each."
  exit 1
fi

echo "Regenerating the Yocto machine configuration from $sdt"
cd "$yocto"
set +u
# edf-init-build-env passes "$@" through to the Yocto init, and that init
# treats $1 as the build directory and $2 as the bitbake directory. The
# overlay and checkout paths are already saved above.
set --
# shellcheck disable=SC1091
source edf-init-build-env
if ! command -v bitbake >/dev/null 2>&1; then
  echo "ERROR: bitbake is not on PATH after sourcing $yocto/edf-init-build-env."
  exit 1
fi
machine_conf_changed=1
gen-machineconf parse-sdt --hw-description "$sdt" --template "$machine_yaml"
bash "$alias_fix" --dts-file "$dts"

# Remove the previous images first, so a failed build never leaves a stale pair behind.
rm -f -- "$overlay/BOOT_VMA.bin" "$overlay/OSPI_VMA.bin"
echo "Building BOOT_VMA.bin for $MACHINE"
MACHINE=$MACHINE bitbake xilinx-bootbin

if [[ -n ${YOCTO_TMP_DIR:-} ]]; then
  deploy=${YOCTO_TMP_DIR%/}/deploy/images/$MACHINE
else
  deploy=$yocto/build/tmp/deploy/images/$MACHINE
fi
boot_link=$deploy/BOOT-${MACHINE}.bin
if [[ ! -e $boot_link ]]; then
  echo "ERROR: $boot_link was not produced."
  exit 1
fi

cp -Lf "$boot_link" "$overlay/BOOT_VMA.bin"
cp -f "${pld_pdis[0]}" "$overlay/$(basename "${pld_pdis[0]}")"
echo "BOOT_VMA.bin: $overlay/BOOT_VMA.bin"

# edf-ospi packs the image selector, image recovery, update metadata and the boot
# image just built into the flash image. A failure here exits with a status the
# caller tells apart from a BOOT_VMA.bin failure, which is already in $overlay.
echo "Building OSPI_VMA.bin for $MACHINE"
if ! MACHINE=$MACHINE bitbake edf-ospi; then
  echo "ERROR: bitbake edf-ospi failed. BOOT_VMA.bin was built: $overlay/BOOT_VMA.bin" >&2
  exit __OSPI_FAILED_STATUS__
fi
ospi_link=$deploy/edf-ospi-${MACHINE}.bin
if [[ ! -e $ospi_link ]]; then
  echo "ERROR: $ospi_link was not produced. BOOT_VMA.bin was built: $overlay/BOOT_VMA.bin" >&2
  exit __OSPI_FAILED_STATUS__
fi
cp -Lf "$ospi_link" "$overlay/OSPI_VMA.bin"
echo "OSPI_VMA.bin: $overlay/OSPI_VMA.bin"
"""

# Opens the implemented overlay project, writes the fixed XSA, and runs pr_verify of
# the overlay's routed design against the base design's routed design.
ARTIFACTS_TCL = r"""#******************************************************************************
# Copyright (C) 2026, Advanced Micro Devices, Inc. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#******************************************************************************

if {$argc != 5} {
	error "usage: vivado -source v2v_build_artifacts.tcl -tclargs xpr xsa base_dcp overlay_dcp report"
}
set xpr [file normalize [lindex $argv 0]]
set xsa [file normalize [lindex $argv 1]]
set initial [file normalize [lindex $argv 2]]
set additional [file normalize [lindex $argv 3]]
set report [file normalize [lindex $argv 4]]
foreach f [list $xpr $initial $additional] {
	if {![file exists $f]} {
		error "$f not found"
	}
}
open_project $xpr
if {[catch {open_run impl_1} msg]} {
	error "impl_1 is not implemented: $msg. Generate the device image, then close Vivado."
}
write_hw_platform -fixed -include_bit -force -file $xsa
close_project
# Run after the project is closed. With the implemented design open, pr_verify
# returned at once and printed nothing. Closed, it reads both checkpoints
# itself and takes a few minutes. -file is the only way to get its result into
# a file, because the batch Tcl has no redirect command.
file delete -force $report
if {[catch {pr_verify -initial $initial -additional $additional -file $report} msg]} {
	error "pr_verify failed: $msg"
}
if {![file exists $report] || [file size $report] == 0} {
	error "pr_verify wrote no report ($report)"
}
"""


class FlowError(Exception):
    """A stage failed. The message is already printed when this is empty."""


class Layout:
    """Paths for one run. VITIS_PRJ_PATH and SW_DIR_PATH, when set, win. Otherwise each
    sits under the checkout, which is the parent of hw_vma. The platform XSAs are in
    xsa_dir, the directory that v2v_package.py recorded in hw_vma."""

    def __init__(self, checkout: Path, xsa_dir: Path, vitis_prj: Path, sw_dir: Path) -> None:
        self.checkout = checkout
        self.xsa_dir = xsa_dir
        self.vitis_prj = vitis_prj
        self.sw_dir = sw_dir

    @property
    def fixed(self) -> Path:
        return self.xsa_dir / "example_design_pfm_fixed.xsa"

    @property
    def ext(self) -> Path:
        return self.xsa_dir / "example_design_pfm_extensible.xsa"

    @property
    def dcp(self) -> Path:
        return self.xsa_dir / "example_design.runs" / "impl_1" / "bd_wrapper_routed.dcp"


def rel(checkout: Path, path: Path) -> str:
    try:
        return path.relative_to(checkout).as_posix()
    except ValueError:
        return str(path)


def env_path(name: str) -> Path | None:
    raw = os.environ.get(name, "").strip()
    if not raw:
        return None
    return Path(raw).expanduser().resolve()


def remove_path(path: Path, root: Path) -> None:
    if path.is_symlink():
        path.unlink()
        return
    resolved = path.resolve()
    if root.resolve() not in resolved.parents and resolved != root.resolve():
        raise FlowError(f"{path} is outside {root}")
    if path.is_dir():
        shutil.rmtree(path)
        return
    path.unlink()


_OVERLAY_CP = re.compile(
    r"^\s*@?cp\s+(?P<flags>(?:-\S+\s+)*)(?P<src>\S+)\s+"
    r"(?P<dest>\./overlay|\$\(ABS_PATH\)/overlay|overlay)(?P<tail>/\S+)?\s*$"
)
_GENERATED_OVERLAY = (".pdi", ".xclbin", ".dtbo")


def _package_recipe(vitis_prj: Path) -> list[str] | None:
    """Return the active _package recipe. None when this DDR layout has no _package target."""
    result = subprocess.run(
        ["make", "-C", str(vitis_prj), "-f", "Makefile", "-qp", "-n", "_package"],
        capture_output=True,
        text=True,
    )
    if result.returncode == 2 and "No rule to make target '_package'" in result.stderr:
        return None
    if result.returncode not in (0, 1):
        detail = (result.stderr or result.stdout).strip()
        raise FlowError(f"could not read the vitis_prj package recipe: {detail}")
    start = result.stdout.find("\n_package:")
    if start < 0:
        raise FlowError("vitis_prj Makefile has no _package recipe to copy overlay files from")
    recipe = result.stdout[start:]
    marker = recipe.find("recipe to execute")
    if marker < 0:
        raise FlowError("vitis_prj Makefile _package target has no recipe")
    lines: list[str] = []
    for line in recipe[marker:].splitlines()[1:]:
        if not line.startswith("\t"):
            break
        lines.append(line)
    return lines


def overlay_sidecars(vitis_prj: Path) -> str:
    """Copy lines for overlay files the Makefile installs besides the PDI, xclbin, and dtbo.

    These lines are the other files the active _package recipe copies into overlay,
    so a kernel cfg added there is picked up without naming it here. An x1x2x2 build
    has no _package target; pkg/Makefile copies its overlay tree itself.
    """
    recipe = _package_recipe(vitis_prj)
    if recipe is None:
        return ""
    copies: list[str] = []
    for line in recipe:
        match = _OVERLAY_CP.match(line)
        if match is None:
            continue
        src = match.group("src")
        tail = match.group("tail") or ""
        name = tail or src
        if name.endswith(_GENERATED_OVERLAY) or "PLAIN_PDI" in src:
            continue
        flags = match.group("flags") or "-f "
        copies.append(f"\tcp {flags}{src} $(VMA_OVERLAY_DIR){tail or '/'}")
    if not copies:
        return ""
    return (
        "\t# Files the Makefile _package recipe copies into overlay, other than\n"
        "\t# the PDI, xclbin, and dtbo rebuilt from the fixed XSA.\n"
        + "\n".join(copies)
        + "\n"
    )


def package_argv(layout: Layout, xsa: Path, overlay: Path) -> list[str]:
    """Write vma_package.mk into vitis_prj and return the make command that uses it."""
    if "__OVERLAY_SIDECARS__" not in VMA_PACKAGE_MK_TEXT:
        raise FlowError("embedded vma_package.mk has no overlay sidecar marker")
    if not (layout.vitis_prj / "Makefile").is_file():
        raise FlowError(f"vitis project not found: {rel(layout.checkout, layout.vitis_prj)}")
    makefile = layout.vitis_prj / "vma_package.mk"
    makefile.write_text(
        VMA_PACKAGE_MK_TEXT.replace("__OVERLAY_SIDECARS__\n", overlay_sidecars(layout.vitis_prj)),
        encoding="utf-8",
    )
    # PFM defaults to ../hw/<xsa> in the Makefile, relative to vitis_prj. Pass this
    # run's extensible XSA so a VITIS_PRJ_PATH outside that layout still works.
    return [
        "make",
        "-C",
        str(layout.vitis_prj),
        "-f",
        "Makefile",
        "-f",
        str(makefile),
        f"PFM={layout.ext}",
        f"VMA_FIXED_XSA={xsa}",
        f"OVLY_INSTALL_DIR={overlay}",
        "vma_package",
    ]


def is_failure_line(line: str) -> bool:
    if line.startswith("make:"):
        return True
    marks = ("ERROR:", "build failed", "command not found", "No such file", "not set", "failed to ")
    return any(mark in line for mark in marks)


def error_lines_from(path: Path, start: int) -> list[str]:
    size = path.stat().st_size
    if size < start:
        start = 0
    lines = []
    with path.open("rb") as stream:
        stream.seek(start)
        for raw in stream:
            line = raw.decode("utf-8", errors="replace").rstrip()
            if is_failure_line(line):
                lines.append(line)
    return lines


def keep_errors(lines: list[str]) -> list[str]:
    seen: set[str] = set()
    kept = []
    for line in lines:
        if not line or line in seen or not is_failure_line(line):
            continue
        seen.add(line)
        kept.append(line)
    if len(kept) > 40:
        return kept[-40:]
    return kept


def report_failure(title: str, errors: list[str], log: Path | None, checkout: Path) -> None:
    print()
    print(style(title, "bold", "red"))
    if errors:
        print()
        for line in errors:
            print(line)
    print()
    if log is not None:
        print(f"Refer to {rel(checkout, log)} for more details.")
    elif not errors:
        print("No log was written.")


_TASK = re.compile(r"Running task\s+(\d+)\s+of\s+(\d+)", re.IGNORECASE)
# Printed by the boot script before the second bitbake run.
_OSPI_START = "Building OSPI_VMA.bin"
_YOCTO_SETUP = re.compile(
    r"Loading cache|Parsing recipes|Initialising tasks|Initializing tasks|Regenerating the Yocto",
    re.IGNORECASE,
)
# Later entries win. Vivado echoes sourced Tcl with a leading "#"; those lines
# are removed before matching, so a comment is not progress.
_STAGE_MARKERS: dict[str, tuple[tuple[re.Pattern[str], int, str], ...]] = {
    "XSA export": (
        (re.compile(r"^open_project:", re.MULTILINE), 12, "opening the project"),
        (re.compile(r"^open_run:", re.MULTILINE), 30, "opening the implementation"),
        (re.compile(r"^write_hw_platform:", re.MULTILINE), 50, "writing the fixed XSA"),
        (re.compile(r"^close_project:", re.MULTILINE), 55, "running pr_verify"),
        (re.compile(r"Dfx 88-260"), 85, "running pr_verify"),
    ),
    "VMA package": (
        (re.compile(r"Packaging for hardware"), 25, "packaging the overlay"),
        (re.compile(r"x_plus_ml\.dtbo"), 70, "writing the device tree"),
        (re.compile(r"Successfully copied a temporary xclbin"), 90, "writing the xclbin"),
    ),
}

BAR_WIDTH = 20


class StagePlan:
    """Stages of one script run, each with a bar weight in minutes.

    A stage percent comes from the log when the log has a count or a known
    step; otherwise it is elapsed time over the weight, capped at 95 so a slow
    run does not show 100 before it finishes. Skipped work is left out.
    """

    def __init__(self, weights: dict[str, int]) -> None:
        self.weights = dict(weights)
        self.completed: list[str] = []

    def add(self, name: str, minutes: int) -> None:
        self.weights[name] = minutes

    def finish(self, name: str) -> None:
        if name not in self.completed:
            self.completed.append(name)

    def overall(self, current: str, stage_percent: int) -> int:
        total = sum(self.weights.values()) or 1
        done = sum(
            minutes for name, minutes in self.weights.items() if name in self.completed
        )
        if current in self.weights and current not in self.completed:
            done += self.weights[current] * stage_percent / 100
        return max(0, min(99, int(100 * done / total)))


def progress_bar(percent: int, width: int = BAR_WIDTH) -> str:
    percent = max(0, min(100, int(percent)))
    filled = round(width * percent / 100)
    return "[" + "#" * filled + "-" * (width - filled) + "]"


def _visible_log(text: str) -> str:
    return "\n".join(line for line in text.splitlines() if not line.lstrip().startswith("#"))


def _read_since(path: Path, start: int, limit: int = 1_000_000) -> str:
    """Bytes written after start. A shrunk file was truncated, so read it from the start."""
    try:
        size = path.stat().st_size
    except OSError:
        return ""
    if size < start:
        start = 0
    if size <= start:
        return ""
    try:
        with path.open("rb") as handle:
            handle.seek(max(start, size - limit))
            return handle.read().decode("utf-8", errors="replace")
    except OSError:
        return ""


def stage_progress(
    stage: str, text: str, elapsed_min: float, allowance_min: int
) -> tuple[int, str]:
    """Percent and detail for one stage. The percent stays below 100 until the stage exits."""
    visible = _visible_log(text)
    if stage == BOOT_STAGE:
        start, share, name = 0, BOOT_SHARE, "BOOT_VMA.bin"
        if _OSPI_START in visible:
            # The second bitbake run restarts its task count. Read only that run.
            visible = visible[visible.rindex(_OSPI_START):]
            start, share, name = BOOT_SHARE, 100 - BOOT_SHARE, "OSPI_VMA.bin"
        matches = [match for match in _TASK.finditer(visible) if match.group(2) != "0"]
        if matches:
            done, total = int(matches[-1].group(1)), int(matches[-1].group(2))
            return (
                min(99, start + round(share * done / total)),
                f"{name}, Yocto task {done} of {total}",
            )
        if _YOCTO_SETUP.search(visible) or start:
            return start, f"{name}, preparing the Yocto build"
    found: tuple[int, str] | None = None
    for pattern, percent, detail in _STAGE_MARKERS.get(stage, ()):
        if pattern.search(visible):
            found = (percent, detail)
    if found is not None:
        return min(found[0], 99), found[1]
    if elapsed_min <= 0:
        return 0, ""
    return min(95, round(100 * elapsed_min / allowance_min)), ""


def show_status(percent: int, stage: str, detail: str, width: list[int]) -> None:
    label = f"{stage}, {detail}" if detail else stage
    line = f"{progress_bar(percent)} {percent:3d}%   {label}"
    pad = max(width[0] - len(line), 0)
    width[0] = max(width[0], len(line))
    sys.stdout.write("\r" + line + " " * pad)
    sys.stdout.flush()


def clear_status(width: list[int]) -> None:
    sys.stdout.write("\r" + " " * width[0] + "\r")
    sys.stdout.flush()


def watch(
    argv: list[str],
    layout: Layout,
    stage: str,
    log_path: Path | None = None,
    extra_logs: tuple[Path, ...] = (),
    plan: StagePlan | None = None,
    opening: str | None = None,
    closing: str | None = None,
) -> tuple[int, list[str], Path | None]:
    """Run argv. Tool stdout stays in the log. The terminal gets one progress line.

    opening and closing are printed only when given.
    """
    if opening:
        print(opening)
    candidates = list(extra_logs)
    offsets = {path: path.stat().st_size if path.is_file() else 0 for path in candidates}
    make_log = log_path
    if make_log is not None and make_log not in candidates:
        candidates.append(make_log)
    process = subprocess.Popen(
        argv,
        cwd=layout.checkout,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        bufsize=1,
    )
    started = time.monotonic()
    stop = threading.Event()
    interactive = sys.stdout.isatty()
    # Without a plan there is no weight for this stage, so the elapsed-time
    # fallback reads as 10 minutes.
    allowance = plan.weights.get(stage, 10) if plan is not None else 10
    captured: deque[str] = deque(maxlen=8000)
    lock = threading.Lock()
    width = [1]

    def tick() -> None:
        while True:
            with lock:
                text = "\n".join(captured)
            for path in candidates:
                text += "\n" + _read_since(path, offsets.get(path, 0))
            percent, detail = stage_progress(
                stage, text, (time.monotonic() - started) / 60, allowance
            )
            shown = plan.overall(stage, percent) if plan is not None else percent
            show_status(shown, stage, detail, width)
            if stop.wait(1):
                return

    thread = threading.Thread(target=tick, daemon=True)
    matched: list[str] = []
    tail: deque[str] = deque(maxlen=5)
    log_file = None
    code = 1
    assert process.stdout is not None
    try:
        if make_log is not None:
            log_file = make_log.open("w", encoding="utf-8", buffering=1)
            offsets[make_log] = 0
        if interactive:
            thread.start()
        for line in process.stdout:
            if log_file is not None:
                log_file.write(line)
            line = line.rstrip("\n")
            if line.strip():
                tail.append(line)
                with lock:
                    captured.append(line)
            if is_failure_line(line):
                matched.append(line)
        code = process.wait()
    finally:
        stop.set()
        if thread.is_alive():
            thread.join()
        if interactive:
            clear_status(width)
        if log_file is not None:
            log_file.close()
        if process.poll() is None:
            process.kill()
            process.wait()
    # This run truncates the make log, so read that file from the start.
    if make_log is not None:
        offsets[make_log] = 0
    grown = []
    for path in candidates:
        if not path.is_file() or path.stat().st_size == 0:
            continue
        start = offsets.get(path, 0)
        if path.stat().st_size != start:
            grown.append(path)
            matched.extend(error_lines_from(path, start))
    errors = keep_errors(matched)
    if not errors:
        errors = [line for line in tail if line.strip()]
    if grown:
        log = max(grown, key=lambda path: path.stat().st_mtime)
    else:
        log = make_log if make_log is not None and make_log.is_file() else None
    if code == 0:
        if plan is not None:
            plan.finish(stage)
        if closing:
            print(closing)
    return code, errors, log


def missing_environment() -> list[tuple[str, str]]:
    missing = []
    if not (shutil.which("vivado") and shutil.which("v++")):
        missing.append((
            "source /path/to/Vitis/settings64.sh",
            "vivado and v++ are not on PATH.",
        ))
    # XILINX_PATH is optional. A folder it lists must exist.
    bad = [
        part
        for part in os.environ.get("XILINX_PATH", "").split(":")
        if part and not Path(part).expanduser().is_dir()
    ]
    if bad:
        missing.append((
            "export XILINX_PATH=/path/to/patch1:/path/to/patch2",
            "Patch folder not found: " + " ".join(bad),
        ))
    return missing


def ensure_environment() -> None:
    missing = missing_environment()
    if not missing:
        return
    print("Set the required environment, then start v2v_build_artifacts.py again.")
    print()
    for command, reason in missing:
        print(f"  {command}")
        print(f"    {reason}")
        print()
    raise FlowError("")


# XSA members the boot PDI is built from, besides plm.elf and the boot NoC data. These
# carry the PS, PMC, AIE and ASU configuration and have no build-time content.
BOOT_MEMBERS = (
    "pdi_files/gen_files/pmc_data.cdo",
    "pdi_files/gen_files/lpd_data.cdo",
    "pdi_files/gen_files/fpd_data.cdo",
    "pdi_files/gen_files/ai_engine_data.cdo",
    "pdi_files/static_files/asu_data.cdo",
    "pdi_files/static_files/asufw.elf",
)
PLM_MEMBER = "pdi_files/gen_files/plm.elf"
# Sections that hold the build host's paths, not firmware.
_PLM_SKIP = (".debug", ".symtab", ".strtab", ".shstrtab", ".comment")
_SHT_NOBITS = 8
# __TIME__ and __DATE__ compiled into plm.elf, for example "21:34:24", then "Nov 10 2026".
_BUILD_STAMP = re.compile(rb"\d\d:\d\d:\d\d\x00+[A-Z][a-z]{2} [ \d]\d \d{4}")


def plm_firmware(data: bytes) -> dict[str, bytes]:
    """Loadable sections of plm.elf by name, with the build date and time zeroed.

    The debug and symbol sections are left out. They hold the Vivado run path,
    so they differ between any two runs of the same design.
    """
    if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] not in (1, 2):
        raise FlowError("plm.elf is not a 32-bit ELF file")
    order = "<" if data[5] == 1 else ">"
    shoff, = struct.unpack_from(order + "I", data, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from(order + "HHH", data, 0x2E)
    headers = [
        struct.unpack_from(order + "10I", data, shoff + index * shentsize)
        for index in range(shnum)
    ]
    names_offset = headers[shstrndx][4]
    sections: dict[str, bytes] = {}
    for name_index, kind, _flags, _addr, offset, size, *_rest in headers:
        end = data.index(b"\x00", names_offset + name_index)
        name = data[names_offset + name_index : end].decode("ascii")
        if not name or name.startswith(_PLM_SKIP):
            continue
        body = b"" if kind == _SHT_NOBITS else data[offset : offset + size]
        sections[name] = _BUILD_STAMP.sub(lambda match: b"\x00" * len(match.group()), body)
    return sections


def boot_input_differences(base_xsa: Path, vma_xsa: Path) -> list[str]:
    """Names of the boot inputs that differ between two fixed XSAs.

    Compares the PS, PMC, AIE, and ASU data and the plm.elf firmware. It leaves out
    the boot NoC data (bd_wrapper_boot_markers.rnpi), which the VMA flow regenerates,
    and the *_boot.pdi itself, which embeds the build date. pr_verify covers the
    boot NoC routing instead.
    """
    differences: list[str] = []
    with zipfile.ZipFile(base_xsa) as base, zipfile.ZipFile(vma_xsa) as vma:
        for member in BOOT_MEMBERS + (PLM_MEMBER,):
            for archive, path in ((base, base_xsa), (vma, vma_xsa)):
                if member not in archive.namelist():
                    raise FlowError(f"{path} has no {member}")
        for member in BOOT_MEMBERS:
            if base.read(member) != vma.read(member):
                differences.append(Path(member).name)
        base_plm = plm_firmware(base.read(PLM_MEMBER))
        vma_plm = plm_firmware(vma.read(PLM_MEMBER))
    for name in sorted(base_plm.keys() | vma_plm.keys()):
        if base_plm.get(name) != vma_plm.get(name):
            differences.append(f"plm.elf {name}")
    return differences


def boot_board_dts(xsa_dir: Path) -> str:
    """Board DTS name for sdtgen, read from BOARD_DTSI in <xsa_dir>/Makefile.

    Without that Makefile the user sets BOARD_DTSI in the environment.
    """
    makefile = xsa_dir / "Makefile"
    ask = "Set it with: export BOARD_DTSI=<board dts name>"
    if not makefile.is_file():
        value = os.environ.get("BOARD_DTSI", "").strip()
        if value:
            return value
        raise FlowError(f"{makefile} not found. {ask}")
    match = re.search(r"^\s*BOARD_DTSI\s*[:?]?=\s*(\S+)\s*$", makefile.read_text(), re.MULTILINE)
    if match is None or "$" in match.group(1):
        raise FlowError(f"{makefile} has no plain BOARD_DTSI value. {ask}")
    return match.group(1)


def boot_machine(sw_dir: Path) -> str:
    """Yocto MACHINE: the one <machine>.conf in sw/yocto/build/conf/machine."""
    machine_dir = sw_dir / "yocto" / "build" / "conf" / "machine"
    confs = sorted(machine_dir.glob("*.conf")) if machine_dir.is_dir() else []
    if len(confs) == 1:
        return confs[0].stem
    if not confs:
        raise FlowError(f"no machine .conf in {machine_dir}. Initialize the Yocto build first.")
    names = ", ".join(path.stem for path in confs)
    raise FlowError(f"{machine_dir} has more than one machine ({names}); cannot pick one.")


def base_design_changed(report: str) -> bool | None:
    """True when pr_verify says the base design changed. None when it did not say."""
    text = report.lower()
    if "not compatible" in text or "incompatible" in text:
        return True
    if "are compatible" in text:
        return False
    return None


def help_text() -> str:
    return """\

usage: python3 v2v_build_artifacts.py [-h] [-y] <hw_vma>
Export the final XSA and build overlay pdi/dtbo.
Build BOOT_VMA.bin and OSPI_VMA.bin only when base design changes.

options:
  <hw_vma>
        Required. Directory that contains hw_vma.xpr.
  -y
        Overwrite existing output without asking. Needed to overwrite outside a terminal.
  -h, --help
        Show this help and exit.

"""


def layout_for_overlay(overlay: Path) -> Layout:
    """Checkout is the parent of hw_vma. The XSA directory is the one v2v_package.py
    recorded in hw_vma, so it can have any name."""
    checkout = overlay.parent
    record = overlay / XSA_DIR_RECORD
    if not record.is_file():
        raise FlowError(
            f"{record} not found. Run v2v_package.py again, or write the path of the "
            f"XSA directory that built {overlay.name} into that file."
        )
    xsa_dir = Path(record.read_text(encoding="utf-8").strip())
    if not xsa_dir.is_dir():
        raise FlowError(f"XSA directory recorded in {record} not found: {xsa_dir}")
    vitis_prj = env_path("VITIS_PRJ_PATH")
    sw_dir = env_path("SW_DIR_PATH")
    return Layout(
        checkout,
        xsa_dir,
        vitis_prj if vitis_prj is not None else checkout / "vitis_prj",
        sw_dir if sw_dir is not None else checkout / "sw",
    )


def install_to_artifact(layout: Layout, *sources: Path) -> None:
    """Copy files or directories into <checkout>/artifacts/amd/boot_images, replacing the
    same names there, and print one line. The folder is created by the platform build,
    so skip it when absent."""
    folder = layout.checkout / "artifacts" / "amd" / "boot_images"
    listed = [source.name for source in sources]
    names = ", ".join(listed[:-1]) + " and " + listed[-1] if len(listed) > 1 else listed[0]
    if not folder.is_dir():
        print(style(f"{rel(layout.checkout, folder)} not found. {names} not copied there.", "yellow"))
        return
    for source in sources:
        dest = folder / source.name
        if dest.exists() or dest.is_symlink():
            remove_path(dest, folder)
        if source.is_dir():
            shutil.copytree(source, dest)
        else:
            shutil.copy2(source, dest)
    print(f"Copied {names} to {rel(layout.checkout, folder)}/")


def confirm_overwrite(question: str, assume_yes: bool = False) -> bool:
    """Ask a yes or no question. -y answers yes. Without a terminal the answer is no."""
    if assume_yes:
        print(f"{question} [Y/N] Y (-y)")
        return True
    if not sys.stdin.isatty():
        print(f"{question} [Y/N] Not a terminal, answering N.")
        return False
    while True:
        answer = input(f"{question} [Y/N] ").strip().lower()
        if answer in {"y", "yes"}:
            return True
        if answer in {"n", "no"}:
            return False


def print_inputs(layout: Layout, overlay: Path) -> None:
    """Show the projects, XSA and environment variables this run uses."""

    def source(name: str) -> str:
        return "from the environment" if env_path(name) is not None else "default"

    xilinx_path = os.environ.get("XILINX_PATH", "") or "(not set, no patches)"
    def label(name: str) -> str:
        return style(f"{name:<14}", "dim")

    def origin(name: str) -> str:
        return style(f"({source(name)})", "dim")

    print(style("Environment", "bold"))
    print(f"  {label('hw_vma')} {overlay}")
    print(f"  {label('Base XSA')} {layout.fixed}")
    print(f"  {label('VITIS_PRJ_PATH')} {layout.vitis_prj} {origin('VITIS_PRJ_PATH')}")
    print(f"  {label('SW_DIR_PATH')} {layout.sw_dir} {origin('SW_DIR_PATH')}")
    print(f"  {label('XILINX_PATH')} {xilinx_path}")
    yocto_tmp = os.environ.get("YOCTO_TMP_DIR", "").strip()
    if yocto_tmp:
        print(f"  {label('YOCTO_TMP_DIR')} {yocto_tmp}")
    print()


def run(layout: Layout, overlay: Path, assume_yes: bool = False) -> None:
    xpr = overlay / "hw_vma.xpr"
    xsa = overlay / "example_design_pfm_fixed_vma.xsa"
    vivado_log = overlay / "artifacts.vivado.log"
    if not xpr.is_file():
        raise FlowError(f"overlay project not found: {rel(layout.checkout, xpr)}")
    if not layout.fixed.is_file():
        raise FlowError(
            f"base fixed XSA not found: {rel(layout.checkout, layout.fixed)}"
        )
    if not layout.dcp.is_file():
        raise FlowError(
            f"base routed checkpoint not found: {rel(layout.checkout, layout.dcp)}"
        )
    overlay_dcp = overlay / "hw_vma.runs" / "impl_1" / "bd_wrapper_routed.dcp"
    if not overlay_dcp.is_file():
        raise FlowError(
            f"overlay routed checkpoint not found: {rel(layout.checkout, overlay_dcp)}. "
            "Generate the device image first."
        )
    verify_report = overlay / "pr_verify.rpt"
    if not (layout.vitis_prj / "Makefile").is_file():
        raise FlowError(f"vitis project not found: {rel(layout.checkout, layout.vitis_prj)}")
    ensure_environment()
    print_inputs(layout, overlay)
    # Ask before the first long step. A No leaves the existing output in place.
    overlay_out = overlay / "overlay_vma"
    if overlay_out.exists():
        question = f"{rel(layout.checkout, overlay_out)} already exists, regenerate?"
        if not assume_yes and not sys.stdin.isatty():
            # A scripted run would answer No and exit 0 without building anything.
            raise FlowError(f"{question} Not a terminal. Run with -y to regenerate.")
        if not confirm_overwrite(question, assume_yes):
            print("Leaving the existing overlay in place.")
            return
    boot_out = overlay / "BOOT_VMA.bin"
    ospi_out = overlay / "OSPI_VMA.bin"
    existing = [path for path in (boot_out, ospi_out) if path.exists()]
    names = " and ".join(rel(layout.checkout, path) for path in existing)
    verb = "exist" if len(existing) > 1 else "exists"
    keep_boot = bool(existing) and not confirm_overwrite(
        f"{names} already {verb}, rebuild if the base design changed?", assume_yes
    )
    print(style("Building boot artifacts", "bold") + style(", estimated time 15-30mins", "dim"))
    tcl = overlay / "v2v_build_artifacts.tcl"
    tcl.write_text(ARTIFACTS_TCL, encoding="utf-8")
    # Bar weights are minutes measured on one machine: XSA export 4m 14s and
    # 4m 23s plus pr_verify 3m 38s (8 total), VMA package 2m 10s and 2m 12s, BOOT_VMA.bin 13m 39s with a warm Yocto
    # build (2963 of 3246 tasks did not rerun). The printed ranges add room for
    # a slower machine or a fresh checkout; their high ends are not measured.
    # The BOOT_VMA.bin high end is a guess, since no cold Yocto build was timed.
    # The OSPI_VMA.bin build was not timed at all; the 14 minute weight covers both
    # Yocto builds and the printed range was not widened for the second one.
    # BOOT_VMA.bin is added to the plan after the base design compare, because it may
    # not run and would hold the bar down.
    plan = StagePlan({"XSA export": 8, "VMA package": 2})

    code, errors, log = watch(
        [
            "vivado", "-mode", "batch", "-nojournal", "-log", str(vivado_log),
            "-source", str(tcl), "-tclargs", str(xpr), str(xsa),
            str(layout.dcp), str(overlay_dcp), str(verify_report),
        ],
        layout,
        "XSA export",
        extra_logs=(vivado_log,),
        plan=plan,
    )
    if code != 0 or not xsa.is_file():
        report_failure(
            "Fixed XSA export or pr_verify failed.", errors, log or vivado_log, layout.checkout
        )
        raise FlowError("")

    # BOOT_VMA.bin is built when pr_verify, which covers the boot NoC routing, reports
    # a change, or when the PS, PMC, AIE, ASU data or the plm.elf firmware differ.
    # The *_boot.pdi hash is not used: plm.elf embeds its build date and path, so
    # that hash differs after every Vivado run.
    verdict = base_design_changed(verify_report.read_text(encoding="utf-8", errors="replace"))
    if verdict is None:
        raise FlowError(
            "pr_verify did not report compatible or not compatible. "
            f"Read {rel(layout.checkout, verify_report)}."
        )
    boot_diffs = boot_input_differences(layout.fixed, xsa)
    changed = verdict or bool(boot_diffs)
    if not changed:
        print(style("No base design change", "green") + ", building overlay_vma pdi/dtbo")
    elif keep_boot:
        print(
            style("Identified base design change", "yellow")
            + ", keeping the existing boot images, building overlay_vma pdi/dtbo"
        )
    else:
        print(
            style("Identified base design change", "yellow")
            + ", building BOOT_VMA.bin, OSPI_VMA.bin and overlay_vma pdi/dtbo"
        )
        # Resolved before packaging so a missing setting fails before the long steps run.
        board_dts = boot_board_dts(layout.xsa_dir)
        machine = boot_machine(layout.sw_dir)
        plan.add(BOOT_STAGE, 14)
    print()

    code, errors, log = watch(
        package_argv(layout, xsa, overlay),
        layout,
        "VMA package",
        log_path=layout.vitis_prj / "vma_package.make.log",
        plan=plan,
    )
    if code != 0:
        report_failure("VMA package failed.", errors, log, layout.checkout)
        raise FlowError("")
    installed = overlay / "overlay_vma"
    staged = layout.vitis_prj / "overlay_vma"
    if not installed.is_dir():
        raise FlowError(f"overlay was not installed: {rel(layout.checkout, installed)}")
    if staged.is_dir() and staged.resolve() != installed.resolve():
        shutil.rmtree(staged)
    print(f"{style('Overlay built:', 'green')} {installed}")

    if not changed or keep_boot:
        install_to_artifact(layout, installed)
        return
    fd, name = tempfile.mkstemp(prefix="v2v_build_boot_", suffix=".sh")
    os.close(fd)
    script = Path(name)
    script.write_text(
        BOOT_SH.replace("__OSPI_FAILED_STATUS__", str(OSPI_FAILED_STATUS)), encoding="utf-8"
    )
    os.chmod(script, 0o700)
    try:
        code, errors, log = watch(
            [
                "bash", str(script), str(overlay), str(layout.checkout), str(layout.sw_dir),
                machine, board_dts, str(layout.xsa_dir),
            ],
            layout,
            BOOT_STAGE,
            log_path=overlay / "boot.log",
            plan=plan,
        )
    finally:
        script.unlink(missing_ok=True)
    boot = overlay / "BOOT_VMA.bin"
    if code == OSPI_FAILED_STATUS:
        # The overlay is complete, so install it. BOOT_VMA.bin stays in hw_vma and is
        # not installed, so artifact/ never holds a new boot image beside an old OSPI image.
        install_to_artifact(layout, installed)
        print(f"{style('Boot image built:', 'green')} {boot}")
        report_failure("OSPI_VMA.bin build failed.", errors, log, layout.checkout)
        raise FlowError("")
    if code != 0:
        # The overlay is complete, so install it even though the boot image failed.
        install_to_artifact(layout, installed)
        report_failure("BOOT_VMA.bin build failed.", errors, log, layout.checkout)
        raise FlowError("")
    ospi = overlay / "OSPI_VMA.bin"
    for image in (boot, ospi):
        if not image.is_file():
            raise FlowError(f"{image.name} was not written: {rel(layout.checkout, image)}")
    print(f"{style('Boot image built:', 'green')} {boot}")
    print(f"{style('OSPI image built:', 'green')} {ospi}")
    install_to_artifact(layout, installed, boot, ospi)


def main(argv: list[str] | None = None) -> int:
    args = list(sys.argv[1:] if argv is None else argv)
    if "-h" in args or "--help" in args:
        print(help_text(), end="")
        return 0
    positional: list[str] = []
    assume_yes = False
    for arg in args:
        if arg == "-y":
            assume_yes = True
            continue
        if arg.startswith("-"):
            print(help_text(), end="", file=sys.stderr)
            return 1
        positional.append(arg)
    if len(positional) != 1:
        print(help_text(), end="", file=sys.stderr)
        return 1
    overlay = Path(positional[0]).expanduser().resolve()
    checkout = overlay.parent
    if (
        not overlay.is_dir()
        or not (overlay / "hw_vma.xpr").is_file()
    ):
        print_error(f"{overlay} is not an overlay project path")
        return 1
    try:
        run(layout_for_overlay(overlay), overlay, assume_yes)
    except KeyboardInterrupt:
        print()
        return 130
    except FlowError as exc:
        if str(exc):
            print_error(str(exc))
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
