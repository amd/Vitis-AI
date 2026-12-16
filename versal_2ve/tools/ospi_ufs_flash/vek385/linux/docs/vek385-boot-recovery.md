# vek385-boot-recovery.exp -- Enter Image Recovery and capture IP

VEK385-only. After OSPI is programmed, this script enters Image Recovery over xsdb (no FWUEN button, no Enter) and captures the board address for `http://<ip>:8080`.

It does **not** write UFS. After the banner it logs in as **amd-edf** and sets that password to `root`. Do not use it on VEK385. `vek385-flash-ufs.sh` may exec this script after onboard UFS is enabled (Image Recovery is a ramdisk; the amd-edf password does not survive reboot). Close serial before that handoff.

## Prerequisites

```bash
sudo apt install expect
```

Vivado 2026.1 (or Vivado Lab) for `xsdb`. Source path via `--vivado-dir` or `VIVADO_INSTALL_DIR`.

**Hardware / firmware:**
- VEK385 (`xc2ve3858`) powered on, USB JTAG + serial connected
- OSPI already programmed with a recovery PDI at `0xE0000` (`vek385-flash-ospi.exp`)
- Ethernet connected if you expect DHCP
- Serial console not held by another session (any user)

Do not run `zboard` and xsdb at the same time. Do not power cycle after OSPI flash before this script. After a power cycle, start again from recovery (or OSPI if NOR is blank); do not resume a half-finished step.

## Usage

```
Usage: vek385-boot-recovery.exp --vivado-dir <path> [options]

Required:
  --vivado-dir <path>    Vivado installation directory
                         (or set VIVADO_INSTALL_DIR env var)

Options:
  --serial-port <dev>    Serial port device (default: auto-detect)
  --xsdb-port <port>     XSDB port number (default: 3121)
  --log-file <path>      Log file path (default: ./vek385-boot-recovery_<timestamp>.log)
  --dry-run              Validate paths and settings without touching hardware
  --help                 Show this help message

Advanced (do not pass this yourself):
  --continue-ufs-flash   Added by vek385-flash-ufs.sh when onboard UFS
                         is already enabled. Changes the Next: footer
                         only. Same recovery steps as a normal run.
```

`--help` exits 0. Unknown options and missing `--vivado-dir` exit 1.

Exit codes:

| Code | Meaning |
|---|---|
| 0 | Recovery up and a unicast IPv4 was parsed |
| 1 | Failed to enter recovery or login |
| 2 | Recovery up, no unicast IP |
| 130 | Interrupted (SIGINT) |
| 143 | Terminated (SIGTERM) |

```bash
./vek385-boot-recovery.exp \
  --vivado-dir /tools/Xilinx/Vivado/2026.1 \
  --serial-port /dev/ttyUSB1
```

## How it works

```
         Host                                   Board (VEK385)
Step 1   open serial 115200
Step 2   xsdb connect; set port <port>, target *xc2ve3858*
         mwr BOOT_MODE_USER 0x8100              OSPI alt boot until a power cycle
         mwr PMC_MULTI_BOOT 0x1C                recovery PDI at 0xE0000
         target name == PMC; rst
Step 3   serial  ←  MULTIBOOT: 0x1C, recovery banner + IP
Step 4   login amd-edf, set password root
         exit xsdb (no reset)                   leave recovery running
```

The script does **not** run XSDB `targets`. PMC is selected with `{name == "PMC"}` so ASU descriptions that mention PMC cannot match. XSDB errors are matched at line start (`error:`).

### Pre-flight

1. Locate `settings64.sh`
2. Auto-detect serial: `udevadm` `ID_MODEL` matching `2VE3588` / `VEK385` / `RAVE-2` on USB interface `01`. Fallback: unique FTDI vendor `0403` interface `01`
3. Fail if the port is in use: `fuser` (same user) plus `ps` command lines that name this device (any user)
4. `--dry-run` prints the summary and exits without a log file

If `open` of the serial port fails with busy/permission, close the other session (any user) and rerun.

