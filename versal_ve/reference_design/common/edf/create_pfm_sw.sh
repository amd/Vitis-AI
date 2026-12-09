#!/usr/bin/env bash
# ===========================================================
# Copyright 2026 Advanced Micro Devices Inc.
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
# ===========================================================
###############################################################################
# create_pfm_sw.sh  (EDF flow — SW/EDF stage, shared by every board)
#
# Builds the EDF SOFTWARE stage against the committed meta-<board> BSP layer and the shared
# ../common/edf/yocto/meta-vitis-ai AI layer.
# Sourced by create_image.sh after the hw and link stages (HW_XSA, LINK_XSA, NPU settings).
#
# Stage order:
#   1  repo init + sync (yocto-manifests rel-v2026.1 default-edf.xml)
#   2  source edf-init-build-env -> build/ + host-tools check
#   3  write build/conf/local.conf (MACHINE, sstate, DL_DIR, WKS, IMAGE_INSTALL)
#      (ZynqMP: MACHINE is pinned later, in 7b — see _sw_write_localconf)
#   4  fold sw/yocto/meta-<board> + shared meta-vitis-ai into sources/
#      (+ overlay this board's 99-npuip.rules onto the shared layer)
#   5  NPU dtsi (variant selection when board.env defines select_npu_dtsi) -> active
#      ${NPU_DTSI} in layer files/
#   6  sdtgen (with -zocl enable) on HW_XSA -> SDT  [must precede any bitbake]
#   7  gen-machine-conf parse-sdt -> ${BOARD_MACHINE}.conf  [must precede any bitbake]
#   7b ZynqMP only: pin MACHINE + keep the PL bitstream out of the EDF bootbin
#   8  MACHINE=${BOARD_MACHINE} bitbake device-tree  (fast gate + ZOCL_DTB)
#   9  MACHINE=${BOARD_MACHINE} bitbake xilinx-bootbin  (dtsi stamp guard)
#   9b segmented only: zocl.dtsi zip (boot.bin-extracted + sw/package_zocl/) -> ZOCL_DTSI
#  10  MACHINE=${SOC_MACHINE} bitbake edf-linux-disk-image
#  10b bitbake's own mcopy/bmaptool on PATH
#  11  MACHINE=${SOC_MACHINE} bitbake meta-edf-app-sdk  (optional SDK tarball)
#
# Uses HW_XSA for sdtgen — PS .conf is byte-identical to LINK_XSA's. Segmented designs
# (SEGMENTED_FLOW=1) use LINK_XSA instead, like thin_yocto does with its _fixed.xsa.
# The rootfs bakes the post-link fpga_info (vitis_prj/package_ip/), so v++ link runs first.
#
# ZynqMP note: BOOT.BIN needs an FSBL and a PMU firmware in addition to ATF and u-boot.
# gen-machine-conf emits the <machine>-cortexa53-fsbl and <machine>-microblaze-pmu
# multiconfigs, and xilinx-bootbin pulls both in through FSBL_MCDEPENDS / PMU_MCDEPENDS,
# so all four land in boot.bin-extracted/.
#
# Sourced by create_image.sh; also runnable standalone after sourcing npu_ip/settings.sh.
#
# Required env (from npu_ip/settings.sh + hw stage):
#   NB_DDRS, NPU_IP2, ENABLE_NPU_TAIL, NPU_TAIL  (dtsi variant selection, if the board has any)
#   HW_XSA                                        (base HW xsa from make xsa)
#   LINK_XSA                                      (v++ link output; sdtgen input when segmented)
# Optional overrides:
#   EDF_WORK_DIR   workspace (default: <board>/edf_build)
#   VITIS_SETTINGS Vitis settings64.sh path
###############################################################################

BOARD_ROOT="${BOARD_ROOT:-$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)}"  # run only in script directory
BOARD="$(basename "${BOARD_ROOT}")"
BOARD_PLATFORM="${BOARD_PLATFORM:-${BOARD_ROOT}}"
PFMSW_DIR="${BOARD_PLATFORM}/sw"                                        # .../sw
VITIS_SETTINGS="${VITIS_SETTINGS:-}"

# EDF constants
MANIFEST_REPO="https://github.com/Xilinx/yocto-manifests"
MANIFEST_BRANCH="rel-v2026.1"
MANIFEST_FILE="default-edf.xml"
# Board-specific values: BOARD_MACHINE, SOC_MACHINE, NPU_DTSI and the optional select_npu_dtsi(),
# SDT_BOARD_DTS, SDT_USER_DTS, SDT_USER_DTS_ALIAS, ZYNQMP, DEFER_MACHINE, SEGMENTED_FLOW (see board.env).
[ -f "${BOARD_ROOT}/board.env" ] || { echo "missing ${BOARD_ROOT}/board.env" >&2; return 1; }
# shellcheck source=/dev/null
source "${BOARD_ROOT}/board.env"
: "${BOARD_MACHINE:?board.env must set BOARD_MACHINE}"
: "${SOC_MACHINE:?board.env must set SOC_MACHINE}"
: "${NPU_DTSI:?board.env must set NPU_DTSI}"

# Workspace + committed layers
EDF_WORK_DIR="${EDF_WORK_DIR:-${BOARD_ROOT}/edf_build}"
BUILD_DIR="${EDF_WORK_DIR}/build"
EDF_TMPDIR="${BUILD_DIR}/tmp"          # bitbake TMPDIR (local disk: build/ is relocated on NFS)
SOURCES_DIR="${EDF_WORK_DIR}/sources"

# True when $1 is on an NFS filesystem. Creates the dir first: `stat -f` on a missing path
# returns empty (not "nfs"), so on a fresh clone the test must mkdir before probing.
_edf_is_nfs() {
    mkdir -p "$1" 2>/dev/null || true
    [ "$(stat -f -c %T "$1" 2>/dev/null)" = "nfs" ]
}
SW_DIR="${PFMSW_DIR}"                                             # dtsi source + committed layers root (= sw/)
COMMITTED_LAYER="${SW_DIR}/yocto/meta-${BOARD}"
META_BOARD="${SOURCES_DIR}/meta-${BOARD}"
# meta-vitis-ai is board-independent and shared; the board only supplies
# 99-npuip.rules, overlaid in _sw_fold_layer below.
COMMITTED_VITIS_AI="${BOARD_ROOT}/../common/edf/yocto/meta-vitis-ai"
BOARD_UDEV_RULES="${SW_DIR}/mipso-udev/files/99-npuip.rules"
META_VITIS_AI="${SOURCES_DIR}/meta-vitis-ai"


