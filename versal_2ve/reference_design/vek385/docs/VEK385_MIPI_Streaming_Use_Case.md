# VEK385 MIPI Streaming AI Use Case

This document describes how to initialize 1–6 cameras and run the AI inference pipelines on the VEK385 MIPI Streaming AI Reference Design. It assumes the board is set up and booted as described in [VEK385 MIPI Streaming AI Reference Design](VEK385_MIPI_Streaming_AI_Reference_Design.md).

## 1. Initialize Camera and Run Applications

All scripts are installed under `/etc/vvas/examples/camera/` on the target board.

> **Note:** Camera initialization requires the `--sensor` argument with explicit sensor IDs; for example, `--sensor OX03F10:0,1,4,5,8,9`. Multiple `--sensor` arguments allow OX03F10 and IMX728 sensors to be mixed in one run. The runner scripts also require `--sensor` with explicit sensor IDs. The scripts configure the FMC-96716A camera mapping, virtual channels, and ISP tuning files. OX03F10 operates at 1920×1080 @ 30 FPS; IMX728 operates at 3840×2160 @ 25 FPS and is downscaled by the ISP to 1920×1080 for display and AI processing. The frame rate is selected automatically based on the sensor type (30 FPS for OX03F10, 25 FPS for IMX728, 25 FPS for a mix of both). Tuning files are loaded from `/usr/share/Tuning_files/OX03F10/` and `/usr/share/Tuning_files/IMX728/`.

| Script | Purpose |
| --- | --- |
| `camera_init.sh --sensor <sensor-type>:<camera-IDs>` | Initializes the selected cameras and starts `isp_media_server`. The `--sensor` argument is required; for example, `--sensor OX03F10:0,1,4,5,8,9`. |
| `compute_preprocess_params.sh --v4l-subdev=N` | Computes and programs model-specific preprocessing parameters. The runner scripts invoke it automatically. |
| `camera_run_yoloxm.sh --sensor <camera-IDs>` | Runs YOLOx-M object detection on 1–6 cameras with tiled DisplayPort output. The `--sensor` argument with camera IDs is required; for example, `--sensor 0,1,4,5,8,9`. |
| `camera_run_resnet50.sh --sensor <camera-IDs>` | Runs ResNet-50 classification on 1–6 cameras with tiled DisplayPort output. The `--sensor` argument with camera IDs is required; for example, `--sensor 0,1,4,5,8,9`. |

The supported FMC-96716A sensor IDs are:

| MIPI link | Sensor IDs |
| --- | --- |
| MIPI1 | 0, 1 |
| MIPI3 | 4, 5 |
| MIPI5 | 8, 9 |

All commands in this guide require root access:

```bash
sudo -i
cd /etc/vvas/examples/camera/
```

### Step 1: Inspect the available cameras

Use `--list` to display the supported sensors and the state of each sensor ID in the loaded camera design:

```bash
./camera_init.sh --list
```

A sensor ID is reported as ready when its ISP firmware and driver started successfully. Do not initialize camera ports that do not have a connected sensor; doing so can time out while waiting for an RPU acknowledgement.

### Step 2: Initialize the cameras

The `--sensor` argument requires a sensor type followed by explicit sensor IDs. Initialize only the camera ports that have a sensor physically connected.

Initialize all six OX03F10 cameras:

```bash
./camera_init.sh --sensor OX03F10:0,1,4,5,8,9
```

Initialize four IMX728 cameras:

```bash
./camera_init.sh --sensor IMX728:0,1,4,5
```

Initialize a smaller subset:

```bash
./camera_init.sh --sensor IMX728:0,1
```

Different sensor types can be mixed in the same run by specifying `--sensor` once per type:

```bash
./camera_init.sh \
  --sensor OX03F10:0,1,4 \
  --sensor IMX728:5,8,9
```

Sensor type matching is case-insensitive. The script discovers the six ISPs and their virtual-channel assignments from the loaded device tree, configures only the selected cameras, verifies ISP/RPU health, and starts `isp_media_server`.

Use `--dry-run` to validate the selection without programming the cameras:

```bash
./camera_init.sh --sensor OX03F10:0,1,4,5,8,9 --dry-run
```

### Step 3 (Optional): Verify the media pipelines

The media and video node numbers are assigned dynamically and are not guaranteed to be the same across platform configurations. The inference runners discover the nodes from the media graph and print the resolved mapping at startup.

Inspect the available media graphs with:

```bash
for node in /dev/media*; do
  media-ctl -p -d "$node"
done
```

For each initialized camera, confirm that the graph contains:

- A `visp-isp-subdev-lilo.N` entity
- A `preprocess_accel` entity
- A Main Path display capture node
- A Secondary Path tensor capture node

For IMX728, the sensor input is 3840×2160 @ 25 FPS and the ISP supplies 1920×1080 to the display and preprocessing paths. OX03F10 operates at 1920×1080 @ 30 FPS.

### Step 4: Run an inference pipeline

> **Compiling your own models:** This release includes prebuilt, Vitis AI 6.4–compiled YOLOx-M and ResNet-50 models. To run a different model, first quantize and compile the ONNX model using the **Vitis AI 6.4** tools. Then create the corresponding per-camera `vvas_xinfer` configuration files and adapt one of the runner scripts with the model's input resolution and preprocessing parameters. For the complete flow, see the [Vitis AI 6.4 User Guide for Versal AI Edge Series Gen2](https://vitisai.docs.amd.com/projects/gen2/en/6.4/), including [Model Quantization](https://vitisai.docs.amd.com/projects/gen2/en/6.4/docs/model_quantization/model_quantization.html) and [Model Compilation](https://vitisai.docs.amd.com/projects/gen2/en/6.4/docs/model_compilation/compiling.html). For camera-pipeline integration steps, see [Updating the Camera Inference Pipeline for a New AI Model](adding_a_new_model.md).

