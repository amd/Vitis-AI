DESCRIPTION = "Runs VAIML tests on the board with the vaiprofile detailed report flow"
LICENSE = "Apache-2.0"

require ${THISDIR}/../mldebugger/mldebugger-git.inc

SRC_URI = "${MLDEBUGGER_GIT_URI}"
SRCREV = "781a9160d9e911c276173c812496a135ceaa1325"

S = "${WORKDIR}/git"
LIC_FILES_CHKSUM = "file://${S}/LICENSE;md5=339c1da88443bff3a1b84d59a9bdefa6"

inherit allarch

RDEPENDS:${PN} = " \
    python3-core \
    python3-modules \
    python3-pip \
    vaiprofile-collect-data \
"

do_compile[noexec] = "1"

do_install() {
    install -d ${D}${bindir}
    install -m 0755 ${S}/src/mldebug/scripts/vaiprofile_detailed_report_runner.py \
        ${D}${bindir}/vaiprofile_detailed_report_runner
}

FILES:${PN} = "${bindir}/vaiprofile_detailed_report_runner"
