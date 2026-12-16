#!/bin/bash

#
# Copyright (C) 2026, Advanced Micro Devices, Inc. All rights reserved.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# Description:
#   Common bash script to build rootfs, kernel Image and sysroot from the
#   released edf yocto sources with the Vitis AI (VAIML) custom configuration.
#   One copy serves vek385 rev-a and vek385 rev-b: each platform's
#   sw/yocto directory symlinks to this file and keeps its own board layer
#   (meta-vek385) and recipes-vaiml-models; the platform is detected
#   from the directory it is run in.
#   Source it from the platform's sw/yocto directory (it is also sourced by
#   the platform's create_pfm_sw.sh).
#

# Function to display usage
usage() {
  echo "Usage: $0 [-i] [-s] [-c] [-h]"
  echo "  -i    Build Image (rootfs and kernel)"
  echo "  -s    Build SDK"
  echo "  -c    Clean (remove build/, sources/, .repo/, edf-init-build-env)"
  echo "  -h    Display this help message"
  echo ""
  echo "  If no options are provided, both Image and SDK will be built"
  exit 1
}

ABS_PATH=$(pwd)

# The common yocto sources live next to this script (versal_2ve/reference_design/common/sw/yocto);
# resolve symlinks so this works when sourced through a platform symlink.
COMMON_YOCTO_DIR="$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")"

# The platform is taken from the directory this script is run in:
#  vek385/rev-a/sw/yocto or vek385/rev-b/sw/yocto
# Each of those holds a symlink to this script plus the platform's own board
# layer meta-vek385 and recipes-vaiml-models.
STAGE_UFS_ARTIFACTS=0; SUPPORTS_BUILD_CFG=0
DDR_LAYOUT_DEFAULT=x1x4   # DDR_LAYOUT values are platform specific; build.cfg overrides this
PLATFORM_DIR="$(basename "$(dirname "$(dirname "$ABS_PATH")")")"
if [ "$PLATFORM_DIR" != "rev-a" ] && [ "$PLATFORM_DIR" != "rev-b" ]; then
  echo "ERROR: run create_yocto.sh from vek385/rev-a/sw/yocto" \
       "or vek385/rev-b/sw/yocto (current: $ABS_PATH)."
  return 1 2>/dev/null || exit 1
fi

BOARD_LAYER=meta-vek385; BOARD_SETUP_PKG=vek385-board-setup
if [ "$PLATFORM_DIR" = "rev-b" ]; then
  PLATFORM=vek385-rev-b
  BOOT_MACHINE=versal-2ve-2vm-vek385-revb-multidomain
  SUPPORTS_BUILD_CFG=1   # rev-b build.cfg: MIPI, DDR_LAYOUT
else
  PLATFORM=vek385-rev-a
  BOOT_MACHINE=versal-2ve-2vm-vek385-multidomain
  # rev-a runs the same compiled models as rev-b; it keeps no copy of its own.
  VAIML_MODELS_DIR="$ABS_PATH/../../../rev-b/sw/yocto/recipes-vaiml-models"
fi

# Platforms that carry a build.cfg load their switches from it. build.cfg is
# authoritative: it is sourced last so its values win over any inherited/exported
# env values. Env is used only as a fallback when build.cfg is missing (or omits
# a key); defaults apply otherwise.
if [ "$SUPPORTS_BUILD_CFG" -eq 1 ]; then
  BUILD_CFG="$ABS_PATH/../../build.cfg"
  MIPI=${MIPI:-0}
  DDR_LAYOUT=${DDR_LAYOUT:-$DDR_LAYOUT_DEFAULT}
  if [ -f "$BUILD_CFG" ]; then
    source "$BUILD_CFG"
  fi
else
  MIPI=0
fi

VITIS_AI_LAYER="meta-vitis-ai"
build_image=0
build_sdk=0
clean_build=0

OPTIND=1

while getopts "isch" opt; do
  case ${opt} in
    i )
      build_image=1
      ;;
    s )
      build_sdk=1
      ;;
    c )
      clean_build=1
      ;;
    h )
      usage
      ;;
    \? )
      usage
      ;;
  esac
done

# If clean option is specified, clean and exit
if [ $clean_build -eq 1 ]; then
  echo "Cleaning build artifacts..."
  rm -rf build/ sources/ .repo/ edf-init-build-env
  echo "Clean completed."
  return 0 2>/dev/null || exit 0
fi

# If no build options specified, build both
if [ $build_image -eq 0 ] && [ $build_sdk -eq 0 ]; then
  build_image=1
  build_sdk=1
fi

set --
if [ ! -d "sources" ]; then
  source "$COMMON_YOCTO_DIR/repopull_default-edf.sh"
  if [ $? -ne 0 ]; then
    echo repopull_default-edf.sh failed;
    return 1
  fi