# Segmented design: sdtgen runs on the v++ link output, the domain is described by
# sw/package_zocl/domain.yaml, and the package step needs a zocl.dtsi zip.
LINK_XSA="${LINK_XSA:-${BOARD_ROOT}/vitis_prj/link/example_design_link.xsa}"
PACKAGE_ZOCL_DIR="${SW_DIR}/package_zocl"
DOMAIN_YAML="${PACKAGE_ZOCL_DIR}/domain.yaml"
ZOCL_DTSI="${EDF_WORK_DIR}/zocl.dtsi"   # exported for the vitis_prj/Makefile package step

# SoC CPU name used by the device-tree deploy: amd-cortexa72-common -> cortexa72
DT_CPU="${SOC_MACHINE#amd-}"; DT_CPU="${DT_CPU%-common}"

# HW_XSA — recompute default for standalone sourcing; hw stage export takes precedence
HW_XSA="${HW_XSA:-${BOARD_PLATFORM}/hw/example_design_pfm.xsa}"

# Custom-recipe fingerprint files, as left by v++ link (IP hooks may patch them)
FPGA_INFO_GLOB="${BOARD_ROOT}/vitis_prj/package_ip/fpga_info_"*.txt

# Shared caches (read-only ACCELERATOR mirrors -> SSTATE_MIRRORS / SOURCE_MIRROR_URL).
# SHARED_* is the preferred (pinned) mirror. ROLLING_* is the rolling "verified latest"
# mirror used as an automatic fallback when the pinned snapshot has rotated
# away (see _sw_write_localconf). Override SHARED_SSTATE/SHARED_DOWNLOADS in the
# environment to force a specific mirror.
SHARED_SSTATE="${SHARED_SSTATE:-/proj/yocto/edf/2026.1/stable/Yocto_edf_2026.1_06092318/sstate-cache}"
SHARED_DOWNLOADS="${SHARED_DOWNLOADS:-/proj/yocto/edf/2026.1/stable/Yocto_edf_2026.1_06092318/downloads}"
ROLLING_SSTATE="/proj/yocto/edf/2026.1/stable/Yocto_edf_2026.1_verified_latest/sstate-cache"
ROLLING_DOWNLOADS="/proj/yocto/edf/2026.1/stable/Yocto_edf_2026.1_verified_latest/downloads"
LOCAL_SSTATE="${EDF_WORK_DIR}/sstate-cache"
LOCAL_DOWNLOADS="${EDF_WORK_DIR}/downloads"

# SDT directory (gen-machine-conf input)
SDT_DIR="${EDF_WORK_DIR}/${BOARD}_sdt"

_sw_info() { printf '\033[0;34m[sw ]\033[0m %s\n' "$*"; }
_sw_ok()   { printf '\033[0;32m[sw ]\033[0m %s\n' "$*"; }
_sw_warn() { printf '\033[1;33m[sw ]\033[0m %s\n' "$*"; }
_sw_err()  { printf '\033[0;31m[sw ]\033[0m %s\n' "$*" >&2; }

###############################################################################
# 1. repo init + sync
###############################################################################
_sw_repo_sync() {
    _sw_info "EDF workspace: ${EDF_WORK_DIR}"

    # --- NFS: relocate the bitbake build dir to local disk ---
    # bitbake's pseudo TMPDIR and gen-machine-conf's .hw-description unpack cannot run on
    # NFS (pseudo needs local ownership DB/hardlinks/xattrs; the .hw-description recursive
    # copy hits NFS rename-over-dir ENOTEMPTY races). Symlink build/ -> a per-build mktemp
    # dir on local /scratch so everything under build/ (tmp, conf, .hw-description) is local.
    # The symlink is the only record of the target — clean_image.sh/image_assemble.sh
    # readlink it (no marker file). [ ! -L ] guards reruns so incremental rebuilds reuse the
    # same local build/. On a local-disk workspace this is skipped and behaviour is unchanged.
    #
    # A DANGLING symlink is re-pointed at a fresh scratch dir rather than failing every later
    # stage on a dead path. Under LSF this is the normal case, not an error: /scratch is local
    # to the exec host, so a symlink written by a job on host A does not resolve when the next
    # job lands on host B (or when inspecting from the submit host). Starting fresh is the only
    # correct response — host A's tmp/ is unreachable. The expensive state (SSTATE_DIR, DL_DIR)
    # lives on NFS under edf_build/ and is shared across hosts, so the rebuild restores from
    # sstate rather than from source.
    if _edf_is_nfs "${EDF_WORK_DIR}" && { [ ! -L "${BUILD_DIR}" ] || [ ! -d "${BUILD_DIR}" ]; }; then
        [ -L "${BUILD_DIR}" ] && [ ! -d "${BUILD_DIR}" ] && \
            _sw_warn "build/ -> $(readlink "${BUILD_DIR}") not reachable on $(hostname -s) (other exec host, or reaped) — starting a fresh build dir; sstate/downloads are reused"
        mkdir -p "${EDF_LOCAL_TMPROOT:-/scratch/$USER}" || {
            _sw_err "cannot create local scratch root: ${EDF_LOCAL_TMPROOT:-/scratch/$USER}"; return 1; }
        local _edf_scr
        _edf_scr="$(mktemp -d -p "${EDF_LOCAL_TMPROOT:-/scratch/$USER}" edf_build.XXXXXXXX)" || {
            _sw_err "mktemp on local scratch failed"; return 1; }
        rm -rf "${BUILD_DIR}"
        ln -s "${_edf_scr}" "${BUILD_DIR}"
        _sw_warn "workspace on NFS — bitbake build/ relocated to local disk: ${_edf_scr}"
    fi

    mkdir -p "${EDF_WORK_DIR}" "${LOCAL_SSTATE}" "${LOCAL_DOWNLOADS}" || return 1

    export PATH="$HOME/bin:$PATH"
    if ! command -v repo >/dev/null 2>&1; then
        _sw_info "repo tool not found — installing to ~/bin/repo"
        mkdir -p ~/bin
        curl -fsSL https://storage.googleapis.com/git-repo-downloads/repo -o ~/bin/repo || {
            _sw_err "repo download failed"; return 1; }
        chmod a+x ~/bin/repo
    fi
    _sw_ok "repo: $(repo --version 2>&1 | head -1)"

    ( cd "${EDF_WORK_DIR}" || exit 1
      if [ ! -d .repo ]; then
          _sw_info "repo init  (-b ${MANIFEST_BRANCH} -m ${MANIFEST_FILE})"
          repo init -u "${MANIFEST_REPO}" -b "${MANIFEST_BRANCH}" \
                    -m "${MANIFEST_FILE}" --no-clone-bundle || exit 1
      else
          _sw_info ".repo exists — skipping init"
      fi
      if [ -d "${EDF_WORK_DIR}/sources/poky" ]; then
          _sw_info "sources present — skipping repo sync"
      else
          _sw_info "repo sync"
          repo sync --no-clone-bundle -j8 || exit 1
      fi
    ) || { _sw_err "repo init/sync failed"; return 1; }

    [ -d "${SOURCES_DIR}/poky" ] || { _sw_err "sources/poky missing after sync"; return 1; }
    [ -f "${EDF_WORK_DIR}/edf-init-build-env" ] || [ -f "${EDF_WORK_DIR}/setupsdk" ] || {
        _sw_err "edf-init-build-env not placed by manifest"; return 1; }
    _sw_ok "EDF sources synced."
}

