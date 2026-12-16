# vek385-flash-ospi.exp -- Unattended VEK385 OSPI Flash

VEK385-only. Programs the 128 MiB OSPI image with no Enter prompt and no boot-mode jumper change. The script writes `BOOT_MODE_USER`, issues one `dev reset`, downloads `BOOT.bin`, waits for `versal2>`, and writes NOR.

Do not use this on VEK385.

This script does not enter Image Recovery and does not program UFS.

## Prerequisites

```bash
sudo apt install expect
```

Vivado 2026.1 must already be installed (provides XSDB).

**Hardware:** VEK385 (`xc2ve3858`) powered on, USB JTAG + serial connected. Close other serial sessions on the console port (any user on the host).

## Usage

```
Usage: vek385-flash-ospi.exp --vivado-dir <path> --boot-images <path> [options]

Required:
  --vivado-dir <path>    Vivado installation directory
                         (or set VIVADO_INSTALL_DIR env var)
  --boot-images <path>   Path to boot_images directory

Options:
  --serial-port <dev>    Serial port device (default: auto-detect)
  --xsdb-port <port>     XSDB port number (default: 3121)
  --ospi-image <file>    OSPI image filename (default: auto-detect *ospi*.bin)
  --boot-bin <file>      Boot binary filename (default: BOOT.bin)
  --log-file <path>      Log file path (default: ./vek385-flash-ospi_<timestamp>.log)
  --dry-run              Validate paths and settings without touching hardware
  --help                 Show this help message
```

`--help` exits 0. Unknown options and missing required arguments exit 1. Exit 130 is SIGINT, 143 is SIGTERM.

```bash
./vek385-flash-ospi.exp \
  --vivado-dir /tools/Xilinx/Vivado/2026.1 \
  --boot-images /path/to/boot_images \
  --dry-run

./vek385-flash-ospi.exp \
  --vivado-dir /tools/Xilinx/Vivado/2026.1 \
  --boot-images /path/to/boot_images \
  --serial-port /dev/ttyUSB1
```

`--dry-run` does not create or truncate the log file.

## How it works

Two channels: XSDB (JTAG) for `BOOT.bin` and the OSPI image, serial for U-Boot `sf probe` / `sf erase` / `sf write`. Do not run `zboard` at the same time. The script never runs XSDB `targets`; it selects `*xc2ve3858*` only.

```
         Host                                 Board (VEK385)
         pre-flight (paths, exactly 128 MiB, serial not in use)
Step 1   open serial 115200
Step 2   xsdb connect; set port <port>
         mwr BOOT_MODE_USER 0x0100              JTAG alt boot (jumpers ignored)
         dev reset (always, once)
         jtag_status: BOOT MODE 0, SBI JTAG ENABLED 1
         dev p BOOT.bin
Step 3   serial  ←  versal2>
Step 4   dow -data ospi.bin → DDR @ 0x20000000
Step 5   sf probe / sf erase 0x0 0x08000000 / sf write
         exit
```

`BOOT_MODE_USER` (`0xF1260200`) overrides the MODE pins until a power cycle. It survives `dev reset`. Jumpers are not read or changed.

### Pre-flight

1. Validate `--vivado-dir` and `--boot-images`
2. Auto-detect `*ospi*.bin` (or `--ospi-image`). The file must be **exactly 270532608 bytes** (258 MiB)
3. Auto-detect serial: `udevadm` `ID_MODEL` matching `2VE3588` / `VEK385` / `RAVE-2` on USB interface `01`. Fallback: unique FTDI vendor `0403` interface `01`. Two named VEK385 ports is an error. Override with `--serial-port`
4. Fail if the port is in use: `fuser` (same user) plus `ps` command lines that name this device (any user)
5. `--dry-run` prints the summary and exits without a log file

If `open` of the serial port fails with busy/permission, close the other session (any user) and rerun.

### Step 2: JTAG, then `dev p`

```
connect
set port 3121
mwr 0xf1260200 0x0100
mrd 0xf1260200                          # expect 00000100
dev reset
after 2000
device status -hex jtag_status          # BOOT MODE 0, SBI JTAG ENABLED 1
dev p BOOT.bin
```

If `jtag_status` is not BOOT MODE 0 / SBI JTAG 1, or `dev p` reports `ROM in error state`, the script exits. Power-cycle the board, wait for serial activity, then rerun.

### Steps 3–5: U-Boot flash

Interrupt autoboot, then `dow -data` to `0x20000000`. `[INFO]` is on its own line; XSDB prints the `dow` command and percent/MB/s on the next line. Then `sf probe` / `sf erase 0x0 0x08000000` / `sf write`. Erase is 128 MiB. Write length is the image size (exactly 128 MiB).

## After `Written: OK`

Do not power cycle. The script writes `./vek385-flash.handoff` (Vivado path, boot-images directory, serial port) for later `Next:` suggestions. Those paths are a suggestion from the last OSPI run in this directory, not a silent default for later scripts. It prints recovery without `--boot-images`:

```
  Do not power cycle.
  Next:
    /path/to/vek385-boot-recovery.exp \
      --vivado-dir /tools/Xilinx/Vivado/2026.1 \
      --serial-port /dev/ttyUSB1
```

The `.exp` files are executable (`#!/usr/bin/expect -f`); do not prefix `/usr/bin/expect`. See [`vek385-boot-recovery.md`](vek385-boot-recovery.md). This script does not program UFS.

After a power cycle, start again from recovery (or from this script if NOR is blank); do not resume a half-finished step.

## Errors

| Scenario | What to do |
|---|---|
| Serial in use or `open` busy | Close screen/minicom/other sessions on that port (any user) |
| No JTAG target / cannot connect | Power, USB/JTAG cable |
| JTAG memory access, bad `jtag_status`, `ROM in error state` | Power-cycle, wait for serial activity, rerun |
| U-Boot prompt not found | Close other serial sessions; confirm `--serial-port` |
| `sf probe` / erase / write failed | See the log; recovery is next only after a successful write |
| OSPI image not exactly 128 MiB | Rejected before flashing |
| Ctrl-C during erase | NOR may be blank. Power-cycle, then restart this script |
| Ctrl-C otherwise | Closes XSDB and serial; does not reset the board |

## Log file

Default: `./vek385-flash-ospi_<timestamp>.log` in the current directory. Override with `--log-file`. The log is sanitized on exit (strip `\r`, ANSI, backspace). Not created on `--dry-run`.
