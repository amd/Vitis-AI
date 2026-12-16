# Board Setup

This setup uses the VEK385 board to run applications.

The following images show the connections between the board and the Ubuntu host machine.

[![host-to-board](images/host-to-board.png)](images/host-to-board.png) [![working-setup](images/working-setup.png)](images/working-setup.png)

## Switch Settings for JTAG Mode

The following image shows the switch settings required to operate the board in JTAG mode.

<a href="images/switch-settings.png"><img src="images/switch-settings.png" alt="switch-settings" width="400"></a>

### Install the Cable Driver on the Host Machine

> **Important**
>
> Unplug the cable before installing the driver.

The Vivado installer includes the cable driver and is essential for enabling JTAG and serial connections to the board through USB.

Before installing the cable driver, install either **Vivado 2026.1** or **Vivado Lab Tools 2026.1** on the host machine. Vivado Lab Tools is a lightweight alternative that contains only the programming and debugging tools, and is sufficient for cable driver installation and board bring-up. Download from [Xilinx Downloads](https://www.xilinx.com/support/download/index.html/content/xilinx/en/downloadNav/vivado-design-tools.html).

To install the driver, run the following commands on the host as root:

```bash
cd ${vivado_install_dir}/2026.1/data/xicom/cable_drivers/lin64/install_script/install_drivers/
sudo ./install_drivers
```

> **Note**
>
> Replace `${vivado_install_dir}` with the Vivado installation directory (for example, `/opt/Xilinx/Vivado` for the full Vivado installation, or `/opt/Xilinx/Vivado_Lab` for Vivado Lab Tools).

After installing the cable driver, proceed to [OSPI and SD Card Boot Flow](VEK385_OSPI_SD_Boot_Flow.md) to continue with the board bring-up on a Linux host.

For a Windows host, follow [OSPI and SD Card Boot Flow (Windows)](VEK385_OSPI_SD_Boot_Flow_windows.md).

## Writing the Linux Disk Image (WIC) to the Secondary Boot Media: UFS Device

On the VEK385 Rev-B board, the secondary boot media can be a UFS device. In this flow, write the `.wic.ufs.xz` Linux disk image to the UFS device. To do this, follow [OSPI + UFS Boot Flow](VEK385_OSPI_UFS_Boot_Flow.md), which covers the one-time UFS configuration, the OSPI flash, writing the WIC image to UFS and booting. The OSPI + UFS flow is supported on VEK385 Rev-B only.