###############################################################################
# 2. source EDF env -> build/
###############################################################################
_sw_source_edf_env() {
    local env_script=""
    [ -f "${EDF_WORK_DIR}/edf-init-build-env" ] && env_script="${EDF_WORK_DIR}/edf-init-build-env"
    [ -f "${EDF_WORK_DIR}/setupsdk" ]           && env_script="${EDF_WORK_DIR}/setupsdk"
    [ -n "${env_script}" ] || { _sw_err "no EDF env script in ${EDF_WORK_DIR}"; return 1; }

    # Only bitbake's own host requirements are checked here. mcopy/bmaptool are needed by the
    # assemble stage, which runs after _sw_native_tools_path() puts bitbake's own mcopy/bmaptool
    # on PATH — that function (and image_assemble.sh) check them once the fallback is in place.
    local _t _missing=""
    for _t in chrpath diffstat lz4c; do
        command -v "${_t}" >/dev/null 2>&1 || _missing="${_missing} ${_t}"
    done
    [ -z "${_missing}" ] || {
        _sw_err "missing host build tools:${_missing} — run ${BOARD_PLATFORM}/setup_yocto_host.sh first"
        return 1
    }
    _sw_ok "host tools present"

    [ -n "${TEMPLATECONF:-}" ] && { _sw_warn "unsetting stale TEMPLATECONF"; unset TEMPLATECONF; }

    _sw_info "source ${env_script} ${BUILD_DIR}"
    # EDF env scripts (and AMD PS1/PROMPT_COMMAND hooks) reference SSH_CLIENT / SSH2_CLIENT,
    # which are unset in non-SSH sessions.
    export SSH_CLIENT="${SSH_CLIENT:-}"
    export SSH2_CLIENT="${SSH2_CLIENT:-}"
    set +u
    source "${env_script}" "${BUILD_DIR}" || {
        set -u 2>/dev/null || true; _sw_err "EDF env source failed"; return 1; }
    set -u 2>/dev/null || true
    [ -d "${BUILD_DIR}/conf" ] || { _sw_err "build/conf not created"; return 1; }
    _sw_ok "EDF build env active: ${BUILD_DIR}"
}

