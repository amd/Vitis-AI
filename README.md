<!--
Copyright (C) 2025-2026 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
http://www.apache.org/licenses/LICENSE-2.0.

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
-->

# Vitis AI 6.4

Vitis AI is AMD's development stack for AI inference on AMD adaptive computing platforms. This repository provides examples, reference designs, tools, and kernels for **AMD Versal AI Edge Series** and **AMD Versal AI Edge Series Gen 2** devices.

Compiler support, software dependencies, and tools vary by device series. Start by selecting your device series and board.

## Getting Started

Choose your device series and board, then follow the matching setup guidance:

| Device series | Board selection | Getting started |
|---|---|---|
| AMD Versal AI Edge Series | See supported-device guidance in the official documentation. | Follow the [Vitis AI documentation](https://vitisai.docs.amd.com/) and refer to the "Versal AI Edge Series Development Flow" section. The [series README](versal_ve/README.md) summarizes repository-specific information. |
| AMD Versal AI Edge Series Gen 2 | Select VEK385 Rev-A, VEK385 Rev-B, or RAVE2 in the [reference design overview](versal_2ve/reference_design/README.md). | Follow the [Vitis AI documentation](https://vitisai.docs.amd.com/) for installation and board bring-up, then use the selected board's linked reference-design guide. Browse [Gen 2 examples](versal_2ve/examples/README.md) for tutorials and sample applications. |

## Repository Contents

| Folder | Contents |
|---|---|
| [versal_ve/](versal_ve/) | Information and documentation links for Versal AI Edge Series. |
| [versal_2ve/](versal_2ve/) | Gen 2 examples, reference designs, and host and board tools. |
| [vitis_kernels/](vitis_kernels/) | Shared programmable logic HLS kernels. |

For setup instructions, API references, and tutorials, see the [Vitis AI documentation portal](https://vitisai.docs.amd.com/). Select documentation for Vitis AI 6.4 when available.

## License

Licensed under the Apache License, Version 2.0. See [LICENSE](LICENSE) for the full text.