### Enter Image Recovery

```
mwr 0xf1260200 0x8100
mrd 0xf1260200                 # Use_Alt + OSPI in [15:12]; readback may be 0x8108
mwr 0xf1110004 0x1C
mrd 0xf1110004                 # expect 0000001C (case-insensitive)
target -set -filter {name == "PMC"}
rst
```

Accepted `BOOT_MODE_USER` readback: `0x8100` or `0x8108` (Use_Alt and OSPI in bits [15:12]). `0x0108` is rejected. A failed MultiBoot write says rerun this script; do not power cycle.

### Serial capture and login

Wait up to 180s for the Image Recovery banner. If the banner arrives before DHCP, the script waits up to 15s more for `udhcpc`. After login it can also run `ip -4 -o addr show` if still no address. `MULTIBOOT: 0x2B8` or `0x2B0` plus `versal2>` means OSPI + UFS boot — exit 1.

Then sign in as **amd-edf**. First login sets the password to `root`; later logins use `root`. Banner `#` lines are not a shell prompt. Broadcast `*.255`, loopback, link-local, and multicast addresses are treated as missing IP.

## After the script

Do not power cycle. **Exit 0** — unicast IP captured:

```
  Image Recovery is up
  http://10.10.7.9:8080
  user: amd-edf  password: root
  Log: /path/to/log

  Do not power cycle.
  Next:
    /path/to/vek385-flash-ufs.sh \
      --ip 10.10.7.9 \
      --boot-images /path/to/boot_images
  Confirm these paths before running.
```

`--boot-images` in that footer comes from `./vek385-flash.handoff` (written by a successful `vek385-flash-ospi.exp` in this directory). It is a suggestion from the last OSPI run, not a silent default. If the file is missing or that directory is gone, the line prints `BOOT_IMAGES`.

See [`vek385-flash-ufs.md`](vek385-flash-ufs.md).

### Advanced

Do not pass `--continue-ufs-flash` yourself. `vek385-flash-ufs.sh` adds it when onboard UFS is already enabled. Recovery steps are unchanged; only the `Next:` preamble differs:

```
  Onboard UFS is enabled and configured.
  Continue the WIC write (same script, new IP). Do not power cycle.
  Next:
    /path/to/vek385-flash-ufs.sh \
      --ip 10.10.7.9 \
      --boot-images /path/to/boot_images
  Confirm these paths before running.
```

**Exit 2** — recovery is up and `amd-edf` / `root` is already set. Serial is closed so you can attach:

```
  Image Recovery is up (no unicast IP)
  user: amd-edf  password: root
  Log: /path/to/log

  1. Connect:  screen /dev/ttyUSB1 115200
     Login:    amd-edf / root
  2. Assign a static IP:
     https://vitisai.docs.amd.com/projects/gen2/en/latest/docs/appendix/UFS_boot_flow.html#step-2-launch-image-recovery-web-interface

  Do not power cycle.
  Next:
    /path/to/vek385-flash-ufs.sh \
      --ip BOARD_IP \
      --boot-images BOOT_IMAGES
```

## Errors

| Scenario | What to do |
|---|---|
| Serial in use or `open` busy | Close screen/minicom/other sessions on that port (any user) |
| No JTAG target / cannot connect | Power, USB/JTAG cable |
| JTAG memory access failed | Power-cycle, wait for serial activity, rerun |
| OSPI/MultiBoot write failed | Rerun this script; do not power cycle |
| OSPI + UFS MULTIBOOT `0x2B8` / `0x2B0` | Run this script without power-cycling after OSPI flash |
| No recovery banner | Close other serial sessions; confirm `--serial-port` |
| Banner, no unicast IP | Exit 2; screen + static IP doc, then `vek385-flash-ufs.sh` |
| Ctrl-C | Closes XSDB and serial; does not reset the board |

## Log file

Default: `./vek385-boot-recovery_<timestamp>.log`. Override with `--log-file`. Sanitized on exit (strip `\r`, ANSI, backspace). Not created on `--dry-run`.
