#!/bin/bash
#
# Copyright (C) 2026, Advanced Micro Devices, Inc. All rights reserved.
#
# SPDX-License-Identifier: Apache-2.0
#
# vek385-flash-ufs.sh -- Unattended WIC write to VEK385 onboard UFS
#
# Prerequisites:
#   - Recovery Linux up (http://<ip>:8080 banner), do not power cycle
#   - dropbear listening (package is in image-recovery-tiny-initramfs)
#   - OpenSSH client (ssh) and expect. Login is amd-edf / root (set by
#     vek385-boot-recovery.exp). expect feeds the SSH password once into a
#     ControlMaster; small remote commands reuse that socket. The WIC
#     stream uses a dedicated SSH (not the mux) so Dropbear cannot stall
#     stdin. Remote commands run via sudo. No sshpass.
#   - rootfs.wic.ufs.xz and rootfs.wic.ufs.bmap (not needed with --skip-write)
#   - ufsconfig_256gb next to this script (not needed with --skip-write)
#   - boot_images/overlay/ with x_plus_ml.{pdi,dtbo,xclbin} and, when the
#     overlay links image_processing, image_processing.cfg (unless --no-overlay)
#
# After this script: vek385-modeset-ospi.exp (do not power cycle).
#
# Usage:
#   ./vek385-flash-ufs.sh --ip <addr> --boot-images <path> [options]
#

set -euo pipefail

# ---------------------------------------------------------------------------
# Defaults -- VEK385 only
# ---------------------------------------------------------------------------
BOARD_IP=""
BOOT_IMAGES=""
WIC=""
BMAP=""
DEVICE=""
VIVADO_DIR=""
SSH_USER="amd-edf"
SSH_PASS="root"
SSH_PORT="22"
DRY_RUN=false
SKIP_WRITE=false
COPY_OVERLAY=true
SCRIPTS_DIR=""
OVERLAY_DIR=""
TIMESTAMP=$(date +%Y%m%d_%H%M%S)
LOG_FILE="$(pwd)/vek385-flash-ufs_${TIMESTAMP}.log"

# Reject UFS boot LUs (~4 MiB) and other small disks.
MIN_DISK_BYTES=$((16 * 1024 * 1024 * 1024))

REMOTE_BMAP="/tmp/rootfs.wic.ufs.bmap"
REMOTE_MNT="/mnt/ufs-esp"
REMOTE_UFSCONFIG="/tmp/ufsconfig_256gb"
UFS_BSG="/dev/bsg/ufs-bsg0"
REMOTE_MOUNTED=false
OVERLAY_STAGED_ON=""
UFS_WROTE_DESCRIPTOR=false
LU0_DISABLED=false
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
UFSCONFIG_SRC="${SCRIPT_DIR}/ufsconfig_256gb"

OVERLAY_REQUIRED=(
    x_plus_ml.pdi
    x_plus_ml.dtbo
    x_plus_ml.xclbin
)
# Only shipped when the overlay links the image_processing PL kernel.
OVERLAY_OPTIONAL=(
    image_processing.cfg
)
# Resolved during argument validation: required files plus optional ones present.
OVERLAY_FILES=()

# ---------------------------------------------------------------------------
# Argument parsing
# ---------------------------------------------------------------------------
usage() {
    cat <<'USAGE'
Usage: vek385-flash-ufs.sh --ip <addr> --boot-images <path> [options]

Unattended WIC write to VEK385 onboard UFS. Board must already be in
Image Recovery. Writes ufsconfig_256gb if LU0 is disabled, streams xz
over SSH into bmap-writer, then copies boot_images/overlay (3 files, plus image_processing.cfg if present)
onto the ESP VFAT partition. Then run vek385-modeset-ospi.exp to leave
Image Recovery and start OSPI + UFS boot (do not power cycle; do not
stop autoboot). No browser, no JTAG, no fw_setenv, no Boot Image.

Required:
  --ip <addr>            Recovery board IPv4 (from vek385-boot-recovery.exp)
  --boot-images <path>   Directory with rootfs.wic.ufs.xz, .bmap, overlay/
                         (WIC not required with --skip-write; overlay/ not
                         required with --no-overlay)

Options:
  --wic <file>           WIC image (.wic.ufs.xz or .wic.ufs)
  --bmap <file>          Block map (default: rootfs.wic.ufs.bmap next to --wic)
  --device <dev>         Whole-disk target. Auto-selects only if exactly one
                         non-removable sd[a-z] disk is >= 16 GiB; otherwise
                         this flag is required.
  --user <name>          SSH user (default: amd-edf)
  --password <pass>      SSH / sudo password (default: root)
  --ssh-port <port>      SSH port (default: 22)
  --log-file <path>      Log file (default: ./vek385-flash-ufs_<timestamp>.log)
  --vivado-dir <path>    Vivado install (only used to launch
                         vek385-boot-recovery.exp after a descriptor reboot)
  --skip-write           Do not write the UFS descriptor or run bmap-writer;
                         stage overlay on ESP only
  --no-overlay           Skip overlay copy (WIC only). Overlay is required
                         unless this flag is set.
  --scripts-dir <path>   Also copy setup_overlay.sh and runtime_env.sh to ESP /overlay
  --dry-run              Resolve files, probe the board, print the command
                         (does not print the next-step modeset command;
                         does not reboot)
  --help                 Show this help message

Do not power cycle between vek385-boot-recovery.exp and this script.
After a successful run, vek385-modeset-ospi.exp (do not power cycle).

Exit status:
  0    Success
  1    Failure (preflight, write, or more than one large disk without --device)
  3    Onboard UFS is enabled and configured, but
       vek385-boot-recovery.exp could not be started. Run that
       script, then continue the WIC write with the new IP.
  130  Interrupted (Ctrl-C)

When this script starts vek385-boot-recovery.exp, this process is
replaced; that script's 0/1/2/130/143 apply.
USAGE
    exit 0
}

need_arg() {
    local opt="$1"
    local val="${2:-}"
    if [[ -z "$val" || "$val" == --* ]]; then
        echo "ERROR: $opt requires a value."
        echo "Run '$0 --help' for usage."
        exit 1
    fi
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --ip)            need_arg "$1" "${2:-}"; BOARD_IP="$2"; shift 2 ;;
        --boot-images)   need_arg "$1" "${2:-}"; BOOT_IMAGES="$2"; shift 2 ;;
        --wic)           need_arg "$1" "${2:-}"; WIC="$2"; shift 2 ;;
        --bmap)          need_arg "$1" "${2:-}"; BMAP="$2"; shift 2 ;;
        --device)        need_arg "$1" "${2:-}"; DEVICE="$2"; shift 2 ;;
        --user)          need_arg "$1" "${2:-}"; SSH_USER="$2"; shift 2 ;;
        --password)      need_arg "$1" "${2:-}"; SSH_PASS="$2"; shift 2 ;;
        --ssh-port)      need_arg "$1" "${2:-}"; SSH_PORT="$2"; shift 2 ;;
        --log-file)      need_arg "$1" "${2:-}"; LOG_FILE="$2"; shift 2 ;;
        --vivado-dir)    need_arg "$1" "${2:-}"; VIVADO_DIR="$2"; shift 2 ;;
        --skip-write)    SKIP_WRITE=true; shift ;;
        --no-overlay)    COPY_OVERLAY=false; shift ;;
        --scripts-dir)   need_arg "$1" "${2:-}"; SCRIPTS_DIR="$2"; shift 2 ;;
        --dry-run)       DRY_RUN=true; shift ;;
        --help|-h)       usage ;;
        *)
            echo "ERROR: Unknown option: $1"
            echo "Run '$0 --help' for usage."
            exit 1
            ;;
    esac
