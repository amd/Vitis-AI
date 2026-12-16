# VEK385 VCU Decoder Use Case

## 1. Introduction

This use case decodes video with the **VCU2** hardware video codec on the VEK385 Rev-B platform, runs AI inference on the decoded frames, and writes the annotated result to a file. It is driven by standalone `gst-launch-1.0` pipelines — there is no decoder helper script. The VCU2 tile has no `build.cfg` switch of its own: it is present in every VEK385 Rev-B platform build except the x1x4 base platform (`DDR_LAYOUT=x1x4` with `MIPI=0`, `WTS_STREAM_PLIO=0` and `NPU_FW=0`). Encoder and decoder are two halves of the same tile. The decoder is `omxh265dec` for H.265 and `omxh264dec` for H.264, both on `/dev/al_d3xx`. The examples below use 1920×1080 input and inference with YOLOx-M or ResNet-50 on the AI Engine via `vvas_xinfer`.

**For the codec's capabilities and feature set — supported profiles, levels, chroma formats and resolutions — see the [VCU2 Product Guide (PG447)](https://docs.amd.com/r/en-US/pg447-vcu2-solutions).** This document covers only how to drive it on this platform.

Most of what follows needs only a video file. The camera round trip in [3.3](#33-encode-from-a-camera-and-decode) is the exception: it records with the script described in the [VEK385 VCU Encoder Use Case](VEK385_VCU_Encoder_Use_Case.md), so it also needs the MIPI camera hardware that document depends on.

## 2. Prerequisites

- Board setup and boot as described in [VEK385 AI Reference Design](VEK385_AI_Reference_Design.md#5-flash-and-boot-the-board).
- A platform build that contains the codec: any build except the x1x4 base platform (`DDR_LAYOUT=x1x4` with `MIPI=0`, `WTS_STREAM_PLIO=0` and `NPU_FW=0`), which has no VCU2.
- The VCU2 kernel modules loaded and their MCU firmware started, so that `/dev/al_d3xx` (decoder) exists:

  ```bash
  ls -l /dev/al_*
  dmesg | grep -E 'ale2_riscv|ald3_riscv'
  ```

  Expected: `/dev/al_d3xx` and `/dev/al_e2xx` both present, and a line for each codec reporting that its MCU started:

  ```text
  ald3_riscv e8080000.ald3xx: All 1 MCUs loaded and started successfully
  ale2_riscv e8040000.ale2xx: All 1 MCUs loaded and started successfully
  ```

- Root access:

  ```bash
  sudo -i
  ```

Each use case below adds its own prerequisites; [3.1](#31-codec-pass-through-test) needs nothing beyond the above.

## 3. Run the Use Case

Three use cases, each adding one dependency to the one before it. Run them in order: if [3.1](#31-codec-pass-through-test) fails there is no point debugging inference or a camera.

| | Use case | Additional prerequisites |
| --- | --- | --- |
| [3.1](#31-codec-pass-through-test) | Encode a generated test pattern and decode it back | none — VCU2 only |
| [3.2](#32-decode-a-user-file-to-an-encoded-file) | Decode a user file, run inference, re-encode the result to a file | VVAS runtime, `x_plus_ml.xclbin`, compiled models — **no monitor** |
| [3.3](#33-encode-from-a-camera-and-decode) | Encode live camera frames, then decode them | MIPI cameras (FMC-96716A), a `MIPI=1` platform build |

**Decoding H.264.** The pipelines below use H.265. To decode H.264 instead, swap the parser and the decoder — `h265parse` becomes `h264parse` and `omxh265dec` becomes `omxh264dec`. Nothing else in the pipeline changes:

```bash
# H.265
gst-launch-1.0 filesrc location=/tmp/input.h265 ! h265parse ! omxh265dec ! filesink location=/tmp/out.nv12

# the same decode, H.264
gst-launch-1.0 filesrc location=/tmp/input.h264 ! h264parse ! omxh264dec ! filesink location=/tmp/out.nv12
```

### 3.1 Codec pass-through test

Encode a synthesised test pattern and decode it back to raw frames, then check the byte count. This exercises both halves of the codec with no camera, no AI Engine and no display, so a failure here is the codec itself.

**Step 1 — encode 120 frames of 1080p NV12:**

```bash
gst-launch-1.0 videotestsrc num-buffers=120 ! \
  video/x-raw,format=NV12,width=1920,height=1080,framerate=30/1 ! \
  omxh265enc ! filesink location=/tmp/enc.h265
```

**Step 2 — decode them back to raw NV12:**

```bash
gst-launch-1.0 filesrc location=/tmp/enc.h265 ! h265parse ! omxh265dec ! \
  filesink location=/tmp/dec.nv12
```

**Step 3 — check the size:**

```bash
stat -c %s /tmp/dec.nv12     # expect 373248000
```

NV12 is 8-bit 4:2:0 semi-planar — a full-resolution Y plane followed by a half-height interleaved UV plane:

```text
Y  plane  = 1920 × 1080       = 2,073,600 B
UV plane  = 1920 × 1080 / 2   = 1,036,800 B
per frame                     = 3,110,400 B   (W × H × 1.5)
× 120 frames                  = 373,248,000 B
```

Getting *exactly* that number also confirms the decoder returned an unpadded stride. A padded stride — 1920 rounded up to 2048, say — would give 398,131,200 instead. 1920 is already a multiple of 64, 128 and 256, so no padding is needed here.

### 3.2 Decode a user file to an encoded file

**A user-supplied H.265 file is decoded, preprocessed, inferred on, overlaid, and re-encoded to a new file.** No monitor is needed: the annotated video is written to disk, copied off the target, and played on a host.

```text
filesrc → h265parse → omxh265dec → vvas_xinfer → vvas_xmetaconvert
                                                        ↓
       filesink ← matroskamux ← h265parse ← omxh265enc ← vvas_xoverlay
```

| Stage | Element | What it does |
| --- | --- | --- |
| Read | `filesrc` | Reads the file from the root filesystem. |
| Parse | `h265parse` | Frames the elementary stream for the decoder. |
| Decode | `omxh265dec` | VCU2 hardware decode to NV12. |
| Preprocess + infer | `vvas_xinfer` | Resizes and normalizes each frame into the model input tensor in hardware, then runs the model on the AI Engine. Preprocessing is internal to this element — no separate scaler is needed for it. |
| Convert metadata | `vvas_xmetaconvert` | Turns inference results into boxes, labels and colors. |
| Draw | `vvas_xoverlay` | Draws them onto the frame. |
| Encode | `omxh265enc` | VCU2 hardware encode of the annotated frames. |
| Write | `matroskamux` → `filesink` | Writes a playable `.mkv`. |

The frame stays NV12 from the decoder to the encoder, and every element shares the same buffer, so there is no color conversion and no copy between elements. The one copy in the pipeline is at the source, where `filesrc` reads into system memory.

**Additional prerequisites.** The VVAS runtime, the `x_plus_ml.xclbin` hardware design, and the compiled VART model artifacts under `/etc/vai/models/`. Confirm VVAS is installed with `gst-inspect-1.0 vvas_xinfer`.

**Preparing the input file.** Use a **4:2:0** stream, so the decoder outputs NV12 — `vvas_xinfer` accepts NV12 but not the NV16 a 4:2:2 stream decodes to. To produce a suitable file on a host from an existing video:

```bash
ffmpeg -i input.mp4 -c:v libx265 -pix_fmt yuv420p -s 1920x1080 -an /tmp/input.h265
```

Copy it to the target, for example into `/tmp` or `/root/storage`.

*YOLOx-M object detection:*

```bash
gst-launch-1.0 -e \
  filesrc location=/tmp/input.h265 \
  ! h265parse \
  ! omxh265dec \
  ! queue \
  ! vvas_xinfer config-file=/etc/vvas/configs/infer/yoloxm_int8_vart_zerocopy.json \
  ! queue \
  ! vvas_xmetaconvert config-location=/etc/vvas/configs/metaconvert/metaconvert_config.json \
  ! vvas_xoverlay \
  ! queue \
  ! omxh265enc target-bitrate=10000 control-rate=2 periodicity-idr=30 b-frames=0 \
  ! h265parse config-interval=-1 \
  ! matroskamux \
  ! filesink location=/tmp/inference_out.mkv
```

*ResNet-50 scene classification* — the same pipeline with a different inference config:

```bash
  ! vvas_xinfer config-file=/etc/vvas/configs/infer/resnet50_int8_vart_zerocopy_intppe.json \
```

Both configs ship in the root filesystem and use the VART backend with internal preprocessing, so `vvas_xinfer` scales and normalizes each frame straight into the model input tensor. The YOLOx-M config letterboxes to 640×640 with zero mean and unit scale; the ResNet-50 config scales to 224×224 with ImageNet normalization.

**Throughput.** At 1080p the pipeline runs faster than real time, set by decode and inference. No frame is converted or copied between elements, so there is no CPU conversion cost to tune.

**`-e` is required.** It turns the end of the stream into a clean EOS so `matroskamux` writes its trailer and the file stays playable. Let the pipeline run to the end of the file rather than stopping it early: interrupting a decode leaves the decoder unusable until the board is rebooted, as described in [Troubleshooting](#5-troubleshooting-and-known-issues). Bound the work by using a shorter input file.

**Containerised input.** A `.mkv` or `.mp4` file is demuxed before parsing. Insert the matching demuxer between `filesrc` and the parser:

| Container | Element |
| --- | --- |
| `.mkv` (Matroska) | `matroskademux` |
| `.mp4`, `.mov` | `qtdemux` |
| `.h265`, `.265` (elementary stream) | none |

```bash
  filesrc location=/tmp/input.mp4 ! qtdemux ! h265parse ! omxh265dec ! ...
```

**Checking the result.** Copy it off the target and play it with any H.265-capable player:

```bash
scp /tmp/inference_out.mkv <user>@<host>:/tmp/
```

To check it on the board, decode it back and confirm it reaches EOS:

```bash
gst-launch-1.0 filesrc location=/tmp/inference_out.mkv ! matroskademux ! h265parse ! \
  omxh265dec ! fakesink
```

**Running a model on your own data.** This release ships prebuilt, Vitis AI 6.4–compiled YOLOx-M and ResNet-50 models. To run a different model, quantize and compile the ONNX model with the Vitis AI 6.4 tools and point a copy of the `vvas_xinfer` config JSON at the result. See the [Vitis AI 6.4 User Guide for Versal AI Edge Series Gen2](https://vitisai.docs.amd.com/projects/advanced-micro-devices-63-gen2/en/latest/index.html), in particular [Model Compilation](https://vitisai.docs.amd.com/projects/advanced-micro-devices-63-gen2/en/latest/docs/model_compilation/compiling.html).

### 3.3 Encode from a camera and decode

Record live camera frames with the VCU2 encoder, then decode them back. This closes the loop through the whole video path: ISP capture, hardware encode, hardware decode.

**Additional prerequisites.** MIPI cameras on the FMC-96716A card and a `MIPI=1` platform build, as described in [VEK385 MIPI Streaming AI Reference Design](VEK385_MIPI_Streaming_AI_Reference_Design.md). Initialize the cameras once since boot with `camera_init.sh`.

**Step 1 — record one camera.** The recording script captures in BGR and
encodes to 4:2:0, so the file decodes back to NV12. Every frame already carries
YOLOx-M detections drawn into the picture — the recording is annotated video,
not a clean camera capture.

```bash
/etc/vvas/examples/camera/camera_run_yoloxm_encode.sh --cameras=1 \
  --num-buffers=300 --output-dir=/tmp
```

See the [VEK385 VCU Encoder Use Case](VEK385_VCU_Encoder_Use_Case.md) for the
full set of options.

**Step 2 — decode the recording.** The files are Matroska, so they are demuxed
before parsing:

```bash
# Decode and discard — checks that the file decodes cleanly to EOS
gst-launch-1.0 filesrc location=/tmp/vcu_cam1.mkv ! matroskademux ! h265parse ! \
  omxh265dec ! fakesink

# Decode to raw frames on disk
gst-launch-1.0 filesrc location=/tmp/vcu_cam1.mkv ! matroskademux ! h265parse ! \
  omxh265dec ! filesink location=/tmp/cam1.nv12
```

The recording is 4:2:0, so it decodes to NV12: 300 frames of 1080p is
300 × 3,110,400 = 933,120,000 bytes. Swap `h265parse`/`omxh265dec` for
`h264parse`/`omxh264dec` if the recording was made with `--codec=h264`.

Let each decode reach EOS and exit before starting the next, as above. A
second `omxh265dec` pipeline started while the first is still tearing down has
occasionally been seen to stall in `PREROLLING`; it is intermittent and does
not reproduce on demand. If it happens, interrupt that pipeline and re-run it.

**Checking the detections.** They are already in the picture, so no inference
pipeline is needed to see them — copy the `.mkv` off the target and play it, or
extract a frame on a host:

```bash
ffmpeg -i vcu_cam1.mkv -vf "select=eq(n\,100)" -frames:v 1 frame.png
```

Detection confidence varies with the scene, so individual frames can legitimately
carry no boxes. Sample several before concluding that inference did not run.

## 4. Expected Results

| Check | Expected |
| --- | --- |
| `/dev/al_d3xx` | present after boot |
| `dmesg \| grep ald3_riscv` | `ald3_riscv e8080000.ald3xx: All 1 MCUs loaded and started successfully` |
| Pass-through test ([3.1](#31-codec-pass-through-test)) | `/tmp/dec.nv12` is exactly **373,248,000 bytes** |
| `gst-inspect-1.0 vvas_xinfer` | element found, no plugin load error |
| Inference to file ([3.2](#32-decode-a-user-file-to-an-encoded-file)) | `/tmp/inference_out.mkv` written and playable, with detection boxes and class labels drawn into the video, ending with `Got EOS from element "pipeline0"` |
| Camera round trip ([3.3](#33-encode-from-a-camera-and-decode)) | the recording decodes to EOS with no errors, 300 frames giving 933,120,000 bytes of NV12, with detections already drawn into the picture |

Add `-v` to a pipeline to see the negotiated caps at every link, and `GST_DEBUG=2` to surface warnings and errors.

## 5. Troubleshooting and Known Issues

**`/dev/al_d3xx` is missing**

The decoder node appears only after `ald3_riscv` probes *and* its MCU firmware starts. Check `dmesg` for `MCU 0: Failed to start` and for `al_common` DMA errors.

**Negotiation fails after `omxh265dec` with a 4:2:2 stream**

A 4:2:2 stream decodes to NV16, which neither `vvas_xinfer` nor `vvas_xoverlay` accepts. Negotiation fails immediately and harmlessly.

Insert a conversion to NV12 after the decoder — `! videoconvert n-threads=4 ! video/x-raw,format=NV12 !`. Camera recordings are already 4:2:0 and need no conversion.

**Do not interrupt a running decode.** Ctrl+C, `kill` and `timeout` all abort codec teardown and leave the decoder unusable for every subsequent pipeline; reloading the modules does not recover it. Reboot the board.

**Nothing is drawn on the output**

`vvas_xoverlay` draws only what `vvas_xmetaconvert` produced, so the order `vvas_xinfer ! vvas_xmetaconvert ! vvas_xoverlay` must be preserved. Check that `config-location` points at a readable metaconvert JSON — `vvas_xinfer` uses `config-file=`, `vvas_xmetaconvert` uses `config-location=`.

**The decoder stalls or produces no output**

Run the pass-through test in [3.1](#31-codec-pass-through-test) first. It uses no camera, no file from an earlier run and no AI Engine, so if it passes the problem is the input file or a later stage, not the codec.

**`dmesg` reports a huge reserved-memory size**

The codec driver prints the reserved-memory size with a decimal format specifier behind a hex prefix, so a 2 GiB pool appears as `size: 0x2147483648` — which reads as 143 GB. The pool is not oversized; only the message is wrong. Reported upstream.

**`ERROR: failed to load GStreamer plugin: ...`**

Clear the plugin registry cache and retry:

```bash
rm -f ~/.cache/gstreamer-1.0/registry.*.bin
```

**Known issues:**

- A recording produced by an encode run that was killed rather than stopped cleanly has no Matroska trailer and will not decode to the end. That applies to the camera encode script, whose stop handling is described in the [VCU encoder use case](VEK385_VCU_Encoder_Use_Case.md); the decode pipelines in this document are not stopped early at all, see above.
- 4:2:2 decodes, but nothing in the inference path accepts the resulting NV16 — neither `vvas_xinfer` nor `vvas_xoverlay`. Feeding 4:2:2 to inference therefore costs one `videoconvert` per frame.
- `filesrc` reads into system memory, so each frame is copied into device memory once at the source. This is inherent to a file source and does not apply to the camera pipelines, which import their buffers directly.
- Multi-stream and long-duration decode have not been characterised.