fi

if [ -d "sources" ]; then
  if [ -d "build" ]; then
    rm -rf $ABS_PATH/build/conf/local.conf
  fi
fi

# Initialize Yocto
source edf-init-build-env

LOCAL_CONF_PATH="$ABS_PATH/build/conf/local.conf"

# Detect the filesystem backing the build dir. When create_pfm_sw.sh sources this
# script it exports src_fs_type; when create_yocto.sh runs standalone we must
# compute it here, otherwise the NFS TMPDIR guard below never fires.
: "${src_fs_type:=$(stat -f --format=%T "$ABS_PATH")}"

if [[ "$src_fs_type" == "nfs" || ! -z "${YOCTO_TMP_DIR}" ]]; then
  # Patch local.conf to change the TMPDIR right after Yocto initialization.
  sed -i "s|^#TMPDIR = \"\${TOPDIR}/tmp\"|TMPDIR = \"${YOCTO_TMP_DIR}\"|" \
  ${LOCAL_CONF_PATH}
fi

# Preserve the MIPI/DDR_LAYOUT platform selection after local.conf regeneration
# above (device-tree.bbappend reads these). They travel with build.cfg.
if [ "$SUPPORTS_BUILD_CFG" -eq 1 ]; then
  echo "MIPI = \"$MIPI\"" >> "$LOCAL_CONF_PATH"
  echo "DDR_LAYOUT = \"$DDR_LAYOUT\"" >> "$LOCAL_CONF_PATH"
fi

# Add vitis-ai layer (create/add are one-time; the content is synced below).
#
# Creation and registration are guarded SEPARATELY because they have different
# lifetimes. The directory lives under sources/, which survives a build wipe;
# the registration lives in build/conf/bblayers.conf, which does not. Guarding
# add-layer on the directory means that wiping sw/yocto/build while keeping the
# fetched layers leaves the directory present and bblayers.conf empty, and the
# build then fails in gen-machineconf on an unexpanded ${LAYER_PATH_meta-vek385}.
# Guard registration on bblayers.conf itself, which is what it actually writes.
if [ ! -d $ABS_PATH/sources/$VITIS_AI_LAYER ]; then
  bitbake-layers create-layer $ABS_PATH/sources/$VITIS_AI_LAYER
  rm -rf $ABS_PATH/sources/$VITIS_AI_LAYER/recipes-example
  rm -rf $ABS_PATH/sources/$VITIS_AI_LAYER/COPYING.MIT
fi
if ! grep -qE "sources/$VITIS_AI_LAYER([[:space:]]|$)" \
     "$ABS_PATH/build/conf/bblayers.conf" 2>/dev/null; then
  bitbake-layers add-layer $ABS_PATH/sources/$VITIS_AI_LAYER
fi

# Add the board-specific layer (meta-vek385) kept in the platform's
# sw/yocto directory. Same split as above.
if [ -n "$BOARD_LAYER" ] && [ ! -d $ABS_PATH/sources/$BOARD_LAYER ]; then
  bitbake-layers create-layer $ABS_PATH/sources/$BOARD_LAYER
  rm -rf $ABS_PATH/sources/$BOARD_LAYER/recipes-example
  rm -rf $ABS_PATH/sources/$BOARD_LAYER/COPYING.MIT
fi
if [ -n "$BOARD_LAYER" ] &&
   ! grep -qE "sources/$BOARD_LAYER([[:space:]]|$)" \
     "$ABS_PATH/build/conf/bblayers.conf" 2>/dev/null; then
  bitbake-layers add-layer $ABS_PATH/sources/$BOARD_LAYER
fi

# --- Sync both layers from their templates on EVERY run ----------------------
# create-layer / add-layer above are one-time operations (running them twice
# duplicates the bblayers.conf entry), but the copy that carries recipe edits
# into the layer must NOT share that guard: bitbake reads sources/, never the
# template, so a layer left unsynced builds stale content with no warning.

# meta-vitis-ai: the common recipes (kernel, XRT, ...) shared by all platforms,
# plus the recipes-vaiml-models from the platform sw/yocto directory (the models
# are compiled for that platform; rev-a reuses rev-b's, see VAIML_MODELS_DIR). The recipe folders are
# rebuilt from scratch so a recipe removed from the templates does not leave stale folders behind.
VAIML_MODELS_DIR="${VAIML_MODELS_DIR:-$ABS_PATH/recipes-vaiml-models}"
if [ ! -d "$VAIML_MODELS_DIR" ]; then
  echo "ERROR: $VAIML_MODELS_DIR not found (platform vaiml models)."
  return 1
