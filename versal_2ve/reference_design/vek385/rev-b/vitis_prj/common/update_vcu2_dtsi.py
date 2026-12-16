#!/usr/bin/env python3
"""
Rewrite the VCU2 codec nodes in a generated pl.dtsi so the codec can reach DDR.

Three things the Vitis/lopper flow does not emit, applied together:

1. A DMA bus wrapper carrying 'dma-ranges'.

   The codec drives 40-bit masters and cannot emit 0x500_0000_0000.
   VCU2_Remap_NoC rewrites 0xC0_0000_0000 -> 0x500_0000_0000 over the DDR
   behind the topology's NoC cell, so the kernel has to hand the tile
   addresses in that same window. The window
   is read from hw/common/vcu2_ddr_remap.tcl rather than repeated here --
   that file's SOFTWARE CONTRACT requires the identical from/to/size, and a
   mismatch produces addresses the NoC does not route with nothing reporting
   it.

   'dma-ranges' cannot go on the codec nodes themselves. of_dma_configure_id()
   calls __of_get_dma_parent() when np == dev->of_node (drivers/of/device.c:98),
   so a device's own dma-ranges is never read; the walk reaches / unmatched and
   returns -ENODEV silently, leaving dma_range_map NULL and dma_handle
   untranslated. It has to sit on a parent.

   The wrapper must be 'simple-pm-bus', not 'simple-bus'. of_platform_notify()
   only creates a device whose parent carries OF_POPULATED_BUS, which a node
   added by overlay does not have, so children are reached only when a driver
   probes the wrapper and calls of_platform_populate(). simple_pm_bus_probe()
   does that for simple-pm-bus but returns early for simple-bus
   (.data = ONLY_BUS), which would leave the codec devices uncreated entirely.

   Empty 'ranges' keeps MMIO 1:1 so the children's reg still resolve.

2. 'memory-region' pointing at the codec's own pool.

   The driver reads it from dev->of_node and takes the 64-bit DMA mask
   (al_common.c:1376) instead of the 39-bit one (:1364). Buffers the codec
   allocates for itself -- firmware image, mailboxes, MCU working memory --
   then come from that pool instead of competing with capture and compositor
   buffers in the default CMA pool. Frames arrive from the default pool by
   import, which needs no binding, only that the pool lie inside the remap
   window.

3. 'clocks' phandles for the MCU clocks.

   lopper emits 'clock-names = "mcu"' with no 'clocks', which is the one
   invalid combination -- devm_clk_get(dev, "mcu") returns -ENOENT and
   clk_rate stays 0. It also emits 'xlnx,mcu-clk', which no driver reads and
   which is in MHz where the CCF is in Hz.

   vcu2@... declares '#clock-cells = <1>' but no driver binds to
   "xlnx,vcu2-3.0" (the ZynqMP xlnx_vcu.c clock driver was never ported to
   Versal) and it carries no reg, so referencing it would leave the codec in
   EPROBE_DEFER forever. fixed-clock stand-ins at the synthesised rates avoid
   that; clk-fixed-rate registers via CLK_OF_DECLARE, so there is no
   probe-order risk. Rates come from the vcu2 node's xlnx,actual-* properties.

   The driver only forwards the rate into the firmware boot header
   (al_common.c:437); the boot timeout is floored at 2000 ms either way.

4. An 'apb' base that keeps the MCU's register window clear of DDR.

   Each MCU reaches the codec's control registers through a 128 MB APB
   window placed on its own address ruler, and the second 'reg' entry
   ('apb') seeds where that window lands. The driver does not use the value
   directly: parse_single_mcu_dt() computes
   ALIGN(apb + MACHINE_ID_2_IP_OFFSET, MACHINE_ID_2_ALIGN)
   (al_common.c:1022), which for any 64 MB-aligned seed is seed + 0x8000000.
   So the window always sits one 128 MB step above what is written here.

   Because the I/D offset equals the pool start, an MCU address is the
   offset into the pool, and anything the MCU addresses shares the ruler
   with that window. What lopper emits -- 0x0 for the decoder and 0x8000000
   for the encoder -- therefore places both windows inside the codec's own
   pool, and a buffer far enough into the pool resolves to registers rather
   than memory: the MCU reads and writes hardware instead of the frame and
   the decode hangs with no error.

   The window is seeded at twice the remap size so it lands above every
   pool reachable through the remap, which is the only region guaranteed to
   hold no memory the codec can address. Placing it just past the codec's
   own pool is not enough -- the default pool frames are imported from
   begins there, so the collision would move rather than disappear. Twice
   the window is far below the MCU's 256 GB addressable range
   (MCU_VIRTUAL_SIZE, al_common.c:52), so there is room for both windows.

Usage:
    update_vcu2_dtsi.py <pl.dtsi> --ddr-layout {x1x4} [-o out.dtsi]
"""

