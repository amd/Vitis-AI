# YOLOv8n

Object detection model: **YOLOv8n** (nano) trained on **COCO** (80 classes).

| Property | Value |
| --- | --- |
| Source | [Ultralytics YOLOv8](https://github.com/ultralytics/ultralytics) |
| Input | `images` `[1, 3, 640, 640]` fp32, NCHW, RGB, normalized [0,1] |
| Output | `output0` `[1, 84, 8400]` fp32 |
| Opset | 19 |
| Device | ve2 (INT8) |

### Quantized Model (`yolov8n_int8_fp32.onnx`)

| Property | Value |
| --- | --- |
| Input | `images` `[1, 3, 640, 640]` fp32, NCHW, RGB, normalized [0,1] |
| Output | `output0` `[1, 84, 8400]` fp32 |
| Quantization | VINT8 + FP32 (mixed precision) |
| Calibration | COCO val2017 (10-100 images) |

---

## 0. Setup and Environment

This model spans **three environments**. Run each step in the right place:

| Stage | Where | What runs |
| --- | --- | --- |
| 1. Export | **Host terminal** (no Docker) | `export_yolov8n.py`, CPU accuracy eval |
| 2. Quantize | **Vitis AI Docker** (Linux workstation) | `quantize.py` |
| 3. Compile | **Vitis AI Docker** (Linux workstation) | `../../../Utils/compile.py` |
| 4. Run inference | **Target board** (VEK385) | `ml_vart` / VART app |

For the full toolchain and board bring-up, follow the official
**Vitis AI Gen2 documentation**:
<https://vitisai.docs.amd.com/projects/gen2/en/latest/index.html>
(see the *Quick Start Guide* for board setup and *Development Flow* for Docker).

### Host dependencies (export)

#### Host machine

Install the Python dependencies in your **host terminal**:

```bash
pip install torch==2.4.0 torchvision==0.19.0
pip install onnxscript
python -m pip install ultralytics==8.4.12 --no-deps
```

#### Export inside Vitis AI Docker (recommended)

If exporting inside the Vitis AI Docker container:

```bash
python3 -m pip install ultralytics==8.4.12 --no-deps
```

### Vitis AI Docker (quantization + compilation)

Model **quantization** and **compilation** must be run **inside the Vitis AI Docker
container**. Launch it *before* quantizing/compiling, mounting this cookbook into the
container (adjust the license dir and `REPOSITORY:TAG` for your install):

```bash
docker run -it --rm --ulimit stack=-1:-1 --network host \
    -v </yourLicenseDir>:/usr/licenses \
    -v <path>/<to>/cookbook:/cookbook \
    <Docker REPOSITORY:TAG> bash

# inside the container:
cd /cookbook/Models/YOLOv8/yolov8n
```

The `onnxruntime` VitisAI Execution Provider, `../../../Utils/compile.py`, and Quark
are all provided by this Docker image.

Before quantizing, make the working directory writable (the container writes the quantized model, cache, and outputs here):

```bash
chmod -R a+w yolov8n
```

**Install additional dependencies for quantization:**

`quantize.py` only needs AMD Quark, `onnxruntime`, `onnx`, `numpy`, and OpenCV
(`cv2`). It does not import `ultralytics`. If `cv2` is missing in the container,
install it before running quantization:

```bash
python3 -m pip install opencv-python-headless
```

### Target board (run inference)

To run inference on the **target board**, first
**copy or mount this repository onto the board** (e.g. via `scp` or NFS) so the
compiled `.rai`, `vart_config.json`, and `input.bin` are available there:

```bash
# from the host, copy the yolov8n dir to the board (replace TARGET_IP):
scp -r yolov8n amd-edf@TARGET_IP:~/
```

Then, on the board (as root, once per boot), program the PL + AIE overlay via `fpgautil`
and set `LD_LIBRARY_PATH` for the runtime libraries:

```bash
# program the PL + AIE overlay (mandatory before any AI/ML app):
sudo fpgautil -b ./overlay/x_plus_ml.pdi -o ./overlay/x_plus_ml.dtbo

# runtime libraries (FlexML / VOE / VART):
export LD_LIBRARY_PATH=/usr/lib/python3.12/site-packages/flexmlrt/lib/:/usr/lib/python3.12/site-packages/voe/lib/:/usr/lib/python3.12/site-packages/onnxruntime/capi:/usr/lib/python3.12/site-packages/vart_ml/lib/
```

> **Note:** Log in to the board as `root` (not `amd-edf`) for all board steps
> (overlay setup, `ml_vart`, and NPU evaluation). As `amd-edf`, creating the NPU
> runtime fails with an error like:
>
> ```
> FlexMLRT Exception: ERROR during FlexMLHWRunner creation: mmap failed: ... Resource temporarily unavailable (err=11)
> ```
>
> The board image does not include every Python package used by the evaluation
> scripts. If a script fails with `ModuleNotFoundError`, install the missing
> package on the board, e.g. `python3 -m pip install tqdm`.

See the Vitis AI Gen2 *Quick Start Guide* and the repo's
`OSPI_SDCard_Bootflow.md` for the complete board bring-up (boot, overlay files,
firmware).

---

## 1. Export the model

Export the reference ONNX from Ultralytics checkpoint. Run this in
your **host terminal** or Vitis AI Docker as recommended (dependencies from Section 0):

```bash
python3 export_yolov8n.py
```

Outputs: `yolov8n.onnx`

---

## 2. Download COCO dataset (for calibration)

Download the COCO validation dataset for quantization calibration. Run this on
your **host machine**:

```bash
# Create dataset directory
mkdir -p coco && cd coco

# Download COCO 2017 validation images (~1GB, 5000 images)
wget http://images.cocodataset.org/zips/val2017.zip
unzip val2017.zip

# Download COCO 2017 annotations (~241MB, required for accuracy evaluation)
wget http://images.cocodataset.org/annotations/annotations_trainval2017.zip
unzip annotations_trainval2017.zip

cd ..
```

Only a subset of images is needed for calibration (e.g., 10-100 images). The annotations are required for accuracy evaluation.

---

## 3. Quantize the model

Quantize to INT8 using Quark with COCO calibration data. Run this **inside the
Vitis AI Docker container** (see Section 0):

```bash
python3 quantize.py \
    --input yolov8n.onnx \
    --output yolov8n_int8_fp32.onnx \
    --calib-dir <path/to/coco/dataset> \
    --max-images 100
```

---

## 4. Compile the model

Run this **inside the Vitis AI Docker container** (see Section 0 — launch Docker
first):

```bash
python3 ../../../Utils/compile.py \
    --onnx_model_path yolov8n_int8_fp32.onnx \
    --config_file vitisai_config.json \
    --cache_dir ./ \
    --cache_key yolov8n_int8_fp32 \
    --enable-ai-analyzer
```

During compilation the following parallelism parameters are selected:

| Parameter | Value |
|-----------|-------|
| TP_Size | 5 |
| DP_Size | 1 |

`../../../Utils/compile.py` runs the quantized model through the VitisAI Execution Provider (configured via `vitisai_config.json`, target VAIML). The `--enable-ai-analyzer` flag generates partition metadata required for runtime execution on the target device.

Emits the compiled artifact at `yolov8n_int8_fp32/yolov8n_int8_fp32.rai`.

---

## 5. Run inference (on board)

> **Note:** Log in to the board as `root`, not `amd-edf` (see Section 0).

Run on the **target board**. First copy this repo onto the board and run the
board setup (see Section 0 — `scp` the dir, then run overlay setup).

### Generate input.bin

Before running inference, generate the input binary file:

```bash
python3 generate_input_bin.py
```

This creates `input.bin` (4,915,200 bytes) containing a deterministic random tensor
with shape `[1, 3, 640, 640]` (NCHW, float32, normalized [0,1]).

### Run ml_vart

```bash
ml_vart --app-config vart_config.json --dry-run --runs 100
```

`vart_config.json` points at the compiled `.rai` and feeds `input.bin` (FP32 normalized [0,1]).

> **Note:** `--dry-run` does not use `input.bin`. To run inference with the generated input, remove `--dry-run` from the command.

---

## 6. Evaluate model accuracy

Evaluate INT8 model accuracy on COCO validation set.

> **Note:** By default, evaluates on all 5000 COCO validation images. Use `--max-images <N>` to limit the number of images evaluated.

### CPU evaluation (inside Vitis AI Docker)

```bash
python3 -m pip install pycocotools

python3 evaluate_coco.py \
    --onnx_model_path yolov8n_int8_fp32.onnx \
    --coco-dir <path/to/coco/dataset>
```

### NPU evaluation (on target board)

```bash
python3 -m pip install tqdm pycocotools

python3 evaluate_coco.py \
    --onnx_model_path yolov8n_int8_fp32.onnx \
    --coco-dir <path/to/coco/dataset> \
    --use-npu \
    --vitis-config vitisai_config.json \
    --cache-dir ./ \
    --cache-key yolov8n_int8_fp32
```

Outputs mAP, mAP@0.50, and mAP@0.75 metrics.

---