done

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------
step() {
    echo "" | tee -a "$LOG_FILE"
    echo "========================================================================" | tee -a "$LOG_FILE"
    echo "  $1" | tee -a "$LOG_FILE"
    echo "========================================================================" | tee -a "$LOG_FILE"
}

info() {
    echo "  [INFO]  $1" | tee -a "$LOG_FILE"
}

warn() {
    echo "  [WARN]  $1" | tee -a "$LOG_FILE"
}

error_exit() {
    echo "" | tee -a "$LOG_FILE"
    printf '  [ERROR] %b\n' "$1" | tee -a "$LOG_FILE"
    if [[ -n "${LOG_FILE:-}" && -f "$LOG_FILE" ]]; then
        echo "           Log: $LOG_FILE" | tee -a "$LOG_FILE"
    fi
    echo "" | tee -a "$LOG_FILE"
    exit 1
}

action_exit() {
    echo "" | tee -a "$LOG_FILE"
    printf '  [ACTION] %b\n' "$1" | tee -a "$LOG_FILE"
    if [[ -n "${LOG_FILE:-}" && -f "$LOG_FILE" ]]; then
        echo "           Log: $LOG_FILE" | tee -a "$LOG_FILE"
    fi
    echo "" | tee -a "$LOG_FILE"
    exit 3
}

human_bytes() {
    local n="$1"
    if command -v numfmt >/dev/null 2>&1; then
        numfmt --to=iec --suffix=B "$n"
    else
        echo "${n} B"
    fi
}

lu_is_enabled() {
    local v="${1:-}"
    v="${v,,}"
    v="${v//[[:space:]]/}"
    [[ "$v" == "0x1" || "$v" == "0x01" || "$v" == "1" ]]
}

is_whole_disk() {
    local d="$1"
    [[ "$d" =~ ^/dev/sd[a-z]$ ]]
}

handoff_get() {
    local k="$1"
    local f="./vek385-flash.handoff"
    [[ -f "$f" ]] || return 0
    sed -n "s/^${k}=//p" "$f" | tail -n 1
}

print_next_ospi_boot() {
    local exp="${SCRIPT_DIR}/vek385-modeset-ospi.exp"
    local viv serial
    viv=$(handoff_get vivado_dir)
    serial=$(handoff_get serial_port)
    if [[ -z "$viv" || ! -d "$viv" ]]; then
        viv=""
    fi
    [[ -n "$serial" ]] || serial=/dev/ttyUSB1
    echo "  Attach serial now and leave it running:" | tee -a "$LOG_FILE"
    echo "    screen $serial 115200" | tee -a "$LOG_FILE"
    echo "  Do not power cycle." | tee -a "$LOG_FILE"
    echo "  Next:" | tee -a "$LOG_FILE"
    echo "    $exp \\" | tee -a "$LOG_FILE"
    if [[ -n "$viv" ]]; then
        echo "      --vivado-dir $viv" | tee -a "$LOG_FILE"
    else
        echo "      --vivado-dir VIVADO_INSTALL_DIR" | tee -a "$LOG_FILE"
    fi
    echo "  Confirm these paths before running." | tee -a "$LOG_FILE"
}

# Suggestion only: --vivado-dir, then VIVADO_INSTALL_DIR, then last OSPI handoff.
resolve_vivado_dir() {
    local v=""
    if [[ -n "${VIVADO_DIR:-}" && -d "$VIVADO_DIR" ]]; then
        (cd "$VIVADO_DIR" && pwd)
        return 0
    fi
    if [[ -n "${VIVADO_INSTALL_DIR:-}" && -d "$VIVADO_INSTALL_DIR" ]]; then
        (cd "$VIVADO_INSTALL_DIR" && pwd)
        return 0
    fi
    v=$(handoff_get vivado_dir)
    if [[ -n "$v" && -d "$v" ]]; then
        printf '%s\n' "$v"
        return 0
    fi
    return 1
}

print_next_recovery() {
    local rec="${SCRIPT_DIR}/vek385-boot-recovery.exp"
    local viv=""
    viv=$(resolve_vivado_dir) || viv=""
    echo "  Do not power cycle." | tee -a "$LOG_FILE"
    echo "  Next:" | tee -a "$LOG_FILE"
    echo "    $rec \\" | tee -a "$LOG_FILE"
    if [[ -n "$viv" ]]; then
        echo "      --vivado-dir $viv \\" | tee -a "$LOG_FILE"
    else
        echo "      --vivado-dir VIVADO_INSTALL_DIR \\" | tee -a "$LOG_FILE"
    fi
    echo "      --continue-ufs-flash" | tee -a "$LOG_FILE"
    echo "  Confirm these paths before running." | tee -a "$LOG_FILE"
}

print_would_run_recovery() {
    local rec="${SCRIPT_DIR}/vek385-boot-recovery.exp"
    local viv="" serial=""
    viv=$(resolve_vivado_dir) || viv="VIVADO_INSTALL_DIR"
    serial=$(handoff_get serial_port)
    echo "  Would reboot: Image Recovery (not a power cycle)" | tee -a "$LOG_FILE"
    if [[ -n "$serial" ]]; then
        echo "  Would run:    $rec --vivado-dir $viv --serial-port $serial --continue-ufs-flash" | tee -a "$LOG_FILE"
    else
        echo "  Would run:    $rec --vivado-dir $viv --continue-ufs-flash" | tee -a "$LOG_FILE"
    fi
}