###############################################################################
# 3. local.conf  (MACHINE, caches, WKS override, IMAGE_INSTALL)
#
#    ZynqMP (ZYNQMP=1) or any board with DEFER_MACHINE=1 (board.env; no upstream machine of that
#    name, e.g. TE0950 — VEK280's versal-vek280-sdt-seg exists upstream): MACHINE is
#    deliberately NOT set here. meta-amd-adaptive-socs ships
#    a zynqmp-zcu104-sdt-full machine, but that one fetches the SDT of the *stock* board
#    design from an upstream SDT_URI tarball — it knows nothing about the NPU in PL. Our
#    machine is produced from our own XSA by gen-machine-conf in step 7 under a distinct
#    name. Setting MACHINE before that point makes OE's sanity checker abort every bitbake
#    call ("MACHINE=zynqmp-zcu104-sdt-seg is invalid"), including the one gen-machine-conf
#    itself starts, which then also fails to locate kconfig-frontends-native/mconf. The EDF
#    template leaves MACHINE ??= "qemuarm64", which is valid, so steps 4-7 run fine;
#    _sw_pin_machine() appends the real MACHINE once its conf exists.
###############################################################################
_sw_write_localconf() {
    local lc="${BUILD_DIR}/conf/local.conf"
    if ! grep -q "${BOARD^^} EDF self-contained" "${lc}" 2>/dev/null; then
        _sw_info "writing local.conf"
        # ZynqMP has no AI Engine array, hence no ai-engine-driver.
        local _machine_line="MACHINE ?= \"${BOARD_MACHINE}\"" _ai_drv=" ai-engine-driver"
        if [ -n "${DEFER_MACHINE:-${ZYNQMP:-}}" ]; then
            _machine_line="# MACHINE is pinned later (_sw_pin_machine), once gen-machine-conf has produced it."
        fi
        [ -z "${ZYNQMP:-}" ] || _ai_drv=""
        cat >> "${lc}" <<LOCALCONF

# === ${BOARD^^} EDF self-contained config ===
${_machine_line}

SSTATE_DIR = "${LOCAL_SSTATE}"
DL_DIR     = "${LOCAL_DOWNLOADS}"

BB_NUMBER_THREADS = "16"
PARALLEL_MAKE     = "-j16"

# Delete each recipe's WORKDIR after it builds — cuts peak disk/memory use.
INHERIT += "rm_work"

# 2-partition MBR wks — the BootROM cannot parse GPT.
WKS_FILES:forcevariable = "${BOARD}-sd.wks"

IMAGE_INSTALL:append = " onnxruntime${_ai_drv} jansson python3-pybind11 libdfx e2fsprogs-resize2fs e2fsprogs-tune2fs gdb gdbserver strace lsof curl rsync bash-completion u-boot-tools packagegroup-self-hosted valgrind git vartml-sw vart x-plus-ml uio-npu-conf mipso-udev"
# SDK sysroot: xrt, xrt-dev, onnxruntime, already present; add vartml-sw-dev, vart-dev, onnxruntime-dev, libyaml-dev, libevent-2.1-dev
TOOLCHAIN_TARGET_TASK:append:aarch64 = " vartml-sw-dev vart-dev onnxruntime-dev libyaml-dev libevent-2.1-dev"

LOCALCONF

        # When build/ is relocated to /scratch (NFS case), it is a symlink and bitbake resolves
        # TOPDIR to the physical /scratch path. The vart/vartml-sw/x-plus-ml recipes locate their
        # sibling sources via LOCAL_DIR ?= "${TOPDIR}/../../../../{src,examples}", which then points
        # outside the repo and fails "file could not be found". Pin LOCAL_DIR to absolute repo paths
        # (derived from BOARD_ROOT, a real NFS path) so the anchor is independent of TOPDIR. Only
        # needed when relocated — on a real build/ the baseline relative anchor already resolves.
        if [ -L "${BUILD_DIR}" ]; then
            local _src_dir _ex_dir
            _src_dir="$(cd "${BOARD_ROOT}/../../src" && pwd)"
            _ex_dir="$(cd "${BOARD_ROOT}/../../examples" && pwd)"
            cat >> "${lc}" <<LOCALDIRCONF

# build/ relocated to local disk (symlink) — pin recipe source anchors to absolute repo paths.
LOCAL_DIR:pn-vart = "${_src_dir}"
LOCAL_DIR:pn-vartml-sw = "${_src_dir}"
LOCAL_DIR:pn-x-plus-ml = "${_ex_dir}"
LOCALDIRCONF
            _sw_ok "pinned LOCAL_DIR (relocated build): src=${_src_dir} examples=${_ex_dir}"
        fi

        # Set up SSTATE_MIRRORS + SOURCE_MIRROR_URL for shared accelerator mirrors. If the pinned
        # mirror is missing, fall back to the rolling mirror. If both are missing, warn
        # and continue without a mirror download.
        local eff_sstate="" eff_downloads="" mirror_src=""
        if [ -d "${SHARED_SSTATE}" ] && [ -d "${SHARED_DOWNLOADS}" ]; then
            eff_sstate="${SHARED_SSTATE}"; eff_downloads="${SHARED_DOWNLOADS}"; mirror_src="pinned SHARED_*"
        elif [ -d "${ROLLING_SSTATE}" ] && [ -d "${ROLLING_DOWNLOADS}" ]; then
            eff_sstate="${ROLLING_SSTATE}"; eff_downloads="${ROLLING_DOWNLOADS}"; mirror_src="rolling fallback"
            _sw_warn "pinned mirror missing (${SHARED_SSTATE}) — using rolling fallback"
        fi
        if [ -n "${eff_sstate}" ]; then
            cat >> "${lc}" <<MIRRORCONF

SSTATE_MIRRORS += "file://.* file://${eff_sstate}/PATH"
SOURCE_MIRROR_URL = "file://${eff_downloads}"
INHERIT += "own-mirrors"
MIRRORCONF
            _sw_ok "accelerator mirrors enabled (${mirror_src}): sstate=${eff_sstate}"
        else
            _sw_warn "no shared mirror found (pinned + rolling both missing) — building WITHOUT"
            _sw_warn "  sstate/download accelerator. OK if upstream source URLs are reachable"
            _sw_warn "  (slower first build); FATAL on an air-gapped host. Point SHARED_SSTATE/"
            _sw_warn "  SHARED_DOWNLOADS at a current mirror under /proj/yocto/edf/2026.1/stable/."
        fi
        _sw_ok "local.conf written"
    else
        _sw_ok "local.conf already configured"
    fi
}

###############################################################################
# 4. fold committed layers (cp -rf + add-layer; no create-layer needed)
###############################################################################
_sw_fold_layer() {
    _sw_info "folding meta-${BOARD} -> ${META_BOARD}"
    mkdir -p "${META_BOARD}"
    cp -rf "${COMMITTED_LAYER}/." "${META_BOARD}/" || { _sw_err "copy meta-${BOARD} failed"; return 1; }
    if ! grep -q "meta-${BOARD}" "${BUILD_DIR}/conf/bblayers.conf" 2>/dev/null; then
        ( cd "${EDF_WORK_DIR}" && bitbake-layers add-layer "${META_BOARD}" ) || {
            _sw_err "add-layer meta-${BOARD} failed"; return 1; }
    fi
    _sw_ok "meta-${BOARD} folded"

    mkdir -p "${META_VITIS_AI}"
    cp -rf "${COMMITTED_VITIS_AI}/." "${META_VITIS_AI}/" || { _sw_err "copy meta-vitis-ai failed"; return 1; }
    # Board-specific UIO node names — the shared layer ships no rules file.
    [ -f "${BOARD_UDEV_RULES}" ] || { _sw_err "missing board udev rules: ${BOARD_UDEV_RULES}"; return 1; }
    cp -f "${BOARD_UDEV_RULES}" "${META_VITIS_AI}/recipes-vitis-ai/mipso-udev/files/" \
        || { _sw_err "99-npuip.rules overlay failed"; return 1; }
    if ! grep -q "meta-vitis-ai" "${BUILD_DIR}/conf/bblayers.conf" 2>/dev/null; then
        ( cd "${EDF_WORK_DIR}" && bitbake-layers add-layer "${META_VITIS_AI}" ) || {
            _sw_err "add-layer meta-vitis-ai failed"; return 1; }
    fi
    _sw_ok "meta-vitis-ai folded"

    # Copy fpga_info fingerprint files into vartml-sw recipe dir
    local fi
    for fi in ${FPGA_INFO_GLOB}; do
        [ -f "${fi}" ] || continue
        local dest="${META_VITIS_AI}/recipes-vitis-ai/vartml-sw/vartml-sw"
        mkdir -p "${dest}" || { _sw_err "mkdir failed: ${dest}"; return 1; }
        cp "${fi}" "${dest}/" || { _sw_err "fpga_info copy failed: ${fi}"; return 1; }
        _sw_ok "fpga_info: $(basename "${fi}") staged"
    done
}