The `--sensor` argument with sensor IDs is required. Provide the sensor IDs of the cameras to run; they must have been initialized by `camera_init.sh`. Sensor types are configured by `camera_init.sh`; the runners take sensor IDs only. Selected cameras are composed in ascending sensor-ID order.

#### YOLOx-M object detection

```bash
./camera_run_yoloxm.sh --sensor 0,1,4,5,8,9    # All six cameras
./camera_run_yoloxm.sh --sensor 0,1,4,5         # Four cameras
./camera_run_yoloxm.sh --sensor 0,4              # Two cameras
```

#### ResNet-50 classification

```bash
./camera_run_resnet50.sh --sensor 0,1,4,5,8,9   # All six cameras
./camera_run_resnet50.sh --sensor 0,1,4,5        # Four cameras
./camera_run_resnet50.sh --sensor 1,5            # Two cameras
```

### Frame rate

The frame rate is selected automatically based on the sensor types that were initialized by `camera_init.sh`:

| Sensors | Frame rate |
| --- | --- |
| OX03F10 only | 30 FPS |
| IMX728 only | 25 FPS |
| Mixed (OX03F10 + IMX728) | 25 FPS |

No manual configuration is required.

### Automatic display layout

The zero-copy tile compositor chooses the grid automatically from the number of selected cameras:

| Cameras | Layout |
| --- | --- |
| 1 | 1×1 |
| 2 | 2×1 |
| 3–4 | 2×2 |
| 5–6 | 3×2 |

The default display resolution is 3840×2160. The default camera resolution is 1920×1080 for up to four cameras and 1280×720 for five or six cameras. Override either value when required:

```bash
./camera_run_yoloxm.sh \
  --sensor 0,1,4,5,8,9 \
  --camera-resolution=1280x720 \
  --display-resolution=3840x2160
```

When a camera image is smaller than its tile, it is centered and the remaining area stays black.

### Display FPS

Use `--display-fps` to print the live frame rate for each selected camera:

```bash
./camera_run_yoloxm.sh --sensor 0,1,4,5,8,9 --display-fps
./camera_run_resnet50.sh --sensor 0,1,4,5 --display-fps
```

### Dry-run mode

Use `--dry-run` to print the generated `gst-launch-1.0` pipeline without starting it:

```bash
./camera_run_yoloxm.sh --sensor 0,1,4,5,8,9 --dry-run
./camera_run_resnet50.sh --sensor 0,1,4,5 --dry-run
```

The printed pipeline includes the dynamically discovered capture nodes and one inference branch per selected camera.

### MIPI error detection

The runners monitor CSI-2 RX, D-PHY, and VISP status in the background. The default verbosity reports fatal errors. Use the following options to change the behavior:

```bash
# Errors and warnings
./camera_run_yoloxm.sh --err-det-verbosity=2

# Full diagnostic register output
./camera_run_yoloxm.sh --err-det-verbosity=3

# Disable error detection
./camera_run_yoloxm.sh --no-err-det
```

Only the MIPI links used by the selected cameras are monitored.

### Optional raw-frame capture

For debug, `yavta` can capture the ISP Main Path or the preprocessed tensor output after the runner has configured the media profile. Use the display and tensor video nodes printed by the runner rather than assuming fixed `/dev/videoN` values.

After stopping the runner, capture from the resolved nodes:

```bash
# ISP Main Path — substitute the display node printed by the runner
yavta --capture=100 -s 1920x1080 -f RGB24 \
  -F <display-video-node> --file=isp_1920x1080_rgb.bin -n 10

# YOLOx-M tensor path — substitute the tensor node printed by the runner
yavta --capture=100 -s 640x640 -f HCWNC4_8_4_4 \
  -F <tensor-video-node> --file=preproc_640x640_hcwnc4.bin -n 10
```

## 2. Expected Results

- Every selected media graph negotiates successfully without format-mismatch errors.
- The DisplayPort monitor shows the selected camera streams in the automatically selected layout.
- YOLOx-M renders object-detection overlays on each camera stream.
- ResNet-50 renders classification results on each camera stream.
- The pipeline sustains the configured frame rate when the camera and display modes support it.

Example YOLOx-M INT8 output for six cameras:

![YOLOx-M INT8 six-camera detection output on 4K DisplayPort](images/yoloxm_6cam_output.png)

## 3. Troubleshooting

- **No initialized cameras:** Run `camera_init.sh` first and select only connected sensor IDs.
- **ISP firmware or driver unavailable:** Run `camera_init.sh --list`, review the reported ISP/RPU state, and reload the camera overlay before `isp_media_server` starts.
- **GStreamer plugin load failure:** Clear the plugin registry cache and retry:

  ```bash
  rm -f ~/.cache/gstreamer-1.0/registry.*.bin
  ```

- **Display connector or plane mismatch:** Discover valid DRM connector and plane IDs on the target with `modetest -M mmi-dc -c` (connectors) and `modetest -M mmi-dc -p` (planes), then set them in the environment when starting the runner, for example `DP_CONNECTOR_ID=46 DP_PLANE_ID=34 ./camera_run_yoloxm.sh --sensor 0,1`.

- **Inspect the NPU runtime:** Use the following command to list detected devices and inspect the active NPU context:

  ```bash
  xrt-smi examine
  ```
