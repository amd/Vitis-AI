# CR-1287825: fix a kernel oops in ale2_riscv/ald3_riscv (client_dma_buf_remove,
# double list_del) when a VCU client exits early, e.g. an omxh264enc pipeline
# killed during startup. The exported dma-buf now holds a client reference, so
# the client outlives a deferred dma-buf release.
#
# Backport of the client refcount part of vcu2-modules 43c2325 (2026.2+) to the
# 2026.1 SRCREV 056476b8. Remove this append when the base recipe moves to
# 43c2325 or later: the patch would then take the reference twice. The check
# below stops the build if SRCREV changes, so this cannot happen silently.

FILESEXTRAPATHS:prepend := "${THISDIR}/${PN}:"

SRC_URI += "file://0001-al_riscv-dma-buf-holds-a-client-reference.patch"

python () {
    if d.getVar('SRCREV') != '056476b8a37d2ad2d4a3eb10ae5a1e3a24ef4e95':
        bb.fatal("kernel-module-vcu2: CR-1287825 backport is for SRCREV 056476b8 only; "
                 "remove kernel-module-vcu2_%.bbappend from this layer (43c2325+ has the fix)")
}
