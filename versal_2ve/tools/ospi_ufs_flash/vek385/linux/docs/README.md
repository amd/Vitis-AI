# VEK385 flash tools (Linux)

These scripts program a VEK385 board (`xc2ve3858`) through OSPI and UFS. Run them from a Linux host: there is no Windows flash script for VEK385.

Run them from `versal_2ve/tools/ospi_ufs_flash/vek385/linux`, in this order, without a power cycle between steps:

| Step | Script | Doc |
| --- | --- | --- |
| 1 | `vek385-flash-ospi.exp` | [vek385-flash-ospi.md](vek385-flash-ospi.md) |
| 2 | `vek385-boot-recovery.exp` | [vek385-boot-recovery.md](vek385-boot-recovery.md) |
| 3 | `vek385-flash-ufs.sh` | [vek385-flash-ufs.md](vek385-flash-ufs.md) |
| 4 | `vek385-modeset-ospi.exp` | [vek385-modeset-ospi.md](vek385-modeset-ospi.md) |

Step 1 writes `BOOT.bin` and a `*ospi*.bin` that is exactly 268435456 bytes. It sets `BOOT_MODE_USER` over JTAG. Boot-mode jumpers are not part of this procedure.

Step 3 writes `rootfs.wic.ufs.xz` with `rootfs.wic.ufs.bmap` and copies `overlay/x_plus_ml.pdi`, `x_plus_ml.dtbo`, `x_plus_ml.xclbin` and, when present, `image_processing.cfg` onto the ESP. After step 4, `vek385-setup.service` copies that overlay and runs `fpgautil -b x_plus_ml.pdi -o x_plus_ml.dtbo`.

If UFS logical unit 0 is still disabled, step 3 first writes the configuration descriptor `ufsconfig_256gb` (next to the scripts). It then streams the image onto the largest non-removable disk of at least 16 GiB. If the descriptor was written but that disk is still 16 GiB or smaller, reboot the board with `sudo reboot` (not a power cycle) so the logical unit appears, and run step 3 again. The board-level sequence, including inference after boot, is in [Quick Start Guide](https://vitisai.docs.amd.com/projects/gen2/en/6.4/docs/getting_started/quick-start-guide.html).
