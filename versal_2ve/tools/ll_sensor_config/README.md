<!--
Copyright (C) 2026 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# `ll_sensor_config`

`ll_sensor_config` is the one-step sensor and FMC configuration for the VEK385 low-latency MIPI design. Any compatible sensor and FMC card is supported. For a validated build, the script takes the FMC card and camera sensors that are part of the release source. For a custom design, it takes the XDC, the drivers, and the tuning from one build file.

From that configuration it builds the camera platform from a Vitis AI source tree. It checks the host, then produces the Vivado project, the hardware platforms, the boot image, the root filesystem, the camera overlay, and the UFS image. A validated design uses the FMC and cameras already in that source. A custom design brings your own FMC, your own camera, or both, and the script builds those into the same platform artifacts. When the build is done, section 5 shows how to bring the cameras up on the board.

## Folder contents

The package contains:

| File | What it is |
| --- | --- |
| `ll_sensor_config.sh` | The command. Needs Python 3.11 or newer. It runs the Python scripts in `scripts/`. There is no install step. |
| `scripts/` | The Python package the command runs. |
| `templates/build.json` | The one build file. Set `source` in your copy. |
| `README.md` | This document. |

## Sections

1. Quick build: the prerequisites, and the shortest path for the validated design.
2. Validated design: the build file for the design in the release source.
3. Custom design: bring your own FMC, camera, or both.
4. Run the build: the build screens, and how to stop and restart.
5. Test on the board: flash, boot, and run the cameras.
6. Known issues.

## 1. Quick build

### Prerequisites

Refer to the Vitis AI documentation, [VEK385 MIPI Streaming AI Reference Design](../../reference_design/vek385/docs/VEK385_MIPI_Streaming_AI_Reference_Design.md), for instructions on downloading the source code, applying patches, and setting up the Vivado license.

Clone the source from the branch named in that document. The repository is https://github.com/amd/Vitis-AI. Before the build:

| Item | What to do |
| --- | --- |
| Host OS | Ubuntu 22.04 LTS, as in the release document. |
| Tools | Install AMD Vivado and Vitis 2026.1. Download the Vivado patches AR000040517 and AR000040616 listed in the release document, and export `XILINX_PATH` to the `vivado` folder of each patch, as that document describes. The release document link is above. |
| License | Obtain licenses for the AI Engine compiler and Vivado ML Enterprise, as the release document describes. Export `XILINXD_LICENSE_FILE` when Vivado needs a license file or a license server. |
| Python | Python 3.11 or newer. The launcher tries `python3.12`, `python3.11`, then `python3`. Ubuntu 22.04 installs Python 3.10 as `python3`, so install a newer one. `python3` on PATH must be able to load SSL, because `repo` uses that interpreter. Check with `python3 -c "import ssl"`. |
| Source layout | Both layouts work. The release source keeps the Yocto scripts and `meta-vitis-ai` inside `rev-b`. Newer `main` keeps them in `versal_2ve/reference_design/common/sw/yocto` and links `rev-b/sw/yocto/create_yocto.sh` to them. The build copies `common` with `rev-b` into its private source copy, replaces that link with the real script, and adds the shared `meta-vitis-ai` to `rev-b/sw/yocto`. Your clone is not changed. Any other symlink in the source stops the build with `SOURCE_SYMLINKS_PRESENT`. |
| Git identity | Set `git config --global user.name` and `user.email`. |
| Disk and memory | At least 100 GiB free on a local disk, and at least 32 GiB of RAM. The clone and the build directory next to it must be on a local disk. The script stops on NFS, so the release document's NFS option for `YOCTO_TMP_DIR` does not apply here. Setting `YOCTO_TMP_DIR` is optional. If the build stops with `Argument list too long` or in the root file system, see the Yocto temporary folder entry in section 6. |

Install these host packages, then set the locale. The first command is the release document's package list. `git-lfs` is added because the build stops when the source holds Git LFS placeholder files. After cloning, run `git lfs pull`. On Ubuntu, lz4c is in the lz4 package, makeinfo is in texinfo, and xz is in xz-utils.

```bash
sudo apt update
sudo apt install -y curl build-essential chrpath cpio debianutils diffstat file gawk gcc git git-lfs \
    iputils-ping libacl1 liblz4-tool lz4 locales python3 python3-git python3-jinja2 \
    python3-pexpect python3-pip python3-subunit socat texinfo unzip wget xz-utils zstd graphviz
export LC_ALL=en_US.UTF-8
export LANG=en_US.UTF-8
```

### Set the Yocto temporary folder

Setting `YOCTO_TMP_DIR`, the Yocto temporary folder, is optional. Leave it unset to use the default folder. If a build stops as described in section 6, set it as follows. For this tool:

- Use a local disk. Do not use an NFS path.
- Do not put the folder inside the clone.
- Keep the path long enough. A short path such as `/tmp/yocto` makes the Software stage stop later, during the root file system build (section 6).

```bash
export YOCTO_TMP_DIR=<local path>/yocto-tmp
mkdir -p "$YOCTO_TMP_DIR"
```

Export it in the same shell that runs `ll_sensor_config.sh build-start`, or add the line to your shell profile. Set it before the first build. If a build has already stopped, export it and then run `build-start <run-id>`. Completed stages are kept.

### Build steps

This is the shortest path for the validated design. Each step points to the section with the details.

