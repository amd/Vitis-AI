FILESEXTRAPATHS:prepend := "${THISDIR}/${PN}:"

# fpga_info is installed from THISDIR, not SRC_URI: track its content so a re-patched file rebuilds
do_install[file-checksums] += "${THISDIR}/${PN}/fpga_info_*.txt:True"

do_install:append() {
        install -d ${D}/${sysconfdir}/vai
        install -d ${D}/${sysconfdir}/vai/bitstream
        install  ${THISDIR}/${PN}/fpga_info_* ${D}/${sysconfdir}/vai/bitstream
}
