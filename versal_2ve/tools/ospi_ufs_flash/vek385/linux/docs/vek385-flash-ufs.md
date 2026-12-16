# vek385-flash-ufs.sh -- Unattended WIC write to VEK385 UFS

VEK385-only. Board must already be in Image Recovery with a unicast IP (`vek385-boot-recovery.exp`). The script:

1. Writes [`ufsconfig_256gb`](../ufsconfig_256gb) if LU0 is disabled (same `ufs-utils desc` steps as Yocto `configure_ufs.sh`). If no large LU is visible after that write, the script reboots Image Recovery (not a power cycle) and execs [`vek385-boot-recovery.exp`](vek385-boot-recovery.md) so serial login and IP can be captured again.
2. Streams `rootfs.wic.ufs.xz` over SSH into `xzcat | bmap-writer` (same pipe as the Image Recovery web GUI)
3. Copies the overlay files onto the ESP VFAT partition (`/overlay/`)

Then run [`vek385-modeset-ospi.exp`](vek385-modeset-ospi.md) (do not power cycle). Attach serial **before** that script so you can watch the reset. Do not stop autoboot. Production `vek385-setup.service` copies `FAT32:/overlay` → `/overlay` and programs the PL.

It does **not** copy the WIC into recovery RAM, does not call `fw_setenv`, and does not upload Boot Image. Do not use it on VEK385.

## Prerequisites

`ssh` and `expect`. Do not install `sshpass`. Login is **amd-edf** / **root** (set by `vek385-boot-recovery.exp`). expect types the SSH password once into a ControlMaster; later commands reuse that socket. Remote work runs as root via `sudo`.

**Hardware / firmware:**
- VEK385 (`xc2ve3858`) still in Image Recovery from `vek385-boot-recovery.exp`
- Unicast IPv4 printed by that script (not `*.255`)
- dropbear listening (it is packaged in `image-recovery-tiny-initramfs`)
- Ethernet path from the lab host to the board
- `ufsconfig_256gb` next to this script (230 bytes; not needed with `--skip-write`)
- `rootfs.wic.ufs.xz` and `rootfs.wic.ufs.bmap` from the same `boot_images` drop used for OSPI (not needed with `--skip-write`)
- `boot_images/overlay/` with these files (not needed with `--no-overlay`):
  - `x_plus_ml.pdi`
  - `x_plus_ml.dtbo`
  - `x_plus_ml.xclbin`
  - `image_processing.cfg`: optional. Present only when the overlay links the
    image_processing PL kernel; staged when present, skipped (and any stale
    copy removed from the ESP) when absent.

Do **not** power cycle between recovery boot and this script. A power cycle clears `BOOT_MODE_USER` and `PMC_MULTI_BOOT`; Image Selector then returns to OSPI from offset 0. After a power cycle, start again from recovery (or OSPI if NOR is blank); do not resume a half-finished step.

## Usage

```
Usage: vek385-flash-ufs.sh --ip <addr> --boot-images <path> [options]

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
```

Exit 0 is a successful write and/or overlay copy. Exit 1 is preflight or write failure. Exit 3 means onboard UFS is enabled and configured, but `vek385-boot-recovery.exp` could not be started — run the printed `Next:` command, then continue the WIC write with the new IP. If recovery.exp is started, this process is replaced and that script's 0/1/2 apply. Exit 130 is Ctrl-C (UFS may be partial; do not power cycle; re-run). `--vivado-dir` is a suggestion for the recovery handoff (else `VIVADO_INSTALL_DIR`, else `./vek385-flash.handoff`); it is not a silent default.

`--no-overlay` is real: the WIC is still written, overlay files are not copied. Without that flag, `--boot-images` must contain `overlay/{x_plus_ml.pdi,x_plus_ml.dtbo,x_plus_ml.xclbin}`; `image_processing.cfg` is copied when present.

### Examples

```bash
# Dry run -- files, SSH, LU state, chosen /dev/sdX, no write
./vek385-flash-ufs.sh \
  --ip 10.10.7.9 \
  --boot-images /path/to/boot_images \
  --dry-run

# Full write: descriptor if needed, WIC, overlay on ESP
./vek385-flash-ufs.sh \
  --ip 10.10.7.9 \
  --boot-images /path/to/boot_images

# Overlay only (WIC already on UFS, board still in recovery)
./vek385-flash-ufs.sh \
  --ip 10.10.7.9 \
  --boot-images /path/to/boot_images \
  --skip-write
```

`--skip-write` is the path after a WIC write that already finished: overlay on ESP only, no second `bmap-writer`, no descriptor write.

## How it maps to the web GUI