1. **Prepare the host.** Install the Ubuntu 22.04 packages, Python 3.11 or newer, Vivado and Vitis 2026.1 with the patches, and optionally set `YOCTO_TMP_DIR` (see Prerequisites above).
2. **Clone the source** from the branch named in the release document (see Prerequisites above), then run `git lfs pull` in the clone.
3. **Set the build file.** Copy `templates/build.json` to a folder of its own. Set `source` to the `rev-b` folder inside your clone, for example `/path/to/vitis-ai/versal_2ve/reference_design/vek385/rev-b`. Set `xdc`, `fmc_drivers`, `camera_drivers`, and `tuning_files` to `""`, which selects the validated design (section 2).

   ```bash
   mkdir -p ~/camera-build
   cp /path/to/ll_sensor_config/templates/build.json ~/camera-build/
   ```

4. **Start the build.** Source the Vitis tools and export `XILINX_PATH` as the release document describes. Then run:

   ```bash
   cd ~/camera-build
   /path/to/ll_sensor_config/ll_sensor_config.sh build-start
   ```

   Answer `y` at the input check. The build is done when the screen says `Build complete` (section 4 covers the screens, and how to stop and restart).
5. **Flash, boot, and run the cameras** (section 5).

For a custom FMC, a custom camera, or both, see section 3. For a build that stopped, see section 6.

## 2. Validated design

In `templates/build.json`, set `source` to the `rev-b` folder inside the clone of the repository from the release document. Set `xdc`, `fmc_drivers`, `camera_drivers`, and `tuning_files` to `""`. The script also treats a help sentence left in a field as no value, so the validated design is used either way. The field table under Custom design says what to put in a field when you replace part of this design. That one build supports FMC 96716A with these cameras. It is the Rev-B MIPI 6-camera X4 design from the release document (`MIPI=1`, `NPU_FW=0`, `DDR_LAYOUT=x1x4`). You choose the cameras on the board in section 5.

| Cameras | What the build supports | Validated resolution |
| --- | --- | --- |
| OX03F10 | FMC 96716A with OX03F10. | 1920x1080 |
| IMX728 | FMC 96716A with IMX728. | 3840x2160 |
| OX03F10 and IMX728 | FMC 96716A with OX03F10 and IMX728. | OX03F10 at 1920x1080, IMX728 at 3840x2160 |

## 3. Custom design

A custom design replaces selected components of a validated design. Specify both fields in a pair, or leave both blank. `xdc` and `fmc_drivers` form one pair; `camera_drivers` and `tuning_files` form the other. The snippets below are examples of what goes in the files. They are not the full files.

1. **Custom camera on the validated FMC (recommended starting point).** Set `camera_drivers` and `tuning_files`. Leave `xdc` and `fmc_drivers` blank. The build compiles your camera with the FMC already supported in the Vitis source.
2. **Custom FMC with the validated cameras.** Set `xdc` and `fmc_drivers`. Leave `camera_drivers` and `tuning_files` blank. The build compiles your FMC with the cameras already supported in the Vitis source.
3. **Custom FMC and custom camera.** Set `xdc`, `fmc_drivers`, `camera_drivers`, and `tuning_files`. The build uses your inputs to produce the platform artifacts.

The files shown are examples, not the complete tuning files. Organize each sensor's files in a folder named after the corresponding sensor. `OX03F10_v1.0.json` is the sensor calibration file. It specifies the sensor name and 1920x1080 resolution, followed by the calibration data. `auto_OX03F10_v1.0.json` contains the automatic tuning configuration, including the work mode, automatic exposure, white balance, and other automatic image-processing blocks. `manual_OX03F10_v1.0.json` contains the manual ISP8200 tuning configuration, covering black-level correction, lens shading, manual white balance, color tuning, and other relevant parameters.

`OX03F10_v1.0.json`:

```json
{
  "version": { "versionNumber": "6.8.25.2" },
  "header": {
    "creator": "VSI",
    "sample_name": "ox03f10_Cali_raw_ox03f10_24bit_PlusH",
    "resolution": [ { "name": "1920x1080", "width": 1920, "height": 1080 } ]
  }
}
```

`auto_OX03F10_v1.0.json`:

```json
{
  "root": [
    { "classname": "AutoWorkMode", "workMode": 1 },
    { "classname": "AdaptiveAe", "enable": true, "setPoint": 0.05 }
  ]
}
```

`manual_OX03F10_v1.0.json`:

```json
{
  "ARCH": "ISP8200",
  "LOOP": true,
  "root": [
    { "driver": [ { "class": "CCpdv1", "enable": true } ] }
  ]
}
```

A custom FMC also requires an FMC pin-constraints file. `vek385_fmc_96716a.xdc` is an example of a two-link pin-constraints file, assigning `MIPI2` and `MIPI3`. The six-camera design uses `vek385_fmc_96716a_6cam.xdc`, which assigns `MIPI1`, `MIPI3`, and `MIPI5`, as described in the MIPI design documentation. Each camera port defines `PACKAGE_PIN` assignments for the clock pair and each data pair, along with the `IOSTANDARD MIPI_DPHY` and `DIFF_TERM_ADV TERM_100` settings. The I2C pins use `LVCMOS12`.

`vek385_fmc_96716a.xdc`:

