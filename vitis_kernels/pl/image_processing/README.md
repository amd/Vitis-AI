<!--
Copyright (C) 2026 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
http://www.apache.org/licenses/LICENSE-2.0.

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
-->

# Pre-processing PL Kernel

Pre-processing in machine learning is a crucial step that involves preparing and transforming data into a suitable format given as input to the machine learning models.

Examples of pre-processing tasks include resizing, color space conversion, mean subtraction, and normalization. Although these operations can be achieved in software, the performance benefit is substantial when accelerated in hardware. We use a Vitis High-Level Synthesis (HLS) kernel named "Image Processing" that can be implemented in the Programmable Logic (PL) region of the Versal Adaptive SoC for pre-processing.

This kernel is common to all reference designs: VEK385 Rev-A, VEK385 Rev-B (all `build.cfg` variants), and RAVE2. Each design's `vitis_prj` builds and links this same source.

## Features of the Pre-processing Kernel

- Memory-mapped AXI4 interface
- Supports spatial resolutions from 16 × 16 up to 3840 × 2160
- Converts input color images of one size to output color images of a different size
- Can process four pixels per clock
- The pre-processing PL IP is clocked at 300 MHz.
- Supports INT8 pixel data types of RGB8, BGR8, RGBX8, BGRX8, RGBP (Planar RGB), BGRP (Planar BGR), NV12, and GRAY8 formats for both input and output.
- Supports floating-point and BF16 pixel data types on the output side.
- Supports FP32 pixel data types: RGB_FLOAT, RGBP_FLOAT (Planar RGB), BGR_FLOAT, BGRP_FLOAT (Planar BGR), and GRAY32_FLOAT, available only on the output side.

  > **Note:** FP32 pixel formats store pixel data as a float data type in 4 bytes instead of a single byte.

- Supports BF16 pixel data types: RGB_BF16, BGR_BF16, RGBP_BF16 (Planar RGB), BGRP_BF16 (Planar BGR), RGBx_BF16, BGRx_BF16, and GRAY_BF16, available only on the output side.

  > **Note:** BF16 formats store pixel data as BF16 (Brain Float 16) in 2 bytes instead of a single byte.

- Supports FP16 pixel data types: RGB_FP16, BGR_FP16, RGBP_FP16 (Planar RGB), BGRP_FP16 (Planar BGR), RGBx_FP16, BGRx_FP16, and GRAY_FP16, available only on the output side.

  > **Note:** FP16 formats store pixel data in 2 bytes instead of a single byte.

- Dynamically configurable source and destination buffer addresses
- Supports bilinear interpolation for resizing
- Supports 64-bit DDR memory address access
- Supports interrupts to notify the APU upon kernel completion

## Pre-processing Kernel Block Diagram

<img src="images/pre1.png" alt="Pre-processing kernel block diagram" width="600">

## Address Mapping of the Pre-processing Kernel

The Vitis tool links the pre-processing kernel to the pre-defined Vitis platform. Upon linking, the kernel interfaces are automatically connected to the corresponding IPs. The AXI4-Lite interface of the pre-processing kernel allows you to dynamically control parameters within the core. These kernel registers can be configured through the AXI4-Lite interface by using VART X pre-processing APIs running on the APU.

The following diagram shows the address mapping of the pre-processing PL kernel in the X+ML Reference Design.

<img src="images/pre2.png" alt="Address mapping of the pre-processing PL kernel" width="600">

## Pre-processing Resource Utilization

Pre-processing is implemented using PL hardware on the XC2VE3858 Versal Adaptive SoC device that is present on the VEK385 board. The following table summarizes the resource utilization numbers of this kernel.

<img src="images/pre3.png" alt="Pre-processing kernel resource utilization" width="600">

## Vek385 Rev-B System Resource Utilization

Refer to the following table for system resource utilization of X+ML reference design.

<img src="images/pre4.png" alt="System resource utilization of the X+ML reference design" width="600">

## Source Directory Contents

