# VEK385 MIPI Streaming AI Reference Design

## 1. Introduction

### 1a. Overview

This Reference Design provides a complete end-to-end implementation on the Versal AI Edge Series Gen2 platform for multi-camera video capture, AI inferencing, and display on a 4K monitor. The design captures up to six live MIPI camera streams through the Versal hardened ISP, performs hardware-accelerated streaming preprocessing in the PL, runs AI inference on the AI Engine (AIE), and displays composited results with inference overlays on a 4K DisplayPort monitor.

This reference design targets the **VEK385 Rev-B** evaluation board with **up to 6 camera sensors** connected via the **FMC-96716A** daughter card. The following sensors are supported:

- **OX03F10** — OmniVision 3MP, 12-bit RAW HDR sensor, 1920×1080 @ 30 FPS
- **Sony IMX728** — 8MP, 12-bit RAW sensor, 3840×2160 @ 25 FPS (ISP downscales to 1920×1080 for display and AI paths)

Different sensor types can be mixed in a single run (e.g. OX03F10 on some ports and IMX728 on others).

For the architecture and design details, refer to [Design Details](Design_details_streaming_ref_design.md).

### 1b. Features, Specifications, and Limitations

**Supported Features:**

- **1- to 6-camera streaming:** Up to 6× live MIPI capture via FMC-96716A (3 MIPI links × 2 virtual channels each, 3 ISP tiles), with streaming in **LILO** mode. Mixed sensor types supported in a single run.
- **Streaming preprocessing:** Hardware-accelerated PL-based [Preprocess and AI Layout Formatter IPs](streaming_preprocess_ips.md) perform resize, color space conversion, normalization, and tensor layout formatting on the ISP Secondary Path output
- **AI inferencing:** AI Engine inferencing on Secondary Path tensors via NPU. Validated with YOLOx-M (object detection) and ResNet-50 (classification); other Vitis AI–compiled ONNX models can be run using the same pipeline (see the model-compilation note under [Step 4: Run an inference pipeline](VEK385_MIPI_Streaming_Use_Case.md#step-4-run-an-inference-pipeline))
- **Auto-grid display compositor:** Zero-copy tile compositor that automatically chooses its layout from the number of cameras (1×1, 2×1, 2×2, or 3×2). 4K DisplayPort output with inference overlays.
- **AI data formats:** INT8 and BF16 with HCWNC4 / NHWC / NCHW layouts
- **MIPI / D-PHY / VISP error detection:** Background polling of CSI-2 RX, D-PHY lane status, and VISP interrupts during pipeline operation, with configurable verbosity levels
- **Dynamic topology discovery:** Camera device nodes, ISP entities, and preprocess accelerators are discovered at runtime from the media graph; no hardcoded device addresses
- **Application pipelines:** GStreamer-based pipelines for object detection and scene classification
- **Custom camera and FMC support (optional):** Build the platform for your own camera sensor or FMC card with the [ll_sensor_config tool](../../../tools/ll_sensor_config/README.md).

**Hardware Specifications:**

| Parameter | Value |
| --- | --- |
| Target Board | VEK385 Rev-B |
| FMC Card | Xylon FMC-96716A |
| Camera Sensors | 1–6× OX03F10 (3MP, 12-bit RAW HDR, 1080p @ 30 FPS), 1–6× Sony IMX728 (8MP, 12-bit RAW, 4K @ 25 FPS), or a mix of both |
| Sensor Input (IBA) | 1920×1080 (OX03F10) **or** 3840×2160 (IMX728) |
| Main Path (display tile) | 1920×1080 per camera (configurable via `--camera-resolution`) |
| Secondary Path (AI) | **640×640** (YOLO), **224×224** (ResNet-50) after preprocess |
| ISP Tiles | Tile0 + Tile1 + Tile2 (6 ISP cores, 2 per tile) |
| ISP Mode | LILO (Live-In Live-Out), Non-MCM |
| MIPI Links | 3 links (MIPI1 + MIPI3 + MIPI5) |
| MIPI Configuration | 4 lanes, 1500 Mbps, RAW12, 4 PPC per link |
| Display Output | 4K (3840×2160) via PS DisplayPort (configurable via `--display-resolution`) |
| Tool Version | Vivado/Vitis 2026.1 |

## 2. Quick Start Guide

### 2a. Hardware Prerequisites

| Component | Requirement |
| --- | --- |
| Board | VEK385 **Rev-B** |
| FMC Card | FMC-96716A ([Xylon LogiFMC-GMSL2-96716A-12C - 12-Ch GMSL2 FMC Board](https://xylon-lab.com/product-category/related-products/xylon-fmc/)) |
| Camera Sensors | 1–6× OX03F10 (12-bit RAW HDR) and/or 1–6× Sony IMX728 (12-bit RAW) connected via FAKRA coax cables. On FMC-96716A, the sensor IDs are **0, 1** (MIPI1), **4, 5** (MIPI3), and **8, 9** (MIPI5). |
| Display | 4K PS DisplayPort monitor + cable (HDMI not supported) |
| SD Card | SD/microSD card, **16 GB minimum** (**32 GB or larger recommended** — the flashed root filesystem uses ~11 GB, and extra space is needed for models/data). Class 10 / UHS-I or faster recommended. Flashing `rootfs.wic.xz` creates three partitions: a 1 GB **FAT32** boot partition (kernel/bootloader), a 1 GB **EXT4** storage partition (`/root/storage`, for models/user data), and an **EXT4** root filesystem partition that expands to fill the card on first boot. |
| Power | 12V, 15A, 180W power supply |
| Connectivity | Ethernet, USB-UART serial console cable |
| Tools | Vivado/Vitis 2026.1 |

### 2b. Board Setup

1. Connect the camera sensors to the FMC-96716A card. Sensors connect in pairs through three GMSL2 deserializers: sensor IDs **0, 1** via MIPI1 (deserializer 1), IDs **4, 5** via MIPI3 (deserializer 3), and IDs **8, 9** via MIPI5 (deserializer 5). Connect sensors to the ports for the cameras you intend to use; the scripts allow any subset of 1–6 cameras to be selected at runtime.

   ![FMC-96716A Camera Port Mapping](images/fmc_camera_ports.png)

2. Connect the FMC card (with cameras attached) to the VEK385 Rev-B FMC slot

   ![VEK385 Rev-B with FMC card and cameras connected](images/board_fmc_connection_cameras.png)

   ![VEK385 Rev-B with FMC card (top view)](images/board_fmc_connection_top.jpg)

3. Connect the PS DisplayPort monitor
4. Connect the USB Type-C UART cable and Ethernet cable
5. Connect the 12V power supply

### 2c. Boot the Board

For OSPI and SD card flashing, switch settings, and boot verification steps, see [Flash and Boot the VEK385 Board](VEK385_Flash_and_Boot.md).

### 2d. Run the Use Case

Once the board has booted and `vek385-setup.service` has completed, initialize the cameras and run the desired use case. We currently support two use cases with MIPI — one with display output and another with video encoding:

- **MIPI Streaming AI (Display):** Run the YOLOx-M and ResNet-50 pipelines with tiled DisplayPort output as described in [VEK385 MIPI Streaming AI Use Case](VEK385_MIPI_Streaming_Use_Case.md).
- **VCU Encoder:** Encode live MIPI camera frames with YOLOx-M detections to H.265/H.264 Matroska files using the VCU2 hardware codec as described in [VEK385 VCU Encoder Use Case](VEK385_VCU_Encoder_Use_Case.md).


## 3. How to Build the Boot Images from Sources

For the full build flow — directory structure, tool setup, and build steps — see [Build the VEK385 Reference Designs from Source](VEK385_Build_From_Source.md).

To build the MIPI streaming design, set `MIPI=1` in `versal_2ve/reference_design/vek385/rev-b/build.cfg` before running the build:

```
MIPI=1
```

**Custom camera or FMC card (optional):**

Use this step when your camera sensor or FMC card is not the reference FMC-96716A with OX03F10 or IMX728. The `ll_sensor_config` tool builds the complete camera platform (hardware platform, ISP firmware, Yocto image, and camera overlay) with one command from a single `build.json` file. You supply only the files that differ: the camera driver and tuning files, the FMC driver and pin constraints, or both.

For prerequisites, inputs, and the build procedure, see the [ll_sensor_config README](../../../tools/ll_sensor_config/README.md).


**Additional System Device Tree details - Informative only, no action required:**

**System Device Tree Changes for MIPI:**

The MIPI-specific system device tree changes are defined in `versal_2ve/reference_design/vek385/rev-b/sw/yocto/meta-vek385/recipes-bsp/device-tree/files/custom_isp_x1x4.dtsi`. This file reserves CMA memory regions for the 6 video capture (VCAP) nodes.

**PL DTSI Update for MIPI:**

The PL device tree overlay is automatically updated for MIPI using the `versal_2ve/reference_design/vek385/rev-b/vitis_prj/common/update_mipi_dtsi.py` script. This script updates compatible strings, adds port/endpoint nodes, configures DMA channels, and sets memory regions for the preprocess and AI Layout Formatter IPs. For the 6-camera design, it configures all 6 preprocess and AI Layout Formatter instances.

## Design Details

For detailed hardware architecture, software architecture, and GStreamer pipeline details, refer to [Design Details — VEK385 MIPI Streaming AI Reference Design](Design_details_streaming_ref_design.md).

## Known Issues

_None at this time._