###############################################################################
# 5. NPU dtsi
#    Boards with a variant matrix define select_npu_dtsi() in board.env, which maps
#    NB_DDRS / NPU_IP2 / ENABLE_NPU_TAIL to a variant; the source is then
#    ${SW_DIR}/npu_versal_<variant>.dtsi and only that variant is copied as the active
#    ${NPU_DTSI} — not all of them. Boards without it (single NPU) ship ${SW_DIR}/${NPU_DTSI}.
###############################################################################
_sw_select_dtsi() {
    local dest_dir="${META_BOARD}/recipes-bsp/device-tree/files"
    local act="${dest_dir}/${NPU_DTSI}"
    mkdir -p "${dest_dir}"
    if ! declare -F select_npu_dtsi >/dev/null; then
        [ -f "${SW_DIR}/${NPU_DTSI}" ] || { _sw_err "missing: ${SW_DIR}/${NPU_DTSI}"; return 1; }
        cp -f "${SW_DIR}/${NPU_DTSI}" "${act}" || { _sw_err "${NPU_DTSI} copy failed"; return 1; }
        _sw_ok "${NPU_DTSI} staged -> ${act}"
        export ACTIVE_DTSI="${act}"
        return 0
    fi
    : "${NB_DDRS:?NB_DDRS not set — source npu_ip/settings.sh first}"

    local SEL; SEL="$(select_npu_dtsi)"
    [ -f "${SW_DIR}/npu_versal_${SEL}.dtsi" ] || {
        _sw_err "no dtsi variant '${SEL}' (NB_DDRS=${NB_DDRS} NPU_IP2='${NPU_IP2:-}' ENABLE_NPU_TAIL='${ENABLE_NPU_TAIL:-}'): ${SW_DIR}/npu_versal_${SEL}.dtsi"
        return 1
    }
    cp -f "${SW_DIR}/npu_versal_${SEL}.dtsi" "${act}" || return 1
    _sw_ok "${NPU_DTSI} <- npu_versal_${SEL}.dtsi (NB_DDRS=${NB_DDRS})"
    export ACTIVE_DTSI="${act}"
}

###############################################################################
# 6. sdtgen on HW_XSA -> SDT  [prerequisite for gen-machine-conf]
###############################################################################
_sw_sdtgen() {
    local xsa="${HW_XSA}" xsa_var=HW_XSA
    if [ -n "${SEGMENTED_FLOW:-}" ]; then
        xsa="${LINK_XSA}"; xsa_var=LINK_XSA
        [ -f "${DOMAIN_YAML}" ] || { _sw_err "domain.yaml missing: ${DOMAIN_YAML}"; return 1; }
    fi
    : "${xsa:?${xsa_var} not set — run create_pfm_hw.sh first}"
    [ -f "${xsa}" ] || { _sw_err "${xsa_var} missing: ${xsa}"; return 1; }

    if [ -n "${VITIS_SETTINGS}" ]; then
        [ -f "${VITIS_SETTINGS}" ] || { _sw_err "Vitis settings not found: ${VITIS_SETTINGS}"; return 1; }
    elif ! command -v sdtgen >/dev/null 2>&1; then
        _sw_err "Vitis not on PATH — source <Vitis>/settings64.sh or set VITIS_SETTINGS"; return 1
    fi

    mkdir -p "${SDT_DIR}"
    _sw_info "sdtgen on ${xsa_var} -> ${SDT_DIR}"
    # Run in a clean subshell — EDF bitbake env rejects Vitis env vars.
    if [ -n "${SEGMENTED_FLOW:-}" ]; then
        # Aligned with thin_yocto linux/sdtgen/Makefile: sdtgen CLI, then lopper builds the
        # Linux A72 domain dts.
        bash -c "
            set -e
            [ -z '${VITIS_SETTINGS}' ] || source '${VITIS_SETTINGS}'
            sdtgen -xsa '${xsa}' \\
                   -dir '${SDT_DIR}' \\
                   -user_dts ${SDT_USER_DTS_ALIAS} '${SW_DIR}/${SDT_USER_DTS}' \\
                   -zocl enable
            export LOPPER_DTC_FLAGS='-b 0 -@'
            lopper -f --enhanced -i lop-a72-imux.dts \\
                '${SDT_DIR}/system-top.dts' '${SDT_DIR}/system.dtb' \\
                -- gen_domain_dts psv_cortexa72_0 linux_dt
        " || { _sw_err "sdtgen/lopper failed"; return 1; }
    else
        bash -c "
            set -e
            [ -z '${VITIS_SETTINGS}' ] || source '${VITIS_SETTINGS}'
            sdtgen <<'SDTEOF'
set_dt_param -dir ${SDT_DIR}
set_dt_param -xsa ${xsa}
${SDT_BOARD_DTS:+set_dt_param -board_dts ${SDT_BOARD_DTS}}
${SDT_USER_DTS:+set_dt_param -user_dts ${SW_DIR}/${SDT_USER_DTS}}
set_dt_param -zocl "enable"
generate_sdt
exit
SDTEOF
        " || { _sw_err "sdtgen failed"; return 1; }
    fi

    [ -f "${SDT_DIR}/system-top.dts" ] || { _sw_err "sdtgen: no system-top.dts produced"; return 1; }
    _sw_ok "SDT generated: ${SDT_DIR}"
}

###############################################################################
# 7. gen-machine-conf parse-sdt -> ${BOARD_MACHINE}.conf
#    Required before any bitbake — no pre-built conf exists in EDF sources for these boards.
###############################################################################
_sw_gen_machine_conf() {
    command -v gen-machine-conf >/dev/null 2>&1 || {
        _sw_err "gen-machine-conf not in PATH (EDF env not sourced?)"; return 1; }

    local mc_dir="${META_BOARD}/conf/machine"
    mkdir -p "${mc_dir}"

    if [ -f "${mc_dir}/${BOARD_MACHINE}.conf" ]; then
        _sw_ok "machine conf already present — skipping regen"
        return 0
    fi

    _sw_info "gen-machine-conf parse-sdt"
    if [ -n "${SEGMENTED_FLOW:-}" ]; then
        # Aligned with thin_yocto linux/yocto/Makefile machineconf target. --native-sysroot is
        # omitted: mconf (kconfig-frontends-native) is not in the poky buildtools sysroot, so
        # gen-machine-conf builds it through bitbake. The conf lands in build/conf/machine and
        # is mirrored into the layer below.
        gen-machine-conf parse-sdt \
            --domain-file "${DOMAIN_YAML}" \
            --soc-family versal \
            --hw-description "${SDT_DIR}" \
            -g full \
            -c conf \
            --machine-name "${BOARD_MACHINE}" \
            -O "${BOARD_MACHINE}" || { _sw_err "gen-machine-conf failed"; return 1; }
    else
        gen-machine-conf parse-sdt \
            --hw-description "${SDT_DIR}" \
            --machine-name "${BOARD_MACHINE}" \
            -O "${mc_dir}" || { _sw_err "gen-machine-conf failed"; return 1; }
    fi

    # gen-machine-conf may write to build/conf/machine on name clash; mirror into layer.
    if [ ! -f "${mc_dir}/${BOARD_MACHINE}.conf" ] && \
       [ -f "${BUILD_DIR}/conf/machine/${BOARD_MACHINE}.conf" ]; then
        cp "${BUILD_DIR}/conf/machine/${BOARD_MACHINE}.conf" "${mc_dir}/"
        cp -r "${BUILD_DIR}/conf/machine/include" "${mc_dir}/" 2>/dev/null || true
    fi
    [ -f "${mc_dir}/${BOARD_MACHINE}.conf" ] || { _sw_err "no machine conf produced"; return 1; }
    _sw_ok "machine conf: ${mc_dir}/${BOARD_MACHINE}.conf"
}

