# Enabling New Data Types and Layouts in the Preprocess Pipeline

## Introduction

The VEK385 streaming reference design ships with the Preprocess and AI Layout
Formatter IPs configured for **INT8** data type with the **HCWNC4** layout.
Both IPs share the same data-type and layout parameter names and the design
instantiates **one pair per camera lane**. Data types and layouts
are **compile-time parameters** — changing them requires modifying the Vivado
block design TCL script and rebuilding the bitstream. Additionally, the
**NoC AXI ports** (`axi_noc2_1/S00_AXI` through `S03_AXI`) that carry DMA
writes from the Layout Formatter to DDR have a `CONFIG.DATA_WIDTH` setting
that must be updated to match the new output-cycle bit width.

This document explains:

1. Which IP parameters control data types and layouts.
2. How to enable a new data type (using BF16 as a worked example).
3. How to enable a new layout (using HCWNC8 as a worked example).
4. How to compute and update the NoC `DATA_WIDTH` to match.

All IP configuration changes described in this document are made in the block
design TCL scripts:

- [`versal_2ve/reference_design/vek385/rev-b/hw/x1x4/mipi_rx_ss_hier.tcl`](../rev-b/hw/x1x4/mipi_rx_ss_hier.tcl) — Tile0 and Tile1 IP instances (cameras 0–3)
- [`versal_2ve/reference_design/vek385/rev-b/hw/x1x4/mipi_rx_ss_hier_6cam_ext.tcl`](../rev-b/hw/x1x4/mipi_rx_ss_hier_6cam_ext.tcl) — Tile2 IP instances (cameras 4–5)

When changing data types or layouts, update the IP properties in **both** files and the corresponding NoC `DATA_WIDTH` settings.

After making changes, rebuild the bitstream by following the
[VEK385 Rev-B Build Steps](../rev-b/README.md):

