## VEK280 top-level build (AMD-EDF / Yocto, 2026.1)

Requires the 2026.1 Vitis tools on PATH (for sdtgen / v++ / xclbinutil / bootgen) plus the Yocto
host build tools. This is an **AMD-EDF flow**: the boot
artifacts (u-boot, ATF, device-tree, rootfs) are produced by bitbake from the EDF yocto-manifests.
See the "In AMD internal networks" section of `README_AMD.md` for the exact 2026.1 Vitis tool path.


### Prerequisites

Before running `make` for the first time, provision the required host tools by running:

```bash
bash setup_yocto_host.sh
```

This installs all required build-time host packages (including `bmaptool`, `wic`, `chrpath`,
`diffstat`, and others). `make` assumes these are already on PATH and will fail fast if any
are missing.

> **Note:** `setup_yocto_host.sh` requires `sudo` and is intended to be run once per build
> host.

### Yocto layers

Two layers are **generated** files, committed to git:

| Layer | Where | Scope |
|---|---|---|
| `meta-vek280` | `sw/yocto/` | this board's BSP deltas (DT bbappend, u-boot bootcmd, kernel autoload, WKS) |
| `meta-vitis-ai` | `../common/edf/yocto/` | the AI stack — **shared by every AMD-EDF board** |

Regenerate both with `./amd-edf_env_config.sh` (a symlink to the shared generator in
`../common/edf/`). Everything board-specific comes from `board.env` (`BOARD_MACHINE`,
`SOC_MACHINE`, `NPU_DTSI`, `KERNEL_LOAD_ADDR`, `MMC_DEV`, ...); the layer, WKS and bootcmd names derive from
this directory's name.

The one board-specific file in the AI layer, `99-npuip.rules`, lives in `sw/mipso-udev/files/`
and is overlaid onto the shared layer by `create_pfm_sw.sh::_sw_fold_layer()` at build time.

Commit the generator, `sw/yocto/` and `../common/edf/yocto/` together.

### Usage
```
make all          # or: ./create_image.sh
make clean        # or: ./clean_image.sh   (granular: ./clean_image.sh hw vitis edf output)
```
`SKIP_SNAPSHOT=1 make all` bypasses the ResNet50 snapshot stage.

The top-level `Makefile` is a thin launcher; all build/clean orchestration lives in the scripts
(`create_image.sh` / `clean_image.sh`).

`make all` runs the following stages (see `create_image.sh`):
```
0. ResNet50 TF2 snapshot generation (docker)            [skippable: SKIP_SNAPSHOT=1]
1. create_pfm_hw.sh     — Vivado extensible XSA (hw/)
2. link_vitis_app.sh    — v++ link -> LINK_XSA (+ post-link fpga_info)
3. create_pfm_sw.sh     — AMD-EDF/Yocto SW: device-tree, BOOT assets, rootfs WIC, SDK
4. package_vitis_app.sh — v++ -p package (overlay xclbin + EDF BOOT.BIN)
5. image_assemble.sh    — wic cp BOOT.BIN + xclbin + snapshots -> bootable WIC
```
On success, the `output/` directory contains the final deliverables:
`*_vitis_assembled.wic`, `x_plus_ml.xclbin`, `BOOT.BIN`, `version.txt`,
`npu_*_utilization.rpt`, and (unless `NO_SDK_BUILD=1`) `sdk.sh`.