import argparse
import os
import re
import sys

# Label of the pool the codec allocates its OWN buffers from, as created in
# meta-vek385/recipes-bsp/device-tree/files/custom_<layout>.dtsi. The label is
# exported in __symbols__, so the overlay resolves it into the base tree.
#
# x1x4 carves a dedicated 2 GiB pool at the base of its remap window. Binding
# the default pool instead would work only by accident -- the codec would then
# allocate from the same CMA area as capture and compositor buffers.
POOL = {
    "x1x4": "vcu2_pool",
}

CODEC_RE = r"\b(ale2xx|ald3xx)@[0-9a-fA-F]+\s*\{"
BUS_LABEL = "vcu2_dma_bus"

# Size of one MCU APB register window, and the stride between the two. The
# driver's ALIGN of the seed adds exactly this much for any 64 MB-aligned
# value, so seeding the decoder at B and the encoder at B + APB_WINDOW puts
# the windows themselves at B + APB_WINDOW and B + 2 * APB_WINDOW -- adjacent
# and non-overlapping.
APB_WINDOW = 0x8000000

# How far above the remap window to seed the first APB window, as a multiple
# of the remap size. Any factor > 1 clears every pool inside the window; 2
# keeps the arithmetic obvious and stays far below MCU_VIRTUAL_SIZE on x1x4
# (32 GiB).
APB_REMAP_MULTIPLE = 2

# Cell index of the apb address within the codec's 'reg', which is
# <regs_addr regs_size apb_addr apb_size> with #address-cells = #size-cells = 2.
APB_ADDR_CELL = 4
REG_CELLS = 8

# role -> (clock node label, regex for the synthesised rate on the vcu2 node)
CLOCKS = {
    "ale2xx": ("vcu2_enc_mcu_clk",
               r"xlnx,actual-c\d-enc-mcu-and-core-clk\s*=\s*<\s*([0-9a-fA-Fx]+)"),
    "ald3xx": ("vcu2_dec_mcu_clk",
               r"xlnx,actual-c\d-dec-mcu-and-core-clk\s*=\s*<\s*([0-9a-fA-Fx]+)"),
}

# Default location of the hardware script that owns the remap window:
# <rev-b>/vitis_prj/common/this.py -> <rev-b>/hw/common/vcu2_ddr_remap.tcl
DEFAULT_REMAP_TCL = os.path.normpath(
    os.path.join(os.path.dirname(os.path.abspath(__file__)),
                 "..", "..", "hw", "common", "vcu2_ddr_remap.tcl"))


def fatal(msg):
    sys.stderr.write(f"ERROR: update_vcu2_dtsi: {msg}\n")
    sys.exit(1)


def read_file(path):
    try:
        with open(path) as f:
            return f.read().split("\n")
    except OSError as e:
        fatal(f"cannot read {path}: {e}")


def write_file(path, lines):
    try:
        with open(path, "w") as f:
            f.write("\n".join(lines))
    except OSError as e:
        fatal(f"cannot write {path}: {e}")


def find_brace_end(lines, start):
    """lines[start] opens a brace; return the index of its matching close."""
    depth = 0
    for i in range(start, len(lines)):
        depth += lines[i].count("{")
        depth -= lines[i].count("}")
        if depth == 0:
            return i
    fatal(f"unmatched braces starting at line {start + 1}")


