# VEK385 System Requirements

This page lists the host, board, software, and licensing requirements for the [VEK385 AI Reference Design](VEK385_AI_Reference_Design.md). The MIPI streaming design has its own hardware requirements in its [design documentation](VEK385_MIPI_Streaming_AI_Reference_Design.md). After meeting these requirements, continue with [Software Setup](VEK385_Software_Setup.md).

## 1. Hardware

| Component | Requirement |
| --- | --- |
| Host machine | 64-bit Linux system with 20 or more cores, 64 GB RAM, and 100 GB of free storage (the Yocto build needs the 100 GB). Ubuntu 22.04.4 LTS or 24.04.2 LTS. Ubuntu 24.04.2 works with Vitis and Vivado, but Yocto does not support it yet. |
| SD card | 32 GB minimum |
| Target board | VEK385 Rev-A or Rev-B with pre-production silicon |
| Connectivity | UART USB cable (Type A to host, Type C to board, supplied with the board). An Ethernet link to the host is optional. |

> **Note:** Ethernet is useful for moving files such as the model cache directory and overlays to the board. Running inference does not need a network.

## 2. Software

| Component | Requirement |
| --- | --- |
| Host OS | Ubuntu 22.04.4 LTS or 24.04.2 LTS. Yocto does not support 24.04.2, so use 22.04.4 for the Yocto workflow (building the boot images). |
| Vivado | 2026.1 |
| Vitis | 2026.1 |
| Python | 3.12 |
| PyTorch | 2.5.1 |
| ONNX | 1.16.1 |
| ONNX Runtime | 1.28.0 |
| Docker | 28.5.1 |
| Quark (in the Docker image) | 0.12 |
| Software packages | Binaries for PDI, Linux images, and models (see [Release Package](VEK385_Release_Package.md)) |

> **Note:** AMD has verified Docker up to 28.5.1. Newer versions may work but have not been tested with Vitis AI.

### 2.1 Required Vivado Patches

Apply both patches **before** running `create_pfm_hw.sh` or `create_vitis_app.sh`:

- [AR000040517](https://adaptivesupport.amd.com/s/article/000040517?language=en_US)
- [AR000040616](https://adaptivesupport.amd.com/s/article/000040616?language=en_US)

## 3. ONNX Opset Support

The compiler accepts a limited range of ONNX opset versions. Keep this in mind when exporting or converting models.

| Opset | Support | Notes |
| --- | --- | --- |
| 11–20 | Full | Opset 20 is recommended for the best compatibility and performance. |
| 21–22 | Partial | Some operators may fail to compile. Validate the model before deployment. |
| Above 22 | None | Re-export or down-convert to a supported opset. |

> **Note:** For an unsupported opset, re-export from the source framework targeting opset 20, or use the ONNX version converter to down-convert.

## 4. Licenses

Both licenses are needed before you begin:

| License | Needed for |
| --- | --- |
| AIE-MLv2 Compiler | Compiling ONNX models with the Vitis AI compiler inside the Docker container |
| Vivado ML Enterprise Edition | Building the reference design |

Follow the [license instructions](https://vitisai.docs.amd.com/projects/advanced-micro-devices-63-gen2/en/latest/docs/additional_information/license.html) to obtain them. Point `XILINXD_LICENSE_FILE` at the license file as described in [Software Setup](VEK385_Software_Setup.md#1-tools-and-licenses).
