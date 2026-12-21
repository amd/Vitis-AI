# VEK385 Release Package

AMD provides the pre-built reference design image, along with a collection of C++ example applications, that you can run directly on the board to evaluate performance. These applications let you exercise the reference design without building anything from source.

## 1. Contents

This section provides instructions on how to download and install the VEK385 AI Reference Design and the associated software examples and tutorials.

The Vitis AI GitHub repository provides access to the software examples, tutorials, and the VEK385 platform source code.

The following TAR files contain the prebuilt boot images for VEK385 board setup that allow you to run these software examples on hardware. Download the archive that matches your board revision:

- [Prebuilt boot images (Rev-B): vai6.4_vek385_RevB_ai_ref_design_boot_images.tar](https://account.amd.com/en/forms/downloads/eula-for-ai-development-software-xef.html?filename=vai6.4_vek385_RevB_ai_ref_design_boot_images.tar)
- [Prebuilt boot images (Rev-A): vai6.4_vek385_RevA_ai_ref_design_boot_images.tar](https://account.amd.com/en/forms/downloads/eula-for-ai-development-software-xef.html?filename=vai6.4_vek385_RevA_ai_ref_design_boot_images.tar)

The release package includes:

- Boot images
- ONNX model
- VART-based and ONNX Runtime-based applications

## 2. Extracting the Package

Extract the package under `/home` on the host machine. You can extract the package to another path, but you must update commands to match your path.

The following commands show how to extract the prebuilt images and clone the Vitis AI GitHub repository. The examples use the Rev-B archive; substitute `vai6.4_vek385_RevA_ai_ref_design_boot_images.tar` if you are using a Rev-A board.

### Extract To `/home`

```bash
sudo mkdir -p /home/amd/boot_images
sudo tar -xvf vai6.4_vek385_RevB_ai_ref_design_boot_images.tar -C /home/amd/boot_images --strip-components=1
sudo git clone -b release/6.4 https://github.com/amd/Vitis-AI.git /home/Vitis-AI
cd /home
```

### Extract To A User-Owned Directory

```bash
mkdir -p <your_preferred_path>/amd/boot_images
tar -xvf vai6.4_vek385_RevB_ai_ref_design_boot_images.tar -C <your_preferred_path>/amd/boot_images --strip-components=1
git clone -b release/6.4 https://github.com/amd/Vitis-AI.git <your_preferred_path>/Vitis-AI
cd <your_preferred_path>
```

> **Note**
>
> Verify directory ownership and permissions before extraction. Use `sudo` when the extraction directory belongs to `root` (for example, `/home`). For a user-owned directory, you might not need `sudo`.

### Directory Structure

This topic assumes that you extract `vai6.4_vek385_RevB_ai_ref_design_boot_images.tar` to `/home/amd/boot_images`. The following directory structure shows the extracted contents:

```text
/home/
|-- amd/
|   |-- boot_images/
|   |      |-- amd-end-user-license-agreement.pdf
|   |      |-- vitis-ai-vaiml-versal-2ve-vai-6.4-third-party-notices.pdf
```

### AMD End User License Agreement

Review the licensing files under `/home/amd/boot_images`:

- `amd-end-user-license-agreement.pdf`
- `vitis-ai-vaiml-versal-2ve-vai-6.4-third-party-notices.pdf`

### MIPI Streaming Example

The VEK385 MIPI Streaming AI Reference Design is an additional example that uses this same host environment but requires a Rev-B board and extra camera and display hardware. Its requirements, build steps, and run procedure are in [VEK385 MIPI Streaming AI Reference Design](https://github.com/amd/Vitis-AI/blob/release/6.4/versal_2ve/reference_design/vek385/docs/VEK385_MIPI_Streaming_AI_Reference_Design.md) in the [amd/Vitis-AI](https://github.com/amd/Vitis-AI/tree/release/6.4) repository.

The Vitis AI GitHub repository provides access to the VEK385 MIPI design platform source code.

The following TAR file contains the prebuilt boot images for VEK385 board setup that allow you to run software examples on MIPI streaming enabled hardware. Download the prebuilt boot image archive for the RevB board:

- [Prebuilt boot images (Rev-B): vai6.4_vek385_RevB_mipi_streaming_ai_ref_design_boot_images.tar](https://account.amd.com/en/forms/downloads/eula-for-ai-development-software-xef.html?filename=vai6.4_vek385_RevB_mipi_stream_ai_ref_design_boot_images.tar)

## 3. Running and Building the VEK385 AI Reference Design
After the environment is set up, continue as follows:
1. Flash the board and boot, see [Flash and Boot the Board](VEK385_Flash_and_Boot.md).
2. For step-by-step instructions on running the C++ applications with the pre-built reference design image, see [C++ examples](https://github.com/amd/Vitis-AI/tree/release/6.4/versal_2ve/examples/cpp_examples).

## 4. Building from Source

To modify the hardware, Linux image, or overlay, see [Build from Source](VEK385_Build_From_Source.md).
