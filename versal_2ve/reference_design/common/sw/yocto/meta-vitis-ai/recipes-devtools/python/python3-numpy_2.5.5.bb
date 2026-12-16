SUMMARY = "A sophisticated Numeric Processing Package for Python"
DESCRIPTION = "NumPy 2.5.5, bumped from the 1.26.4 recipe shipped in poky so the \
target/SDK numpy matches the version installed in the Vitis AI docker."
HOMEPAGE = "https://numpy.org/"
SECTION = "devel/python"
LICENSE = "BSD-3-Clause & BSD-2-Clause & PSF-2.0 & Apache-2.0 & MIT"
LIC_FILES_CHKSUM = "file://LICENSE.txt;md5=26080bf81b2662c7119d3ef28ae197fd"

SRCNAME = "numpy"

inherit pypi python_mesonpy

SRC_URI[sha256sum] = "5cddc243c75114ba845f01b1f87aca1572dbf7b6c2d88636ed3e1d2bccd7f1bf"

# numpy >= 2.5 needs meson-python >= 0.18 and Cython >= 3.1; the matching
# python3-meson-python / python3-cython recipes are in this directory (poky
# ships 0.15.0 / 3.0.8). numpy builds with its own vendored meson.
DEPENDS += "python3-cython-native python3-pybind11-native"
# meson only finds python3 through pkg-config when pkgconfig-native is in the
# build; without it meson falls back to the host include path and the cross
# compiler rejects it.
DEPENDS += "pkgconfig-native"

# Do not link against an external BLAS/LAPACK (numpy falls back to its own
# lapack_lite); keeps the image small and cross-builds hermetic.
EXTRA_OEMESON += "-Dallow-noblas=true -Dblas=none -Dlapack=none"

# numpy ships static helper libs (libnpyrandom.a, libnpymath.a) in its package
FILES:${PN}-staticdev += "${PYTHON_SITEPACKAGES_DIR}/numpy/*/lib/*.a"

# nativesdk is a meson "cross" build with no exe_wrapper, so numpy's
# long-double detection (which compiles *and runs* a test program) cannot run.
# The SDK host is x86_64, whose long double is the x87 80-bit extended format.
# (The target build runs the test through the qemu wrapper, so it is unaffected.)
EXTRA_OEMESON:append:class-nativesdk = " --cross-file ${WORKDIR}/numpy-nativesdk.cross"
do_compile:prepend:class-nativesdk() {
    cat > ${WORKDIR}/numpy-nativesdk.cross <<EOF2
[properties]
longdouble_format = 'INTEL_EXTENDED_16_BYTES_LE'
EOF2
}

CVE_PRODUCT = "numpy"
UPSTREAM_CHECK_REGEX = "numpy-(?P<pver>\d+(\.\d+)+)\.tar"

RDEPENDS:${PN} += " \
    python3-unittest \
    python3-difflib \
    python3-pprint \
    python3-pickle \
    python3-shell \
    python3-math \
    python3-compression \
    python3-ctypes \
    python3-datetime \
    python3-json \
    python3-misc \
    python3-netclient \
    python3-numbers \
    python3-threading \
    python3-unittest-automake-output \
"

BBCLASSEXTEND = "native nativesdk"