Ethernet Recovery in the browser is three POSTs to `cgi-bin/upload_wicimage.sh`:

1. `X-Upload-Type: main` — copy the xz into `cgi-bin/` (initramfs RAM)
2. `X-Upload-Type: bmap` — copy the bmap the same way
3. `X-Upload-Type: flash` + `X-Target-Device` — unmount, then:

```sh
xzcat "$main_file" | bmap-writer - "$bmap_to_use" "$real_dev"
```

This script runs that last pipe. It also writes `ufsconfig_256gb` first if LU0 is disabled, then copies overlay binaries onto the ESP (the host-side equivalent of the Windows SD overlay drop).

```
         Host                                   Board (recovery Linux)
         ────                                   ─────────────────────
         SSH ControlMaster (amd-edf / root)
         curl :8080, sudo whoami
         ufs-utils desc -t 1; write ufsconfig_256gb if LU0 off
         sysfs                                  exactly one non-removable /dev/sdX >= 16 GiB, else --device
         cat bmap | ssh cat > /tmp/...bmap
         ssh umount ${dev}*
         stream xz (pv / dd / python) | ssh 'xzcat | bmap-writer - bmap dev'
         mount VFAT ESP on that disk, copy overlay files to /overlay/
         umount. Do not write /etc from recovery.
```

`--device` must be a whole disk (`/dev/sda`), never `sda1` / `sda3`. The GUI dropdown also lists the ~4 MiB UFS boot LUs; this script refuses anything smaller than 16 GiB. Removable USB disks are skipped. Auto-select runs only when sysfs shows exactly one non-removable `sd[a-z]` disk >= 16 GiB; two or more (including USB-SATA bridges that report `removable=0`) require `--device`. `mmcblk` is not a candidate.

If this script enables onboard UFS and no disk >= 16 GiB is visible yet, it reboots Image Recovery (**do not power cycle**) and execs `vek385-boot-recovery.exp` (advanced `--continue-ufs-flash`; do not pass that flag yourself). Image Recovery is a ramdisk, so the `amd-edf` password does not survive that reboot and SSH will not come back; recovery.exp logs in on serial and prints the (possibly new) IP. Continue the WIC write with that IP (same script). recovery.exp still issues PMC `rst` (a second reboot); that is expected. Do not power cycle. Close serial before the handoff. If Vivado cannot be resolved (`--vivado-dir`, `VIVADO_INSTALL_DIR`, or `./vek385-flash.handoff`), the script exits 3 and prints `Next:` for recovery.exp instead of starting it.

That recovery footer is:

```
  Onboard UFS is enabled and configured.
  Continue the WIC write (same script, new IP). Do not power cycle.
  Next:
    /path/to/vek385-flash-ufs.sh \
      --ip 10.10.7.9 \
      --boot-images /path/to/boot_images
  Confirm these paths before running.
```

ESP is located with `blkid` on the selected disk only (`LABEL=esp` is matched with BusyBox `awk` `tolower()`, not gawk `IGNORECASE`). Overlay is not staged onto a VFAT USB stick.

## Overlay

Recovery cannot mount ext4 `/etc`. The overlay files go on **ESP VFAT** `overlay/` (partition 1). Production `setup_overlay.sh` (from the WIC, started by `vek385-setup.service`) copies `FAT32:/overlay` → `/overlay` on boot, then `fpgautil`.

| Host path | On UFS (recovery) | After production `setup_overlay.sh` |
|---|---|---|
| `boot_images/overlay/x_plus_ml.pdi` | ESP `/overlay/x_plus_ml.pdi` | `/overlay/x_plus_ml.pdi` |
| `boot_images/overlay/x_plus_ml.dtbo` | ESP `/overlay/x_plus_ml.dtbo` | `/overlay/x_plus_ml.dtbo` |
| `boot_images/overlay/x_plus_ml.xclbin` | ESP `/overlay/x_plus_ml.xclbin` | `/overlay/x_plus_ml.xclbin` |
| `boot_images/overlay/image_processing.cfg` (optional) | ESP `/overlay/image_processing.cfg` | `/overlay/image_processing.cfg` |

The WIC already has Yocto `vek385-board-setup`: `/overlay/setup_overlay.sh`, `/overlay/runtime_env.sh`, and `vek385-setup.service`. Overlay **binaries** are not in the rootfs.

`--scripts-dir` copies `setup_overlay.sh` and `runtime_env.sh` onto the same FAT `overlay/` (those overwrite the WIC copies after OSPI + UFS boot).

## UFS descriptor

