# VEK385 AI Reference Design

## 1. Introduction

### 1.1 Overview

This reference design integrates hardware-accelerated pre-processing with machine learning inference on the Neural Processing Unit (NPU). It demonstrates a complete, end-to-end pipeline, from ingesting image or video inputs to producing and saving the inference results.

The build is split into three stages:

1. **Vitis platform** (Vivado) — fixed and extensible XSA.
2. **Linux software** (Yocto) — BOOT.bin, kernel image, root filesystem, SDK.
3. **Vitis application** — PL and AI Engine PDI and device tree overlay.

This is a complete end-to-end file-based pipeline on the Versal AI Edge Series Gen2 platform. It takes image or video files as input and writes inference results to disk. Use it to evaluate accelerated pre-processing and NPU inference on stored media.

### 1.2 Reference Design Contents

- Source code for the System Integrated Reference Design.
- Sample applications that demonstrate ML inference accelerated on the AI Engines, hardware-accelerated pre-processing using the image_processing PL HLS (High-Level Synthesis) kernel, and CPU-based post-processing.
- Ready-to-test boot images that embed the application binary for immediate evaluation on target hardware.

### 1.3 Supported Board Revisions (VEK385)

| Revision | Source directory | Notes |
| --- | --- | --- |
| Rev-A | `versal_2ve/reference_design/vek385/rev-a/` | File-based inferencing. |
| Rev-B | `versal_2ve/reference_design/vek385/rev-b/` | File-based inferencing (`MIPI=0`, default). Also hosts the MIPI streaming design (`MIPI=1`) (see [Build Configuration](../rev-b/build.cfg)). |

### 1.4 Reference Design Variants (VEK385)

| Board | Reference design | `MIPI` |
| --- | --- | --- |
| Rev-A | AI Reference design | N/A |
| Rev-B | AI Reference design | 0 |
| Rev-B | MIPI streaming AI reference design | 1 |

## 2. Supported Features

- Hardware-accelerated pre-processing via the Image Processing PL kernel, including resizing, color space conversion, normalization, and cropping.
- Inference execution on the NPU.
- Software-based post-processing on the CPU.
- Visualization utilities that overlay bounding boxes and labels (text) on the input image based on inference results.

## 3. Get Started

| Step | Page |
| --- | --- |
| 1. Check host, board, and licensing requirements | [System Requirements](VEK385_System_Requirements.md) |
| 2. Set up the host tools and environment | [Software Setup](VEK385_Software_Setup.md) |
| 3a. Use the prebuilt boot images | [Release Package](VEK385_Release_Package.md) |
| 3b. Or build the boot images and overlay from source (includes the `build.cfg` switches) | [Build from Source](VEK385_Build_From_Source.md) |
| 4. Flash and boot the board | [Flash and Boot the Board](VEK385_Flash_and_Boot.md) |

## 4. Run Inference

To compile models and run file-based inference on the built design, see the examples in [`versal_2ve/examples`](../../../examples/README.md).