1. **Rebuild the hardware platform** — run `source create_pfm_hw.sh`
   (see [Step 1 — Vitis platform design](../rev-b/README.md#1-vitis-platform-design)).
2. **Rebuild the software components** — run `source create_pfm_sw.sh`
   (see [Step 2 — Software components](../rev-b/README.md#2-software-components-yocto-build)).
3. **Rebuild the Vitis application** — run `source create_vitis_app.sh`
   (see [Step 3 — Vitis AI Engine example application](../rev-b/README.md#3-vitis-ai-engine-example-application)).

Alternatively, run `source create_image.sh` to rebuild everything in one
step.

> **Prerequisite:** Familiarity with the IP parameters described in
> [Streaming Preprocess and AI Layout Formatter PL IPs](streaming_preprocess_ips.md).

---

## IP Parameters Reference

### Data Type Parameters

These parameters are set on **both** the Preprocess and AI Layout Formatter IPs:

| Parameter | Values | Description |
|-----------|--------|-------------|
| `CONFIG.XF_INT8_X` | `{0}` / `{1}` | Enable INT8 (8-bit fixed-point) output |
| `CONFIG.XF_BF16_X` | `{0}` / `{1}` | Enable BF16 (16-bit Brain Floating Point) output |
| `CONFIG.XF_FP16_X` | `{0}` / `{1}` | Enable FP16 (16-bit half-precision) output |
| `CONFIG.XF_FP32_X` | `{0}` / `{1}` | Enable FP32 (32-bit single-precision) output |

Multiple data types can be enabled simultaneously. The IP stream width is
sized for the **widest** enabled type at compile time; the active type is
selected at runtime via the V4L2 media pad format.

### Layout Parameters

These parameters are set on the **AI Layout Formatter** IPs only:

| Parameter | Values | Description |
|-----------|--------|-------------|
| `CONFIG._XF_NHWC_X`   | `{0}` / `{1}` | Enable NHWC layout (channels last) |
| `CONFIG._XF_NCHW_X`   | `{0}` / `{1}` | Enable NCHW layout (channels first) |
| `CONFIG._XF_HCWNC4_X` | `{0}` / `{1}` | Enable HCWNC4 layout (4-channel interleave) |
| `CONFIG._XF_HCWNC8_X` | `{0}` / `{1}` | Enable HCWNC8 layout (8-channel interleave) |
| `CONFIG._XF_RGBA_X`   | `{0}` / `{1}` | Enable plain RGBA passthrough |

Multiple layouts can be enabled simultaneously. The active layout is selected
at runtime. However, the output port width is sized for the **widest** enabled
layout (HCWNC8 > HCWNC4/NHWC/NCHW).

---

## Computing the NoC DATA_WIDTH

The NoC `DATA_WIDTH` on each `axi_noc2_1/S0x_AXI` port must be at least as
wide as the AI Layout Formatter output-cycle bit width. The formula is:

```
DATA_WIDTH = BitDepth(widest enabled datatype)
           × PPC
           × ChannelGroup(widest enabled layout)
```

where:

| Factor | Description | Typical values |
|--------|-------------|----------------|
| **BitDepth** | Bit width of the widest enabled data type | INT8 = 8, BF16/FP16 = 16, FP32 = 32 |
| **PPC** | Pixels per clock (compile-time NPPC) | 4 in the VEK385 design |
| **ChannelGroup** | Channels per pixel in the widest enabled layout | NHWC/NCHW/HCWNC4 = 4, HCWNC8 = 8 |

### Calculation Examples

| Enabled datatypes | Enabled layouts | Calculation | DATA_WIDTH |
|-------------------|-----------------|-------------|------------|
| INT8 only | HCWNC4 | 8 × 4 × 4 | **128** (default) |
| INT8 + BF16 | HCWNC4 | 16 × 4 × 4 | **256** |
| INT8 + BF16 | HCWNC4 + HCWNC8 | 16 × 4 × 8 | **512** |
| INT8 + FP32 | HCWNC4 | 32 × 4 × 4 | **512** |
| INT8 only | HCWNC8 | 8 × 4 × 8 | **256** |

> **Important:** `DATA_WIDTH` must be updated on **all** `axi_noc2_1` S_AXI ports
> (one per camera lane).

---

## Examples

The default design is configured with **INT8** data type and **HCWNC4**
tensor layout enabled. The `DATA_WIDTH` on each `axi_noc2_1` S_AXI
port is set to **128** (8 × 4 × 4). The following examples illustrate
how to enable additional data types and layouts on top of this baseline.

### Example 1: Enabling New Data Type

This example shows the exact changes needed to add BF16 support to the default
INT8-only design while keeping the same HCWNC4 layout.

#### Step 1 — Identify the IP instances

In [`mipi_rx_ss_hier.tcl`](../rev-b/hw/x1x4/mipi_rx_ss_hier.tcl) and [`mipi_rx_ss_hier_6cam_ext.tcl`](../rev-b/hw/x1x4/mipi_rx_ss_hier_6cam_ext.tcl), each camera lane has two IPs — one Preprocess and one AI Layout Formatter instance (e.g., `preprocess_accel_N` and `frmbuf_accel_N`). All instances across both files must be updated.

#### Step 2 — Enable BF16 on all IP instances

On **every** Preprocess and AI Layout Formatter instance, change:

```tcl
# Before (INT8 only):
    CONFIG.XF_BF16_X {0} \

# After (INT8 + BF16):
    CONFIG.XF_BF16_X {1} \
```

This must be done for **every** Preprocess and AI Layout Formatter instance in the design.

#### Step 3 — Update the NoC DATA_WIDTH

With BF16 enabled and HCWNC4 as the widest layout:

```
DATA_WIDTH = 16 bits (BF16) × 4 PPC × 4 elements (HCWNC4) = 256 bits
```

Update **every** `axi_noc2_1` S_AXI port (one per camera lane):

```tcl
# Before (INT8 × 4 PPC × 4 HCWNC4 = 128):
  set_property -dict [ list \
   CONFIG.DATA_WIDTH {128} \
   ...
 ] [get_bd_intf_pins $axi_noc2_1/S00_AXI]

# After (BF16 × 4 PPC × 4 HCWNC4 = 256):
  set_property -dict [ list \
   CONFIG.DATA_WIDTH {256} \
   ...
 ] [get_bd_intf_pins $axi_noc2_1/S00_AXI]
```

Repeat for all remaining S_AXI ports.

#### Summary

In total, enabling BF16 requires changes in
[`mipi_rx_ss_hier.tcl`](../rev-b/hw/x1x4/mipi_rx_ss_hier.tcl) and [`mipi_rx_ss_hier_6cam_ext.tcl`](../rev-b/hw/x1x4/mipi_rx_ss_hier_6cam_ext.tcl):
`XF_BF16_X` on every Preprocess and AI Layout Formatter instance (all 6 lanes), plus
`DATA_WIDTH` on every NoC S_AXI port (one per camera lane).

---

### Example 2: Enabling New Layout

This example adds the HCWNC8 layout to a design that already has HCWNC4.

#### Step 1 — Enable HCWNC8 on the AI Layout Formatter instances

Layout parameters are on the **AI Layout Formatter** IPs only (not the
Preprocess IPs). On **each** AI Layout Formatter instance, change:

```tcl
# Before:
    CONFIG._XF_HCWNC8_X {0} \

# After:
    CONFIG._XF_HCWNC8_X {1} \
```

#### Step 2 — Update the NoC DATA_WIDTH

HCWNC8 uses 8 channels per pixel instead of 4. The new width depends on the
widest data type:

| Enabled datatypes | Calculation with HCWNC8 | DATA_WIDTH |
|-------------------|-------------------------|------------|
| INT8 only | 8 × 4 × 8 = 256 | **256** |
| INT8 + BF16 | 16 × 4 × 8 = 512 | **512** |
| INT8 + FP32 | 32 × 4 × 8 = 1024 | **1024** |

Update all `axi_noc2_1` S_AXI ports (one per camera lane) accordingly.

---

## <a id="resource-utilization"></a>Resource Utilization

The tables below compare per-instance resource utilization for the Preprocess and AI Layout Formatter IPs across different data type and layout configurations on the VEK385 design (**xc2ve3858** device, NPPC = 4).

> **Note:** The default design (INT8 + BF16, NHWC / NCHW / HCWNC4 layouts) resource utilization is documented in [Streaming Preprocess and AI Layout Formatter PL IPs — Resource Utilization](streaming_preprocess_ips.md#resource-utilization).

### INT8 Only

**Configuration:** INT8 data type, NHWC / NCHW / HCWNC4 layouts. NoC DATA_WIDTH = 128.

**Preprocess IP — Per-Instance Resource Utilization:**

| Resource | Used (per instance) | Total Device Resources | % Utilization |
| --- | ---: | ---: | ---: |
| Registers | 5,280 | 1,086,208 | 0.49% |
| CLB LUTs | 7,078 | 543,104 | 1.30% |
| SLICE | 1,416 | 67,888 | 2.09% |
| Block RAM Tile | 24 | 1,342 | 1.79% |
| URAM | 15 | 118 | 12.71% |
| DSP Slices | 30 | 2,064 | 1.45% |

**AI Layout Formatter IP — Per-Instance Resource Utilization:**

| Resource | Used (per instance) | Total Device Resources | % Utilization |
| --- | ---: | ---: | ---: |
| Registers | 8,712 | 1,086,208 | 0.80% |
| CLB LUTs | 16,381 | 543,104 | 3.02% |
| SLICE | 2,753 | 67,888 | 4.06% |
| Block RAM Tile | 12 | 1,342 | 0.89% |
| URAM | 0 | 118 | 0.00% |
| DSP Slices | 12 | 2,064 | 0.58% |

---

### INT8 + BF16 + FP16

**Configuration:** INT8, BF16, and FP16 data types enabled. NHWC / NCHW / HCWNC4 layouts. NoC DATA_WIDTH = 256.

**Preprocess IP — Per-Instance Resource Utilization:**

| Resource | Used (per instance) | Total Device Resources | % Utilization |
| --- | ---: | ---: | ---: |
| Registers | 11,202 | 1,086,208 | 1.03% |
| CLB LUTs | 20,060 | 543,104 | 3.69% |
| SLICE | 3,556 | 67,888 | 5.24% |
| Block RAM Tile | 24 | 1,342 | 1.79% |
| URAM | 15 | 118 | 12.71% |
| DSP Slices | 64 | 2,064 | 3.10% |

**AI Layout Formatter IP — Per-Instance Resource Utilization:**

| Resource | Used (per instance) | Total Device Resources | % Utilization |
| --- | ---: | ---: | ---: |
| Registers | 14,485 | 1,086,208 | 1.33% |
| CLB LUTs | 31,814 | 543,104 | 5.86% |
| SLICE | 5,533 | 67,888 | 8.15% |
| Block RAM Tile | 25 | 1,342 | 1.86% |
| URAM | 0 | 118 | 0.00% |
| DSP Slices | 12 | 2,064 | 0.58% |

---

### INT8 + FP16 + FP32

**Configuration:** INT8, FP16, and FP32 data types enabled. NHWC / NCHW / HCWNC4 layouts. NoC DATA_WIDTH = 512.

**Preprocess IP — Per-Instance Resource Utilization:**

| Resource | Used (per instance) | Total Device Resources | % Utilization |
| --- | ---: | ---: | ---: |
| Registers | 11,619 | 1,086,208 | 1.07% |
| CLB LUTs | 17,553 | 543,104 | 3.23% |
| SLICE | 3,254 | 67,888 | 4.79% |
| Block RAM Tile | 24 | 1,342 | 1.79% |
| URAM | 15 | 118 | 12.71% |
| DSP Slices | 64 | 2,064 | 3.10% |

**AI Layout Formatter IP — Per-Instance Resource Utilization:**

| Resource | Used (per instance) | Total Device Resources | % Utilization |
| --- | ---: | ---: | ---: |
| Registers | 25,514 | 1,086,208 | 2.35% |
| CLB LUTs | 56,003 | 543,104 | 10.31% |
| SLICE | 9,779 | 67,888 | 14.40% |
| Block RAM Tile | 48 | 1,342 | 3.58% |
| URAM | 0 | 118 | 0.00% |
| DSP Slices | 12 | 2,064 | 0.58% |

> **Warning:** The INT8+FP16+FP32 configuration reaches **98.5% SLICE utilization** at the top level (66,891 / 67,888), leaving almost no routing headroom. Timing closure may be difficult.

---

### INT8 + HCWNC8 Layout

**Configuration:** INT8 data type only. NHWC / NCHW / HCWNC4 / HCWNC8 layouts (HCWNC8 added). NoC DATA_WIDTH = 256.

**Preprocess IP — Per-Instance Resource Utilization:**

| Resource | Used (per instance) | Total Device Resources | % Utilization |
| --- | ---: | ---: | ---: |
| Registers | 5,276 | 1,086,208 | 0.49% |
| CLB LUTs | 7,034 | 543,104 | 1.30% |
| SLICE | 1,430 | 67,888 | 2.11% |
| Block RAM Tile | 24 | 1,342 | 1.79% |
| URAM | 15 | 118 | 12.71% |
| DSP Slices | 30 | 2,064 | 1.45% |

> **Note:** HCWNC8 is a layout parameter on the AI Layout Formatter only — it has no effect on the Preprocess IP resources.

**AI Layout Formatter IP — Per-Instance Resource Utilization:**

| Resource | Used (per instance) | Total Device Resources | % Utilization |
| --- | ---: | ---: | ---: |
| Registers | 11,204 | 1,086,208 | 1.03% |
| CLB LUTs | 24,617 | 543,104 | 4.53% |
| SLICE | 4,209 | 67,888 | 6.20% |
| Block RAM Tile | 21 | 1,342 | 1.56% |
| URAM | 0 | 118 | 0.00% |
| DSP Slices | 12 | 2,064 | 0.58% |

---

## Additional References

| Resource | Link |
|----------|------|
| Streaming Preprocess IPs overview | [streaming_preprocess_ips.md](streaming_preprocess_ips.md) |
| Vitis Vision Library — Preprocess IP | [Vitis Libraries — Vision](https://docs.amd.com/r/en-US/Vitis_Libraries/vision/overview.html_5_7) |
