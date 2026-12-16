<!--
Copyright (C) 2026 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
http://www.apache.org/licenses/LICENSE-2.0.

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
-->

# Tools — Versal AI Edge Series Gen 2

Host-side setup and board preparation scripts for **Vitis AI 6.3** on the **AMD Versal AI Edge Series Gen 2** (VEK385).

For **installation** and **board bringup** instructions, see the [Vitis AI documentation portal](https://vitisai.docs.amd.com/).

## Contents

This folder contains helper scripts (`host_setup`, `ospi_sd_flash/`, `ospi_ufs_flash/`, and related utilities). Refer to the documentation portal above for when and how to use them.

- `ll_sensor_config/` — VEK385 camera platform build (`ll_sensor_config.sh`, `README.md`, `scripts/`, `templates/`, `temporary/`)
- `ospi_sd_flash/` — VEK385 OSPI and SD card flash (`vek385-flash-ospi.exp`, `vek385-flash-sdcard.sh`)
- `ospi_ufs_flash/vek385/linux/` — VEK385 chain: `vek385-flash-ospi.exp` → `vek385-boot-recovery.exp` → `vek385-flash-ufs.sh` (`ufsconfig_256gb`) → `vek385-modeset-ospi.exp` (docs in `ospi_ufs_flash/vek385/linux/docs/`)
- `v2v_build_flow` - Vitis to Vivado flow is a VEK385 utility that creates and exports VMA to Vivado tool and generate the boot artifacts.