| Path | Purpose |
| --- | --- |
| `src/` | HLS sources (`image_processing.cpp`, scaler, CSC, resampler and DMA stages) |
| `image_processing_config.h` | Compile-time configuration: max resolution, samples per clock, scale mode, enabled input/output formats |
| `create_imgproc_config.sh` | Generates `image_processing.cfg` (enabled VVAS video formats, scaler settings and, when the header defines them, the `[mem-bank]` section) from the config header |
| `Makefile` | Builds `image_processing.xo` with `v++` |
| `images/` | Figures used in this document |

Floating-point, BF16, and FP16 outputs require their matching INT8 format to be enabled in `image_processing_config.h` (for example, `HAS_RGB_BF16` requires `HAS_RGB8_YUV8`). `create_imgproc_config.sh` validates this when generating `image_processing.cfg`.

## Memory bank indexes (`[mem-bank]`)

The applications `vart_zerocopy`, `x_plus_ml_vart`, `x_plus_ml_ort` and `spatial_mt_ml_ort` allocate the preprocess input and output buffers on XRT memory banks. They take the indexes from the `[mem-bank]` section of `image_processing.cfg` instead of from the application code:

```ini
[mem-bank]
in-mem-bank: <index>
out-mem-bank: <index>
```

The index is the `MEM_TOPOLOGY` index of the xclbin that connects the `image_processing` AXI master (`m_axi_mm_video`) to a memory. It depends on the platform and on the `sp=image_processing_1.m_axi_mm_video:<memory>` line in the design's link configuration, so the application cannot choose it.

**Where the values come from.** Each reference design sets them in its own copy of the config header, `vitis_prj/vitis_kernels_config/image_processing/image_processing_config.h`:

```c
#define IMGPROC_IN_MEM_BANK         <index>
#define IMGPROC_OUT_MEM_BANK        <index>
```

`create_imgproc_config.sh` writes the `[mem-bank]` section only when the header defines **both** macros. The shared header in this directory defines neither, so a cfg generated from it has no `[mem-bank]` section. The applications then stop at startup unless the model JSON sets both `in-mem-bank` and `out-mem-bank`.

| Design | Header | `IMGPROC_IN_MEM_BANK` / `IMGPROC_OUT_MEM_BANK` |
| --- | --- | --- |
| VEK385 Rev-A | `versal_2ve/reference_design/vek385/rev-a/vitis_prj/vitis_kernels_config/image_processing/` | 2 / 2 |
| VEK385 Rev-B | `versal_2ve/reference_design/vek385/rev-b/vitis_prj/vitis_kernels_config/image_processing/` | 3 / 3 |
| RAVE2 | `versal_2ve/reference_design/rave2/vitis_prj/vitis_kernels_config/image_processing/` | 2 / 2 |

**Checking or changing a value.** After the build, read the memory indexes of the xclbin on the target:

```bash
xclbinutil --info --input /run/media/mmcblk0p1/x_plus_ml.xclbin
```

Under `Memory Configuration`, use an `Index` that the `image_processing` arguments `ms_maxi_srcbuf` and `ms_maxi_dstbuf` are connected to. If you change the DDR layout, the `sp=` line or the platform, update both macros in that design's header and rebuild, so the generated `image_processing.cfg` carries the new values. Do not edit the cfg on the board to work around a wrong build.

**How an application resolves the banks.** An application reads `/run/media/mmcblk0p1/image_processing.cfg`, or the file named by `kernel-config` in its JSON. Setting `in-mem-bank` or `out-mem-bank` in the application's `preprocess-config` overrides the same key from the file. The cfg file must exist, and a bank missing from both the file and the JSON stops startup. `vart_zerocopy` has no JSON override and requires both keys in the file. See [preprocessing_config.md](../../../versal_2ve/examples/docs/preprocessing_config.md) for the JSON fields.

## Building

The kernel is built as part of each reference design's Vitis application build (`create_vitis_app.sh`), which uses the design's `vitis_prj` Makefiles. See the reference design documentation for the full flow:

- [Reference designs overview](../../../versal_2ve/reference_design/README.md)
- [VEK385 Rev-B `vitis_prj`](../../../versal_2ve/reference_design/vek385/rev-b/vitis_prj/README.md)

To change the supported formats or maximum resolution, edit `image_processing_config.h` and rebuild the Vitis application.