###############################################################################
# 7b. ZynqMP only — set the default MACHINE in local.conf, valid now that step 7 produced
#     its .conf (see the note on _sw_write_localconf for why this cannot happen earlier).
#
#     MUST be a weak assignment. BitBake loads the passed-through environment into the
#     datastore BEFORE parsing conf files, so a hard `MACHINE = ` in local.conf silently
#     overrides `MACHINE=${SOC_MACHINE} bitbake ...` in steps 10/11 — the rootfs then builds
#     for the board machine and deploys to images/${BOARD_MACHINE}/, where _sw_build_rootfs
#     is not looking. `?=` defers to the environment.
###############################################################################
_sw_pin_machine() {
    local lc="${BUILD_DIR}/conf/local.conf"
    if grep -q "^MACHINE ?= \"${BOARD_MACHINE}\"" "${lc}" 2>/dev/null; then
        _sw_ok "MACHINE default already set in local.conf"
        return 0
    fi
    # The SKIP_META_* lines are the ones gen-machine-conf prints for a freshly generated
    # machine: the baremetal (cortexa53 FSBL / microblaze PMU) multiconfigs that
    # xilinx-bootbin pulls in trip the meta-virtualization / meta-security / meta-tpm
    # layer sanity checks, which are present in the EDF manifest but unused here.
    cat >> "${lc}" <<MACHINECONF

# Set after gen-machine-conf produced meta-${BOARD}/conf/machine/${BOARD_MACHINE}.conf.
# Weak (?=) on purpose: steps 10/11 override it with MACHINE=${SOC_MACHINE} in the environment.
MACHINE ?= "${BOARD_MACHINE}"
SKIP_META_VIRT_SANITY_CHECK = "1"
SKIP_META_SECURITY_SANITY_CHECK = "1"
SKIP_META_TPM_SANITY_CHECK = "1"
MACHINECONF
    _sw_ok "MACHINE default set: ${BOARD_MACHINE} (overridable from the environment)"
}

###############################################################################
# 7c. ZynqMP only — keep the PL bitstream out of the EDF bootbin.
#
#     gen-machine-conf does not put `fpga-overlay` in MACHINE_FEATURES (upstream's
#     zynqmp-zcu104-sdt-full does), so xilinx-bootbin.bb resolves
#       BIF_BITSTREAM_ATTR ?= "${@bb.utils.contains('MACHINE_FEATURES','fpga-overlay','','bitstream',d)}"
#     to "bitstream" and pulls in virtual/bitstream. That recipe then fails with
#     "Unable to find BITSTREAM_PATH", because our extensible XSA is pre-synth and carries
#     no .bit at all.
#
#     Which is correct for this flow: the EDF BOOT.bin is thrown away — we only harvest
#     fsbl/pmufw/arm-trusted-firmware/u-boot from boot.bin-extracted/. The real PL bitstream
#     is produced by v++ and embedded by our own bootgen step in vitis_prj/Makefile
#     ([destination_device=pl] _x/package/system.bit). A bitstream here would be the wrong
#     one anyway (platform only, no NPU).
#
#     A plain `=` in local.conf beats the recipe's `?=`. Guarded separately from
#     _sw_write_localconf so existing workspaces pick it up on a re-run.
###############################################################################
_sw_no_bootbin_bitstream() {
    local lc="${BUILD_DIR}/conf/local.conf"
    if grep -q '^BIF_BITSTREAM_ATTR' "${lc}" 2>/dev/null; then
        _sw_ok "bootbin bitstream already disabled in local.conf"
        return 0
    fi
    cat >> "${lc}" <<'BITCONF'

# The EDF BOOT.bin is only a source of fsbl/pmufw/atf/u-boot; vitis_prj/Makefile rebuilds
# BOOT.BIN with the v++ PL bitstream. Keep virtual/bitstream out of the bootbin BIF — the
# pre-synth extensible XSA has no .bit for it to install.
BIF_BITSTREAM_ATTR = ""
BITCONF
    _sw_ok "bootbin bitstream disabled (BIF_BITSTREAM_ATTR = \"\")"
}
###############################################################################
# 8. One-pass device-tree build  (fast verification gate + ZOCL_DTB)
#    Machine conf from step 7 must exist before this runs.
#    Produces <cpu>-linux.dtb (cortexa72 on Versal, cortexa53 on ZynqMP) = runtime
#    --package.dtb for v++ -p (Versal) / the dtb bootgen loads at 0x00100000 (ZynqMP).
#    UIO regression guard: checks linux,uio-name present at DT root.
###############################################################################
_sw_build_device_tree() {
    _sw_info "MACHINE=${BOARD_MACHINE} bitbake device-tree"
    ( cd "${EDF_WORK_DIR}" && MACHINE="${BOARD_MACHINE}" bitbake device-tree ) || {
        _sw_err "device-tree bitbake failed"; return 1; }

    local dtb_path="${EDF_TMPDIR}/deploy/images/${BOARD_MACHINE}/devicetree/${DT_CPU}-linux.dtb"
    [ -f "${dtb_path}" ] || { _sw_err "${DT_CPU}-linux.dtb not found at ${dtb_path}"; return 1; }
    ZOCL_DTB="${dtb_path}"

    if command -v dtc >/dev/null 2>&1; then
        dtc -I dtb -O dts "${ZOCL_DTB}" 2>/dev/null | grep -q "linux,uio-name" \
            || _sw_warn "linux,uio-name not in dtb — ${NPU_DTSI} may not have been included"
    fi

    export ZOCL_DTB
    _sw_ok "device-tree built; ZOCL_DTB=${ZOCL_DTB}"
}

