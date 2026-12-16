# numpy 2.x moved its C headers from numpy/core/include to numpy/_core/include.
# The meta-oe recipe hard-codes the numpy 1.x location, so cv2.hpp cannot find
# numpy/ndarrayobject.h. Same flags as upstream, new numpy include path.
PACKAGECONFIG[python3] = "-DPYTHON3_INCLUDE_PATH=${STAGING_INCDIR}/${PYTHON_DIR}${PYTHON_ABI} -DPYTHON3_NUMPY_INCLUDE_DIRS:PATH=${STAGING_LIBDIR}/${PYTHON_DIR}/site-packages/numpy/_core/include,,python3-numpy,"
