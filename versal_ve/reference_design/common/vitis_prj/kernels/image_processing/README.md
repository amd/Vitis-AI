# Image Processing HLS kernel Build

The pre-built HLS kernel(image_processing.xo) is provided to integrate into design.

If required, user can also build the kernel from sources, by following steps.

Source the required tools:
```
source <path-to-installed-Vitis-2026.1>/settings64.sh
```
Make sure the Vitis platform is ready to integrate the kernel.
### If platform is not available, build the Vitis platformi

cd ../../vek280_platform
make all

### Usage
```
rm -rf image_processing.xo
make clean
make all 
```
The above steps will generate image_processing.xo from the sources.

