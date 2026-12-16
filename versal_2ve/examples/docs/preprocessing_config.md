# preprocess-config Reference

<!--
## Copyright and license statement

Copyright (C) 2025 - 2026 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
[http://www.apache.org/licenses/LICENSE-2.0](http://www.apache.org/licenses/LICENSE-2.0).

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
-->


## Overview

`preprocess-config` configures the input pre-processing stage applied to raw image and video frames before inference. The framework is modular and works with the `x_plus_ml_ort`, `x_plus_ml_vart`, and `spatial_mt_ml_ort` applications, independent of the model.

Pre-processing runs on the `image_processing` HLS kernel on the PL fabric (driven through `vart::PreProcess`) and performs color-space conversion, optional aspect-preserving resize, per-channel mean / scale normalization, and packing into the layout expected by the model's hardware input tensor.

The pipeline is configured by a fixed schema of common fields, plus an output `colour-format` selector that ties the pre-processed buffer to the model's tensor layout and data type.

---

## Common Fields

Every `preprocess-config` accepts the following fields.

| Field                              | Type    | Required | Default                                  | Description                                                                                                                              |
| ---------------------------------- | ------- | -------- | ---------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------- |
| `kernel-name`                      | string  | Together with `kernel-config`\* | `image_processing:{image_processing_1}` | Hardware `image_processing` IP instance bound to this stage (see [Selecting `kernel-name` and `kernel-config`](#selecting-kernel-name-and-kernel-config)) |
| `kernel-config`                    | string  | Together with `kernel-name`\*   | `/run/media/mmcblk0p1/image_processing.cfg` on edge | Path (absolute or relative) to the `image_processing.cfg` describing the IP instance named by `kernel-name` (see [Selecting `kernel-name` and `kernel-config`](#selecting-kernel-name-and-kernel-config)) |
| `mean-r` / `mean-g` / `mean-b`     | float   | Yes      | —                                        | Per-channel mean used for normalization (`y = (x - mean) * scale`)                                                                       |
| `scale-r` / `scale-g` / `scale-b`  | float   | Yes      | —                                        | Per-channel scale used for normalization                                                                                                 |
| `colour-format`                    | string  | No\*     | Auto-derived                             | Pre-processor output format (see [Selecting `colour-format`](#selecting-colour-format)). \*In `x_plus_ml_vart` this field is optional; when omitted the format is derived from the inference tensor's layout and data type assuming RGB color space. Other apps require this field. |
| `resizing-type`                    | string  | No       | `DEFAULT`                                | Image resizing strategy: `DEFAULT` (direct stretch), `LETTERBOX` (aspect-ratio preserving with centered symmetric padding), `PANSCAN` (center-crop then resize). See [Resizing Modes](#resizing-modes). |
| `maintain-aspect-ratio`            | boolean | No       | `false`                                  | When `resizing-type` is `DEFAULT`, controls whether to preserve aspect ratio. Ignored for `LETTERBOX` and `PANSCAN`. |
| `symmetric-padding`                | boolean | No       | `false`                                  | When `resizing-type` is `DEFAULT` and `maintain-aspect-ratio` is `true`, controls whether padding is split equally on both sides. Ignored for `LETTERBOX` and `PANSCAN`. |
| `in-mem-bank`                      | integer | No       | `[mem-bank]` in `image_processing.cfg`   | Optional override of the input memory-bank index. When set, it wins over `in-mem-bank` in the cfg. |
| `out-mem-bank`                     | integer | No       | `[mem-bank]` in `image_processing.cfg`   | Optional override of the output memory-bank index. When set, it wins over `out-mem-bank` in the cfg. |
| `quant-scale-factor`               | float   | No       | from model                               | Overrides the input-tensor quantization factor compiled into the model                                                                   |

\* Provide both `kernel-name` and `kernel-config`, or neither — giving only one is an error. The cfg file named by `kernel-config` must exist. `x_plus_ml_vart`, `x_plus_ml_ort`, and `spatial_mt_ml_ort` take each preprocess bank from `[mem-bank]` in that file unless the same key is set in this JSON, in which case the JSON value wins. A bank missing from both stops startup. `vart_zerocopy` has no JSON override and requires both cfg keys.

To determine the memory-bank connections exposed by a given XCLBIN, run on the target:

```bash
xclbinutil --info --input <xclbin>
```

---

## Selecting `kernel-name` and `kernel-config`

The pre-processing pipeline binds to a specific instance of the `image_processing` PL kernel inside the loaded XCLBIN, and reads that instance's own `image_processing.cfg`. `kernel-name` and `kernel-config` must be given together or not at all — giving only one is an error, because the default for the missing key could describe a different kernel than the one selected. The cfg is not checked against the kernel: pairing an IP with the cfg of another IP is accepted, so make sure each `kernel-config` describes its `kernel-name`.

When neither key is given, the runtime defaults to `image_processing:{image_processing_1}` with the default `image_processing.cfg` path (`/run/media/mmcblk0p1/image_processing.cfg` on edge).

Each `PreProcess` instance reads its own cfg, so every instance is configured independently. Two instances can use the **same** config (e.g. two identical IPs), or **different** configs when the IPs differ in capabilities (pixels per clock, filter taps, supported formats, resolution limits).

To list the kernel instances available in the currently loaded XCLBIN, run on the target:

```bash
xrt-smi program --device 1 --user /run/media/mmcblk0p1/x_plus_ml.xclbin    #program the XCLBIN if not already done
xrt-smi examine --device 1 --report dynamic-regions                        #list the dynamic regions, which include the `image_processing` kernel instances
```

Each kernel instance reported by the second command can be referenced as `image_processing:{<instance_name>}` in `kernel-name`.

### Examples

Two IPs sharing one config:

```json
"preprocess-config": {
  "kernel-name": "image_processing:{image_processing_1}",
  "kernel-config": "/run/media/mmcblk0p1/image_processing.cfg"
}
```
```json
"preprocess-config": {
  "kernel-name": "image_processing:{image_processing_2}",
  "kernel-config": "/run/media/mmcblk0p1/image_processing.cfg"
}
```

Two IPs with different configs:

```json
"preprocess-config": {
  "kernel-name": "image_processing:{image_processing_1}",
  "kernel-config": "/run/media/mmcblk0p1/image_processing_1.cfg"
}
```
```json
"preprocess-config": {
  "kernel-name": "image_processing:{image_processing_2}",
  "kernel-config": "/run/media/mmcblk0p1/image_processing_2.cfg"
}
```

### Errors

- Only one of `kernel-name` and `kernel-config` given: the `PreProcess` constructor fails with an error naming which one was given.
- A value that is not a string: the constructor fails.
- `kernel-config` not a non-empty string, or a cfg file that cannot be opened: the constructor fails; the log names the key or the path.
- A `kernel-name` missing from the XCLBIN: fails when the kernel is created.

---

## Selecting `colour-format`

The `image_processing` IP describes its output in video-format terms (`RGB`, `RGBP`, `RGBX`, `Y_UV8_420`, ...). The inference runtime describes its inputs in tensor-layout terms (`NCHW`, `NHWC`, `NHW`, `HCWNC4`). These two naming systems do not map one-to-one, so `colour-format` is the bridge: it must match both the tensor's memory layout and its element data type.

To look up the model's input tensor layout and data type, use the [`ml_vart`](../cpp_examples/ml_vart/README.md) companion application with the [`--get-model-info`](../cpp_examples/ml_vart/README.md#inspecting-model-metadata) flag:

```bash
ml_vart --get-model-info <model-path>
```

The dumped `<model_basename>_info.json` reports `memory_layout` and `dtype` for every input tensor under both a `cpu` and an `hw` block. Which block to read depends on the runtime that will consume the pre-processed buffer:

- **ONNX RT-based applications** (`x_plus_ml_ort`, `spatial_mt_ml_ort`) always operate against the CPU tensor type. Read `memory_layout` and `dtype` from the `cpu` block.
- **VART-ML-based applications** (`x_plus_ml_vart`) can operate against either the CPU or HW tensor type, selected per model via `inference-config.runner-options.input-tensor-type` (`"CPU"` or `"HW"`). Read `memory_layout` and `dtype` from the block that matches the configured tensor type.

Use that `memory_layout` / `dtype` pair to pick a value from the tables below.

### Quick mapping

The shortlist below is the common subset accepted by all three applications. For dtype / layout combinations not covered here (e.g. NCHW BGR planar, NHWC BGR FP16/BF16, HCWNC4 BGR FP16/BF16), see the per-app coverage in [Accepted values](#accepted-values).

| Tensor memory layout | `colour-format` (INT8) | `colour-format` (FP32)       |
| -------------------- | ---------------------- | ---------------------------- |
| `NCHW`               | `RGBP`                 | `RGBP_FLOAT`                 |
| `NHWC`               | `RGB`, `BGR`           | `RGB_FLOAT`, `BGR_FLOAT`     |
| `HCWNC4`             | `RGBX`, `BGRX`         | —                            |
| `NV12` (raw input)   | `Y_UV8_420`            | —                            |

### Accepted values

Each application parses its own list of `colour-format` strings. The table below is the union of what the three preprocess-driving applications recognize; the per-app columns mark which strings each app accepts. A value not accepted by the chosen app is rejected with `Unknown preprocessing Video Format`.

| Format        | Layout / dtype                                       | `x_plus_ml_vart` | `x_plus_ml_ort` | `spatial_mt_ml_ort` |
| ------------- | ---------------------------------------------------- | :--------------: | :-------------: | :-----------------: |
| `RGB`         | NHWC INT8 RGB interleaved                            | x                | x               | x                   |
| `BGR`         | NHWC INT8 BGR interleaved                            | x                | x               | x                   |
| `RGBP`        | NCHW INT8 RGB planar                                 | x                | x               | x                   |
| `BGRP`        | NCHW INT8 BGR planar                                 |                  | x               |                     |
| `RGBX`        | HCWNC4 INT8 RGB with 4-byte channel padding          | x                | x               | x                   |
| `BGRX`        | HCWNC4 INT8 BGR with 4-byte channel padding          | x                | x               | x                   |
| `Y_UV8_420`   | NV12 semi-planar Y plus interleaved UV at 4:2:0      | x                | x               | x                   |
| `RGB_FLOAT`   | NHWC FP32 RGB interleaved                            | x                | x               | x                   |
| `BGR_FLOAT`   | NHWC FP32 BGR interleaved                            | x                | x               | x                   |
| `RGBP_FLOAT`  | NCHW FP32 RGB planar                                 | x                | x               | x                   |
| `RGB_FP16`    | NHWC FP16 RGB interleaved                            | x                | x               |                     |
| `BGR_FP16`    | NHWC FP16 BGR interleaved                            |                  | x               |                     |
| `RGB_BF16`    | NHWC BF16 RGB interleaved                            | x                | x               |                     |
| `BGR_BF16`    | NHWC BF16 BGR interleaved                            |                  | x               |                     |
| `RGBP_FP16`   | NCHW FP16 RGB planar                                 | x                | x               |                     |
| `RGBP_BF16`   | NCHW BF16 RGB planar                                 | x                | x               |                     |
| `BGRP_FP16`   | NCHW FP16 BGR planar                                 |                  | x               |                     |
| `BGRP_BF16`   | NCHW BF16 BGR planar                                 |                  | x               |                     |
| `RGBX_BF16`   | HCWNC4 BF16 RGB with 4-byte channel padding          | x                | x (also accepts `RGBx_BF16`) | x (only `RGBx_BF16`) |
| `RGBX_FP16`   | HCWNC4 FP16 RGB with 4-byte channel padding          | x                |                 |                     |
| `BGRX_BF16`   | HCWNC4 BF16 BGR with 4-byte channel padding          | x                |                 |                     |
| `BGRX_FP16`   | HCWNC4 FP16 BGR with 4-byte channel padding          | x                |                 |                     |


---

## Resizing Modes

The `resizing-type` field selects the scaling policy applied during pre-processing. Combined with `maintain-aspect-ratio` and `symmetric-padding` (for DEFAULT only), it controls how the source frame is fitted to the model's input dimensions.

| Mode | Description | Configuration |
|------|-------------|----------------|
| **DEFAULT** | Direct stretch-to-fit resize to output dimensions. Optionally use `maintain-aspect-ratio` and `symmetric-padding` flags to preserve aspect ratio with padding. | `"resizing-type": "DEFAULT"` |
| **LETTERBOX** | Preserve aspect ratio with centered symmetric padding. Content is not cropped. | `"resizing-type": "LETTERBOX"` (do NOT include `maintain-aspect-ratio` or `symmetric-padding` fields) |
| **PANSCAN** | Center-crop the source to match output aspect ratio, then resize without padding. Content may be cropped. | `"resizing-type": "PANSCAN"` (do NOT include `maintain-aspect-ratio` or `symmetric-padding` fields) |

**Notes:**
- For LETTERBOX, padding is always symmetric (centered).
- `maintain-aspect-ratio` and `symmetric-padding` are only evaluated when `resizing-type` is DEFAULT; they are ignored for LETTERBOX and PANSCAN.
- When using DEFAULT with `maintain-aspect-ratio: true` and `symmetric-padding: false`, padding is applied on one side only.

---

## Examples

### ResNet50-style classification (NCHW INT8, PANSCAN)

```json
"preprocess-config": {
  "mean-r": 123.675,
  "mean-g": 116.28,
  "mean-b": 103.53,
  "scale-r": 0.017124,
  "scale-g": 0.017507,
  "scale-b": 0.017429,
  "colour-format": "RGBP",
  "resizing-type": "PANSCAN"
}
```

### YOLOX-style detection (HCWNC4 INT8, LETTERBOX)

```json
"preprocess-config": {
  "mean-r": 0,
  "mean-g": 0,
  "mean-b": 0,
  "scale-r": 1.0,
  "scale-g": 1.0,
  "scale-b": 1.0,
  "colour-format": "RGBX",
  "resizing-type": "LETTERBOX"
}
```

---

## Related documentation

- **[postprocessing_config.md](postprocessing_config.md)** — `postprocess-config`: post-processing functions applied to raw inference output tensors.
- **[metaconvert_config.md](metaconvert_config.md)** — `metaconvert-config`: overlay rendering (`MetaConvert` / `Overlay`) keyed off `postprocess-config.type`.