`ufsconfig_256gb` is the 230-byte Configuration Descriptor from [IPS-SSW/Vitis-AI-Telluride#1169](https://gitenterprise.xilinx.com/IPS-SSW/Vitis-AI-Telluride/pull/1169). The script copies it to `/tmp` on the board and runs the same check/write as Yocto `configure_ufs.sh`:

```
ufs-utils desc -t 1 -p /dev/bsg/ufs-bsg0
# if Config 0 Unit bLUEnable is 0x1 / 0x01 / 1: skip
# else: ufs-utils desc -t 1 -w /tmp/ufsconfig_256gb -p /dev/bsg/ufs-bsg0
```

Skipped with `--skip-write`. Dry-run reads and prints LU state, does not write, and does not reboot. If LU0 is disabled, dry-run continues to `Dry run complete` even when no SCSI disk is enumerated, and prints that it would reboot Image Recovery and run `vek385-boot-recovery.exp`.

Image Recovery must have `ufs-utils` and `/dev/bsg/ufs-bsg0`. If either is missing, the script exits 1.

## Write progress

The host send is visible so the long xz stream does not look stuck:

1. `pv -pterb -i 1 -s <bytes>` if `pv` is on PATH
2. else GNU `dd if=WIC bs=4M status=progress`
3. else Python: MiB + elapsed on stderr every 2s

Remote `xzcat | bmap-writer` can pause for several seconds (sparse regions / TCP window). That is expected; do not treat it as a hang.

Remote stderr from `bmap-writer` is teed into the log.

## What this script will not do

| GUI / CGI action | Why it is skipped |
|---|---|
| Copy xz into `cgi-bin/` | Recovery RAM cannot hold an ~8 GiB WIC; busybox httpd treats oversized POST as `FILE_TOO_LARGE` |
| `fw_setenv BOOT_ORDER "A B"` | VEK385 is OSPI-primary, not A/B MMC |
| `upload_bootbin.sh` | OSPI already holds firmware from `vek385-flash-ospi.exp` |
| `reboot` after a successful WIC write / power cycle | Leaves recovery. Next is `vek385-modeset-ospi.exp`. A Linux reboot *is* issued if the descriptor was written and no large LU is visible yet. |
| `fpgautil` | Runs on production via `setup_overlay.sh`, not from recovery |

If dropbear is not listening, the script prints a serial login hint and exits 1 (it does not type on serial).

## After the script

Do not power cycle. The script prints:

```
  Attach serial now and leave it running:
    screen /dev/ttyUSB1 115200
  Do not power cycle.
  Next:
    /path/to/vek385-modeset-ospi.exp \
      --vivado-dir /tools/Xilinx/Vivado/2026.1
  Confirm these paths before running.
```

`--dry-run` does **not** print that next-step command. `--vivado-dir` on that footer comes from `./vek385-flash.handoff` (a suggestion from the last OSPI run in this directory). If the file is missing or that Vivado path is gone, the line prints `VIVADO_INSTALL_DIR`. The screen device is `serial_port` from the same file, else `/dev/ttyUSB1`.

See [`vek385-modeset-ospi.md`](vek385-modeset-ospi.md). After that boot, production `vek385-setup.service` copies the ESP overlay and programs the PL. Linux root is the large Samsung LU (~238 GiB, 4096-byte sectors).

## Error handling

| Scenario | Behavior |
|---|---|
| Broadcast `*.255` IP | Exit 1 |
| httpd down, SSH up | Warn; continue |
| SSH / dropbear down | Print dropbear hint; exit 1 |
| Missing `bmap-writer` / `xzcat` | Exit 1 (not recovery Linux); skipped with `--skip-write` |
| Missing `ufs-utils` or `/dev/bsg/ufs-bsg0` | Exit 1; skipped with `--skip-write` |
| Descriptor write, no SCSI disk | Reboot Image Recovery (not a power cycle), then exec `vek385-boot-recovery.exp`. Continue the WIC write with the printed IP. Exit 3 only if recovery.exp could not be started. |
| Descriptor write, disk still below 16 GiB | Same reboot + recovery.exp handoff as no SCSI disk |
| More than one non-removable disk >= 16 GiB | Exit 1; pass `--device` |
| Disk below 16 GiB or a partition | Exit 1 |
| Missing overlay pdi/dtbo/xclbin/cfg | Exit 1 (unless `--no-overlay`) |
| No VFAT ESP on the selected disk | Exit 1; do not power cycle |
| Remote bmap size != local | Exit 1. Do not power cycle; re-run. |
| `bmap-writer` non-zero | Exit 1; do not power cycle; re-run |
| Ctrl-C | Exit 130; remote `bmap-writer` is signalled; do not power cycle; re-run |

## Log file

```
./vek385-flash-ufs_<timestamp>.log
```

Override with `--log-file`.
