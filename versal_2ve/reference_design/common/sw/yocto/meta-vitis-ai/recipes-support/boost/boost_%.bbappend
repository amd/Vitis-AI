# Boost.Python's numpy bindings read PyArray_Descr->elsize, which is not
# accessible with NumPy 2.x headers (python3-numpy is 2.5.5 in this layer).
FILESEXTRAPATHS:prepend := "${THISDIR}/files:"
SRC_URI += "file://0001-python-numpy-use-PyDataType_ELSIZE-for-numpy-2.patch"
