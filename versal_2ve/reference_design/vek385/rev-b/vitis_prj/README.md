<!--
Copyright (C) 2025 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
http://www.apache.org/licenses/LICENSE-2.0.

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
-->

# Vitis X+ML Application Build for VEK385

**X+ML** — PL/VART-X vision pipeline interface plus AI Engine ML inference; see [examples glossary](../../../../examples/docs/glossary.md#amd-software-stacks).

## 1. Vitis Application Build

Apply the required Vivado patches, [AR000040517](https://adaptivesupport.amd.com/s/article/000040517?language=en_US) and [AR000040616](https://adaptivesupport.amd.com/s/article/000040616?language=en_US), before running `../create_pfm_hw.sh` or building this Vitis application. After applying them, source the Vitis environment and set `XILINX_PATH` to the patch directories:

Before building, run [`../create_pfm_hw.sh`](../create_pfm_hw.sh) and confirm that both platform XSA files are present in `../hw/`:

- `example_design_pfm_fixed.xsa` — fixed platform used by the Linux software and device-tree build.
- `example_design_pfm_extensible.xsa` — extensible platform used by this Vitis application build.

```bash
source <VITIS_INSTALL_PATH>/2026.1/Vitis/settings64.sh
export XILINX_PATH=<AR000040517_PATCH_PATH>/vivado:<AR000040616_PATCH_PATH>/vivado
```

> **Caution:** Keep `build.cfg` unchanged after the hardware build and through this Vitis application build. The Vitis project must use the same DDR layout and other build settings as the platform created by `create_pfm_hw.sh`; changing the configuration between stages can produce an incompatible overlay.

The Vitis project builds the 36-column AI Engine graph with GMIO weights from `link/aie_wts_dma/aie` and links it with the PL kernel below and the extensible platform `.xsa` to produce the **X+ML overlay PDI**:

- **Image processing PL kernel** (see the [Pre-processing PL kernel README](../../../../../vitis_kernels/pl/image_processing/README.md); shared by Rev-A and Rev-B).

### image_processing memory banks

The preprocess applications (`vart_zerocopy`, `x_plus_ml_vart`, `x_plus_ml_ort`, `spatial_mt_ml_ort`) read the memory-bank indexes from the `[mem-bank]` section of `image_processing.cfg`. For Rev-B this is `in-mem-bank: 3` and `out-mem-bank: 3`, set by `IMGPROC_IN_MEM_BANK` and `IMGPROC_OUT_MEM_BANK` in `vitis_kernels_config/image_processing/image_processing_config.h`. The build packages the generated `image_processing.cfg` in the overlay, and the board setup copies it to `/run/media/mmcblk0p1/`. Rev-B links `image_processing_1.m_axi_mm_video` to `LPDDR` (see `link/aie_wts_dma/system_x1x4.cfg`), which these indexes match. If the topology changes, update both macros and rebuild. See the [Pre-processing PL kernel README](../../../../../vitis_kernels/pl/image_processing/README.md#memory-bank-indexes-mem-bank).

## 2. Usage
```
make clean
make all
```