# After writing the descriptor, the large LU is not visible until Image
# Recovery restarts. Ramdisk passwords do not survive reboot, so SSH
# will not come back; exec vek385-boot-recovery.exp for serial login + IP.
reboot_recovery_then_exec() {
    local rec="${SCRIPT_DIR}/vek385-boot-recovery.exp"
    local viv="" serial="" rc=0
    local -a rec_args

    info "UFS descriptor written. No large LU yet; rebooting Image Recovery."
    info "Do not power cycle. Do not attach serial (recovery.exp will open it)."

    if command -v timeout >/dev/null 2>&1; then
        {
            printf '%s\n' "$SSH_PASS"
            printf '%s\n' "reboot"
        } | timeout 20 ssh "${SSH_OPTS[@]}" "${SSH_USER}@${BOARD_IP}" \
            "sudo -k -S -p '' bash -s" || rc=$?
    else
        ssh_root_cmd "reboot" || rc=$?
    fi
    info "Reboot issued (ssh exit ${rc})."

    cleanup_all
    trap - EXIT INT TERM
    sleep 5

    viv=$(resolve_vivado_dir) || viv=""
    serial=$(handoff_get serial_port)
    if [[ -f "$rec" && -n "$viv" ]]; then
        info "Starting vek385-boot-recovery.exp"
        echo "" | tee -a "$LOG_FILE"
        rec_args=(--vivado-dir "$viv" --continue-ufs-flash)
        if [[ -n "$serial" ]]; then
            rec_args+=(--serial-port "$serial")
        fi
        exec "$rec" "${rec_args[@]}" || rc=$?
        info "exec failed: $rc"
        echo "" | tee -a "$LOG_FILE"
        printf '  [ACTION] Rebooted Image Recovery. exec vek385-boot-recovery.exp failed (rc %s).\n' "$rc" | tee -a "$LOG_FILE"
        if [[ -n "${LOG_FILE:-}" && -f "$LOG_FILE" ]]; then
            echo "           Log: $LOG_FILE" | tee -a "$LOG_FILE"
        fi
        echo "" | tee -a "$LOG_FILE"
        print_next_recovery
        echo "" | tee -a "$LOG_FILE"
        exit 3
    fi

    echo "" | tee -a "$LOG_FILE"
    if [[ ! -f "$rec" ]]; then
        printf '  [ACTION] Rebooted Image Recovery. Could not start vek385-boot-recovery.exp (no file).\n' | tee -a "$LOG_FILE"
    else
        printf '  [ACTION] Rebooted Image Recovery. Could not start vek385-boot-recovery.exp (no vivado).\n' | tee -a "$LOG_FILE"
    fi
    if [[ -n "${LOG_FILE:-}" && -f "$LOG_FILE" ]]; then
        echo "           Log: $LOG_FILE" | tee -a "$LOG_FILE"
    fi
    echo "" | tee -a "$LOG_FILE"
    print_next_recovery
    echo "" | tee -a "$LOG_FILE"
    exit 3
}

# One SSH ControlMaster, authenticated once with expect (password root).
# Later ssh calls reuse the socket and never prompt. Do not send the WIC
# through expect — that would put it on a pty.
SSH_CTL=""

cleanup_ssh() {
    if [[ -n "${SSH_CTL:-}" ]]; then
        ssh -O exit -o ControlPath="$SSH_CTL" -p "$SSH_PORT" \
            "${SSH_USER}@${BOARD_IP}" >/dev/null 2>&1 || true
        rm -f "$SSH_CTL" 2>/dev/null || true
        SSH_CTL=""
    fi
}

cleanup_mount() {
    if $REMOTE_MOUNTED; then
        ssh_root_cmd "umount ${REMOTE_MNT} 2>/dev/null || umount -l ${REMOTE_MNT} 2>/dev/null || true; rmdir ${REMOTE_MNT} 2>/dev/null || true" \
            2>/dev/null || true
        REMOTE_MOUNTED=false
    fi
}

cleanup_writer() {
    if [[ -n "${SSH_CTL:-}" ]]; then
        ssh_root_cmd 'pkill -f bmap-writer >/dev/null 2>&1 || true' 2>/dev/null || true
    fi
}

cleanup_all() {
    cleanup_writer
    cleanup_mount
    cleanup_ssh
}

start_ssh_master() {
    command -v expect >/dev/null 2>&1 || error_exit "expect not found (used to feed the SSH password once).\n           sudo apt install expect"
    info "SSH login as ${SSH_USER}@${BOARD_IP}"
    SSH_CTL=$(mktemp -u /tmp/vek385-ssh-ctl.XXXXXX)
    export VEK385_SSH_PASS="$SSH_PASS"
    export VEK385_SSH_USER="$SSH_USER"
    export VEK385_SSH_IP="$BOARD_IP"
    export VEK385_SSH_PORT="$SSH_PORT"
    export VEK385_SSH_CTL="$SSH_CTL"
    if ! expect << 'EOF'
set timeout 30
log_user 0
set pass $env(VEK385_SSH_PASS)
set user $env(VEK385_SSH_USER)
set ip $env(VEK385_SSH_IP)
set port $env(VEK385_SSH_PORT)
set ctl $env(VEK385_SSH_CTL)
spawn ssh \
  -o StrictHostKeyChecking=no \
  -o UserKnownHostsFile=/dev/null \
  -o GlobalKnownHostsFile=/dev/null \
  -o PreferredAuthentications=password,keyboard-interactive \
  -o PubkeyAuthentication=no \
  -o NumberOfPasswordPrompts=1 \
  -o ControlMaster=yes \
  -o ControlPath=$ctl \
  -o ControlPersist=600 \
  -p $port \
  $user@$ip \
  true
expect {
    -re {(?i)are you sure you want to continue connecting} {
        send "yes\r"
        exp_continue
    }
    -re {(?i)password:} {
        send -- "$pass\r"
        exp_continue
    }
    eof {}
    timeout { exit 1 }
}
set w [wait]
exit [lindex $w 3]
EOF
    then
        dropbear_hint | tee -a "$LOG_FILE"
        error_exit "SSH login as ${SSH_USER}@${BOARD_IP} failed (expect).\n           Re-run vek385-boot-recovery.exp so amd-edf password is root."
    fi
    unset VEK385_SSH_PASS
    if ! ssh -O check -o ControlPath="$SSH_CTL" -p "$SSH_PORT" \
            "${SSH_USER}@${BOARD_IP}" >/dev/null 2>&1; then
        error_exit "SSH control master did not stay up."
    fi
    SSH_OPTS+=( -o ControlMaster=no -o ControlPath="$SSH_CTL" )
}

SSH_OPTS=(
    -o StrictHostKeyChecking=no
    -o UserKnownHostsFile=/dev/null
    -o GlobalKnownHostsFile=/dev/null
    -o Compression=no
    -o ServerAliveInterval=30
    -o ServerAliveCountMax=120
    -o ConnectTimeout=10
    -o LogLevel=ERROR
    -o PreferredAuthentications=password,keyboard-interactive
    -o PubkeyAuthentication=no
    -o NumberOfPasswordPrompts=1
    -p "$SSH_PORT"
)