```tcl
set_property PACKAGE_PIN AL42     [get_ports "MIPI2_clk_p"]
set_property PACKAGE_PIN AM43     [get_ports "MIPI2_clk_n"]
set_property PACKAGE_PIN AM41     [get_ports "MIPI2_data_p[0]"]
set_property PACKAGE_PIN AL41     [get_ports "MIPI2_data_n[0]"]
set_property IOSTANDARD MIPI_DPHY [get_ports "MIPI2_*"]
set_property DIFF_TERM_ADV TERM_100 [get_ports "MIPI2_*"]
set_property PACKAGE_PIN AN45 [get_ports FMC_IIC_2_scl_io]
set_property PACKAGE_PIN AM46 [get_ports FMC_IIC_2_sda_io]
set_property IOSTANDARD LVCMOS12 [get_ports FMC_IIC_2_s*]
```

For a custom FMC, keep this form and use the package pins for that card. The pin file must place one of three MIPI pinouts:

- `MIPI1`, `MIPI3` and `MIPI5`: the 6-camera 96716A design. The build uses the 6-camera hardware with your pins. The file must also place the I2C pins `FMC_IIC_2`, `FMC_IIC_3` and `FMC_IIC_5`, and the Vitis source must use `DDR_LAYOUT=x1x4`, which is the default in its `build.cfg`. The build sets `MIPI=1`.
- `MIPI2` and `MIPI3`: the two-link 96716A pinout. It needs `DDR_LAYOUT=x1x2x2` in the Vitis source `build.cfg`, or an older source without `DDR_LAYOUT`. With `x1x4`, 96716A is the 6-camera design and no card gets this pair.
- `MIPI2` and `MIPI6`: the 9296A pinout.

The build process selects the pin-constraints file from the hardware scripts for the applicable layout (`hw/x1x4` or `hw/x1x2x2`), or from `hw` in older source versions. The build stops if the required scripts are missing.

If the pin-constraints file maps any MIPI ports other than the supported ones, the build fails before Vivado is launched and reports the detected ports.

Name the file using the `fmc_` prefix followed by the FMC card ID and the `.xdc` extension. The card ID corresponds to the number printed on the card and may contain more than four digits. The validated six-camera design for the 96716A FMC uses `vek385_fmc_96716a_6cam.xdc`. Place the file in a directory and specify the `xdc` field as either the file path or the directory path, provided the directory contains exactly one `.xdc` file.

The script clones https://github.com/Xilinx/ISP_Firmware at the release specified in `scripts/camera_pipeline/data/packages.json` (currently `2026.1_release`). It compiles the camera driver and FMC driver sources for the point you chose, and links `isp-r52-6-firmware.elf`, `isp-r52-7-firmware.elf`, `isp-r52-8-firmware.elf`, and `isp-r52-9-firmware.elf`. These replace the stock ISP firmware in `/lib/firmware/` on the image, where the RPUs load it at boot. The build generates the platform artifacts based on the selected configuration. For a custom camera, it generates `supported_cameras.txt`, containing one sensor name per line. For a custom FMC, it generates `supported_fmc.txt`, containing the card name, the FMC ID that `camera_init.sh` writes to `visp_lilo`, and `HW_MCM`. Port IDs are not included. The `visp_lilo` driver passes only FMC ID 0 or 1 to the RPUs, so a custom card is listed with FMC ID 1, and its ISP firmware selects the custom FMC driver for that ID in place of the 96716A driver.

When a custom FMC is used, either on its own or together with a custom camera, the build also generates `supported_sensorid.txt` with the `SENSOR_ID :` header and no value populated. This file is not generated when only a custom camera is used.

These files are generated under `versal_2ve/reference_design/vek385/rev-b/sw/camera/` and installed in the image under `/usr/share/camera/`. Specifying any custom input (`xdc`, `fmc_drivers`, `camera_drivers`, or `tuning_files`) adds the `camera-inputs` package to the image, creating the `/usr/share/camera/` and `/usr/share/Tuning_files/` directories.

