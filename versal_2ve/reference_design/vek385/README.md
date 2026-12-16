<!--
Copyright (C) 2026 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
http://www.apache.org/licenses/LICENSE-2.0.

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
-->

# VEK385 Reference Design

This directory contains the [**X+ML**](../../examples/docs/glossary.md#amd-software-stacks) reference design for the **VEK385** evaluation board — a platform that combines **PL + VART-X** preprocessing/postprocessing (**X**) with **AI Engine ML** inference (**ML**). Use it to build the hardware platform, Linux software stack, and runtime environment needed for AI inference on the AI Engines together with PL HLS kernels.

## 1. What's Here

| Folder&nbsp;&nbsp;&nbsp; | Purpose |
|--------|---------|
| [`rev-a/`](rev-a/) | **VEK385 Rev-A Reference Design** — Vivado/Vitis design, Yocto Linux, and build artifacts. This folder contains the **AI Reference Design** (file-based AI inferencing with PL preprocessing and AI Engine inference). For details, refer to the [VEK385 AI Reference Design](docs/VEK385_AI_Reference_Design.md) document. |
| [`rev-b/`](rev-b/) | **VEK385 Rev-B Reference Designs** — Vivado/Vitis design, Yocto Linux, and build artifacts. This folder contains two reference designs: <br>• **AI Reference Design** — file-based inferencing. For details, refer to the [VEK385 AI Reference Design](docs/VEK385_AI_Reference_Design.md) document. <br>• **MIPI Streaming AI Reference Design** — 6-camera MIPI streaming, AI inferencing, and 4K display. For details, refer to the [VEK385 MIPI Streaming AI Reference Design](docs/VEK385_MIPI_Streaming_AI_Reference_Design.md) document. |

Each revision's `sw/yocto/` holds its own `meta-vek385` board layer; `recipes-vaiml-models` lives only in rev-b and rev-a reuses it. `create_yocto.sh` and the common `meta-vitis-ai` recipes are shared by Rev-A and Rev-B and live in [`../common/sw/yocto/`](../common/sw/yocto/README.md).

## 2. Prerequisites for Platform Build

```text
Vivado Version : 2026.1
Host OS        : Ubuntu 22.04 LTS
```

Source the required environment variables from the bash shell:

```bash
source <VITIS_INSTALL_PATH>/2026.1/Vitis/settings64.sh

# Set this variable only when using an NFS-mounted path for Yocto builds
export YOCTO_TMP_DIR=<path_to_yocto_tmp_dir>
```

### Apply the Vivado 2026.1 patches

Apply the following Vivado 2026.1 patches **before** running `create_pfm_hw.sh` or `create_vitis_app.sh`.

1. Download both patch ZIP files from AMD Support:

   - [AR000040517](https://adaptivesupport.amd.com/s/article/000040517?language=en_US)
   - [AR000040616](https://adaptivesupport.amd.com/s/article/000040616?language=en_US)

2. From the directory that contains the ZIP files, extract each patch into its own directory:

   ```bash
   unzip AR000040517_vivado_2026_1_preliminary_rev1.zip -d AR000040517_vivado_26_1_patch
   unzip AR000040616_preprocess_layoutformatter_preliminary_rev1.zip -d AR000040616_vivado_26_1_patch
   ```

   Each extracted patch directory contains a `vivado/` directory directly beneath it:

   ```text
   AR000040517_vivado_26_1_patch/
   └── vivado/
   AR000040616_vivado_26_1_patch/
   └── vivado/
   ```

3. In the build shell, source your installed Vivado 2026.1 settings script. Replace `/absolute/path/to/Vivado` with your installation path. While still in the directory that contains the extracted patches, check that both `vivado/` directories exist, and then export their absolute paths:

   ```bash
   p1="$PWD/AR000040517_vivado_26_1_patch/vivado"
   p2="$PWD/AR000040616_vivado_26_1_patch/vivado"

   if [ -d "$p1" ] && [ -d "$p2" ]; then
       export XILINX_PATH="$p1:$p2"
   else
       echo "Check both extracted vivado directories before building." >&2
   fi
   ```

## 3. Build Steps

- **Rev-B** — see [rev-b/README.md](rev-b/README.md)
- **Rev-A** — see [rev-a/README.md](rev-a/README.md)