###############################################################################
# 9. EDF boot assets  (xilinx-bootbin -> boot.bin-extracted)
#    dtsi stamp guard — forces cleansstate when ${NPU_DTSI} changes
#    so sstate does not replay a stale BOOT.BIN with the old embedded dtb.
#
#    ZynqMP needs four partition images, not the Versal two; the names come from
#    BIF_PARTITION_IMAGE[...] in machine-xilinx-zynqmp.inc. Segmented designs take BOOT.BIN
#    straight from Yocto (no manual bootgen), so only boot.bin-extracted/ itself is needed.
###############################################################################
_sw_build_boot_assets() {
    local _stamp="${EDF_WORK_DIR}/.dtsi_hash"
    local _hash
    _hash=$(md5sum "${META_BOARD}/recipes-bsp/device-tree/files/${NPU_DTSI}" \
            2>/dev/null | awk '{print $1}')
    if [ -f "${_stamp}" ] && [ "$(cat "${_stamp}")" != "${_hash}" ]; then
        _sw_warn "dtsi changed — forcing xilinx-bootbin cleansstate"
        ( cd "${EDF_WORK_DIR}" && MACHINE="${BOARD_MACHINE}" bitbake -c cleansstate xilinx-bootbin ) \
            || _sw_warn "cleansstate failed -- build may use stale sstate for xilinx-bootbin"
    fi
    echo "${_hash}" > "${_stamp}"

    _sw_info "MACHINE=${BOARD_MACHINE} bitbake xilinx-bootbin"
    ( cd "${EDF_WORK_DIR}" && MACHINE="${BOARD_MACHINE}" bitbake xilinx-bootbin ) || {
        _sw_err "xilinx-bootbin failed"; return 1; }

    local ext="${EDF_TMPDIR}/deploy/images/${BOARD_MACHINE}/boot.bin-extracted"
    if [ -n "${SEGMENTED_FLOW:-}" ]; then
        [ -d "${ext}" ] || { _sw_err "boot.bin-extracted missing: ${ext}"; return 1; }
        _sw_ok "boot.bin-extracted: ${ext}"
        return 0
    fi
    EDF_UBOOT="${ext}/u-boot.elf"
    EDF_ATF="${ext}/arm-trusted-firmware.elf"
    local _f _files=("${EDF_UBOOT}" "${EDF_ATF}")
    if [ -n "${ZYNQMP:-}" ]; then
        EDF_FSBL="${ext}/fsbl.elf"
        EDF_PMUFW="${ext}/pmufw.elf"
        _files+=("${EDF_FSBL}" "${EDF_PMUFW}")
    fi
    for _f in "${_files[@]}"; do
        [ -f "${_f}" ] || { _sw_err "$(basename "${_f}") missing in ${ext}"; return 1; }
    done
    [ -z "${ZYNQMP:-}" ] || {
        _sw_ok "EDF_FSBL : ${EDF_FSBL}"
        _sw_ok "EDF_PMUFW: ${EDF_PMUFW}"; }
    _sw_ok "EDF_UBOOT: ${EDF_UBOOT}"
    _sw_ok "EDF_ATF  : ${EDF_ATF}"
}

###############################################################################
# 9b. Segmented only — build the zocl.dtsi zip (aligned with thin_yocto vitis/Makefile
#     ${BUILD_DIR}/${ZOCL}): boot.bin-extracted + sw/package_zocl/ (domain.yaml +
#     zocl-template.dtsi + board DTSI).
#     Output: ZOCL_DTSI, exported for the vitis_prj/Makefile package step.
###############################################################################
_sw_build_zocl_dtsi() {
    local ext="${EDF_TMPDIR}/deploy/images/${BOARD_MACHINE}/boot.bin-extracted"
    [ -d "${ext}" ] || { _sw_err "boot.bin-extracted missing: ${ext} — run _sw_build_boot_assets first"; return 1; }
    [ -d "${PACKAGE_ZOCL_DIR}" ] || { _sw_err "package_zocl dir missing: ${PACKAGE_ZOCL_DIR}"; return 1; }

    rm -f "${ZOCL_DTSI}"
    _sw_info "building zocl.dtsi zip -> ${ZOCL_DTSI}"
    (cd "${EDF_TMPDIR}/deploy/images/${BOARD_MACHINE}" && zip -r "${ZOCL_DTSI}" boot.bin-extracted) || {
        _sw_err "zip boot.bin-extracted failed"; return 1; }
    (cd "${PACKAGE_ZOCL_DIR}" && zip -r "${ZOCL_DTSI}" .) || {
        _sw_err "zip package_zocl failed"; return 1; }

    [ -f "${ZOCL_DTSI}" ] || { _sw_err "zocl.dtsi not produced"; return 1; }
    export ZOCL_DTSI
    _sw_ok "ZOCL_DTSI: ${ZOCL_DTSI}"
}

###############################################################################
# 10. rootfs WIC  (IMAGE_INSTALL from local.conf)
###############################################################################
_sw_build_rootfs() {
    _sw_info "MACHINE=${SOC_MACHINE} bitbake edf-linux-disk-image"
    ( cd "${EDF_WORK_DIR}" && MACHINE="${SOC_MACHINE}" bitbake edf-linux-disk-image ) || {
        _sw_err "edf-linux-disk-image failed"; return 1; }

    local img="${EDF_TMPDIR}/deploy/images/${SOC_MACHINE}"
    EDF_WIC="${img}/edf-linux-disk-image-${SOC_MACHINE}.rootfs.wic"
    if [ ! -f "${EDF_WIC}" ]; then
        # Fall back to the timestamped name before giving up (IMAGE_LINK_NAME symlink absent).
        EDF_WIC="$(ls -1t "${img}"/edf-linux-disk-image-"${SOC_MACHINE}"*.wic 2>/dev/null | head -1)"
    fi
    if [ -z "${EDF_WIC}" ] || [ ! -f "${EDF_WIC}" ]; then
        # A rootfs built under the wrong MACHINE is the usual cause (local.conf must leave
        # MACHINE weak so the environment wins) — show where images actually landed.
        _sw_err "no WIC in ${img}"
        _sw_err "deploy/images holds: $(ls -1 "${EDF_TMPDIR}/deploy/images" 2>/dev/null | tr '\n' ' ')"
        return 1
    fi
    _sw_ok "EDF_WIC: ${EDF_WIC}"
}