# sudo -k -S always reads the first stdin line as the password, then the
# rest is the command's stdin. Do not wrap commands in printf %q / bash -c:
# lab bash 4.4 %q uses backslash quoting, and dropbear's shell then splits
# on ';' so only the first token runs as root.
ssh_root() {
    local cmd="$1"
    if [[ "$cmd" == *\'* ]]; then
        error_exit "internal: remote command contains a single quote"
    fi
    ssh "${SSH_OPTS[@]}" "${SSH_USER}@${BOARD_IP}" \
        "sudo -k -S -p '' bash -c '${cmd}'"
}

# WIC stdin must not share the ControlMaster socket. OpenSSH mux + Dropbear
# can deadlock: host dd stuck in pipe_write, board xzcat in anon_pipe_read,
# TCP Send-Q 0, UFS idle. Later -o ControlPath=none overrides the mux path.
ssh_root_bulk() {
    local cmd="$1"
    local askpass rc=0
    if [[ "$cmd" == *\'* ]]; then
        error_exit "internal: remote command contains a single quote"
    fi
    askpass=$(mktemp)
    printf '%s\n' '#!/bin/sh' 'printf %s "$VEK385_SSH_PASS"' >"$askpass"
    chmod 700 "$askpass"
    VEK385_SSH_PASS="$SSH_PASS" DISPLAY="${DISPLAY:-:0}" \
        SSH_ASKPASS="$askpass" SSH_ASKPASS_REQUIRE=force \
        ssh "${SSH_OPTS[@]}" -o ControlMaster=no -o ControlPath=none \
            "${SSH_USER}@${BOARD_IP}" \
            "sudo -k -S -p '' bash -c '${cmd}'" || rc=$?
    rm -f "$askpass"
    return "$rc"
}

ssh_root_cmd() {
    {
        printf '%s\n' "$SSH_PASS"
        printf '%s\n' "$1"
    } | ssh "${SSH_OPTS[@]}" "${SSH_USER}@${BOARD_IP}" \
        "sudo -k -S -p '' bash -s"
}

ssh_root_stream() {
    { printf '%s\n' "$SSH_PASS"; cat; } | ssh_root "$1"
}

# Host file -> already-mounted remote path. Password is the first stdin
# line; the rest is the file. File-by-file cat, not tar: recovery VFAT
# rejects tar ownership/timestamps.
copy_file_remote() {
    local src="$1"
    local remotedest="$2"
    [[ -f "$src" ]] || error_exit "missing $src"
    ssh_root_stream "cat > ${remotedest} && echo FILE_OK" < "$src" \
        2>>"$LOG_FILE" | grep -q FILE_OK \
        || error_exit "Failed to copy $(basename "$src") to ${remotedest}"
}

copy_overlay_files_remote() {
    local remotedir="$1"
    local bn
    for bn in "${OVERLAY_FILES[@]}"; do
        [[ -f "$OVERLAY_DIR/$bn" ]] || error_exit "missing $OVERLAY_DIR/$bn"
        info "  $bn"
        copy_file_remote "$OVERLAY_DIR/$bn" "${remotedir}/${bn}"
    done
}

maybe_copy_scripts_remote() {
    local remotedir="$1"
    [[ -n "$SCRIPTS_DIR" ]] || return 0
    local s
    for s in setup_overlay.sh runtime_env.sh; do
        [[ -f "$SCRIPTS_DIR/$s" ]] || error_exit "missing $SCRIPTS_DIR/$s"
        info "Replacing $s from --scripts-dir"
        copy_file_remote "$SCRIPTS_DIR/$s" "${remotedir}/$s"
    done
}

stage_overlay_tree_remote() {
    local remotedir="$1"
    copy_overlay_files_remote "$remotedir"
    maybe_copy_scripts_remote "$remotedir"
    local bn checks="" stale=""
    for bn in "${OVERLAY_FILES[@]}"; do checks+="test -f ${remotedir}/${bn} && "; done
    # Remove optional files this drop does not ship, so a stale copy cannot linger.
    for bn in "${OVERLAY_OPTIONAL[@]}"; do
        [[ " ${OVERLAY_FILES[*]} " == *" $bn "* ]] || stale+=" ${remotedir}/${bn}"
    done
    [[ -z "$stale" ]] || ssh_root_cmd "rm -f${stale}" >>"$LOG_FILE" 2>&1 || true
    ssh_root_cmd "${checks}echo OVERLAY_OK" \
        2>>"$LOG_FILE" | grep -q OVERLAY_OK \
        || error_exit "Overlay tree incomplete on $remotedir"
}

# Stage the overlay files on the ESP. After production OSPI boot,
# Yocto setup_overlay.sh copies ESP:/overlay to /overlay.
provision_overlay() {
    local bn disk part_info ESP_PART overlay_list
    [[ -d "$OVERLAY_DIR" ]] || error_exit "overlay directory not found: $OVERLAY_DIR"
    for bn in "${OVERLAY_FILES[@]}"; do
        [[ -f "$OVERLAY_DIR/$bn" ]] || error_exit "missing $OVERLAY_DIR/$bn"
    done

    step "Copying overlay"
    info "Overlay source: $OVERLAY_DIR"

    disk="${DEVICE#/dev/}"
    ssh_root_cmd "partprobe /dev/${disk} >/dev/null 2>&1 || true" >/dev/null 2>&1 || true
    part_info=$(ssh_root_cmd "blkid /dev/${disk} /dev/${disk}[0-9]* /dev/${disk}p* 2>/dev/null" 2>>"$LOG_FILE") || true
    printf '%s\n' "$part_info" >>"$LOG_FILE"

    ESP_PART=$(printf '%s\n' "$part_info" | awk -v d="/dev/${disk}" '
        index($0, d) == 1 {
            l = tolower($0)
            if (l ~ /label="esp"/ && l ~ /type="vfat"/) {
                sub(/:.*/, "")
                print
                exit
            }
        }
    ')
    if [[ -z "$ESP_PART" ]]; then
        ESP_PART=$(printf '%s\n' "$part_info" | awk -v d="/dev/${disk}" '
            index($0, d) == 1 && /TYPE="vfat"/ {
                sub(/:.*/, "")
                print
                exit
            }
        ')
    fi
    [[ -n "$ESP_PART" ]] || error_exit \
        "No VFAT ESP was found on $DEVICE.\n           Do not power cycle. Re-run after the WIC write finishes."

    overlay_list="${OVERLAY_FILES[*]}"
    info "Staging on VFAT $ESP_PART/overlay: $overlay_list"
    ssh_root_cmd "mkdir -p ${REMOTE_MNT}; umount ${ESP_PART} 2>/dev/null || true; umount ${REMOTE_MNT} 2>/dev/null || true; mount -t vfat ${ESP_PART} ${REMOTE_MNT} && echo MOUNT_OK" \
        2>>"$LOG_FILE" | grep -q MOUNT_OK \
        || error_exit "Failed to mount VFAT $ESP_PART"
    REMOTE_MOUNTED=true
    ssh_root_cmd "mkdir -p ${REMOTE_MNT}/overlay && echo VFAT_OK" \
        2>>"$LOG_FILE" | grep -q VFAT_OK \
        || error_exit "Could not create overlay/ on $ESP_PART"
    stage_overlay_tree_remote "${REMOTE_MNT}/overlay"
    ssh_root_cmd "sync; umount ${REMOTE_MNT}; rmdir ${REMOTE_MNT} 2>/dev/null || true; echo UMOUNT_OK" \
        2>>"$LOG_FILE" | grep -q UMOUNT_OK \
        || error_exit "Failed to unmount ${REMOTE_MNT}."
    REMOTE_MOUNTED=false
    OVERLAY_STAGED_ON="vfat:${ESP_PART}:/overlay"
    info "Overlay staged: $OVERLAY_STAGED_ON"
}

# Same algorithm as Yocto configure_ufs.sh, using /tmp/ufsconfig_256gb.
# If LU0 is already enabled, skip the write. If this call writes the
# descriptor, continue immediately (no reboot).
configure_ufs_on_recovery() {
    local dry="$1"
    local desc_output desc_rc lu0_enable lu0_alloc lu1_enable lu1_alloc
    local lu2_enable lu2_alloc lu0_size_mb lu0_size_gb write_out write_rc

    step "Configuring UFS"
    [[ -f "$UFSCONFIG_SRC" ]] || error_exit "missing $UFSCONFIG_SRC (next to this script)."
    local cfg_sz
    cfg_sz=$(wc -c < "$UFSCONFIG_SRC")
    [[ "$cfg_sz" -eq 230 ]] || error_exit \
        "$UFSCONFIG_SRC must be 230 bytes (got $cfg_sz)."

    if ! ssh_root_cmd 'command -v ufs-utils >/dev/null && echo UFSUTILS_OK' 2>>"$LOG_FILE" | grep -q UFSUTILS_OK; then
        error_exit "Board is missing ufs-utils.\n           This Image Recovery ramdisk cannot write the UFS descriptor."
    fi
    if ! ssh_root_cmd "test -e ${UFS_BSG} && echo BSG_OK" 2>>"$LOG_FILE" | grep -q BSG_OK; then
        error_exit "UFS BSG device ${UFS_BSG} not found."
    fi
    info "ufs-utils and ${UFS_BSG} found."

    if [[ "$dry" != "true" ]]; then
        copy_file_remote "$UFSCONFIG_SRC" "$REMOTE_UFSCONFIG"
    fi

    desc_output=$(ssh_root_cmd "ufs-utils desc -t 1 -p ${UFS_BSG} 2>&1; echo DESC_RC=\$?" 2>>"$LOG_FILE") || true
    printf '%s\n' "$desc_output" >>"$LOG_FILE"
    desc_rc=$(printf '%s\n' "$desc_output" | sed -n 's/^DESC_RC=//p' | tail -n 1)
    desc_output=$(printf '%s\n' "$desc_output" | sed '/^DESC_RC=/d')
    [[ -n "$desc_rc" && "$desc_rc" == "0" ]] || error_exit \
        "Failed to read UFS configuration descriptor (exit ${desc_rc:-none})."

    if ! printf '%s\n' "$desc_output" | grep -q "Config 0 Unit"; then
        error_exit "Unexpected ufs-utils output -- 'Config 0 Unit' not found.\n           Refusing to write the UFS descriptor."
    fi

    lu0_enable=$(printf '%s\n' "$desc_output" | grep -A1 "Config 0 Unit" | grep "bLUEnable" | awk -F'= ' '{print $NF}' | tail -n 1 || true)
    [[ -n "$lu0_enable" ]] || error_exit "Could not parse bLUEnable from 'Config 0 Unit'."

    print_lu_line() {
        local n="$1" en="$2" alloc="$3"
        local mb gb
        if ! lu_is_enabled "$en"; then
            return 0
        fi
        if [[ -n "$alloc" ]]; then
            mb=$((alloc * 4))
            gb=$((mb / 1024))
            info "LU${n}: enabled, dNumAllocUnits=$alloc (~${gb} GB)"
        else
            info "LU${n}: enabled (could not parse allocation units)"
        fi
    }

    if lu_is_enabled "$lu0_enable"; then
        LU0_DISABLED=false
        info "UFS already configured (LU0 enabled). Skipping descriptor write."
        lu0_alloc=$(printf '%s\n' "$desc_output" | grep -A5 "Config 0 Unit" | grep "dNumAllocUnits" | awk -F'= ' '{print $NF}' | tail -n 1 || true)
        lu1_enable=$(printf '%s\n' "$desc_output" | grep -A1 "Config 1 Unit" | grep "bLUEnable" | awk -F'= ' '{print $NF}' | tail -n 1 || true)
        lu1_alloc=$(printf '%s\n' "$desc_output" | grep -A5 "Config 1 Unit" | grep "dNumAllocUnits" | awk -F'= ' '{print $NF}' | tail -n 1 || true)
        lu2_enable=$(printf '%s\n' "$desc_output" | grep -A1 "Config 2 Unit" | grep "bLUEnable" | awk -F'= ' '{print $NF}' | tail -n 1 || true)
        lu2_alloc=$(printf '%s\n' "$desc_output" | grep -A5 "Config 2 Unit" | grep "dNumAllocUnits" | awk -F'= ' '{print $NF}' | tail -n 1 || true)
        print_lu_line 0 "$lu0_enable" "$lu0_alloc"
        print_lu_line 1 "$lu1_enable" "$lu1_alloc"
        print_lu_line 2 "$lu2_enable" "$lu2_alloc"
        return 0
    fi

    LU0_DISABLED=true
    info "UFS is not configured (LU0 bLUEnable=$lu0_enable)."
    if [[ "$dry" == "true" ]]; then
        info "Dry run: would write $UFSCONFIG_SRC via ufs-utils desc -t 1 -w"
        return 0
    fi

    info "Writing $REMOTE_UFSCONFIG"
    write_out=$(ssh_root_cmd "ufs-utils desc -t 1 -w ${REMOTE_UFSCONFIG} -p ${UFS_BSG} 2>&1; echo WRITE_RC=\$?" 2>>"$LOG_FILE") || true
    printf '%s\n' "$write_out" >>"$LOG_FILE"
    write_rc=$(printf '%s\n' "$write_out" | sed -n 's/^WRITE_RC=//p' | tail -n 1)
    [[ -n "$write_rc" && "$write_rc" == "0" ]] || error_exit \
        "ufs-utils descriptor write failed (exit ${write_rc:-none})."
    UFS_WROTE_DESCRIPTOR=true
    info "UFS descriptor written. Continuing to disk select (no reboot)."
}

# Host-side send progress for the long xz stream. Remote pipe is unchanged:
# xzcat | bmap-writer - bmap dev
stream_wic_to_stdout() {
    if command -v pv >/dev/null 2>&1; then
        pv -pterb -i 1 -s "$WIC_SIZE" "$WIC"
    elif dd if=/dev/null of=/dev/null bs=1 count=0 status=progress 2>/dev/null; then
        dd if="$WIC" bs=4M status=progress
    elif command -v python3 >/dev/null 2>&1; then
        python3 - "$WIC" <<'PY'
import sys, time
path = sys.argv[1]
sent = 0
t0 = time.time()
last = 0.0
with open(path, "rb") as f:
    while True:
        chunk = f.read(4 * 1024 * 1024)
        if not chunk:
            break
        sys.stdout.buffer.write(chunk)
        sys.stdout.buffer.flush()
        sent += len(chunk)
        now = time.time()
        if now - last >= 2.0:
            elapsed = max(now - t0, 0.001)
            mb = sent / (1024 * 1024)
            sys.stderr.write("  [INFO]  sent %.1f MiB in %.0fs (%.1f MiB/s)\n" % (
                mb, elapsed, mb / elapsed))
            sys.stderr.flush()
            last = now
PY
    else
        warn "No pv, GNU dd status=progress, or python3; streaming with cat (no progress)."
        cat "$WIC"
    fi
}

dropbear_hint() {
    cat <<EOF

  Dropbear is not reachable as ${SSH_USER}@${BOARD_IP}:${SSH_PORT}.
  Close screen/minicom, then re-run vek385-boot-recovery.exp so it can
  log in as amd-edf and set password root. Do not power cycle.

  Manual serial (if recovery is already up):
    amd-edf login: amd-edf
    first boot: New password / Retype  ->  root
    later:      Password:              ->  root
EOF
}

disk_too_small_exit() {
    local what="$1"
    local size_h
    size_h=$(human_bytes "$DISK_BYTES")
    if $UFS_WROTE_DESCRIPTOR; then
        info "${what} is ${size_h}; that is a UFS boot LU or too small."
        reboot_recovery_then_exec
    fi
    error_exit "${what} is ${size_h}; refusing UFS boot LUs. Need >= 16 GiB (Samsung ~238 GiB)."
}

# ---------------------------------------------------------------------------
# Resolve WIC + bmap
# ---------------------------------------------------------------------------
resolve_file() {
    local given="$1"
    local base="$2"
    if [[ -z "$given" ]]; then
        echo ""
        return 0
    fi
    if [[ "$given" = /* ]]; then
        echo "$given"
    elif [[ -n "$base" && -e "$base/$given" ]]; then
        echo "$base/$given"
    elif [[ -e "$given" ]]; then
        readlink -f "$given"
    else
        echo "$given"
    fi
}

if [[ -z "$BOARD_IP" ]]; then
    echo "ERROR: --ip is required."
    echo "Run '$0 --help' for usage."
    exit 1
fi

if [[ ! "$BOARD_IP" =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
    error_exit "Refusing --ip $BOARD_IP (need IPv4 a.b.c.d)."
fi

if [[ "$BOARD_IP" == *.255 ]]; then
    error_exit "Refusing broadcast address $BOARD_IP. Use the unicast IP from vek385-boot-recovery.exp."
fi

if $SKIP_WRITE && ! $COPY_OVERLAY; then
    error_exit "Nothing to do: --skip-write and --no-overlay together."
fi

if [[ -n "$BOOT_IMAGES" && ! -d "$BOOT_IMAGES" ]]; then
    error_exit "boot-images directory not found: $BOOT_IMAGES"
fi

if [[ -n "$SCRIPTS_DIR" ]]; then
    [[ -d "$SCRIPTS_DIR" ]] || error_exit "scripts-dir not found: $SCRIPTS_DIR"
    SCRIPTS_DIR="$(cd "$SCRIPTS_DIR" && pwd)"
fi

if $COPY_OVERLAY; then
    if [[ -z "$OVERLAY_DIR" ]]; then
        [[ -n "$BOOT_IMAGES" ]] || error_exit "Need --boot-images (directory must contain overlay/{x_plus_ml.pdi,x_plus_ml.dtbo,x_plus_ml.xclbin}, plus image_processing.cfg when built). To skip overlay copy, pass --no-overlay."
        OVERLAY_DIR="$BOOT_IMAGES/overlay"
    fi
    [[ -d "$OVERLAY_DIR" ]] || error_exit "overlay/ directory not found: $OVERLAY_DIR"
    OVERLAY_DIR="$(cd "$OVERLAY_DIR" && pwd)"
    for bn in "${OVERLAY_REQUIRED[@]}"; do
        [[ -f "$OVERLAY_DIR/$bn" ]] || error_exit "missing $OVERLAY_DIR/$bn"
        OVERLAY_FILES+=("$bn")
    done
    for bn in "${OVERLAY_OPTIONAL[@]}"; do
        if [[ -f "$OVERLAY_DIR/$bn" ]]; then
            OVERLAY_FILES+=("$bn")
        else
            info "Optional $bn not in $OVERLAY_DIR (overlay without image_processing); not staged."
        fi
    done
fi

if ! $SKIP_WRITE; then
    [[ -f "$UFSCONFIG_SRC" ]] || error_exit "missing $UFSCONFIG_SRC (next to this script)."
    cfg_bytes=$(wc -c < "$UFSCONFIG_SRC")
    [[ "$cfg_bytes" -eq 230 ]] || error_exit \
        "$UFSCONFIG_SRC must be 230 bytes (got $cfg_bytes)."
fi

WIC="$(resolve_file "$WIC" "$BOOT_IMAGES")"
BMAP="$(resolve_file "$BMAP" "$BOOT_IMAGES")"

if $SKIP_WRITE; then
    WIC=""
    BMAP=""
    WIC_SIZE=0
    BMAP_SIZE=0
    USE_XZCAT=false
else
if [[ -z "$WIC" ]]; then
    [[ -n "$BOOT_IMAGES" ]] || error_exit "Pass --boot-images or --wic."
    if [[ -f "$BOOT_IMAGES/rootfs.wic.ufs.xz" ]]; then
        WIC="$BOOT_IMAGES/rootfs.wic.ufs.xz"
    elif [[ -f "$BOOT_IMAGES/rootfs.wic.ufs" ]]; then
        WIC="$BOOT_IMAGES/rootfs.wic.ufs"
    else
        shopt -s nullglob
        local_xz=( "$BOOT_IMAGES"/*.wic.ufs.xz )
        local_ufs=( "$BOOT_IMAGES"/*.wic.ufs )
        shopt -u nullglob
        if [[ ${#local_xz[@]} -eq 1 ]]; then
            WIC="${local_xz[0]}"
        elif [[ ${#local_ufs[@]} -eq 1 ]]; then
            WIC="${local_ufs[0]}"
        else
            error_exit "No rootfs.wic.ufs.xz (or .wic.ufs) in $BOOT_IMAGES"
        fi
    fi
fi

[[ -f "$WIC" ]] || error_exit "WIC image not found: $WIC"
WIC="$(readlink -f "$WIC")"

if [[ -z "$BMAP" ]]; then
    wic_dir="$(dirname "$WIC")"
    wic_base="$(basename "$WIC")"
    # rootfs.wic.ufs.xz -> rootfs.wic.ufs.bmap
    if [[ "$wic_base" == *.xz ]]; then
        cand="${wic_dir}/${wic_base%.xz}.bmap"
        if [[ -f "$cand" ]]; then
            BMAP="$cand"
        fi
    fi
    if [[ -z "$BMAP" && -f "$wic_dir/rootfs.wic.ufs.bmap" ]]; then
        BMAP="$wic_dir/rootfs.wic.ufs.bmap"
    fi
    if [[ -z "$BMAP" && -n "$BOOT_IMAGES" && -f "$BOOT_IMAGES/rootfs.wic.ufs.bmap" ]]; then
        BMAP="$BOOT_IMAGES/rootfs.wic.ufs.bmap"
    fi
fi

[[ -n "$BMAP" && -f "$BMAP" ]] || error_exit "bmap file not found (pass --bmap). Needed for bmap-writer."
BMAP="$(readlink -f "$BMAP")"

WIC_SIZE=$(stat -c %s "$WIC")
BMAP_SIZE=$(stat -c %s "$BMAP")

USE_XZCAT=false
case "$WIC" in
    *.xz) USE_XZCAT=true ;;
esac
fi

# ---------------------------------------------------------------------------
# Log + banner
# ---------------------------------------------------------------------------
mkdir -p "$(dirname "$LOG_FILE")"
: > "$LOG_FILE"

trap cleanup_all EXIT
trap 'cleanup_all; echo ""; warn "Interrupted. UFS may be partially written; do not power cycle. Re-run this script."; exit 130' INT
trap 'cleanup_all; warn "Terminated."; exit 143' TERM
echo "" | tee -a "$LOG_FILE"
echo "========================================================================" | tee -a "$LOG_FILE"
echo "  VEK385 UFS WIC Flash (SSH stream)" | tee -a "$LOG_FILE"
echo "  Same write as Image Recovery CGI; no RAM copy, no fw_setenv" | tee -a "$LOG_FILE"
echo "========================================================================" | tee -a "$LOG_FILE"
echo "" | tee -a "$LOG_FILE"
echo "  Board IP:     $BOARD_IP" | tee -a "$LOG_FILE"
echo "  SSH:          ${SSH_USER}@${BOARD_IP}:${SSH_PORT}" | tee -a "$LOG_FILE"
if $SKIP_WRITE; then
    echo "  WIC:          (skipped --skip-write)" | tee -a "$LOG_FILE"
    echo "  UFS config:   (skipped --skip-write)" | tee -a "$LOG_FILE"
else
    echo "  WIC:          $WIC  ($(human_bytes "$WIC_SIZE"))" | tee -a "$LOG_FILE"
    echo "  BMAP:         $BMAP  ($(human_bytes "$BMAP_SIZE"))" | tee -a "$LOG_FILE"
    echo "  UFS config:   $UFSCONFIG_SRC" | tee -a "$LOG_FILE"
fi
if $COPY_OVERLAY; then
    echo "  Overlay:      $OVERLAY_DIR" | tee -a "$LOG_FILE"
    echo "  Overlay files: ${OVERLAY_FILES[*]}" | tee -a "$LOG_FILE"
else
    echo "  Overlay:      (skipped --no-overlay)" | tee -a "$LOG_FILE"
fi
echo "  Log file:     $LOG_FILE" | tee -a "$LOG_FILE"
if $DRY_RUN; then
    echo "  Mode:         DRY RUN (no write)" | tee -a "$LOG_FILE"
fi
if $SKIP_WRITE; then
    echo "  Mode:         SKIP WRITE (overlay on ESP only)" | tee -a "$LOG_FILE"
fi
echo "" | tee -a "$LOG_FILE"

command -v ssh >/dev/null 2>&1 || error_exit "ssh not found."

step "Connecting"
start_ssh_master
info "SSH control master up"

# ---------------------------------------------------------------------------
# Preflight  :8080 + SSH
# ---------------------------------------------------------------------------
step "Preflight"

HTTPD_OK=false
if command -v curl >/dev/null 2>&1; then
    if curl -sf --max-time 8 "http://${BOARD_IP}:8080/" >/dev/null 2>&1; then
        info "Image Recovery httpd is up at http://${BOARD_IP}:8080"
        HTTPD_OK=true
    else
        warn "http://${BOARD_IP}:8080 did not respond. SSH can still flash if dropbear is up."
    fi
else
    warn "curl not found; skipping httpd check."
fi

root_probe=$(ssh_root_cmd 'whoami; echo ROOT_OK' 2>>"$LOG_FILE" || true)
if ! grep -q ROOT_OK <<<"$root_probe"; then
    error_exit "SSH is up as ${SSH_USER}, but sudo to root failed.\n           Need password root (set by vek385-boot-recovery.exp). Last output: ${root_probe:-none}"
fi
info "SSH as ${SSH_USER}, sudo to root: OK"

if ! $SKIP_WRITE; then
    if ! ssh_root_cmd 'command -v bmap-writer >/dev/null && command -v xzcat >/dev/null && echo TOOLS_OK' 2>>"$LOG_FILE" | grep -q TOOLS_OK; then
        error_exit "Board is missing bmap-writer or xzcat. This is not Image Recovery Linux."
    fi
    info "Remote bmap-writer and xzcat found."
    if $DRY_RUN; then
        configure_ufs_on_recovery true
    else
        configure_ufs_on_recovery false
    fi
fi

# ---------------------------------------------------------------------------
# Pick the large UFS LU (never 4 MiB boot LUs)
# ---------------------------------------------------------------------------
step "Selecting disk"

CAND_DEV=()
CAND_BYTES=()
SMALL_DEV=""
SMALL_BYTES=-1

add_candidate() {
    local dev="$1"
    local bytes="$2"
    local i
    is_whole_disk "$dev" || return 0
    if (( bytes < MIN_DISK_BYTES )); then
        if (( bytes > SMALL_BYTES )); then
            SMALL_BYTES=$bytes
            SMALL_DEV=$dev
        fi
        return 0
    fi
    if ((${#CAND_DEV[@]} > 0)); then
        for i in "${!CAND_DEV[@]}"; do
            if [[ "${CAND_DEV[$i]}" == "$dev" ]]; then
                return 0
            fi
        done
    fi
    CAND_DEV+=("$dev")
    CAND_BYTES+=("$bytes")
}

DISK_BYTES=""

if [[ -z "$DEVICE" ]]; then
    sysfs=$(ssh_root_cmd 'for d in /sys/block/sd*; do
        [ -e "$d/size" ] || continue
        n=$(basename "$d")
        rem=$(cat "$d/removable" 2>/dev/null || echo 1)
        [ "$rem" = "0" ] || continue
        sz=$(cat "$d/size")
        echo "$n $sz"
    done' 2>>"$LOG_FILE" || true)
    while read -r n sectors; do
        [[ -n "$n" && -n "$sectors" ]] || continue
        [[ "$n" =~ ^sd[a-z]$ ]] || continue
        bytes=$((sectors * 512))
        info "sysfs /dev/$n  $(human_bytes "$bytes")"
        add_candidate "/dev/$n" "$bytes"
    done <<< "$sysfs"
fi

if [[ -n "$DEVICE" ]]; then
    is_whole_disk "$DEVICE" || error_exit "Refusing $DEVICE. Pass a whole disk (/dev/sda), never a partition."
    node="${DEVICE#/dev/}"
    sectors=$(ssh_root_cmd "cat /sys/block/${node}/size" 2>>"$LOG_FILE" || true)
    [[ -n "$sectors" ]] || error_exit "$DEVICE is not present on the board."
    DISK_BYTES=$((sectors * 512))
    (( DISK_BYTES >= MIN_DISK_BYTES )) || disk_too_small_exit "$DEVICE"
    info "Using --device $DEVICE ($(human_bytes "$DISK_BYTES"))"
else
    n_cand=${#CAND_DEV[@]}
    if (( n_cand == 1 )); then
        DEVICE="${CAND_DEV[0]}"
        DISK_BYTES="${CAND_BYTES[0]}"
        info "Auto-selected $DEVICE ($(human_bytes "$DISK_BYTES"))"
    elif (( n_cand > 1 )); then
        listing=""
        for i in "${!CAND_DEV[@]}"; do
            listing+="\n           ${CAND_DEV[$i]} $(human_bytes "${CAND_BYTES[$i]}")"
        done
        error_exit "More than one non-removable disk >= 16 GiB; pass --device.${listing}\n           USB-SATA bridges and enclosures often report removable=0."
    elif $DRY_RUN && $LU0_DISABLED; then
        info "LU0 is disabled, so no LU is enumerated until the descriptor is written and Image Recovery is rebooted."
        info "Re-run without --dry-run. After the write, this script reboots Image Recovery and starts vek385-boot-recovery.exp."
    elif $UFS_WROTE_DESCRIPTOR; then
        if [[ -n "$SMALL_DEV" ]]; then
            DISK_BYTES="$SMALL_BYTES"
            disk_too_small_exit "Largest disk $SMALL_DEV"
        fi
        reboot_recovery_then_exec
    elif [[ -n "$SMALL_DEV" ]]; then
        DISK_BYTES="$SMALL_BYTES"
        disk_too_small_exit "Largest disk $SMALL_DEV"
    else
        error_exit "No SCSI disk found. Is UFS probed in recovery?"
    fi
fi

if ! $SKIP_WRITE && [[ -n "${DEVICE:-}" ]]; then
    if $USE_XZCAT; then
        REMOTE_CMD="xzcat | bmap-writer - ${REMOTE_BMAP} ${DEVICE}"
    else
        REMOTE_CMD="bmap-writer - ${REMOTE_BMAP} ${DEVICE}"
    fi
    info "Remote write: $REMOTE_CMD"
fi

if $DRY_RUN; then
    step "Dry run complete (no write)"
    echo "" | tee -a "$LOG_FILE"
    if ! $SKIP_WRITE; then
        if [[ -n "${DEVICE:-}" ]]; then
            echo "  Would stream:  $WIC" | tee -a "$LOG_FILE"
            echo "  Would copy:    $BMAP -> ${SSH_USER}@${BOARD_IP}:${REMOTE_BMAP}" | tee -a "$LOG_FILE"
            echo "  Would unmount: ${DEVICE}*" | tee -a "$LOG_FILE"
            echo "  Would run:     ${REMOTE_CMD}" | tee -a "$LOG_FILE"
        else
            echo "  Would skip WIC write: LU0 is disabled; no LU is enumerated until the descriptor is written and Image Recovery is rebooted." | tee -a "$LOG_FILE"
            print_would_run_recovery
            echo "  Re-run without --dry-run." | tee -a "$LOG_FILE"
        fi
    else
        echo "  Would skip:    UFS descriptor write and bmap-writer (--skip-write)" | tee -a "$LOG_FILE"
    fi
    if $COPY_OVERLAY && [[ -n "${DEVICE:-}" ]]; then
        echo "  Would overlay: $OVERLAY_DIR -> ESP vfat:/overlay (${OVERLAY_FILES[*]})" | tee -a "$LOG_FILE"
        if [[ -n "$SCRIPTS_DIR" ]]; then
            echo "  Would scripts: $SCRIPTS_DIR/{setup_overlay.sh,runtime_env.sh}" | tee -a "$LOG_FILE"
        fi
    fi
    echo "" | tee -a "$LOG_FILE"
    echo "  Dry run -- nothing was written. Re-run without --dry-run." | tee -a "$LOG_FILE"
    echo "" | tee -a "$LOG_FILE"
    exit 0
fi

# ---------------------------------------------------------------------------
# bmap + unmount + bmap-writer (skipped with --skip-write)
# ---------------------------------------------------------------------------
if ! $SKIP_WRITE; then
    step "Copying bmap"

    ssh_root_stream "cat > ${REMOTE_BMAP}" < "$BMAP" || error_exit "Failed to copy bmap over SSH."
    remote_bmap_sz=$(ssh_root_cmd "wc -c < ${REMOTE_BMAP}" | tr -dc '0-9')
    [[ "$remote_bmap_sz" == "$BMAP_SIZE" ]] || error_exit \
        "Remote bmap size $remote_bmap_sz != local $BMAP_SIZE.\n           Do not power cycle. Re-run this script."
    info "bmap on board: ${REMOTE_BMAP} ($remote_bmap_sz bytes)"

    step "Unmounting"

    ssh_root_cmd "for p in ${DEVICE}*; do
        if grep -q \"^\$p \" /proc/mounts 2>/dev/null; then
            umount \"\$p\" 2>/dev/null || umount -l \"\$p\" 2>/dev/null || true
        fi
    done
    if grep -q \"^${DEVICE} \" /proc/mounts 2>/dev/null; then
        umount ${DEVICE} 2>/dev/null || umount -l ${DEVICE} 2>/dev/null || true
    fi
    echo UNMOUNT_DONE" 2>>"$LOG_FILE" | grep -q UNMOUNT_DONE \
        || error_exit "Unmount step failed."
    info "Partitions unmounted (if any were mounted)."

    step "Writing UFS"
    info "Streaming $(human_bytes "$WIC_SIZE") to $DEVICE via ${REMOTE_CMD}"
    info "This can take many minutes. Progress can pause for several seconds. Do not power cycle, reboot, or close this SSH."

    set +e
    {
        printf '%s\n' "$SSH_PASS"
        stream_wic_to_stdout 2> >(tee -a "$LOG_FILE" >&2)
    } | ssh_root_bulk "$REMOTE_CMD" 2> >(tee -a "$LOG_FILE" >&2)
    pipe=(${PIPESTATUS[@]})
    set -e
    stream_rc="${pipe[0]:-1}"
    ssh_rc="${pipe[1]:-1}"

    if [[ "$stream_rc" -ne 0 ]]; then
        error_exit "Host WIC stream failed (exit $stream_rc). UFS may be partial; do not power cycle. Fix and re-run."
    fi
    if [[ "$ssh_rc" -ne 0 ]]; then
        error_exit "bmap-writer failed (exit $ssh_rc). UFS may be partial; do not power cycle. Fix and re-run."
    fi

    ssh_root_cmd "rm -f ${REMOTE_BMAP}" 2>>"$LOG_FILE" || true
    info "bmap-writer finished on $DEVICE"
else
    info "Skipping UFS descriptor write and WIC write (--skip-write)."
fi

if $COPY_OVERLAY; then
    provision_overlay
fi

step "UFS flash complete"
echo "" | tee -a "$LOG_FILE"
echo "  Target:   $DEVICE" | tee -a "$LOG_FILE"
if ! $SKIP_WRITE; then
    echo "  Image:    $WIC" | tee -a "$LOG_FILE"
fi
if $COPY_OVERLAY; then
    echo "  Overlay:  $OVERLAY_STAGED_ON (${OVERLAY_FILES[*]})" | tee -a "$LOG_FILE"
fi
echo "  Log file: $LOG_FILE" | tee -a "$LOG_FILE"
echo "" | tee -a "$LOG_FILE"
print_next_ospi_boot
echo "" | tee -a "$LOG_FILE"

exit 0
