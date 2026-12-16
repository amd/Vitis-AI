# Updating the Camera Inference Pipeline for a New AI Model

## Introduction

The VEK385 reference design ships with ready-to-run scripts for
**YOLOX-M INT8** (object detection) and **ResNet-50 INT8** (classification).
To run a different model — for example a YOLOv8-M compiled for BF16 — the
model must first be acquired and compiled for the target NPU, as it is
not included in this package. Once the compiled model is ready, you
need to:

1. Deploy the compiled model to the board.
2. Create inference JSON config files (one per camera).
3. Create or adapt a run script with the model's preprocessing profile.

This guide walks through each step using **YOLOv8-M BF16** as a worked
example, starting from the existing YOLOX-M INT8 script and configs.

> **Prerequisites:**
> - The model has been compiled with the [Vitis AI 6.4 tools](https://vitisai.docs.amd.com/projects/gen2/en/6.4/docs/model_compilation/compiling.html) for the target NPU.
> - If the model requires a data type not enabled in the bitstream (e.g., BF16),
>   the bitstream must be rebuilt first — see [Enabling New Data Types and Layouts](enabling_new_datatypes_and_layouts.md).
> - Familiarity with the [GStreamer Pipeline Details](Design_details_streaming_ref_design.md#gstreamer-pipeline-details) and
>   the [Streaming Preprocess IPs](streaming_preprocess_ips.md).

---

## Root Filesystem Paths

All runtime files live at fixed paths on the target root filesystem:

| What | Path on rootfs | Description |
|------|----------------|-------------|
| **Run scripts** | `/etc/vvas/examples/camera/` | Launch scripts (e.g., `camera_run_yoloxm.sh`) |
| **Inference JSON configs** | `/etc/vvas/configs/infer/` | Per-camera `vvas_xinfer` config files |
| **Metaconvert config** | `/etc/vvas/configs/metaconvert/metaconvert_config.json` | Overlay drawing config (shared by all models) |
| **Preprocess helper** | `/etc/vvas/examples/camera/compute_preprocess_params.sh` | Computes Q23 mean/scale and programs V4L2 controls |
| **Compiled models** | `/etc/vai/models/<model_name>/` | VART `.rai` model files |
| **Postprocess libraries** | `/usr/lib/libvvascore_postprocess_*.so` | Model-family postprocessors |
| **XCLBIN** | `/run/media/mmcblk0p1/x_plus_ml.xclbin` | PL + AIE overlay |

### Source locations in the VVAS repo

The run scripts and configs are built from the
[VVAS source tree](https://github.com/amd/VVAS/tree/release/6.4) and installed into the
rootfs via the Yocto build:

| What | Source path (relative to VVAS repo root) |
|------|------------------------------------------|
| Run scripts | [`vvas-examples/scripts/camera/`](https://github.com/amd/VVAS/tree/release/6.4/vvas-examples/scripts/camera) |
| Inference JSON configs | [`vvas-examples/configs/infer/`](https://github.com/amd/VVAS/tree/release/6.4/vvas-examples/configs/infer) |
| Metaconvert config | [`vvas-examples/configs/metaconvert/metaconvert_config.json`](https://github.com/amd/VVAS/tree/release/6.4/vvas-examples/configs/metaconvert) |
| Preprocess helper | [`vvas-examples/scripts/camera/compute_preprocess_params.sh`](https://github.com/amd/VVAS/tree/release/6.4/vvas-examples/scripts/camera) |
| Postprocess libraries | [`vvas-gst-plugins/sys/infer/vvas_postprocess_models/`](https://github.com/amd/VVAS/tree/release/6.4/vvas-gst-plugins/sys/infer/vvas_postprocess_models) |

---

## Step 1 — Deploy the Compiled Model

Copy the compiled `.rai` model file to the board under `/etc/vai/models/`:

```bash
# On the target board (or via scp):
mkdir -p /etc/vai/models/yolov8m_bf16
cp yolov8m_bf16.rai /etc/vai/models/yolov8m_bf16/
```

The path `/etc/vai/models/yolov8m_bf16/yolov8m_bf16.rai` is then
referenced in the inference JSON config.

---

## Step 2 — Create Inference JSON Configs

Each camera needs its own JSON config file that specifies the model path,
AIE column assignment, and postprocessing settings. The design uses
one config per camera, with different `start-column` values so each
camera gets a dedicated AIE partition.

### Config structure

```json
{
  "infer-config": {
    "inference-level": 1,
    "model-format": "RGB",
    "inference-backend-runtime": "vart",
    "vart-config": {
      "vart-model-path": "<model path on rootfs>",
      "start-column": <AIE start column>,
      "aie-columns-sharing": false
    }
  },
  "postprocess-config": {
    "library-path": "<postprocess .so path>",
    "library-config": {
      <model-family-specific options>
    }
  }
}
```

### Key fields to set per model

| Field | Description | How to determine |
|-------|-------------|------------------|
| `vart-model-path` | Absolute path to the `.rai` file on rootfs | Where you copied the model in Step 1 |
| `start-column` | AIE column partition start | Depends on model's column requirement and number of cameras; check the model's compilation output |
| `aie-columns-sharing` | `true` = time-multiplex the partition; `false` = exclusive | Use `false` when each camera has its own partition |
| `library-path` | Postprocess shared object | `/usr/lib/libvvascore_postprocess_yolo-1.0.so` for YOLO, `/usr/lib/libvvascore_postprocess_resnet50-1.0.so` for ResNet |
| `library-config` | Postprocess options (preset, thresholds, etc.) | See [Postprocess Library Reference](https://github.com/amd/VVAS/blob/release/6.4/vvas-gst-plugins/sys/infer/vvas_postprocess_models/README.md) |

### YOLOv8-M BF16 example

Create one config file per camera. The only difference between them is `start-column`:

**`yolov8m_bf16_vart_extppe_column0.json`:**

```json
{
  "infer-config": {
    "inference-level": 1,
    "model-format": "RGB",
    "inference-backend-runtime": "vart",
    "vart-config": {
      "vart-model-path": "/etc/vai/models/yolov8m_bf16/yolov8m_bf16.rai",
      "start-column": 0,
      "aie-columns-sharing": false
    }
  },
  "postprocess-config": {
    "library-path": "/usr/lib/libvvascore_postprocess_yolo-1.0.so",
    "library-config": {
      "preset": "yolov8",
      "apply_sigmoid": true,
      "conf_thresh": 0.5,
      "iou_thresh": 0.45
    }
  }
}
```

Repeat for each additional camera (up to 6), incrementing `start-column` by the model's column requirement (e.g., column 0, 4, 8, 12, 16, 20).

---

## Step 3 — Create or Adapt the Run Script

The run scripts are organized into numbered sections. To add a new model,
copy an existing script and modify **Section 1 (Model Settings)** and,
for BF16 models, **Section 3 (Platform Layout)**.

### Section 1 — Model Settings (always change)

These parameters define the model's identity and preprocessing profile:

```bash
# ---- 1. MODEL SETTINGS — edit these to run a different model ----
MODEL_NAME="YOLOv8-M-BF16"           # Display name in log output
LOG_TAG="camera-yolov8m-bf16"         # Log prefix tag
readonly TENSOR_WIDTH=640              # Model input width
readonly TENSOR_HEIGHT=640             # Model input height
readonly MEAN_R=0                      # Per-channel mean (RGB order)
readonly MEAN_G=0
readonly MEAN_B=0
readonly SCALE_R=0.00392157            # Per-channel scale (RGB order)
readonly SCALE_G=0.00392157            # 1/255 for YOLOv8 [0,1] normalization
readonly SCALE_B=0.00392157
readonly QUANT_SCALE_FACTOR=1          # BF16: no quantization folding
INFER_CFGS=(                           # Per-camera inference JSON configs (one entry per camera, up to 6)
  "$INFER_DIR/yolov8m_bf16_vart_extppe_column0.json"
  "$INFER_DIR/yolov8m_bf16_vart_extppe_column4.json"
  "$INFER_DIR/yolov8m_bf16_vart_extppe_column8.json"
  "$INFER_DIR/yolov8m_bf16_vart_extppe_column12.json"
  "$INFER_DIR/yolov8m_bf16_vart_extppe_column16.json"
  "$INFER_DIR/yolov8m_bf16_vart_extppe_column20.json"
)
```

#### How to determine each parameter

| Parameter | How to determine | Example |
|-----------|------------------|---------|
| `TENSOR_WIDTH`, `TENSOR_HEIGHT` | Model input resolution from the compilation config or `flexmlrt-hsi.json` `cpu_shape` | 640×640 for YOLO, 224×224 for ResNet |
| `MEAN_R/G/B` | Model training preprocessing — typically from the model card or training code | `0,0,0` for YOLO; `123.675, 116.28, 103.53` for ImageNet ResNet |
| `SCALE_R/G/B` | Model training preprocessing — per-channel scale factor. The preprocess IP applies `output = (pixel − mean) × scale × quant_scale` | `1/255` for YOLOv8; `0.017124, 0.017507, 0.017429` for ResNet |
| `QUANT_SCALE_FACTOR` | For **INT8**: the quantization folding factor (e.g., `0.5` for YOLOX, `32` for ResNet). For **BF16/FP16/FP32**: always `1` — no integer quantization; the IP outputs full-precision floating-point values | `0.5` (INT8 YOLOX), `1` (BF16 YOLOv8) |
| `INFER_CFGS` | The JSON files created in Step 2 | Filenames follow the pattern `<model>_<type>_vart_extppe_column<N>.json` |

### Section 3 — Platform Layout (change for BF16)

For BF16 models, the tensor data path uses different formats than INT8:

```bash
# ---- INT8 (default design): ----
readonly TENSOR_FORMAT=RGBx                    # GStreamer format for v4l2src caps
readonly TENSOR_MEDIA_FORMAT=RGBA8888_1X32     # media-ctl pad format

# ---- BF16: ----
readonly TENSOR_FORMAT=RGB_BF16                        # VVAS-custom GStreamer format
readonly TENSOR_MEDIA_FORMAT=RGBA_BF16161616_1X64      # BF16 media-ctl pad format
```

Additionally, the **tensor v4l2src caps** must omit the `format=` constraint
for BF16. The standard GStreamer `v4l2src` element cannot advertise
VVAS-custom BF16 format names, so the caps use only width, height, and
framerate — the media-ctl pad format ensures the driver produces BF16:

```bash
# INT8 tensor caps (explicit format):
! video/x-raw,format=RGBx,width=640,height=640,framerate=25/1

# BF16 tensor caps (no format — auto-negotiated):
! video/x-raw,width=640,height=640,framerate=25/1
```

The `TENSOR_MEDIA_FORMAT` value depends on the data type and layout.
Refer to the [Supported media-ctl and v4l2-ctl Formats](streaming_preprocess_ips.md#supported-media-ctl-and-v4l2-ctl-formats)
table in the Preprocess IPs documentation.

### Sections that do NOT change

The remaining sections (2: Runtime Options, 4: Helpers, 5: Validation,
6: Camera Setup, 7: Pipeline, 8: Entry Point) are model-independent and
can be reused as-is.

---

## Quick Start: Copying an Existing Script

The fastest way to add a new model is to copy and edit:

```bash
# On the host, in the VVAS source tree (https://github.com/amd/VVAS):
cd vvas-examples/scripts/camera/

# Copy the closest existing script:
cp camera_run_yoloxm.sh camera_run_yolov8m_bf16.sh

# Edit Section 1 (model settings) and Section 3 (BF16 formats):
vi camera_run_yolov8m_bf16.sh
```

Then create the per-camera inference JSON configs in [`vvas-examples/configs/infer/`](https://github.com/amd/VVAS/tree/release/6.4/vvas-examples/configs/infer)
and rebuild or copy the files to the target rootfs.

### Deploy to the board without rebuilding

For quick iteration, copy files directly to the running board:

```bash
# Copy the run script:
scp camera_run_yolov8m_bf16.sh root@<board>:/etc/vvas/examples/camera/

# Copy the inference configs:
scp yolov8m_bf16_vart_extppe_column*.json root@<board>:/etc/vvas/configs/infer/

# Copy the model:
scp yolov8m_bf16.rai root@<board>:/etc/vai/models/yolov8m_bf16/

# Run on the board:
ssh root@<board>
cd /etc/vvas/examples/camera
./camera_run_yolov8m_bf16.sh --sensor 0,1,4,5
```

---

## Supported Postprocess Libraries

See the [Postprocess Library Reference](https://github.com/amd/VVAS/blob/release/6.4/vvas-gst-plugins/sys/infer/vvas_postprocess_models/README.md)
for supported model families, configuration options, and guidance on
creating a custom postprocess library.

---

## AIE Column Assignment

For details on AIE column partitioning, `start-column`, and
`aie-columns-sharing` configuration, see the
[Vitis AI 6.4 — Multi-Tenancy: Spatial and Temporal Sharing](https://vitisai.docs.amd.com/projects/gen2/en/6.4/docs/advanced_concepts/spatial_temporal_sharing.html)
documentation.

---

## Additional References

| Resource | Link |
|----------|------|
| GStreamer Pipeline Details | [Design_details_streaming_ref_design.md — GStreamer Pipeline Details](Design_details_streaming_ref_design.md#gstreamer-pipeline-details) |
| Streaming Preprocess IPs | [streaming_preprocess_ips.md](streaming_preprocess_ips.md) |
| Enabling New Data Types in the Bitstream | [enabling_new_datatypes_and_layouts.md](enabling_new_datatypes_and_layouts.md) |
| Postprocess Library Reference | [Postprocess Models README](https://github.com/amd/VVAS/blob/release/6.4/vvas-gst-plugins/sys/infer/vvas_postprocess_models/README.md) |
| VVAS Source Repository | [github.com/amd/VVAS (release/6.4)](https://github.com/amd/VVAS/tree/release/6.4) |
| Vitis AI Model Compilation | [Vitis AI 6.4 — Model Compilation](https://vitisai.docs.amd.com/projects/gen2/en/6.4/docs/model_compilation/compiling.html) |