def find_top_level_nodes(lines, label_re):
    """(start, end) for every direct child of the overlay root matching."""
    results = []
    depth = 0
    for i, line in enumerate(lines):
        opens = line.count("{")
        closes = line.count("}")
        if depth == 1 and opens > 0 and re.search(label_re, line):
            results.append((i, find_brace_end(lines, i)))
        depth += opens - closes
    return results


def get_indent(line):
    return re.match(r"(\s*)", line).group(1)


def parse_remap_window(path, layout):
    """Read vcu2_remap_from/_to/_size from the hardware script.

    Single source of truth: the TCL builds the NMU remap, this emits the
    device-tree view of it, and the two must agree exactly. Missing values are
    fatal rather than defaulted -- a stale default would compile cleanly and
    fail only as a codec that never responds.

    Values that differ per topology are held in the TCL as
    vcu2_remap_<key>_<layout> literals, so the layout-suffixed name is tried
    first and the unsuffixed one is the fallback. The TCL line that resolves
    the suffixed value into vcu2_remap_size is not a literal, so if the
    suffixed lookup ever misses, int() rejects it here rather than silently
    emitting a window the NoC does not route.
    """
    try:
        with open(path) as f:
            text = f.read()
    except OSError as e:
        fatal(f"cannot read remap script {path}: {e}\n"
              "       pass --remap-tcl if the hardware tree is elsewhere.")

    window = {}
    for key in ("from", "to", "size"):
        m = (re.search(rf"^\s*set\s+vcu2_remap_{key}_{layout}\s+(\S+)",
                       text, re.M)
             or re.search(rf"^\s*set\s+vcu2_remap_{key}\s+(\S+)", text, re.M))
        if not m:
            fatal(f"vcu2_remap_{key} not found in {path}")
        try:
            window[key] = int(m.group(1), 0)
        except ValueError:
            fatal(f"vcu2_remap_{key} is not a number: {m.group(1)}")
    return window


def cells(value):
    """Split a 64-bit value into two 32-bit device-tree cells."""
    return f"0x{value >> 32:x} 0x{value & 0xFFFFFFFF:08x}"


def apb_seed(window, role):
    """Value to write as the codec's 'apb' base, in MCU address space.

    The decoder takes the first window and the encoder the one above it. The
    driver adds APB_WINDOW to whichever value it reads, so both land above
    APB_REMAP_MULTIPLE * remap size and neither overlaps the other.
    """
    base = APB_REMAP_MULTIPLE * window["size"]
    return base if role == "ald3xx" else base + APB_WINDOW


def set_apb_seed(node, seed):
    """Rewrite the apb address in the node's 'reg', leaving its size alone.

    Fatal rather than best-effort on an unexpected shape: a reg this script
    failed to recognise would ship the lopper default, which puts the MCU's
    register window inside the pool it allocates frames from.
    """
    for i, line in enumerate(node):
        m = re.search(r"(\breg\s*=\s*<)([^>]*)(>)", line)
        if not m:
            continue
        values = m.group(2).split()
        if len(values) != REG_CELLS:
            fatal(f"expected {REG_CELLS} cells in the codec reg, found "
                  f"{len(values)}: {line.strip()}")
        values[APB_ADDR_CELL:APB_ADDR_CELL + 2] = cells(seed).split()
        node[i] = line[:m.start(2)] + " ".join(values) + line[m.end(2):]
        return
    fatal(f"no reg property found in {node[0].strip()}")


def mcu_rate_hz(all_text, node_text, role):
    """Synthesised MCU clock in Hz.

    Prefer the vcu2 node's xlnx,actual-* value, which is exact. Fall back to
    the codec's own xlnx,mcu-clk, which is MHz rounded to an integer.
    """
    _, rate_re = CLOCKS[role]
    m = re.search(rate_re, all_text)
    if m:
        return int(m.group(1), 0)

    m = re.search(r"xlnx,mcu-clk\s*=\s*<\s*([0-9a-fA-Fx]+)", node_text)
    if m:
        mhz = int(m.group(1), 0)
        print(f"INFO: update_vcu2_dtsi: no xlnx,actual-* rate for {role}, "
              f"falling back to xlnx,mcu-clk = {mhz} MHz")
        return mhz * 1000000

    fatal(f"cannot determine the MCU clock rate for {role}: neither "
          "xlnx,actual-*-mcu-and-core-clk nor xlnx,mcu-clk is present")


