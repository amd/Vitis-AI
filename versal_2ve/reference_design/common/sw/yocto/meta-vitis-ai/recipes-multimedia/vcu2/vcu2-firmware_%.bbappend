# CR-1287826: omxh265enc output is non-deterministic and can be undecodable.
# The encoder MCU firmware writes filler-data NALs in WriteFillerData(), which
# flushed the MCU D-cache from the filler payload onwards. The start code and
# NAL header could stay dirty in the cache, so the host read stale bytes.
#
# Install the 2026.1 firmware rebuilt with two fixes on top of the 2026.1
# release (40d691c), nothing else: the filler flush now starts at the NAL start,
# and the FreeRTOS memory barriers from CR-1277181 (needed because this firmware
# is built with the Vitis 2026.1 RISC-V toolchain). Both ale2xx.fw (encoder) and
# ald3xx.fw (decoder) change. No kernel module, ctrl-sw or OMX IL change.
#
# The binaries in vcu2-firmware/ are copied unmodified from
# AMD-AECG-SSW-PUBLIC/vcu2-firmware, branch xlnx_rel_v2026.1_vai6.4, commit
# f28895f09ab69028f213b7663c3ff55eb0fc8f4d:
#   encoder_firmware.bin  a5af70953c841f24279430cb81f0e2d1
#   decoder_firmware.bin  77b7d39d99fb99c0dfe4d5c7b365b460
#   LICENSE.md            45255dccf90b2447ce2b21b3b6f0f4a3
# That repository is private, so the build cannot fetch it without credentials.
# If the branch is published to the public Xilinx/vcu2-firmware, drop
# vcu2-firmware/ and set BRANCH and SRCREV here instead.
#
# For the 2026.1 VCU2 stack only (vcu2-firmware 0.48.0, vcu2-ctrlsw 1.0.84):
# the firmware/ctrl-sw interface changed in 2026.2 and a mismatch gives empty
# encoder output. The check below stops the build if the base recipe moves.

FILESEXTRAPATHS:prepend := "${THISDIR}/${PN}:"

# Replace the git fetch. subdir=git keeps the base recipe's S, LIC_FILES_CHKSUM
# and do_install unchanged.
SRC_URI = "file://encoder_firmware.bin;subdir=git \
           file://decoder_firmware.bin;subdir=git \
           file://LICENSE.md;subdir=git"

# Sorts above the stock 0.48.0+git0+40d691c4d7 and records the source commit
PV = "0.48.0+git1+f28895f09a"

python () {
    if not d.getVar('FILE').endswith('/vcu2-firmware_0.48.0.bb'):
        bb.fatal("vcu2-firmware: the CR-1287826 firmware is for the 2026.1 VCU2 stack "
                 "(vcu2-firmware 0.48.0) only; remove vcu2-firmware_%.bbappend and "
                 "vcu2-firmware/ from this layer")
}
