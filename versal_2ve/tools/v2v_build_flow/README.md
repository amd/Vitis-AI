<!--
Copyright (C) 2026 Advanced Micro Devices, Inc.
Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at
    http://www.apache.org/licenses/LICENSE-2.0
Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# v2v_build_flow

The vitis to vivado flow utility exports Vitis link as a VMA and creates a Vivado project with the VMA imported. After design implementation in Vivado, it exports the fixed XSA and builds the overlay artifacts, plus BOOT_VMA.bin and OSPI_VMA.bin when the base design changed. The utility is split into two scripts so that the hardware design can be changed in the Vivado GUI between them.

| Step | Script | Result |
|---|---|---|
| 1 | `v2v_build_env.sh` | Environment for the scripts |
| 2 | `v2v_package.py <XSA path>` | Create VMA, and the Vivado project `hw_vma/hw_vma.xpr` with the VMA imported |
| 3 | Vivado GUI (manual steps) | Edit the block design and generate the device image |
| 4 | `v2v_build_artifacts.py <hw_vma>` | Create fixed XSA, VMA overlay, and `BOOT_VMA.bin` and `OSPI_VMA.bin` if the base design changed |

## Prerequisites

1. **Python 3.11 or newer** (both scripts). The scripts use only the standard library.
2. **Pre-built Telluride `hw` and `sw` modules.** The `hw` build produces the base design (`example_design.xpr` and the fixed and extensible XSAs) that the scripts consume. The `sw` build sets up the Yocto tree that is reused to build `BOOT_VMA.bin` and `OSPI_VMA.bin`.

## Step 1: Set up the environment

Edit `v2v_build_env.sh` in this folder:

- Optionally set the path of the Vitis settings64.sh in the source line of this file. Skip it if vivado and v++ are already on PATH.
- Set `XILINX_PATH` to the colon-separated Vivado patch folders for AR000040517 and AR000040616. Apply both patches for Vivado 2026.1 or earlier. Without them, the HLS IPs may fail with `[HLS 207-974]`. When set, the scripts print the value, and each folder must exist.
- Set `XILINXD_LICENSE_FILE` when Vivado or Vitis needs a license file or license server. Leave it unset if your shell already has the license.
- Set `VITIS_PRJ_PATH` to the `vitis_prj` directory. Both scripts need it. When unset/left empty, it assumes the path to be `<XSA path>/../vitis_prj`.
- Set `SW_DIR_PATH` to the directory that contains `yocto/`. `v2v_build_artifacts.py` uses it to build `BOOT_VMA.bin` and `OSPI_VMA.bin`. When unset/left empty, it assumes the path to be `<XSA path>/../sw`.
- Set `YOCTO_TMP_DIR` to a local-disk folder for the Yocto output. It is needed only when the Yocto tree is on NFS.
- Optionally set `NPU_FW_ELF` to the NPU firmware ELF that is merged into the overlay PDI when `NPU_FW=1`. `v2v_build_artifacts.py` uses it. When unset, the Makefile's default path is used.

Source the script:

```bash
source <path to v2v_build_flow>/v2v_build_env.sh
```

Skip this step if your shell already has the Vitis environment set, meaning `vivado` and `v++` are on `PATH`. The scripts check only for those two commands and the optional variables above. The scripts exit with a message if either command is missing.

## Step 2: Create the VMA and the Vivado project

This script creates the VMA, clones the base design Vivado project, and imports the VMA into it.

```bash
python3 v2v_package.py <XSA path>
```

`<XSA path>` is the `hw` work tree from `make -C hw all`. It must contain `example_design.xpr`, the fixed and extensible XSAs, and the implemented `example_design.runs/impl_1`. If the VMA or `hw_vma` already exists, the script asks whether to regenerate. If only the VMA file exists, answering No keeps the VMA and still builds the Vivado project.

Outside a terminal, if `hw_vma` already exists the script exits with an error unless `-y` is passed.

A running stage is one line that updates in place, then a result line:

```text
[######--------------]  30%   VMA export, integrating the design
[1/2] VMA export ............... done (10m 02s)
```

A failure replaces `done` with `failed`, prints `VMA creation failed.` or `Vivado project with VMA import failed.`, then the log path, for example `Refer to vitis_prj/vma.make.log for more details.`

## Step 3: Edit the design in Vivado

1. Open the VMA imported Vivado project (`hw_vma.xpr`) from the shell where `v2v_build_env.sh` is sourced.
2. Update the base or extensible design as required, then synthesize, implement and generate the device image.

## Step 4: Create the artifacts

This script exports the fixed XSA and builds the overlay, plus `BOOT_VMA.bin` and `OSPI_VMA.bin` when the base design changed.

```bash
python3 v2v_build_artifacts.py <hw_vma>
```

`<hw_vma>` is the directory that contains `hw_vma.xpr` and the device image, which is `<XSA path>/../hw_vma`.

It produces, under `<hw_vma>`:
- `example_design_pfm_fixed_vma.xsa`: the fixed XSA exported from the project.
- `overlay_vma/`: the VMA overlay pdi/dtbo.
- `BOOT_VMA.bin`: built when `pr_verify` reports the overlay is not compatible with the base design, or when the XSA's boot inputs differ from the base platform.
- `OSPI_VMA.bin`: the OSPI flash image, built together with `BOOT_VMA.bin`.

If the folder `<XSA path>/../artifacts/amd/boot_images` exists, the script also copies `overlay_vma/`, `BOOT_VMA.bin` and `OSPI_VMA.bin` if they are built.

If `overlay_vma/` already exists, the script asks before replacing it. Outside a terminal it exits with an error unless you pass `-y`, which answers Yes to every question.

If `BOOT_VMA.bin` or `OSPI_VMA.bin` already exists, the script asks whether to rebuild them if the base design changed. The two images are kept or rebuilt together. Answering No keeps both existing images, even when the base design changed. Outside a terminal this question is answered No without an error, unless you pass `-y`. When the images are rebuilt, the old `BOOT_VMA.bin` and `OSPI_VMA.bin` in `<hw_vma>` are deleted first, so a failed boot build leaves neither image in `<hw_vma>`, and `artifact/` keeps its previous images.

If `BOOT_VMA.bin` builds and the OSPI build fails, the script stops with an error. The overlay is still copied to `artifacts/`, and `BOOT_VMA.bin` stays in `<hw_vma>` without being copied, so `artifacts/` never holds a new boot image beside an old OSPI image.

A running stage is one line that updates in place. This script does not print a done or failed line. After the XSA export it prints either `No base design change, building overlay_vma pdi/dtbo` or `Identified base design change, ...`. It then prints `Overlay built: <hw_vma>/overlay_vma`, the `Boot image built` and `OSPI image built` lines for the images that were built, and a `Copied` line, or a warning when `artifact/amd/boot_images` does not exist. A failure prints a title such as `Fixed XSA export or pr_verify failed.` and the log path from the table below.

## Logs

| Script | Stage | Log read on failure |
|---|---|---|
| `v2v_package.py` | VMA export | `<XSA path>/../vitis_prj/vma.make.log` |
| | Vivado project | `<XSA path>/../hw_vma/vivado.log` |
| `v2v_build_artifacts.py` | XSA export | `<hw_vma>/artifacts.vivado.log` |
| | VMA package | `<XSA path>/../vitis_prj/vma_package.make.log` |
| | `BOOT_VMA.bin` and `OSPI_VMA.bin` | `<hw_vma>/boot.log` |