def role_of(line):
    return re.search(CODEC_RE, line).group(1)


def main():
    p = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("dtsi", help="pl.dtsi to transform")
    p.add_argument("--ddr-layout", required=True, choices=sorted(POOL),
                   help="selects which pool label the codec binds")
    p.add_argument("--remap-tcl", default=DEFAULT_REMAP_TCL,
                   help="hardware script defining the remap window "
                        f"(default: {DEFAULT_REMAP_TCL})")
    p.add_argument("-o", "--output", help="output file (default: in place)")
    args = p.parse_args()

    pool = POOL[args.ddr_layout]
    lines = read_file(args.dtsi)
    text = "\n".join(lines)

    # Idempotent: pl.dtsi survives between builds and this may run twice.
    if re.search(rf"\b{BUS_LABEL}\b", text):
        print(f"INFO: update_vcu2_dtsi: {BUS_LABEL} already present, "
              "nothing to do")
        return

    nodes = find_top_level_nodes(lines, CODEC_RE)
    if len(nodes) != 2:
        fatal(f"expected 2 codec nodes (ale2xx, ald3xx), found {len(nodes)}. "
              "This step runs for every platform except the x1x4 base "
              "platform, so this means the hardware stage did not emit them.")

    window = parse_remap_window(args.remap_tcl, args.ddr_layout)

    nodes.sort()
    first = nodes[0][0]
    outer = get_indent(lines[first])
    # Match the generator's own indent unit rather than assuming tabs; lopper
    # emits spaces, and the children gain one level inside the wrapper.
    unit = get_indent(lines[first + 1])[len(outer):] or "\t"
    inner = outer + unit
    prop = inner + unit

    clock_nodes, children, names = [], [], []
    for start, end in nodes:
        role = role_of(lines[start])
        label, _ = CLOCKS[role]
        node_text = "\n".join(lines[start:end + 1])
        rate = mcu_rate_hz(text, node_text, role)

        clock_nodes += [
            f"{outer}{label}: {label} {{",
            f"{inner}#clock-cells = <0x0>;",
            f"{inner}clock-frequency = <0x{rate:x}>;",
            f"{inner}compatible = \"fixed-clock\";",
            f"{outer}}};",
            "",
        ]

        # Move the MCU's register window clear of the remap, then re-indent
        # the node one level and add the two missing properties.
        node = list(lines[start:end + 1])
        set_apb_seed(node, apb_seed(window, role))
        body = [unit + ln if ln.strip() else ln for ln in node]
        children += [body[0], f"{prop}memory-region = <&{pool}>;",
                     f"{prop}clocks = <&{label}>;"] + body[1:] + [""]
        names.append(f"{role}@")

    bus = [
        f"{outer}{BUS_LABEL} {{",
        f"{inner}compatible = \"simple-pm-bus\";",
        f"{inner}#address-cells = <0x2>;",
        f"{inner}#size-cells = <0x2>;",
        f"{inner}ranges;",
        f"{inner}dma-ranges = <{cells(window['from'])} "
        f"{cells(window['to'])} {cells(window['size'])}>;",
        "",
    ] + children + [f"{outer}}};"]

    # Drop the originals highest-first so the earlier positions stay valid,
    # then splice the replacement in where the first one was.
    for start, end in sorted(nodes, reverse=True):
        del lines[start:end + 1]
    lines[first:first] = clock_nodes + bus

    write_file(args.output or args.dtsi, lines)

    gib = window["size"] / (1024 ** 3)
    print(f"INFO: update_vcu2_dtsi: wrapped {', '.join(sorted(names))} in "
          f"{BUS_LABEL} (dma-ranges 0x{window['from']:x} -> "
          f"0x{window['to']:x}, {gib:g} GiB, from "
          f"{os.path.basename(args.remap_tcl)}), bound memory-region "
          f"= <&{pool}>, added fixed-clock MCU clocks and seeded the MCU "
          f"register windows at 0x{apb_seed(window, 'ald3xx'):x} (decoder) "
          f"and 0x{apb_seed(window, 'ale2xx'):x} (encoder)")


if __name__ == "__main__":
    main()
