# VEK385 VCU Encoder Use Case

## 1. Introduction

This use case encodes live MIPI camera frames to H.265 or H.264 with the **VCU2** hardware video codec on the VEK385 Rev-B platform, with **YOLOx-M object detections drawn into every frame before it is encoded**. Each camera is encoded to a Matroska file by an independent GStreamer pipeline — no compositor, no display, no xclbin. The VCU2 tile has no `build.cfg` switch of its own: it is present in every VEK385 Rev-B platform build except the x1x4 base platform (`DDR_LAYOUT=x1x4` with `MIPI=0`, `WTS_STREAM_PLIO=0` and `NPU_FW=0`). Encoder and decoder are two halves of the same tile. The encoder is `omxh265enc` for H.265 and `omxh264enc` for H.264, both on `/dev/al_e2xx`, selected with `--codec` ([3.4](#34-selecting-the-codec)). Capture is 1920×1080 per camera at 25 fps, from one to six cameras, written as Matroska (`.mkv`).

**For the codec's capabilities and feature set — supported profiles, levels, chroma formats and resolutions — see the [VCU2 Product Guide (PG447)](https://docs.amd.com/r/en-US/pg447-vcu2-solutions).** This document covers only how to drive it on this platform.

This use case is built on the **MIPI Streaming AI Reference Design**, using the same cameras, the same ISP capture path and the same YOLOx-M inference as the display runners, with the VCU2 encoder in place of the tiled DisplayPort output. Read the [MIPI Streaming AI Use Case](VEK385_MIPI_Streaming_Use_Case.md) first: everything there about initializing cameras and selecting them by sensor ID applies here unchanged. The VCU encoder runs at 25 fps.

`camera_run_yoloxm_encode.sh` uses the same camera setup and inference flow as `camera_run_yoloxm.sh`, including camera discovery, media pad configuration, preprocessing parameter setup, and inference. `camera_run_yoloxm_encode.sh` uses an encoder instead of the compositor and display sink, and runs each camera in a separate process. This allows a failure in one camera process without affecting the others.

## 2. Prerequisites

**Everything `camera_run_yoloxm.sh` requires, `camera_run_yoloxm_encode.sh` requires too.** Rather than restate it, see the [MIPI Streaming AI Use Case](VEK385_MIPI_Streaming_Use_Case.md) and the board setup it builds on in the [MIPI Streaming AI Reference Design](VEK385_MIPI_Streaming_AI_Reference_Design.md). That covers the camera hardware, the `MIPI=1` platform build, the VVAS runtime, the compiled YOLOx-M model artifacts, the inference and metaconvert configs, and the `preprocess_int8_out_ibits` kernel control. If the display runner works on your board, the inference half of this one will too.

This use case adds only the encoder:

- The VCU2 kernel modules loaded and their MCU firmware started, so that `/dev/al_e2xx` (encoder) exists:

  ```bash
  ls -l /dev/al_*
  dmesg | grep -E 'ale2_riscv|ald3_riscv'
  ```

  Expected: both nodes present, and a line for each codec reporting that its MCU started:

  ```text
  ald3_riscv e8080000.ald3xx: All 1 MCUs loaded and started successfully
  ale2_riscv e8040000.ale2xx: All 1 MCUs loaded and started successfully
  ```

- The GStreamer encode elements on top of those the display runner uses: `videoconvert`, `matroskamux`, `filesink`, and the encoder and parser for the selected codec. All are provided by `packagegroup-xilinx-gstreamer` in the root filesystem. The script checks every element it needs at preflight, for whichever codec is selected.
- One inference config per camera position.
- Root access. All commands below are run as root:

  ```bash
  sudo -i
  cd /etc/vvas/examples/camera/
  ```

## 3. Run the Use Case

### 3.1 The use case

**N MIPI cameras, 1 to 6, encoded concurrently to file — one file per camera, every frame annotated.**

Each camera is captured from its ISP, inferred on, overlaid, and encoded by the VCU2 hardware encoder into a Matroska file. There is no compositor and no display: the cameras stay independent all the way to disk.

Inference does not run on the picture being encoded. The ISP emits a second, model-sized stream from pad 2 through the preprocess accelerator, which resizes and normalizes it in hardware. `vvas_xinfer` consumes that tensor, and `vvas_xmetaaffixer` scales the detections back onto the full-size picture:

```text
per camera:
  v4l2src (tensor, 640x640 RGBx) → vvas_xinfer ─┐
                                                 ├─ vvas_xmetaaffixer
  v4l2src (ISP pad 1, 1920x1080 BGR) ───────────┘
      → vvas_xmetaconvert → vvas_xoverlay → videoconvert (NV12)
      → omxh26Xenc → h26Xparse → matroskamux → <output-dir>/vcu_cam<N>.mkv
```

The tensor branch ends in a `fakesink`: only its metadata is wanted. Splitting the work this way puts the resize and normalize in ISP hardware rather than in `vvas_xinfer`, and gives each camera its own four AI Engine columns, which is what makes several cameras viable.

The N pipelines run as N separate `gst-launch-1.0` processes, so one camera failing does not stop the others and the per-camera summary attributes the failure. Each pipeline writes its own log beside its output file.

`camera_run_yoloxm_encode.sh` drives all of this: it discovers which cameras are initialized, sets the ISP pad formats and the preprocess normalization parameters, launches one pipeline per camera, stops them cleanly on Ctrl+C, and reports a per-camera result.

**Capture format is BGR and you cannot change it.** Two things force the choice:

- **The detections are drawn into the picture, not composited over it.** `vvas_xoverlay` writes the boxes and labels into the frame itself, before the encoder ever sees it — and it cannot write into NV16, the format the ISP would otherwise hand over with no conversion at all.
- **Both ISP outputs have to agree.** Pad 2 feeds the inference path and already runs at `RBG888_1X24`; capturing BGR keeps pad 1 on that same media-bus format.

The encoder adds a separate constraint of its own: it accepts only 4:2:0, which the ISP cannot produce. So every camera runs a CPU `videoconvert` to NV12 between the overlay and the encoder.

**What this costs you.** That conversion touches every frame of every camera on the CPU, so **this pipeline is not zero-copy**, unlike the display runners. It is also the main reason a run takes longer than the video it produces — see **Throughput** in [4](#4-expected-results).

### 3.2 Initialize the cameras

`camera_init.sh` must have run once since boot. `camera_run_yoloxm_encode.sh` encodes only cameras that `camera_init.sh` has already initialized — it sets media pad formats and preprocess parameters, but does not initialize sensors or start `isp_media_server`.

```bash
# Sensor type and IDs are both required; 8 and 9 exist only on a six-ISP design
./camera_init.sh --sensor IMX728:0,1,4,5
./camera_init.sh --sensor OX03F10:0,1,4,5,8,9
```

Use `./camera_init.sh --list` to see the supported sensor types and the channels available on the loaded camera PDI. See the [MIPI Streaming AI Use Case](VEK385_MIPI_Streaming_Use_Case.md) for the full camera-initialization flow.

### 3.3 Encode

```bash
./camera_run_yoloxm_encode.sh
```

The default is four cameras, 300 frames each, 10 Mbps per camera, into `/tmp`. One `gst-launch-1.0` process runs per camera, so a failure on one camera does not stop the others.

**Options:**

| Option | Purpose |
| --- | --- |
| `--cameras=N` | Encode the first N initialized cameras, 1–6 (default 4). Files are named by position: `vcu_cam<N>.mkv`. |
| `--sensor ID[,ID...]` | Encode exactly these cameras, by FMC channel ID — the same IDs `camera_init.sh` takes. Files are named `vcu_sensor<ID>.mkv`. Mutually exclusive with `--cameras`. |
| `--camera-resolution=WxH` | ISP output picture per camera (default `1920x1080`). Only the encoded picture scales with this; the inference tensor stays 640×640. |
| `--codec=CODEC` | Coding standard: `h265` (default) or `h264`. See [3.4](#34-selecting-the-codec). |
| `--bitrate=KBPS` | Encoder target bitrate per camera (default 10000). |
| `--num-buffers=N` | Frames per camera, at least 1 (default 300). `--num-frames` is accepted as an alias. |
| `--output-dir=DIR` | Where the per-camera files go (default `/tmp`). |
| `--leaky` / `--no-leaky` | Drop frames under load, or apply backpressure (default). Backpressure makes a run encode exactly N frames, so sizes are reproducible. |
| `--display-fps` | Insert a `perf` element per camera and log the frame rate. `--show-fps` is accepted as an alias. |
| `--no-err-det` | Do not poll the MIPI links while recording. The poller is the same one the display runners use — see [MIPI error detection](VEK385_MIPI_Streaming_Use_Case.md#mipi-error-detection). |
| `--err-det-verbosity=N` | 0 silent, 1 errors (default), 2 adds warnings, 3 all. |
| `--dry-run` | Print the per-camera `gst-launch-1.0` graphs and exit without touching a camera. |

Each option has a matching environment variable (`CAMERAS`, `CODEC`, `ENCODE_BITRATE`, `NUM_BUFFERS`, `OUTPUT_DIR`, `OUTPUT_PREFIX`, `FPS`, `IO_MODE`, `LEAKY`, `DISPLAY_FPS`, `STOP_TIMEOUT`, `INFER_DIR`, `METACONVERT_CFG`, …); the command-line flag wins.

**Examples:**

```bash
# Six cameras
./camera_run_yoloxm_encode.sh --cameras=6

# Exactly these cameras, 600 frames each
./camera_run_yoloxm_encode.sh --sensor 4,5,8 --num-buffers=600

# Record to USB storage at a higher bitrate, with per-camera FPS logged
./camera_run_yoloxm_encode.sh --output-dir=/run/media/sda1 --bitrate=20000 --display-fps

# Preview the pipelines without starting them
./camera_run_yoloxm_encode.sh --cameras=6 --dry-run
```

**Every run is bounded.** `--num-buffers` must be at least 1; there is no unbounded mode. At 25 fps, N frames is N/25 seconds per camera.

**Output naming.** `--cameras` names files by *position* (`vcu_cam3.mkv` is the 3rd initialized camera) and `--sensor` names them by *sensor ID* (`vcu_sensor4.mkv` is sensor 4). The two are deliberately different words: on a board that comes up as sensors `0,1,4,5`, `vcu_cam4` and `vcu_sensor4` are not the same camera. `OUTPUT_PREFIX` in the environment overrides both. A matching `.log` is written beside each `.mkv`.

**Stopping a run early.** Press **Ctrl+C once**. The script forwards a single EOS to every pipeline so each Matroska trailer is written and every file stays playable; a run stopped this way is a completion, not a failure, and exits 0. A second Ctrl+C does not reach the pipelines and does not shorten the flush. A pipeline that does not act on EOS within `STOP_TIMEOUT` (default 20 s) is killed and reported as a failure. `SIGTERM` and `SIGHUP` — a dropped ssh session — are handled the same way.

### 3.4 Selecting the codec

The VCU2 encoder supports both H.265 (HEVC) and H.264 (AVC). `/etc/xdg/gstomx.conf` registers an element for each:

| Standard | `--codec` value | Element | Parser |
| --- | --- | --- | --- |
| H.265 (HEVC) | `h265`, `hevc` | `omxh265enc` | `h265parse` |
| H.264 (AVC) | `h264`, `avc` | `omxh264enc` | `h264parse` |

Select the coding standard with `--codec`; the default is H.265:

```bash
./camera_run_yoloxm_encode.sh --codec=h264
./camera_run_yoloxm_encode.sh --codec=h264 --cameras=2 --num-buffers=100 --output-dir=/tmp/h264
```

The value is case-insensitive, and `--codec` combines with every other option. The run banner reports the choice:

```text
[camera-yoloxm-encode] Encode settings: codec=h264 (omxh264enc) dir=/tmp/h264 bitrate=10000kbps/camera convert-threads=4
```

Switching codec changes only two elements: the encoder and the parser. Everything else stays the same — the capture format, the inference path, the Matroska container and the output file names. Matroska carries either codec, so both produce `.mkv`.

Because the file names are identical for both codecs, encoding H.265 and H.264 into the same `--output-dir` overwrites the earlier files. Use a different directory, or set `OUTPUT_PREFIX`.

An unsupported value is rejected before any camera is touched:

```text
ERROR: CODEC/--codec must be h265 or h264 (got vp9)
```

## 4. Expected Results

A bounded four-camera run:

```bash
./camera_run_yoloxm_encode.sh --cameras=4 --num-buffers=150 --output-dir=/tmp/out
```

Produces four `.mkv` files and four `.log` files, a per-camera summary, and exit status 0:

```text
[camera-yoloxm-encode] camera 1 (sensor 0): ok, 7543386 bytes -> /tmp/out/vcu_cam1.mkv
[camera-yoloxm-encode] camera 2 (sensor 1): ok, 7512659 bytes -> /tmp/out/vcu_cam2.mkv
[camera-yoloxm-encode] camera 3 (sensor 4): ok, 7565748 bytes -> /tmp/out/vcu_cam3.mkv
[camera-yoloxm-encode] camera 4 (sensor 5): ok, 7564053 bytes -> /tmp/out/vcu_cam4.mkv
[camera-yoloxm-encode] All 4 camera(s) encoded successfully.
```

**Do not use file size to decide whether a run passed.** File size varies with scene content: a static scene compresses well below the target bitrate, so a file much smaller than the bitrate suggests is normal and not a failure. The acceptance criteria are an exit status of 0 — which the script returns only if every camera produced a usable file — and a file that plays to the end.

**Verifying the files.** Copy them off the target and play them with any player
that supports the codec you selected:

```bash
scp /tmp/out/vcu_cam*.mkv <user>@<host>:/tmp/
ffplay /tmp/vcu_cam1.mkv        # or open it in VLC
```

A file that plays to the end was finalized correctly; one that stops short was
not. To confirm which codec it actually holds, run `ffprobe` on it there — the
video stream line reports `h264` or `hevc`:

```bash
ffprobe /tmp/vcu_cam1.mkv
```

**Verifying the detections.** They are drawn into the picture, so they are
visible as the file plays: boxes and class labels appear on frames where the
model detected something. Confidence varies with the scene, so individual
frames can legitimately carry no boxes.

**Throughput.** The pipeline does **not** run in real time. Drawing the overlay into the picture forces a CPU `videoconvert` to NV12 on every frame of every camera, and that cost grows with the number of cameras. With the default backpressure no frames are dropped — the run simply takes longer than the video it produces, so allow for that when choosing `--num-buffers`. Use `--display-fps` to see the per-camera rate.

## 5. Troubleshooting and Known Issues

**`ERROR: VCU2 encoder node /dev/al_e2xx is missing; ale2_riscv did not probe`**

The encoder node appears only after `ale2_riscv` probes *and* its MCU firmware starts. Check `dmesg` for `MCU 0 (MCU0): Started` and for `al_common` DMA errors. A failure here is a driver or device-tree problem, not a pipeline problem — the script checks at preflight so this surfaces as one line rather than as a caps-negotiation failure deep inside N pipelines.

**`ERROR: ... pad 1: requested ..., device reports unknown/0x0`**

`media-ctl -V` returns 0 even when the driver silently refuses a format, so the script reads the pad back and fails if it did not take. An ISP pad frame rate can only ever be *lowered*; re-run `camera_init.sh` to reset it.

**`ERROR: /dev/v4l-subdevN lacks preprocess_int8_out_ibits`**

The preprocess accelerator performs the INT8 normalization in hardware and needs this control. Without the matching kernel patch the tensor stream is unnormalized, which does not fail the pipeline — it silently makes every detection wrong — so the script refuses to start.

**A pipeline fails to negotiate**

Check that the preprocess pads carry `RGBA8888_1X32/640x640` and that the tensor node offers `RGBx`. If the message is `cannot import buffers from downstream pool` on the second `v4l2src`, `IO_MODE` has been forced to a dmabuf mode: the picture branch is software downstream and needs `mmap`, which is what `auto` resolves to.

**Detections are missing on one camera but the file is otherwise fine**

Check the `[ERR-DET]` lines for that run first. A degraded MIPI link delivers corrupted frames that still decode and encode normally, so the only visible symptom is that the model stops detecting. If the links are clean, watch more of the clip before concluding anything: confidence varies with the scene, and a stretch with no boxes is not the same as inference not running.

**`FAILED (337 bytes, below 16384 byte floor — encoded nothing usable)`**

A camera delivered no frames. `gst-launch` exits 0 and `matroskamux` still writes its header, so a dead camera would otherwise look like a success. Check that the camera was initialized and is producing frames.

**`FAILED (gst-launch exit 134)` with a `WriteFillerDataSection` assertion in the camera's log**

```text
module_enc.cpp:779: int WriteFillerDataSection(...):
  Assertion `src[srcOffset + length] == 0x80' failed.
```

The encoder aborts while writing a filler NAL unit. It is intermittent and not tied to a particular camera — two cameras on identical pipelines can differ in outcome, and repeating the same command may succeed. A run that hits it is reported correctly — that camera shows 0 bytes, the summary marks it FAILED, and the script exits non-zero — so the failure is attributed rather than hidden. Re-run the capture.

**Encoder warnings in every per-camera log**

```text
[WARNING]: The specified level is too low and will be adjusted
[WARNING]: The specified CPBSize is higher than the Max CPBSize allowed for this level and will be adjusted
```

These are normal and appear on successful runs. The encoder raises the level and CPB size to suit the resolution and bitrate. They are not a cause of failure.

**`ERROR: another GStreamer/compositor process is running`**

Two pipelines on one capture node fail in a way that looks like a codec problem. Stop the other pipeline first. This is checked before the media graph is enumerated, because a conflicting process can make topology discovery block rather than fail.

**`ERROR: failed to load GStreamer plugin: ...`**

Clear the plugin registry cache and retry:

```bash
rm -f ~/.cache/gstreamer-1.0/registry.*.bin
```

**Known limitations:**

- **The pipeline does not run in real time.** See Throughput in [4](#4-expected-results).
- **A stalled camera hangs a bounded run.** With the default backpressure (`--no-leaky`), a run waits indefinitely for frames that never arrive and must be stopped with Ctrl+C. The *stop* path is bounded by `STOP_TIMEOUT`; the *run* path is not.
- **Re-running into the same `--output-dir` overwrites the previous files** without warning. This is deliberate: the output directory is the user's choice, so the script writes where it is told rather than renaming or archiving what is already there.
- A pipeline killed by an external `SIGINT`/`SIGTERM` is recorded as a success; only the output-size floor catches it.
- Decoding these recordings back on the board is covered in the [VEK385 VCU Decoder Use Case](VEK385_VCU_Decoder_Use_Case.md).
