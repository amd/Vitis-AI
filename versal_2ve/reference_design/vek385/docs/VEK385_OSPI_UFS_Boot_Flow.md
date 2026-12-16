# OSPI + UFS Boot Flow

## UFS Boot Flows for VEK385 (VE2)

The VEK385 board has an onboard 64 GB UFS flash device that can be used as the primary boot device.

> **Note**
>
> The OSPI + UFS boot flow is supported only on VEK385 Rev B platforms. It is not supported on VEK385 Rev A.

  - UFS storage delivers high-performance, low-power managed NAND solutions (UFS 3.1) optimized for automotive platforms, with differentiated firmware features, advanced NAND technology, and industry-leading automotive reliability.

  - Faster booting using UFS (\~3 GB/s) over OSPI SD (300 MB/s) booting.

There are two ways to program the board for the OSPI + UFS boot flow:
1. [Flash Using the VEK385 OSPI + UFS Flash Tool](#flash-using-the-vek385-ospi--ufs-flash-tool) — scripted flow: four scripts run from a Linux host program both OSPI and UFS.
2. [Flash Using the Image Recovery Tool](#flash-using-the-image-recovery-tool) — flash the OSPI image with a script, then write the WIC image to UFS through the Image Recovery web interface.

[Boot VEK385 in OSPI + UFS Mode](#boot-vek385-in-ospi--ufs-mode) — boot the board after either flash flow is complete.

### Prerequisites

The following prerequisites apply to both flash flows.

#### Hardware

- AMD VEK385 Rev B evaluation board
- USB-C cable (provides JTAG + serial console through FTDI)
- Ethernet cable (for Image Recovery tool web interface)
- External power supply for VEK385

#### Host Tools

Install the following tools on your Linux host machine:

```bash
# Install expect (required for OSPI flash script)
sudo apt install expect

# Verify Vivado Lab Edition 2026.1+ is installed
ls /tools/Xilinx/Vivado_Lab/2026.1/
```

Vivado Lab Edition is a free, lightweight download that includes XSDB and JTAG programming tools without the full Vivado design suite. Download from [AMD Downloads](https://www.xilinx.com/content/xilinx/en/support/download.html/).

#### SW1 DIP Switch Reference

| Boot Mode          | Mode Pins \[0:3\] | Mode SW1 \[1:4\]  |
| ------------------ | ----------------- | ----------------- |
| JTAG Boot          | 0000              | ON, ON, ON, ON    |
| OSPI / QSPI Boot   | 0001              | ON, ON, ON, OFF   |
| SD Card Boot (SD1) | 0111              | ON, OFF, OFF, OFF |
| UFS Boot           | 1101              | OFF, OFF, ON, OFF |

#### Required Images

Images required for the UFS flow are described in the following list:

| File                  | Purpose                                                                |
| --------------------- | ---------------------------------------------------------------------- |
| `BOOT.bin`            | The VAIML bootloader binary is provided in the release package.        |
| `*ospi*.bin`          | The OSPI image for OSPI flash is provided in the release package.      |
| `rootfs.wic.ufs.xz`   | The VAIML Linux disk image for UFS is provided in the release package. |
| `rootfs.wic.ufs.bmap` | Block map file (optional, for faster flashing).                        |

## Flash Using the VEK385 OSPI + UFS Flash Tool

Use this flow to program both OSPI and UFS from a Linux host without the Image Recovery web interface. After it completes, go to [Boot VEK385 in OSPI + UFS Mode](#boot-vek385-in-ospi--ufs-mode).

The scripts in `versal_2ve/tools/ospi_ufs_flash/vek385/linux` program a VEK385 board (`xc2ve3858`) through OSPI and UFS. Run them from a Linux host: there is no Windows flash script for VEK385. SD boot is not supported.

For the full script reference, see the [VEK385 OSPI+UFS flash tool](../../../tools/ospi_ufs_flash/vek385/linux/docs/README.md).

### Flash Sequence

Run the scripts from `versal_2ve/tools/ospi_ufs_flash/vek385/linux`, in the following order, **without a power cycle between steps**. Boot-mode jumpers are not part of this procedure.

| Step | Script                     | What it does                                                                                                                                  |
| ---- | -------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------- |
| 1    | `vek385-flash-ospi.exp`    | Writes `BOOT.bin` and the `*ospi*.bin` image (exactly 268435456 bytes) to OSPI. Sets `BOOT_MODE_USER` over JTAG.                              |
| 2    | `vek385-boot-recovery.exp` | Boots the board into Image Recovery and reports the board IP address.                                                                         |
| 3    | `vek385-flash-ufs.sh`      | Writes `rootfs.wic.ufs.xz` to the onboard UFS and copies the PL/AIE overlay files to the ESP partition.                                      |
| 4    | `vek385-modeset-ospi.exp`  | Leaves Image Recovery and starts the OSPI + UFS boot.                                                                                         |

1.  Flash the OSPI image:

    ```bash
    ./vek385-flash-ospi.exp \
      --vivado-dir /tools/Xilinx/Vivado/2026.1 \
      --boot-images /path/to/boot_images
    ```

2.  Boot the board into Image Recovery:

    ```bash
    ./vek385-boot-recovery.exp --vivado-dir /tools/Xilinx/Vivado/2026.1
    ```

    Note the board IP address printed by the script.

3.  Flash the UFS image, using the IP address from the previous step:

    ```bash
    ./vek385-flash-ufs.sh --ip <board-ip> --boot-images /path/to/boot_images
    ```

    - If UFS logical unit 0 is disabled, the script first writes the UFS configuration descriptor (`ufsconfig_256gb`). If the target disk is still 16 GiB or smaller afterwards, reboot the board with `sudo reboot` (not a power cycle) and run this step again.

    - The script copies `overlay/x_plus_ml.pdi`, `x_plus_ml.dtbo`, `x_plus_ml.xclbin` and, when present, `image_processing.cfg` to the ESP partition. After boot, `vek385-setup.service` copies the overlay and runs `fpgautil`, so no manual overlay step is needed.

4.  Leave Image Recovery and start the OSPI + UFS boot. Attach a serial console to the board first (for example, `screen`) to see the boot log:

    ```bash
    ./vek385-modeset-ospi.exp --vivado-dir /tools/Xilinx/Vivado/2026.1
    ```

Each script supports `--help` and `--dry-run` (validates paths and settings without touching hardware) and writes a timestamped log file in the current directory. For all options and error handling, see the per-script docs in the [flash tools docs folder](../../../tools/ospi_ufs_flash/vek385/linux/docs/).

## Flash Using the Image Recovery Tool

Use this flow to flash the OSPI image with a script and then write the Linux disk image (WIC) to UFS through the Image Recovery web interface. After it completes, go to [Boot VEK385 in OSPI + UFS Mode](#boot-vek385-in-ospi--ufs-mode).

### Purpose

Flash the Linux disk image (WIC) to the UFS storage device using the Image Recovery web-based tool.

### Launch Image Recovery Shell

1.  Ensure the OSPI image is programmed.

2.  Power OFF the board.

3.  Press and hold the **FWUEN (SW14)** pushbutton while powering on the board.

4.  After 3-5 seconds, release the pushbutton.

5.  This launches the Linux-based image recovery shell. Check the serial terminal for the boot log.

### Launch Image Recovery Web Interface

1.  In the serial terminal, look for a message similar to:

    ```text
    ##################################################################################################
    #                                                                                                #
    #Launching to Image Recovery shell, Use 10.140.187.142:8080 to launch the Image Recovery web app.#
    #                                                                                                #
    ##################################################################################################
    ```

    > **Warning**
    >
    > If the Image Recovery shell does not show an IP address, configure a static IP manually on both the board and the host PC.

    On the Linux host (laptop/PC side):

    ```bash
    sudo ifconfig eth0 10.10.70.1 netmask 255.255.255.0 up
    ```

    On the Image Recovery shell (board side):

    ```text
    sh-5.2# ip addr add 10.10.70.2/24 dev eth0
    sh-5.2# ip link set eth0 up
    sh-5.2# ip addr show eth0
    3: eth0: <BROADCAST,MULTICAST,UP,LOWER_UP> mtu 1500 qdisc mq state UP qlen 1000
        link/ether 62:8f:6a:c2:40:96 brd ff:ff:ff:ff:ff:ff
        inet 10.10.70.2/24 scope global eth0
           valid_lft forever preferred_lft forever

    sh-5.2# ping 10.10.70.1
    PING 10.10.70.1 (10.10.70.1): 56 data bytes
    64 bytes from 10.10.70.1: seq=0 ttl=128 time=0.784 ms
    64 bytes from 10.10.70.1: seq=1 ttl=128 time=0.600 ms
    ^C
    --- 10.10.70.1 ping statistics ---
    4 packets transmitted, 4 packets received, 0% packet loss
    ```

    After configuring static IP addresses, navigate to `http://10.10.70.2:8080` in your browser to access the Image Recovery web interface.

2.  On the host machine, open a browser (for example, Firefox) and navigate to the IP address shown: `http://<board-ip>:8080`

3.  The Image Recovery web interface opens with three tabs:

    - **System Information** - Board hardware details (name, revision, serial number)

    - **Ethernet Recovery** - Update images through network upload

    - **USB Recovery** - Update images from USB drive

The System Board Information section provides essential hardware details such as VEK385 board name, revision, serial number, part number, and UUID, along with boot image status of Bank A and Bank B.

[![Image Recovery Tool - System Information tab showing VEK385 board details and Bank A/B boot image status](images/ufs_imgrec_system_info.png)](images/ufs_imgrec_system_info.png)

### Flash WIC Image to UFS

From the Image Recovery web-based tool, flash the WIC image using either **Ethernet Recovery** or **USB Recovery**.

**Ethernet Recovery**

1.  Click the **Ethernet Recovery** tab.

2.  Update Linux Image:

    - Click **WIC Image** radio button and select the WIC image file (for example, `rootfs.wic.ufs.xz`).

    - Click **Upload**. A pop-up confirms successful update (takes 3-10 minutes depending on file size).

In the **Ethernet Recovery** tab, select **WIC Image**, choose the `rootfs.wic.ufs.xz` file, set the target storage device to the UFS device (`/dev/sda - UFS (MT064GBCAV1U31AA)`), and click **UPLOAD**:

[![Ethernet Recovery - WIC Image selected with rootfs.wic.ufs.xz targeting the /dev/sda UFS device](images/ufs_imgrec_wic_upload.png)](images/ufs_imgrec_wic_upload.png)

A pop-up confirms the WIC image was flashed successfully to `/dev/sda`:

[![Upload Successful pop-up confirming the WIC image was flashed successfully to /dev/sda](images/ufs_imgrec_upload_success.png)](images/ufs_imgrec_upload_success.png)

**USB Recovery**

As an alternative to Ethernet Recovery, the WIC image can be flashed from a USB drive.

1.  Prepare the USB drive on your host PC:

    - Insert the USB drive and format it as FAT32.

    - Copy the WIC image (for example, `rootfs.wic.ufs.xz`) to the root of the USB drive. Do not rename the file or place it inside a folder.

2.  Insert the USB drive into the evaluation board.

3.  In the Image Recovery web interface, click the **USB Recovery** tab.

4.  Update Linux Image:

    - Click **WIC Image** radio button and select the WIC image file (for example, `rootfs.wic.ufs.xz`).

    - Select the appropriate target storage device (for example, `/dev/sda`).

    - Click **Upload**. A pop-up confirms successful update.

## Boot VEK385 in OSPI + UFS Mode

Complete one of the flash flows before booting:

  - [Flash Using the VEK385 OSPI + UFS Flash Tool](#flash-using-the-vek385-ospi--ufs-flash-tool)

  - [Flash Using the Image Recovery Tool](#flash-using-the-image-recovery-tool)

> **Note**
>
> If you used the flash tool, `vek385-modeset-ospi.exp` (its last step) already started the OSPI + UFS boot. Do not power cycle the board; watch the serial console and continue from [Step 3: First Boot Setup](#step-3-first-boot-setup). Steps 1 and 2 apply to the Image Recovery flow.

### Step 1: Set Boot Mode

1.  Power OFF the board.

2.  Set SW1 DIP switch to OSPI boot mode (`0001` = ON, ON, ON, OFF).

3.  Power ON the board.

### Step 2: Select UFS Boot in U-Boot Menu

After OSPI boots U-Boot, the U-Boot Boot Menu appears:

```text
*** U-Boot Boot Menu ***

  usb 0
  usb 1
  scsi 0
  scsi 1
  Exit

Press UP/DOWN to move, ENTER to select, ESC to quit
Booting: scsi 0
```

  - The UFS device appears as `scsi 0` (or `scsi 1`) since UFS is connected through the SCSI interface.

  - Select `scsi 0` and press ENTER to boot from UFS.

### Step 3: First Boot Setup

  - The system boots from OSPI (bootloader) followed by UFS (Linux kernel + rootfs).

  - On first boot, Linux requires a password to be set for the default user account.

  - Username: `amd-edf`

### Step 4: Copy and Program the PL + AIE Overlay

This step is applicable only when the UFS image is flashed through the Image Recovery Tool (see [Flash Using the Image Recovery Tool](#flash-using-the-image-recovery-tool)). In the flash tool flow, the overlay is handled automatically in [VEK385 OSPI + UFS Flash Tool](#flash-using-the-vek385-ospi--ufs-flash-tool).

Copy the generated or prebuilt `overlay` folder to the `/overlay` directory on the board. Run the following command on the host, replacing `TARGET_IP` with the IP address of the board:

```bash
scp -r /path/on/host/overlay amd-edf@TARGET_IP:/overlay/
```

After the files are copied, activate the overlay in one of the following ways:

  - Reboot the board. The overlay is programmed automatically during boot.

  - Program the overlay without rebooting by running `fpgautil` on the board:

    ```bash
    sudo fpgautil -b /overlay/x_plus_ml.pdi -o /overlay/x_plus_ml.dtbo
    ```

> **Note:** Programming the overlay is mandatory before running any AI/ML (XRT host) application.


### Step 5: Verify Boot

After logging in, verify the boot configuration:

```bash
# Check boot device
lsblk

# Check UFS device
cat /proc/scsi/scsi

# Check kernel version
uname -a
```

## Troubleshooting

### OSPI Flash Issues

| Symptom                    | Resolution                                     |
| -------------------------- | ---------------------------------------------- |
| “Serial port locked” error | Kill minicom/screen: `fuser -k /dev/ttyUSB1`   |
| “No targets found” (XSDB)  | Check USB cable, verify SW1 = JTAG mode (0000) |
| U-Boot prompt timeout      | Check DIP switch, verify board is powered on   |
| `sf probe` fails           | Hardware issue - flash not detected by U-Boot  |
| `sf erase` timeout         | 256 MB erase takes 2-5 minutes, wait longer    |
| OSPI flash script hangs    | Press Ctrl-C, check log file for details       |

### UFS / Image Recovery Issues

| Symptom                              | Resolution                                                                                                     |
| ------------------------------------ | -------------------------------------------------------------------------------------------------------------- |
| Image Recovery shell does not launch | Ensure FWUEN (SW14) is held during power-on for 3-5 seconds.                                                   |
| Cannot access web interface          | Verify the Ethernet connection and check the IP address in the serial output. Configure a static IP if needed. |
| WIC upload fails                     | Check the file format (`.wic.xz` or `.wic.ufs.xz`) and verify file integrity.                                  |
| UFS device not detected              | Run the UFS initial configuration using `ufs-utils`.                                                           |
| Boot menu does not show SCSI devices | Verify the UFS LU configuration and re-run the `ufs-utils` configuration.                                      |

### Boot Issues

| Symptom                         | Resolution                                                                                            |
| ------------------------------- | ----------------------------------------------------------------------------------------------------- |
| Board does not boot from OSPI   | Verify SW1 = OSPI mode (0001), re-flash OSPI                                                          |
| U-Boot appears but no boot menu | UFS not detected, check UFS configuration                                                             |
| Linux boots but no login prompt | Wait for first-boot setup, check serial terminal                                                      |
| Multiple PARTUUID conflict      | Only connect one boot media at a time (EDF 2025.05); EDF 2025.11 generates unique PARTUUIDs per build |