| Field | What to supply |
| --- | --- |
| `xdc` | Place your pin constraints file in a folder and set `xdc` to the file or to the folder when it contains one `.xdc` file. The file must place one of the three pinouts in the custom FMC section: `MIPI1`, `MIPI3` and `MIPI5`; `MIPI2` and `MIPI3`; or `MIPI2` and `MIPI6`. Leave blank, with `fmc_drivers` blank, to keep the FMC constraints already in the Vitis source. When set, copied to `versal_2ve/reference_design/vek385/rev-b/hw/constraints/` as `vek385_fmc_` plus the FMC id plus `.xdc`. A pin file with `MIPI1`, `MIPI3` and `MIPI5` also replaces `vek385_fmc_96716a_6cam.xdc` in that folder. |
| `fmc_drivers` | Create a folder, place your FMC driver source files in it, and set `fmc_drivers` to that folder. Leave blank, with `xdc` blank, to keep the FMC driver sources already in the Vitis source. When set, copied to `versal_2ve/reference_design/vek385/rev-b/sw/camera/fmc_drivers`. The build stops if the required driver names are missing. See [Custom driver requirements](#custom-driver-requirements). It binds the driver in the ISP firmware and writes `supported_fmc.txt` for a card other than 9296A or 96716A. The port ids are not stored. You pass them on the board. |
| `camera_drivers` | Create a folder and place your camera driver source files in it. The build reads the sensor name from the driver source, for example from the line `static const char SensorName[16] = "Ox03f10";`. Use your sensor's own name in that string. Set `camera_drivers` and `tuning_files` together. Leave both blank to keep the camera already in the Vitis source. When set, copied to `versal_2ve/reference_design/vek385/rev-b/sw/camera/sensor_drivers`, and the sensor names are written to `supported_cameras.txt`. |
| `tuning_files` | Create a folder and place one directory per sensor in it. Name each directory for that sensor, for example `OX03F10`, and place the calibration file, the automatic tuning file, and the manual tuning file shown above in that directory. Folders already present, including `OX03F10` and `IMX728`, are kept. The build stops if a file is not valid JSON, or if the calibration file has no `sensor` section or does not list a resolution that the camera driver runs. Set `tuning_files` and `camera_drivers` together. Leave both blank to keep the tuning already in the Vitis source. When set, added under `versal_2ve/reference_design/vek385/rev-b/sw/camera/tuning_files` and installed by the `camera-inputs` recipe to `/usr/share/Tuning_files`. |

### Custom driver requirements

Start with a validated driver, such as the 96716A FMC driver or the OX03F10 sensor driver, and preserve its struct layout. The build validates the required names listed below, as the firmware relies on fixed struct fields.

**Custom FMC driver**

- One `IsiFmc_t g_fmc_<name>` object. The name must be new. `g_fmc_max9296` and `g_fmc_max96716` are already used.
- One `desInterface` array, one `core_des_mapping_t` array, and one `u8` object whose name ends in `CORE_DES_MAP_SIZE`.
- In the `IsiFmc_t` object, set `pIsiCreateFmcIss`, `pIsiIsiFmcSetup`, `pIsiDeserSetup`, `pIsiDeserEnable`, and `pIsiDeserDisable`.
- Fill the serializer and sensor callbacks the same way the 96716A driver does.
- Give the files, the three tables, and every function new names. Do not keep the `max96716` or `max9296` file names, and do not keep their prefixes on globals or functions. Renaming only the files, or only `g_fmc_<name>`, is not enough. For card 12345A copied from 96716A, use `fmc_12345a.c` and `fmc_12345a.h`, `g_fmc_12345a`, `fmc12345a_des_arr`, `fmc12345a_core_des_map`, `FMC12345A_CORE_DES_MAP_SIZE`, and `fmc12345a_` as the prefix of each function. The 12345A sample drivers use this form.

**Custom camera driver**

Copy a validated sensor driver, such as OX03F10, and set `static const char SensorName[16] = "<name>";` to the new name. Keep that driver's I2C address macro and sensor id macro. For OX03F10 those are `SENSOR_OX3F10_ADDRESS` and `OX03F10_SENSOR_ID`. The build adds the new name to the firmware sensor list and selects it with the `IsiCamDrvConfig_t` object and the mode table in your file. `sensor_drv.c` is the firmware sensor list, so it is not a driver file and the build rejects it.

Then choose how your file relates to the stock driver:

- **New file name (recommended).** Name the file for your sensor, for example `ox11f10.c`. The stock `ox03f10.c` stays in the firmware, so every global and function that both files define needs a new name in yours. That includes the `IsiCamDrvConfig_t` object (`Ox03f10_IsiCamDrvConfig`), the mode table (`pox03f10_mode_info`), each `Ox03f10_` function, the `sensor_framecount` counter, and each `CREATE_TRACER` name such as `Ox03f10_DEBUG` (it defines `Ox03f10_DEBUG`, `instance__Ox03f10_DEBUG` and two more globals). A copy of `ox03f10.c` saved under a new name with only `SensorName` changed stops the build with `DRIVER_NAME_CONFLICT`.
- **Stock file name.** Name the file `ox03f10.c`. It replaces the stock driver, so it must still define `Ox03f10_IsiCamDrvConfig` and `pox03f10_mode_info`, which the stock sensor list uses. The stock OX03F10 is then no longer in the firmware.

The sensor ID macro must match one of the IDs already defined in the firmware. An unrecognized macro causes the build to fail with `SENSOR_ID_UNKNOWN`. Configure the `IsiSensor_t` callbacks following the implementation in the OX03F10 driver.

**What the build checks**

These checks run when `build-start` begins, before the `Proceed with these inputs?` question, so a bad input is reported before any stage starts. These run later, after the question: `FMC_OBJECT_MISSING`, `FMC_OBJECT_AMBIGUOUS`, `PINOUT_SELECTOR_UNKNOWN` and, for a pin file that is not the 6-camera one, `XDC_SELECTOR_UNKNOWN` at the start of the build, and `FMC_TABLES_MISSING` and `SENSOR_OBJECT_AMBIGUOUS` in the Software stage, after Hardware. When `isp_firmware_symbols.json` is not for the ISP Firmware release, `SENSOR_ID_UNKNOWN` and `SENSOR_REGISTRATION_MISSING` also wait for the Software stage.

`build-start` prints the code in front of the message, and exits with 3 for an input error. It exits with 1 when you answer `n`.

| Check | If it fails |
| --- | --- |
| One `IsiFmc_t g_fmc_` object | `FMC_OBJECT_MISSING` or `FMC_OBJECT_AMBIGUOUS` |
| `desInterface`, `core_des_mapping_t`, and `CORE_DES_MAP_SIZE` | `FMC_TABLES_MISSING` |
| `SensorName`, the config object, the mode table, the address, and the sensor id | `CAMERA_ID_UNREADABLE` or `SENSOR_REGISTRATION_MISSING` |
| Sensor id macro is one the firmware lists | `SENSOR_ID_UNKNOWN` |
| No global or function shared with a stock driver that stays, another firmware source, a prebuilt firmware library, or another file of yours. Names from `CREATE_TRACER` lines and from the headers a file includes count. No stock name missing from a driver that replaces it, and no stock driver header replaced without its driver | `DRIVER_NAME_CONFLICT` |
| Pin file places `MIPI1`, `MIPI3` and `MIPI5` (6-camera) and the Vitis source does not build the 6-camera design: `build.cfg` sets a `DDR_LAYOUT` other than `x1x4`, or the source is older and has no `DDR_LAYOUT` | `SIX_CAM_LAYOUT` |
| 6-camera pin file also places `FMC_IIC_2`, `FMC_IIC_3` and `FMC_IIC_5` | `XDC_I2C_MISSING` |
| Pin file places `MIPI2` and `MIPI3` (two-link) and the Vitis source builds 96716A as the 6-camera design (`DDR_LAYOUT=x1x4`) | `XDC_PINOUT_LAYOUT` |
| Pin file places none of the three pinouts | `XDC_PINOUT_UNKNOWN` |
| The hardware scripts that select the pin file and the MIPI ports are present | `XDC_SELECTOR_UNKNOWN` or `PINOUT_SELECTOR_UNKNOWN` |
| One definition of the config object | `SENSOR_OBJECT_AMBIGUOUS` |
| Each custom sensor has a calibration file (not `auto_` or `manual_`) with a `sensor` section and a `header.resolution` that the driver runs, and every tuning file is valid JSON | `TUNING_FILE_INVALID` |

The build does not check what the callback functions do. The name check reads the stock names from `scripts/camera_pipeline/data/isp_firmware_symbols.json`, which is built from the ISP Firmware release in `packages.json`. It covers the stock sources, the headers they include and the prebuilt libraries in the ISP Firmware repository. When that file is for another release, the check is skipped and the build prints one warning.

## 4. Run the build

1. **Copy the build file.** From the package folder, copy the build file into a folder of its own. That copy is the file you edit.
   ```bash
   mkdir -p ~/camera-build
   cp templates/build.json ~/camera-build/
   ```

   Open `~/camera-build/build.json` and set `source` to the `rev-b` folder inside the clone from section 1. For the other fields, follow section 2. The copied file looks like this. A help sentence left in a field counts as blank, so for a validated design you only set `source`:

   ```json
   {
     "source": "/path/to/cloned/repository",
     "xdc": "Place your .xdc file in a folder and set this field to the file or the folder when it contains one .xdc file. Leave blank to use the FMC already in the Vitis source.",
     "fmc_drivers": "Create a folder, place your FMC driver source files in it, and set this field to that folder. Leave blank to use the FMC already in the Vitis source.",
     "camera_drivers": "Create a folder, place your camera driver source files in it, and set this field to that folder. Leave blank, with tuning_files blank, to use the camera already in the Vitis source.",
     "tuning_files": "Create a folder, place one directory per sensor in it, and set this field to that folder. Leave blank, with camera_drivers blank, to use the camera already in the Vitis source."
   }
   ```

2. **Source the Vitis tools.** Source the Vitis tools and export `XILINX_PATH` as the release document describes.

3. **Start the build.** Run the launcher by its full path, `/path/to/ll_sensor_config/ll_sensor_config.sh`, from the folder that contains `build.json`. Do not pass the build file. Set the launcher's executable permission once before the first run.

   ```bash
   chmod +x /path/to/ll_sensor_config/ll_sensor_config.sh
   cd ~/camera-build
   /path/to/ll_sensor_config/ll_sensor_config.sh build-start
   ```

   Run `/path/to/ll_sensor_config/ll_sensor_config.sh -h` to see the commands and their options.

   | Command / option | What it does |
   | --- | --- |
   | `build-start` | Start a new build. To resume a previously stopped build, pass its run ID, for example `build-start 20261117T041159Z-fbf03fed`. |
   | `build-status` | Show progress, or the finished files. |
   | `build-stop` | Stop a running build. Completed stages and built files are kept. Pass a run ID, or `--all` to stop every running build in this work folder. |
   | `list` | Show the FMC cards and cameras the Vitis source supports |

   Before the build starts, the command asks you to confirm the inputs. When `xdc`, `fmc_drivers`, `camera_drivers`, and `tuning_files` are blank, it names the FMC and cameras already in the Vitis source and waits for `y`. When any of those fields is set, it prints each path and the FMC and cameras read from those files, and a path that does not exist stops the build. Press Enter or `n` to stop. When the command is not connected to a terminal, it uses these inputs without asking.

`build-start` stays on the screen. Its last lines depend on where the build is. It shows one of four states: **running**, **stopped**, **finished**, or **already finished** (finished artifacts for this configuration already exist). Each is described below.

The build creates a `<name>_ll_sensor_config/` directory alongside your Vitis AI source clone, where `<name>` is the clone directory name with each `.` replaced by `_`. Each build stores its generated artifacts in this directory, under a dedicated `output-<UTC time>/` folder, alongside `work/` and `sysroot/`.

Previous build outputs are retained, so you can compare builds, copy the required artifacts, or delete directories that are no longer needed.

**Running** shows:

```text
Checking prerequisites...
[progress bar] Software, Yocto task 900 of 2140
```

Pressing Ctrl+C hides the progress bar. The build continues in background. Run the command again or build-status command to see the progress bar.

**Stopped** shows:

```text
Stopped during Software.
Install the Yocto host packages from the Vitis AI 6.4 release document. Missing: git.
Log: .../logs/software.log
Completed stages are kept. Run ll_sensor_config.sh build-start again after the fix.
```

To fix it, read the reason on the screen, open the log named on the `Log:` line, and correct the cause. For example, install a missing host package, correct the field the message names in `build.json`, or rename a driver symbol that clashes with a stock driver. Then run `build-start` again from the same folder. It continues the newest stopped build with the same build file, and completed stages are kept.

The log named on the screen is the log of the step that failed. When the custom ISP firmware fails to link during Software, the screen names the symbol and the `Log:` line is `.../logs/isp_firmware.log`, not `software.log`:

```text
Stopped during Software.
Software stopped while linking the ISP firmware: undefined reference to g_fmc_max96716.
The link needs every name defined exactly once. Check that your FMC and camera drivers do not repeat a name from the stock drivers or the firmware (README, Custom driver requirements).
Log: .../logs/isp_firmware.log
Completed stages are kept. Run ll_sensor_config.sh build-start again after the fix.
```

**Finished** shows:

```text
Build complete.
Output: /path/to/output-20261109T063500Z
Vivado project: example_design/example_design.xpr
Hardware platforms: xsa/example_design_pfm_fixed.xsa and example_design_pfm_extensible.xsa
Boot image: boot_bin/BOOT.bin, Image, and edf-ospi-versal-2ve-2vm-vek385-revb-multidomain.bin
Root filesystem: rootfs/rootfs.wic.xz (about 638 MB) and rootfs.wic.bmap (about 1 MB)
Camera overlay: overlay/x_plus_ml.pdi, x_plus_ml.dtbo, x_plus_ml.xclbin, and image_processing.cfg
UFS image: rootfs/rootfs.wic.ufs.xz and rootfs.wic.ufs.bmap
```

Use the files in the output folder, then go to section 5.

**Already finished** shows:

```text
A finished build is already available.
Artifacts: /path/to/output-20261109T063500Z
Built: 2026-10-29 08:49:00 UTC
Use these artifacts, or start a new build?
[use/new]:
```

Press Enter to use the files. Type `new` to build again.

### Stop and restart a build

**Stop.** Run `build-stop` from the folder that contains `build.json`. A stopped build keeps the stages that finished and its `output-<UTC time>/` folder.

When one build is running, the command stops it and prints how to start it again:

```text
$ ../ll_sensor_config.sh build-stop
Build 20261117T041159Z-fbf03fed stopped. Completed stages are kept.
Restart this build with: ../ll_sensor_config.sh build-start 20261117T041159Z-fbf03fed
```

When several builds are running, the command lists them. Pick one number, or the number that stops all of them:

```text
$ ../ll_sensor_config.sh build-stop
These builds are running:
  1) 20261117T041159Z-fbf03fed  running  Hardware  output-20261117T041159Z
  2) 20261116T052023Z-2f682046  running  Software  output-20261116T052023Z
  3) All of them
  4) Cancel
Choose: 1
Build 20261117T041159Z-fbf03fed stopped. Completed stages are kept.
Restart this build with: ../ll_sensor_config.sh build-start 20261117T041159Z-fbf03fed
```

The other build keeps running. Choosing `3` stops both, and the screen prints a restart line for each run ID. `build-stop <run-id>` stops that build without the list. `build-stop --all` stops every running build in the work folder.

**Restart.** Run the `build-start` line that `build-stop` printed. The run ID selects that exact build, so other stopped builds stay as they are. Without a run ID, `build-start` continues the newest stopped build with the same build file.

**Stopped with no error** shows:

```text
Stopped during Hardware.
Restart this build with: ../ll_sensor_config.sh build-start 20261117T041159Z-fbf03fed
Log: .../logs/hardware.log
Completed stages are kept.
```

Nothing failed. You stopped this build on purpose, so restart it with the line shown above when you are ready.

## 5. Test on the board

After the screen says Build complete, flash the board and boot it as the flash and boot section of the release document describes.

Host requirements for the flash: install `expect` and `bmap-tools` (`sudo apt install expect bmap-tools`), and install Vivado Lab Edition 2026.1 on the host for the OSPI flash. The SD card needs 16 GB at minimum, and 32 GB or larger is recommended. The flashed root filesystem uses about 11 GB, and models and data need more space.

1. **Flash OSPI.** Set SW1 to `0000` (JTAG), connect the board over USB, and run the OSPI script from `versal_2ve/tools/ospi_sd_flash/linux`. Point `--boot-images` at the `boot_bin` folder of the output:

   ```bash
   ./vek385-flash-ospi.exp --vivado-dir <path-to-vivado-lab-2026.1> --boot-images <output>/boot_bin
   ```

   The script erases all 256 MB of OSPI flash before it writes, which can take several minutes. It rejects an image that is empty or larger than 256 MB.

   After the flash completes, power off the board and set SW1 to `0001` (OSPI and SD).

2. **Flash the SD card.** Insert the card into the host and run the SD script from the same folder. Point `--boot-images` at the output folder. The script asks you to confirm the device, and `--sd-device /dev/sdX` selects it yourself:

   ```bash
   sudo ./vek385-flash-sdcard.sh --boot-images <output> --rootfs-image rootfs/rootfs.wic.xz
   ```

   The `--rootfs-image` flag is needed for this build's layout. The script looks for a `.wic.xz` at the top of the folder you pass, and the rootfs in the output is under `rootfs/`. The release document's command leaves the flag out because its boot images folder keeps `rootfs.wic.xz` at the top level.

   > **Warning:** All data on the selected device is erased. Make sure the correct card is selected before confirming.

   The script ejects the card when it finishes. Remove it and insert it into the board in step 3.

3. **Boot.** Insert the SD card, keep SW1 at `0001`, power on, and log in on the board as amd-edf. Check the overlay setup with `systemctl status vek385-setup.service`, then enter the root account:

```bash
sudo -i
```

4. **Initialize the cameras.** In `camera_init.sh`, specify `--sensor` once for each sensor type, using either `--sensor=TYPE` or `--sensor=TYPE:ID,ID`. Specifying a sensor type without explicit IDs selects the first four sensor IDs supported by the FMC card: 0, 1, 4, and 5 for the 96716A, and 2, 3, 6, and 7 for the 9296A. To select IDs 8 and 9 on the 96716A, specify them explicitly as `TYPE:8,9`. If fewer sensors are physically connected than the selected IDs, initialization of an absent sensor may time out while waiting for the RPU. Therefore, select only the sensor IDs that correspond to connected sensors. The `--list` option displays the available camera types, the ISPs present in the loaded PDI, and the sensor IDs supported by each FMC card. Custom FMC cards do not have a stored port-ID list, so their port IDs must be specified explicitly. The default FMC card is the 96716A, so specify `--fmc=` explicitly whenever you use a custom FMC card.

```bash
cd /etc/vvas/examples/camera/
```

List the cameras and FMC cards:

```bash
./camera_init.sh --list
```

The list shows the camera types, the ISPs in the loaded PDI, and every FMC card. A validated build prints:

```
Cameras:
  ox03f10 (built-in)
  imx728 (built-in)

Camera ISPs in the loaded PDI: 0 1 2 3

FMC cards:
  96716A (default)  fmc_id 1  hw_mcm 1  sensor IDs 0 1 4 5 8 9
  9296A  fmc_id 0  hw_mcm 0  sensor IDs 2 3 6 7
```

A custom card is listed by the name from the build. With no sensor IDs stored, its section says the IDs you pass are sorted onto the loaded ISPs:

```bash
./camera_init.sh --list --fmc=12345A
```

```
FMC cards:
  96716A  fmc_id 1  hw_mcm 1  sensor IDs 0 1 4 5 8 9
  9296A  fmc_id 0  hw_mcm 0  sensor IDs 2 3 6 7
  12345A (selected)  fmc_id 2  hw_mcm 1  sensor IDs any (SENSOR_ID is empty)
    any IDs assigned in ascending order to ISPs 0 1 2 3
```

Initialize the first four OX03F10 cameras on 96716A (sensor IDs 0, 1, 4, and 5):

```bash
./camera_init.sh --sensor=ox03f10
```

Initialize all six OX03F10 cameras on 96716A:

```bash
./camera_init.sh --sensor=ox03f10:0,1,4,5,8,9
```

OX03F10 on sensor IDs 0 and 1, IMX728 on 4 and 5 (one `--sensor` per type):

```bash
./camera_init.sh --sensor=ox03f10:0,1 --sensor=imx728:4,5
```

For a custom FMC, pass its name with `--fmc=` and list the port IDs after the sensor type. The IDs are sorted and given to the loaded ISPs from lowest to highest, so `2,3` puts 2 on the first ISP and 3 on the next. A bare type such as `ox03f10` is not accepted with a custom FMC, because it has no stored port list. For example, this starts OX03F10 on ports 2 and 3 of FMC 12345A:

```bash
./camera_init.sh --fmc=12345A --sensor=ox03f10:2,3
```

5. **Run one application.** Run object detection or scene classification on the cameras you initialized in step 4. By default the run uses the cameras on ISP slots 0-3, which is four cameras. Pass `--sensor=` with sensor IDs to choose the cameras, including all six. The run scripts take sensor IDs only; the sensor type was set by `camera_init.sh`. Press Ctrl+C to stop.

Default, ISP slots 0-3:

```bash
./camera_run_yoloxm.sh
./camera_run_resnet50.sh
```

All six cameras on 96716A:

```bash
./camera_run_yoloxm.sh --sensor=0,1,4,5,8,9
./camera_run_resnet50.sh --sensor=0,1,4,5,8,9
```

Sensor IDs 0 and 4:

```bash
./camera_run_yoloxm.sh --sensor=0,4
./camera_run_resnet50.sh --sensor=0,4
```

A run script stops with an error when a sensor ID you pass with `--sensor=` was not initialized in step 4. For example, if only sensor IDs 0 and 1 were initialized, `./camera_run_yoloxm.sh --sensor=0,4` prints `ERROR: sensor ID 4 is not initialized; initialized: 0 1 (run camera_init.sh first)` and exits. Run `camera_init.sh` with that sensor ID, then run the script again.

By default each camera runs at 25 fps and 1920×1080 with up to four cameras, or 1280×720 with five or six. The validated resolutions are in section 2: OX03F10 at 1920×1080 and IMX728 at 3840×2160. The images are shown together, with the result drawn on each stream. One camera fills the display, two sit side by side, three or four share a 2x2 grid, and five or six share a 3x2 grid. Add `--camera-resolution=WxH` to set each camera's picture size and `--display-resolution=WxH` to set the display mode. One IMX728 at its validated 3840x2160 needs `--camera-resolution=3840x2160` and a display at least that large. Two cameras split the display width in half, and three or four share a 2x2 grid, so 3840x2160 does not fit those tiles unless you raise `--display-resolution`. The camera picture must fit its tile. A smaller picture is centered with black bars, and a larger one is not supported. The display must support the resolution you choose. Add `--display-fps` to print the frame rate of each camera. Add `--dry-run` to print the pipeline without running it.

## 6. Known issues

### Yocto temporary folder: a path that is too long or too short

`YOCTO_TMP_DIR` is optional. Its length can stop the build in two different places:

- **Too long:** the Software stage stops with `Argument list too long` while building u-boot-xlnx-imgrcvry. This happens with the default folder when the clone path is long, or with a long folder you set. See the first entry below.
- **Too short:** the Software stage stops later, in the root file system, with `ryzenai-wheels requires a host python3-native path`. This happens with a folder such as `/tmp/yocto`. See the second entry below.

If your build stops with either message, check the folder first:

```bash
echo "$YOCTO_TMP_DIR"
echo "${#YOCTO_TMP_DIR} characters"
```

An empty first line means the default folder is in use. The exact limits are not confirmed. Choose a local folder that is not inside the clone and is not as short as `/tmp/yocto`. A folder such as `<local path>/yocto-tmp` is long enough. Then restart the stopped run as described in the first entry below.

### Software stops with "Argument list too long" while building u-boot-xlnx-imgrcvry

The screen shows:

```text
Stopped during Software.
Software stopped while building u-boot-xlnx-imgrcvry. The command is longer than the shell allows (Argument list too long).
Log: .../logs/software.log
Completed stages are kept. Run ll_sensor_config.sh build-start again after the fix.
```

The screen says to shorten the build command, but you do not need to change the build. The Yocto temporary files default to a folder inside the build copy of the clone, under `work/<run-id>/`. With a long clone path, the u-boot build path becomes too long for the shell. The exact limit is not confirmed. In the validation run, the setting below moved the same build past this step.

Point `YOCTO_TMP_DIR` at a local folder that is not on NFS, not inside the clone, and not as short as `/tmp/yocto`, then restart the stopped run. The restart keeps the completed Hardware stage and begins at Software:

```bash
export YOCTO_TMP_DIR=<local path>/yocto-tmp
cd ~/camera-build
/path/to/ll_sensor_config/ll_sensor_config.sh build-start <run-id>
```

For a new build, export `YOCTO_TMP_DIR` before the first `build-start`. The export must be in the shell that runs `build-start`.

### Software stops in the root file system: ryzenai-wheels requires a host python3-native path

The screen shows, with your own folders:

```text
Stopped during Software.
Software stopped while building the root file system. ryzenai-wheels requires /tmp/yocto/work/cortexa72-cortexa53-amd-linux/ryzenai-wheels/1.0/recipe-sysroot-native/usr/bin/python3-native/python3, a Python on this host that the board does not have.
The Yocto temporary folder /tmp/yocto is short, so pip wrote that host path into the scripts ryzenai-wheels installs. Add the do_install:append from README section 6 to <run folder>/source/.../meta-vitis-ai/recipes-vaiml/ryzenai-wheels/ryzenai-wheels_1.0.bb, then restart this build with: ll_sensor_config.sh build-start <run-id>
Log: .../logs/software.log
```

In `software.log`, `do_rootfs` for `edf-linux-disk-image` reports `Could not invoke dnf`, followed by `nothing provides .../python3-native/python3 needed by ryzenai-wheels`.

The `ryzenai-wheels` recipe installs the Ryzen AI wheels with the build host's `python3-native`. pip writes that interpreter on the first line of each script it installs when the line fits in 127 characters, and a `/bin/sh` wrapper when it does not. The package then records the interpreter as a requirement. With a short `YOCTO_TMP_DIR` such as `/tmp/yocto`, the line is 120 characters, so the package requires a file that exists only on the build host, and `dnf` cannot install it. The default folder and a folder such as `<local path>/yocto-tmp` give longer lines, so those builds do not stop here.

Add these lines to the end of the recipe file the screen names. The file is in the build's private copy of the source, which a restart keeps. Then restart the stopped run:

```bash
cat >> <recipe file from the screen> <<'EOF'

do_install:append() {
    for f in ${D}${bindir}/*; do
        [ -f "$f" ] || continue
        sed -i -e '1s|^#!.*/python3-native/python3$|#!/usr/bin/env python3|' "$f"
    done
}
EOF
/path/to/ll_sensor_config/ll_sensor_config.sh build-start <run-id>
```

The recipe change makes Yocto rebuild `ryzenai-wheels`. Changing `YOCTO_TMP_DIR` alone does not fix a stopped build, because the shared state cache brings back the package that already requires the host path.

### Project files stops with "not a git repository"

`build_info.sh` records the git branch and commit. The build's private copy of the source has no `.git`, and a release folder copied without git has none either. This script handles that. When `source` is a git clone, Project files records that clone's commit. When `source` has no repository, the script creates one in the private work copy and continues. You do not run `git init`. That repository holds one empty commit, `ll_sensor_config build snapshot`, so the commit recorded in the build identifies the build run and not your source. A folder inside another git repository is treated the same way, so the other repository's commit is never recorded.