fi
rm -rf $ABS_PATH/sources/$VITIS_AI_LAYER/recipes-*
cp -rf $COMMON_YOCTO_DIR/meta-vitis-ai/* $ABS_PATH/sources/$VITIS_AI_LAYER/
cp -rf $VAIML_MODELS_DIR $ABS_PATH/sources/$VITIS_AI_LAYER/

if [ -n "$BOARD_LAYER" ]; then
  cp -rf $ABS_PATH/$BOARD_LAYER/* $ABS_PATH/sources/$BOARD_LAYER/
fi

echo "IMAGE_INSTALL:append = \" packagegroup-vaiml ${BOARD_SETUP_PKG}\"" >> "$LOCAL_CONF_PATH"
# Platform-specific local.conf additions
if [ "$PLATFORM" = "vek385-rev-b" ]; then
  echo 'VEK385_AIE_VARIANT ?= "TessAI"' >> "$LOCAL_CONF_PATH"
  if [ "$MIPI" -eq 1 ]; then
    cat << 'EOF' >> "$LOCAL_CONF_PATH"
IMAGE_INSTALL:append = " kernel-module-hdmi21 v4l-utils packagegroup-xilinx-gstreamer libdrm libdrm-tests media-ctl dfx-mgr"
IMAGE_INSTALL:append = " isp-firmware"
IMAGE_INSTALL:append = " isp-media-server"
EOF
  fi
fi

cat << 'EOF' >> "$LOCAL_CONF_PATH"
PACKAGECONFIG:append:pn-gdb = " tui"
TOOLCHAIN_HOST_TASK:append = " nativesdk-python3-pip nativesdk-python3-numpy nativesdk-python3-setuptools nativesdk-python3-build nativesdk-python3-wheel nativesdk-python3-protobuf nativesdk-python3-pybind11 nativesdk-protobuf "
EOF

echo 'TOOLCHAIN_TARGET_TASK:append = " ryzenai-wheels-dev opencv-dev jansson-dev vart-ml-dev vvas-utils-dev vvas-gst-plugins-dev vart-x-dev"' >> "$LOCAL_CONF_PATH"
if [ $build_image -eq 1 ]; then
  echo "Building rootfs and kernel Image..."
  # Generate rootfs and kernel Image
  if MACHINE=amd-cortexa78-mali-common bitbake edf-linux-disk-image; then
    echo "Rootfs and Image Build successfully"
  else
    echo "Rootfs and Image Build failed"
    return 1
  fi

  #copy Rootfs and Kernel image to output build directory
  if [ -z $YOCTO_TMP_DIR ]; then
  YOCTO_deploy="$ABS_PATH/build/tmp/deploy"
  else
  YOCTO_deploy="$YOCTO_TMP_DIR/deploy"
  fi

  BOOTBIN_IMAGE_PATH="$YOCTO_deploy/images/${BOOT_MACHINE}"
  BUILD_OUTPUT_DIR="$ABS_PATH/../../artifacts/amd/boot_images"
  if [ ! -d "$BUILD_OUTPUT_DIR" ]; then
    echo "Build directory does not exist. Creating: $BUILD_OUTPUT_DIR"
    mkdir -p "$BUILD_OUTPUT_DIR" || {
      echo " Failed to create build directory."
      exit 1
    }
  fi

  if [ -d "$BOOTBIN_IMAGE_PATH" ]; then
    # Copy BOOT Image
    IMAGE_FILE=$(find "$BOOTBIN_IMAGE_PATH" -name "BOOT-${BOOT_MACHINE}.bin")
    if [ -f "$IMAGE_FILE" ]; then
      cp -Lf "$IMAGE_FILE" "$BUILD_OUTPUT_DIR/BOOT.bin"
    else
      echo "No BOOT-${BOOT_MACHINE}.bin image found."
    fi
    # Copy OSPI BOOT Image
    OSPI_FILE=$(find "$BOOTBIN_IMAGE_PATH" -name "edf-ospi-${BOOT_MACHINE}.bin")
    if [ -f "$OSPI_FILE" ]; then
      cp -Lf "$OSPI_FILE" "$BUILD_OUTPUT_DIR/edf-ospi-${BOOT_MACHINE}.bin"
    else
      echo "No edf-ospi-${BOOT_MACHINE}.bin image found."
    fi

  else
    echo "BOOTBIN directory not found: $BOOTBIN_IMAGE_PATH"
  fi

  IMAGE_PATH="$YOCTO_deploy/images/amd-cortexa78-mali-common"
  if [ -d "$IMAGE_PATH" ]; then
    # Copy rootfs image
    ROOTFS_FILE=$(find "$IMAGE_PATH" -name "*.rootfs.tar.gz")
    if [ -f "$ROOTFS_FILE" ]; then
      cp -Lf "$ROOTFS_FILE" "$BUILD_OUTPUT_DIR/rootfs.tar.gz"
    else
      echo "No rootfs.tar.gz image found."
    fi

    # Copy rootfs.wic.xz image
    ROOTFS_FILE=$(find "$IMAGE_PATH" -name "edf-linux-disk-*.rootfs.wic.xz")
    if [ -f "$ROOTFS_FILE" ]; then
      cp -Lf "$ROOTFS_FILE" "$BUILD_OUTPUT_DIR/rootfs.wic.xz"
    else
      echo "No edf-linux-disk-*.rootfs.wic.xz image found."
    fi

    # Copy rootfs.wic.ufs image
    ROOTUFS_FILE=$(find "$IMAGE_PATH" -name "edf-linux-disk-*.rootfs.wic.ufs")
    if [ -f "$ROOTUFS_FILE" ]; then
      cp -Lf "$ROOTUFS_FILE" "$BUILD_OUTPUT_DIR/rootfs.wic.ufs"
    else
      echo "No edf-linux-disk-*.rootfs.wic.ufs image found."
    fi

    if [ "$STAGE_UFS_ARTIFACTS" -eq 1 ]; then
      # Copy rootfs.wic.ufs.xz image (bitbake CONVERSION_CMD:xz / xz-native)
      ROOTFS_FILE=$(find "$IMAGE_PATH" -name "edf-linux-disk-*.rootfs.wic.ufs.xz")
      if [ -f "$ROOTFS_FILE" ]; then
        cp -Lf "$ROOTFS_FILE" "$BUILD_OUTPUT_DIR/rootfs.wic.ufs.xz"
      else
        echo "No edf-linux-disk-*.rootfs.wic.ufs.xz image found."
      fi

      # Copy rootfs.wic.ufs.bmap. Yocto generates this via the wic.ufs.bmap
      # fstype (bmaptool create runs inside bitbake), so bmaptool validation can
      # be used when flashing the UFS image.
      ROOTFS_FILE=$(find "$IMAGE_PATH" -name "edf-linux-disk-*.rootfs.wic.ufs.bmap")
      if [ -f "$ROOTFS_FILE" ]; then
        cp -Lf "$ROOTFS_FILE" "$BUILD_OUTPUT_DIR/rootfs.wic.ufs.bmap"
      else
        echo "No edf-linux-disk-*.rootfs.wic.ufs.bmap image found."
      fi
    fi

    # Copy rootfs.wic.bmap image
    ROOTFS_FILE=$(find "$IMAGE_PATH" -name "edf-linux-disk-image*rootfs.wic.bmap")
    if [ -f "$ROOTFS_FILE" ]; then
      cp -Lf "$ROOTFS_FILE" "$BUILD_OUTPUT_DIR/rootfs.wic.bmap"
    else
      echo "No edf-linux-disk-image*rootfs.wic.bmap image found."
    fi

    # Copy kernel Image
    IMAGE_FILE=$(find "$IMAGE_PATH" -name "Image")
    if [ -f "$IMAGE_FILE" ]; then
      cp -Lf "$IMAGE_FILE" "$BUILD_OUTPUT_DIR/Image"
    else
      echo "No kernel Image found."
    fi
  else
    echo "Rootfs, Image and BOOT directory not found: $IMAGE_PATH"
  fi
fi

if [ $build_sdk -eq 1 ]; then
  echo "Building SDK..."
  #build sdk
  if MACHINE=amd-cortexa78-mali-common bitbake meta-edf-app-sdk; then
    echo "Yocto SDK Build successfully"
  else
    echo "Yocto SDK Build failed"
    return 1
  fi

  # In case only SDK is being built set YOCTO_deploy variable
  if [ -z "$YOCTO_deploy" ]; then
    if [ -z $YOCTO_TMP_DIR ]; then
      YOCTO_deploy="$ABS_PATH/build/tmp/deploy"
    else
      YOCTO_deploy="$YOCTO_TMP_DIR/deploy"
    fi
  fi

  # Set BUILD_OUTPUT_DIR if not already set
  if [ -z "$BUILD_OUTPUT_DIR" ]; then
    BUILD_OUTPUT_DIR="$ABS_PATH/../../artifacts/amd/boot_images"
    if [ ! -d "$BUILD_OUTPUT_DIR" ]; then
      echo "Build directory does not exist. Creating: $BUILD_OUTPUT_DIR"
      mkdir -p "$BUILD_OUTPUT_DIR" || {
        echo " Failed to create build directory."
        exit 1
      }
    fi
  fi

  SDK_PATH="$YOCTO_deploy/sdk"
  if [ -d "$SDK_PATH" ]; then
    # Copy sdk
    SDK_FILE=$(find "$SDK_PATH" -name "*.sh" | head -n 1)
    if [ -f "$SDK_FILE" ]; then
      cp -f "$SDK_FILE" "$BUILD_OUTPUT_DIR/sdk.sh"
    fi
  else
    echo "sdk file not generated"
  fi
fi

cd $ABS_PATH
