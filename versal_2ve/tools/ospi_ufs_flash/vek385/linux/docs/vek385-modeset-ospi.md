# vek385-modeset-ospi.exp -- OSPI + UFS boot after UFS flash

VEK385-only. Run this after [`vek385-flash-ufs.sh`](vek385-flash-ufs.md), while the board is still in Image Recovery. It does **not** power cycle.

Image Recovery left `BOOT_MODE_USER` as Use_Alt + OSPI and `PMC_MULTI_BOOT` at `0x1C` (recovery PDI at `0xE0000`). Both registers survive SRST and are cleared only by a power cycle. This script writes them for OSPI + UFS boot, then PMC `rst`.

It does **not** open serial. Attach `screen` **before** running this script so you can watch the reset. **DO NOT stop autoboot.**

Exit 0 means PMC `rst` was issued, not that Linux logged in.

Do not use it on VEK385.

## Prerequisites

```bash
sudo apt install expect
```

Vivado 2026.1 (or Vivado Lab) for `xsdb`. Source path via `--vivado-dir` or `VIVADO_INSTALL_DIR`.

**Hardware:**
- VEK385 (`xc2ve3858`) still in Image Recovery after `vek385-flash-ufs.sh`
- USB JTAG connected
- Serial attached (`screen /dev/ttyUSB1 115200`) before PMC `rst`

Do not power cycle after UFS flash before this script. After a power cycle, start again from recovery (or OSPI if NOR is blank); do not resume a half-finished step.

## Usage

```
Usage: vek385-modeset-ospi.exp --vivado-dir <path> [options]

Leave Image Recovery and start OSPI + UFS boot on VEK385 (xc2ve3858).
Writes BOOT_MODE_USER 0x8100 and PMC_MULTI_BOOT 0x0, then PMC rst.
Does not open serial (attach screen before running this script).
Exit 0 means PMC rst was issued, not that Linux logged in.

Required:
  --vivado-dir <path>    Vivado installation directory
                         (or set VIVADO_INSTALL_DIR env var)

Options:
  --serial-port <dev>    Serial port for the screen hint (default: auto-detect)
  --xsdb-port <port>     XSDB port number (default: 3121)
  --force                PMC rst even if MultiBoot is already 0x2B8/0x2B0
  --log-file <path>      Log file path (default: ./vek385-modeset-ospi_<timestamp>.log)
  --dry-run              Validate paths and settings without touching hardware
  --help                 Show this help message
```

`--help` exits 0. Unknown options and missing `--vivado-dir` exit 1.

```bash
./vek385-modeset-ospi.exp \
  --vivado-dir /tools/Xilinx/Vivado/2026.1 \
  --serial-port /dev/ttyUSB1
```

## How it works

```
         Host                                   Board (VEK385)
         xsdb connect; set port <port>, target *xc2ve3858*
         mrd PMC_MULTI_BOOT                     refuse 0x2B8/0x2B0 unless --force
         print screen hint
         mwr BOOT_MODE_USER 0x8100              OSPI alt boot (jumpers ignored)
         mwr PMC_MULTI_BOOT 0x0                 clear recovery 0x1C
         target name == PMC; rst                load OSPI from offset 0
         exit xsdb (no extra reset)
```

PMC is selected with `{name == "PMC"}`. The script does not run XSDB `targets` and does not open the serial port.

### Registers

```
mwr 0xf1260200 0x8100
mrd 0xf1260200                 # Use_Alt + OSPI in [15:12] (readback may be 0x8108)
mwr 0xf1110004 0x0
mrd 0xf1110004                 # expect 00000000
target -set -filter {name == "PMC"}
rst
```

`0x8100` is Use_Alt + OSPI in bits [15:12], the same OSPI force Image Recovery used. `0x0` in MultiBoot is what a power cycle would do to that register, so PLM loads OSPI from the start instead of the recovery PDI at `0xE0000`.

If `PMC_MULTI_BOOT` already reads `0x2B8` or `0x2B0`, the board looks like OSPI + UFS boot. The script exits 1 unless you pass `--force`.

## After the script

Before `rst` the script prints:

```
  Attach serial now and leave it running:
    screen /dev/ttyUSB1 115200
  DO NOT stop autoboot.
```

After `rst`:

```
  PMC rst issued (exit 0 means rst was issued, not that Linux is up).
  Serial: screen /dev/ttyUSB1 115200
  DO NOT stop autoboot.
```

On serial, success looks like `BOOTMODE: 0x8` and `MULTIBOOT: 0x2B8` or `0x2B0`. `MULTIBOOT: 0x1C` means you are still in recovery — rerun this script; do not power cycle.

`vek385-setup.service` copies ESP `/overlay` and programs the PL.

## Errors

| Scenario | What to do |
|---|---|
| No JTAG target / cannot connect | Power, USB/JTAG cable |
| JTAG memory access failed | Power-cycle, wait for serial activity, rerun |
| OSPI/MultiBoot write failed | Rerun this script; do not power cycle |
| Already `0x2B8` / `0x2B0` | Pass `--force` only if you intend to hard-reset a running system |
| Ctrl-C after MultiBoot clear, before `rst` | Rerun this script; do not power cycle |
| Ctrl-C otherwise | Closes XSDB; does not issue another reset |

## Log file

Default: `./vek385-modeset-ospi_<timestamp>.log`. Override with `--log-file`. Sanitized on exit (strip `\r`, ANSI, backspace). Not created on `--dry-run`.
