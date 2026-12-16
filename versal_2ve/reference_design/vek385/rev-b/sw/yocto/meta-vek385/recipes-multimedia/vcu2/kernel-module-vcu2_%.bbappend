FILESEXTRAPATHS:prepend := "${THISDIR}/${PN}:"

# The VCU2 MCUs do not start on this platform without this patch: probe ends in
# "MCU 0: Failed to start" and no /dev/al_e2xx / /dev/al_d3xx appear.
#
# Two defects, both in al_riscv/al_common.c at SRCREV 056476b8:
#   - parse_single_mcu_dt() hardcoded the MCU I/D offset to 0. Only the
#     multi-MCU path (which needs mcu* child nodes in the DT) ever called
#     get_mcu_offset(), and the generated device tree has no such children.
#   - common_setup_dma() stored reserved_mem_start from of_address_to_resource(),
#     i.e. a CPU address, while the firmware buffer address comes from
#     dma_alloc_coherent() and is therefore a bus address. On this design the
#     two differ: vcu2_pool is at CPU 0x500_0000_0000 but bus 0xC0_0000_0000,
#     because VCU2_Remap_NoC remaps that window and the device tree declares it
#     with dma-ranges. Subtracting one from the other wrapped.
#
# Fix supplied by the AMD VCU team 2026-11-09. Verified on vek385 rev-b the
# same day: offset 0xC0_0000_0000, both MCUs start, 1080p H.265 encode and
# decode round-trip cleanly.
#
# REMOVE THIS when the fix reaches the recipe's SRCREV. It will fail to apply
# at that point, which is the intended signal -- do not force it through.
SRC_URI:append = " file://0001-single-mcu-offset.patch"

# Exported dma-bufs are handed to importers without ever being mapped for the
# importing device on kernels 6.2 and newer, so the importer receives the
# codec's own DMA addresses. On this design the codec reaches DDR through
# VCU2_Remap_NoC, so those addresses are not valid for anyone else and the
# importer reads unrelated memory: the display shows corruption, a hardware
# scaler and inference preprocessing read garbage, and a frame-buffer writer
# importing an encoder buffer panics the kernel. The same frames written
# straight to a file are byte-correct, because that path never uses the
# exported address.
#
# Kept here rather than in the common layer, which is shared with platforms
# whose codec has no address translation. There the exported address already
# matches everyone else's and the defect is latent, so the fix is untested on
# them and carries no benefit. Move it to the common layer only once it has
# been validated on those platforms.
#
# NOT a backport, and NOT tied to the SRCREV: upstream vcu2-modules still has
# this on master, so unlike 0001 this patch must be kept when the base recipe
# moves forward.
SRC_URI:append = " file://0002-al_riscv-map-dma-buf-for-the-importing-device.patch"