###############################################################################
# 10b. Put bitbake's own mcopy/bmaptool on PATH for the assemble stage.
#
#      `wic cp` shells out to mcopy for FAT partitions, and we call bmaptool directly.
#      Rather than require mtools on every host — impossible under LSF, where the job lands
#      on an arbitrary exec host — reuse the native tools bitbake already built.
#
#      They are taken from tmp/sysroots-components/<build-arch>/<pn>-native/, OE's canonical
#      location for a native recipe's staged output. Checked against a real EDF tree: that
#      path holds a working mcopy (GNU mtools 4.0.49) and bmaptool, and it survives our
#      `INHERIT += "rm_work"` (mtools-native's own WORKDIR is reduced to temp/, this is not).
#
#      NOT the wic-tools sysroot: wic-tools is never built in this flow — it has no workdir
#      at all in a completed EDF tree — so globbing for it silently found nothing.
#
#      APPENDED, not prepended: these dirs must not shadow host or Vitis tools for the later
#      v++ stages. Appending means they are consulted only for what the host lacks.
###############################################################################
_sw_native_tools_path() {
    local comp="${EDF_TMPDIR}/sysroots-components"
    local n d added=""
    for n in mtools-native bmaptool-native; do
        # `|| true`: `pipefail` is active (set by create_pfm_hw.sh), so a no-match ls would
        # fail the assignment instead of yielding an empty string.
        d="$(ls -d "${comp}"/*/"${n}"/usr/bin 2>/dev/null | head -1 || true)"
        [ -n "${d}" ] || continue
        export PATH="${PATH}:${d}"
        added="${added} ${n}"
    done
    [ -z "${added}" ] || _sw_ok "native tools appended to PATH:${added}"
    _sw_info "  mcopy    -> $(command -v mcopy 2>/dev/null || echo '<missing>')"
    _sw_info "  bmaptool -> $(command -v bmaptool 2>/dev/null || echo '<missing>')"
    # Hard-fail here rather than after the Vitis stage: image_assemble.sh needs mcopy, and
    # reaching it costs the whole v++ link.
    command -v mcopy >/dev/null 2>&1 || {
        _sw_err "mcopy found neither on PATH nor under ${comp}/*/mtools-native/usr/bin"
        # The build dir is on the exec host's local disk, so this cannot be inspected after
        # the fact from the submit host — dump the evidence now.
        _sw_err "  sysroots-components holds: $(ls "${comp}"/*/ 2>/dev/null | tr '\n' ' ' | cut -c1-300)"
        _sw_err "  any mcopy in the tree:     $(find "${EDF_TMPDIR}" -name mcopy 2>/dev/null | head -3 | tr '\n' ' ')"
        return 1
    }
}

###############################################################################
# 11. EDF SDK Generate (meta-edf-app-sdk), skipped if NO_SDK_BUILD is set.
###############################################################################
_sw_build_sdk() {
    if [ -n "${NO_SDK_BUILD:-}" ]; then
        _sw_warn "NO_SDK_BUILD set — skipping EDF SDK (meta-edf-app-sdk) build"
    else
    _sw_info "MACHINE=${SOC_MACHINE} bitbake meta-edf-app-sdk"
    ( cd "${EDF_WORK_DIR}" && MACHINE="${SOC_MACHINE}" bitbake meta-edf-app-sdk ) || {
        _sw_err "meta-edf-app-sdk build failed"; return 1; }
    SDK_SH="$(find "${EDF_TMPDIR}/deploy/sdk" -maxdepth 1 -name '*.sh' 2>/dev/null | head -1)"
    [ -n "${SDK_SH}" ] && [ -f "${SDK_SH}" ] || { _sw_err "SDK .sh not found in ${EDF_TMPDIR}/deploy/sdk"; return 1; }
    export SDK_SH
    _sw_ok "EDF SDK: ${SDK_SH}"
    fi
    [ -f "${ZOCL_DTB:-}" ] || { _sw_err "ZOCL_DTB not set or missing: '${ZOCL_DTB:-}'"; return 1; }
    export ZOCL_DTB
    _sw_ok "runtime --package.dtb: ${ZOCL_DTB}"
}

main_sw() {
    _sw_repo_sync           || return 1
    _sw_source_edf_env      || return 1
    _sw_write_localconf     || return 1
    _sw_fold_layer          || return 1
    _sw_select_dtsi         || return 1
    _sw_sdtgen              || return 1
    _sw_gen_machine_conf    || return 1
    [ -z "${DEFER_MACHINE:-${ZYNQMP:-}}" ] || _sw_pin_machine || return 1
    [ -z "${ZYNQMP:-}" ] || _sw_no_bootbin_bitstream || return 1
    _sw_build_device_tree   || return 1
    _sw_build_boot_assets   || return 1
    [ -z "${SEGMENTED_FLOW:-}" ] || _sw_build_zocl_dtsi || return 1
    _sw_build_rootfs        || return 1
    _sw_native_tools_path   || return 1
    _sw_build_sdk           || return 1

    export ZOCL_DTB
    _sw_ok "SW/EDF stage complete."
    _sw_info "  ZOCL_DTB = ${ZOCL_DTB}"
    if [ -n "${SEGMENTED_FLOW:-}" ]; then
        export ZOCL_DTSI
        _sw_info "  ZOCL_DTSI= ${ZOCL_DTSI}  (pass to: make package ZOCL_DTSI=...)"
    else
        export EDF_UBOOT EDF_ATF
        [ -z "${ZYNQMP:-}" ] || { export EDF_FSBL EDF_PMUFW
            _sw_info "  EDF_FSBL = ${EDF_FSBL}"
            _sw_info "  EDF_PMUFW= ${EDF_PMUFW}"; }
        _sw_info "  EDF_UBOOT= ${EDF_UBOOT}"
        _sw_info "  EDF_ATF  = ${EDF_ATF}"
    fi
    _sw_info "  EDF_WIC  = ${EDF_WIC}"
}

main_sw
