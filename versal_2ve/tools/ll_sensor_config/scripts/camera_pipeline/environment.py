# Copyright (C) 2026 Advanced Micro Devices, Inc.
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

"""Check the user-provided build environment without changing it."""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path
from typing import Any, Callable

from .catalog import load_catalog, repository_root
from .inputs import (
    GENERATED_TREES,
    cameras_in_repo,
    check_custom_inputs,
    fmc_in_repo,
    identify_fmc,
    identify_sensors,
    check_input_paths,
    input_gaps,
)
from .errors import CameraPipelineError
from .isp_firmware import check_driver_symbols, check_sensor_ids, stock_symbols
from .manifest import read_json, safe_path, sha256, verify_hashes
from .resolver import normalize_fmc, normalize_sensors, resolve

WHEEL_NAMES = ("flexmlrt", "onnxruntime_vitisai", "voe")
# VEK385 VAI 6.4 ships these inside the source tree. create_pfm_sw.sh uses them
# when RAI_TA is unset.
YOCTO_WHEEL_GROUPS = {
    "sw/yocto/meta-vitis-ai/recipes-vaiml-examples/vart-ml_vart-x/files/wheels": (
        "vart_ml",
        "vart_x",
    ),
    "sw/yocto/meta-vitis-ai/recipes-vaiml/ryzenai-wheels/files/wheels": (
        "flexmlrt",
        "voe",
        "onnxruntime_vitisai",
    ),
}
# cpp-examples prefers this file and only falls back to RAI_TA when it is absent.
CPP_EXAMPLES_TAR = (
    "sw/yocto/meta-vitis-ai/recipes-vaiml-examples/cpp-examples/files/applications.tar.gz"
)


def _iter_source(root: Path):
    """Walk the source, skipping VCS metadata and generated Vivado trees."""
    for directory, dirnames, filenames in os.walk(root, followlinks=False):
        current = Path(directory)
        kept: list[str] = []
        for name in dirnames:
            path = current / name
            if path.is_symlink() or name not in GENERATED_TREES:
                kept.append(name)
        dirnames[:] = kept
        yield current, dirnames, filenames


def _verify_source_manifest(source: Path) -> None:
    path = source / "SOURCE-MANIFEST.json"
    if not path.is_file():
        return
    manifest = read_json(path)
    hashes = manifest.get("sha256") or {}
    files = [safe_path(source, relative) for relative in hashes]
    if not files:
        raise CameraPipelineError("Source manifest is empty.", "SOURCE_MANIFEST_INVALID")
    actual = {
        (directory / name).relative_to(source).as_posix()
        for directory, _dirnames, filenames in _iter_source(source)
        for name in filenames
        if (directory / name) != path and not (directory / name).is_symlink()
    }
    if set(hashes) != actual:
        raise CameraPipelineError(
            "Source manifest inventory does not match source files.",
            "SOURCE_MANIFEST_INVALID",
        )
    verify_hashes(source, files, hashes)


def _runtime(requested: str | None = None) -> str | None:
    if requested:
        return (
            requested
            if requested in {"podman", "docker"} and shutil.which(requested)
            else None
        )
    return next((name for name in ("podman", "docker") if shutil.which(name)), None)


def _image_present(runtime: str, image: str) -> bool:
    command = (
        [runtime, "image", "exists", image]
        if runtime == "podman"
        else [runtime, "image", "inspect", image]
    )
    return subprocess.run(
        command, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False
    ).returncode == 0


def _id_map_lengths(runtime: str) -> list[int]:
    """Return the id-range lengths Podman maps into a container."""
    if runtime != "podman":
        return []
    completed = subprocess.run(
        [runtime, "unshare", "cat", "/proc/self/uid_map"],
        text=True,
        capture_output=True,
        check=False,
    )
    if completed.returncode:
        return []
    lengths: list[int] = []
    for line in completed.stdout.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[2].isdigit():
            lengths.append(int(parts[2]))
    return lengths


def user_namespace_message(runtime: str, *, next_step: str) -> str | None:
    """Describe a Podman id map that cannot unpack a Yocto archive.

    A one-id map is a host configuration. The skill reports it and waits.
    """
    if runtime != "podman":
        return None
    lengths = _id_map_lengths(runtime)
    if not lengths or max(lengths) > 1:
        return None
    user = os.environ.get("USER") or str(os.getuid())
    return (
        f"Podman on this host maps only one user id for {user}. "
        "Yocto unpack needs a range of ids. Ask an administrator to add a "
        f"range for {user} in /etc/subuid and /etc/subgid, then run "
        "`podman system migrate`. ll_sensor_config does not change the host "
        f"user map. {next_step}"
    )


def _image_identity(runtime: str, image: str) -> str:
    completed = subprocess.run(
        [runtime, "image", "inspect", "--format", "{{.Id}}", image],
        text=True,
        capture_output=True,
        check=False,
    )
    if completed.returncode:
        raise CameraPipelineError("Unable to inspect OCI image.", "OCI_IMAGE_INVALID")
    return completed.stdout.strip()


def _fstype(path: Path) -> str:
    completed = subprocess.run(
        ["findmnt", "-n", "-o", "FSTYPE", "-T", str(path)],
        text=True,
        capture_output=True,
        check=False,
    )
    return completed.stdout.strip() if completed.returncode == 0 else "unknown"


def _tool_version(toolchain: Path) -> str:
    completed = subprocess.run(
        [
            "/bin/bash",
            "-lc",
            'source "$1/Vitis/settings64.sh" >/dev/null 2>&1 && vivado -version',
            "vitis-ai-camera-build",
            str(toolchain),
        ],
        text=True,
        capture_output=True,
        check=False,
    )
    if completed.returncode:
        raise CameraPipelineError(
            "Unable to execute Vivado from the selected toolchain.",
            "TOOLCHAIN_INVALID",
        )
    return completed.stdout


def _memory_gib() -> float:
    for line in Path("/proc/meminfo").read_text(encoding="utf-8").splitlines():
        if line.startswith("MemTotal:"):
            return int(line.split()[1]) / 1024 / 1024
    return 0


def _check_license(toolchain: Path, vivado_part: str) -> None:
    completed = subprocess.run(
        [
            "/bin/bash",
            "-lc",
            'source "$1/Vivado/settings64.sh" >/dev/null 2>&1 && '
            "vivado -mode batch -nolog -nojournal -notrace -source /dev/stdin",
            "vitis-ai-camera-build",
            str(toolchain),
        ],
        input=(
            "create_project -in_memory camera_pipeline_license_check "
            f"-part {vivado_part}\n"
            "close_project\nexit\n"
        ),
        text=True,
        capture_output=True,
        check=False,
    )
    output = completed.stdout + completed.stderr
    license_failure = re.search(
        r"(failed to check ?out|cannot check ?out|license check ?out failed|"
        r"no valid license|licensed feature.{0,80}not found)",
        output,
        flags=re.IGNORECASE,
    )
    if completed.returncode or license_failure:
        raise CameraPipelineError(
            "Vivado license checkout failed.", "LICENSE_CHECKOUT_FAILED", 3
        )


def _check_lfs_pointers(root: Path) -> list[str]:
    pointers: list[str] = []
    marker = b"version https://git-lfs.github.com/spec/v1"
    for directory, _dirnames, filenames in _iter_source(root):
        for name in filenames:
            path = directory / name
            if path.is_symlink():
                continue
            try:
                if path.stat().st_size > 4096:
                    continue
                if path.read_bytes().startswith(marker):
                    pointers.append(path.relative_to(root).as_posix())
            except OSError:
                continue
    return pointers


def shared_folder(reference: Path) -> Path:
    """The folder next to the platform folders that newer sources share between boards."""
    return reference.parents[1] / "common"


def source_path(reference: Path, relative: str) -> Path:
    """Find a yocto file in the platform folder, or in the shared folder when it lives there."""
    for base in (reference, shared_folder(reference)):
        if (base / relative).exists():
            return base / relative
    return reference / relative


def link_is_inside(path: Path, reference: Path) -> bool:
    """True when a symlink points at an existing file or folder that the build copies."""
    target = Path(os.path.realpath(path))
    if not target.exists():
        return False
    for base in (reference, shared_folder(reference)):
        if target == Path(os.path.realpath(base)) or Path(os.path.realpath(base)) in target.parents:
            return True
    return False


def _check_symlinks(root: Path) -> list[str]:
    """List symlinks that cannot be used: broken, or pointing outside the copied folders.

    Newer sources link sw/yocto/create_yocto.sh to the shared folder. The build
    replaces that link with the file it points to, so it is accepted here.
    """
    found: list[str] = []
    for directory, dirnames, filenames in _iter_source(root):
        for name in (*dirnames, *filenames):
            path = directory / name
            if path.is_symlink() and not link_is_inside(path, root):
                found.append(path.relative_to(root).as_posix())
    return found


def _wheel_name(path: Path) -> str:
    try:
        with zipfile.ZipFile(path) as archive:
            metadata_path = next(
                name
                for name in archive.namelist()
                if name.endswith(".dist-info/METADATA")
            )
            metadata = archive.read(metadata_path).decode("utf-8")
        value = next(
            line[6:].strip()
            for line in metadata.splitlines()
            if line.startswith("Name: ")
        )
    except (OSError, KeyError, StopIteration, UnicodeDecodeError, zipfile.BadZipFile) as exc:
        raise CameraPipelineError(
            f"Invalid wheel: {path.name}", "WHEELHOUSE_INVALID"
        ) from exc
    return re.sub(r"[-_.]+", "-", value).lower()


def _verify_release(
    manifest_path: Path,
    source: Path,
    wheelhouse: Path,
    oci_archive: Path,
    image: str,
) -> dict[str, Any]:
    manifest_path = manifest_path.expanduser().resolve()
    signature = Path(str(manifest_path) + ".minisig")
    trusted_key = os.environ.get("CAMERA_PIPELINE_TRUSTED_KEY")
    if signature.is_file():
        if not trusted_key or not shutil.which("minisign"):
            raise CameraPipelineError(
                "A trusted Minisign key and minisign are required.",
                "RELEASE_SIGNATURE_UNVERIFIED",
            )
        completed = subprocess.run(
            ["minisign", "-Vm", str(manifest_path), "-p", trusted_key],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=False,
        )
        if completed.returncode:
            raise CameraPipelineError(
                "Release signature verification failed.",
                "RELEASE_SIGNATURE_INVALID",
            )
    elif os.environ.get("CAMERA_PIPELINE_ALLOW_UNSIGNED") != "1":
        raise CameraPipelineError(
            "Unsigned release is not permitted.", "RELEASE_SIGNATURE_MISSING"
        )

    manifest = read_json(manifest_path)
    artifacts = manifest.get("artifacts") or {}
    for relative, metadata in artifacts.items():
        path = safe_path(manifest_path.parent, relative)
        if not path.is_file():
            raise CameraPipelineError(
                f"Release artifact is missing: {relative}",
                "RELEASE_ARTIFACT_MISSING",
            )
        if sha256(path) != metadata.get("sha256"):
            raise CameraPipelineError(
                f"Release checksum mismatch: {relative}",
                "RELEASE_CHECKSUM_MISMATCH",
            )
    components = manifest.get("components") or {}
    expected_oci = safe_path(manifest_path.parent, str(components.get("oci_archive", "")))
    if expected_oci != oci_archive:
        raise CameraPipelineError(
            "OCI archive does not match the release manifest.",
            "MIXED_RELEASE_INPUTS",
        )
    expected_wheelhouse = safe_path(
        manifest_path.parent, str(components.get("wheelhouse", ""))
    )
    if expected_wheelhouse != wheelhouse or components.get("image") != image:
        raise CameraPipelineError(
            "Wheelhouse or image does not match the release manifest.",
            "MIXED_RELEASE_INPUTS",
        )
    wheelhouse_relative = expected_wheelhouse.relative_to(manifest_path.parent).as_posix()
    expected_wheels = {
        relative
        for relative in artifacts
        if relative.startswith(wheelhouse_relative + "/")
    }
    actual_wheels = {
        path.relative_to(manifest_path.parent).as_posix()
        for path in expected_wheelhouse.rglob("*")
        if path.is_file()
    }
    if expected_wheels != actual_wheels:
        raise CameraPipelineError(
            "Wheelhouse inventory does not match the release manifest.",
            "MIXED_RELEASE_INPUTS",
        )
    source_manifest = source / "SOURCE-MANIFEST.json"
    if (
        not source_manifest.is_file()
        or sha256(source_manifest) != components.get("source_manifest_sha256")
    ):
        raise CameraPipelineError(
            "The Vitis AI source does not match the release manifest.",
            "MIXED_RELEASE_INPUTS",
        )
    return components


def _release_fetches_wheels(reference: Path) -> bool:
    """True when both recipes download the matched wheels from the AMD index, instead of bundling them."""
    recipes = (
        source_path(reference, "sw/yocto/meta-vitis-ai/recipes-vaiml/ryzenai-wheels/ryzenai-wheels_1.0.bb"),
        source_path(reference, "sw/yocto/meta-vitis-ai/recipes-vaiml-examples/vart-ml_vart-x/vart-ml.bb"),
    )
    return all(
        path.is_file() and "https://pypi.amd.com/vai/6.4/simple" in path.read_text(encoding="utf-8", errors="replace")
        for path in recipes
    )


def _missing_yocto_wheels(reference: Path) -> list[str]:
    if _release_fetches_wheels(reference):
        return []
    missing: list[str] = []
    for relative, names in YOCTO_WHEEL_GROUPS.items():
        directory = source_path(reference, relative)
        present = {
            path.name.split("-", 1)[0]
            for path in directory.glob("*.whl")
            if path.is_file()
        } if directory.is_dir() else set()
        for name in names:
            if name not in present:
                missing.append(f"{relative}/{name}-*.whl")
    if not source_path(reference, CPP_EXAMPLES_TAR).is_file():
        missing.append(CPP_EXAMPLES_TAR)
    return missing


def _git_identity() -> tuple[str, str]:
    values = []
    for key in ("user.name", "user.email"):
        completed = subprocess.run(
            ["git", "config", "--get", key],
            check=False,
            capture_output=True,
            text=True,
        )
        values.append(completed.stdout.strip())
    return values[0], values[1]


_CHECK_SKIPPED_SHOWN = False


def _warn_check_skipped() -> None:
    """Tell once per run that the driver name check did not run."""
    global _CHECK_SKIPPED_SHOWN
    if not _CHECK_SKIPPED_SHOWN:
        _CHECK_SKIPPED_SHOWN = True
        print(
            "Warning: the driver name and sensor id checks are skipped because "
            "data/isp_firmware_symbols.json is not for the ISP Firmware release in packages.json.",
            file=sys.stderr,
        )


def _reference_design(source: Path | None) -> Path | None:
    """The reference design in the user's source, or None when it cannot be read yet.

    prepare() reports a source that is not valid, so this only skips the checks that read it.
    """
    if source is None:
        return None
    try:
        reference = safe_path(repository_root(source), load_catalog()["release"]["reference_design"])
    except CameraPipelineError:
        return None
    return reference if reference.is_dir() else None


def resolve_inputs(
    fmc_id: str | None,
    sensor_id: str | list[str] | None,
    xdc: Path | str | None,
    fmc_drivers: Path | str | None,
    camera_drivers: Path | str | None,
    source: Path | None = None,
    tuning_files: Path | str | None = None,
) -> dict[str, Any]:
    """Resolve a design, reading the FMC card and cameras from the supplied files.

    A blank FMC and XDC keep the FMC already in the Vitis source.
    A blank camera driver and tuning keep the cameras already in the Vitis source.
    """
    check_input_paths(xdc, fmc_drivers, camera_drivers, tuning_files)
    if fmc_drivers or camera_drivers:
        stock = stock_symbols()
        if stock is None:
            _warn_check_skipped()
        else:
            check_driver_symbols(stock, fmc_drivers, camera_drivers)
            check_sensor_ids(stock.get("sensors") or {}, camera_drivers)
    fmc = normalize_fmc(fmc_id)
    sensors = normalize_sensors(sensor_id)
    has_fmc_files = bool(xdc or fmc_drivers)
    has_camera_files = bool(camera_drivers)
    if has_fmc_files and not fmc:
        fmc = identify_fmc(xdc, fmc_drivers)
    if has_camera_files and not sensors:
        sensors = identify_sensors(camera_drivers)
    elif not sensors:
        sensors = cameras_in_repo()
    if not fmc:
        fmc = fmc_in_repo(source)
    result = resolve(fmc, sensors)
    check_custom_inputs(
        _reference_design(source), xdc, camera_drivers, tuning_files, result.get("build_config")
    )
    if has_fmc_files or has_camera_files:
        result = dict(result)
        result["validated"] = False
        result["configuration_id"] = "custom-" + result["fmc_id"] + "-" + "-".join(sensors)
        result["package"] = None
        result["metadata"] = {}
    return result


def prepare(
    *,
    fmc_id: str | None = None,
    sensor_id: str | list[str] | None = None,
    source: Path,
    toolchain: Path,
    work_root: Path,
    wheelhouse: Path | None = None,
    oci_archive: Path | None = None,
    image: str = "",
    release_manifest: Path | None = None,
    skip_license: bool = False,
    xilinx_path: str = "",
    runtime: str | None = None,
    xdc: Path | None = None,
    fmc_drivers: Path | None = None,
    camera_drivers: Path | None = None,
    tuning_files: Path | None = None,
    sysroot: Path | None = None,
    report: Callable[[str], None] | None = None,
) -> dict[str, Any]:
    def checking(item: str) -> None:
        if report:
            report(f"Checking {item}")

    checking("the build inputs")
    source = repository_root(source)
    package = resolve_inputs(
        fmc_id, sensor_id, xdc, fmc_drivers, camera_drivers, source, tuning_files
    )
    if wheelhouse is not None:
        wheelhouse = wheelhouse.expanduser().resolve()
    if oci_archive is not None:
        oci_archive = oci_archive.expanduser().resolve()
    toolchain = toolchain.expanduser().resolve()
    work_root = work_root.expanduser().resolve()

    release_components = None
    if release_manifest:
        release_components = _verify_release(
            release_manifest, source, wheelhouse, oci_archive, image
        )
    checking("the Vitis AI source")
    reference = safe_path(source, load_catalog()["release"]["reference_design"])
    if not reference.is_dir():
        raise CameraPipelineError(
            "Set source to "
            f"{load_catalog()['release']['reference_design']} inside the Vitis AI source.",
            "SOURCE_INVALID",
        )
    symlinks = _check_symlinks(reference)
    if symlinks:
        raise CameraPipelineError(
            "The Vitis AI source contains symlinks that do not point to a file inside the reference design or its common folder: " + ", ".join(symlinks[:10]),
            "SOURCE_SYMLINKS_PRESENT",
        )
    pointers = _check_lfs_pointers(reference)
    if pointers:
        raise CameraPipelineError(
            "The Vitis AI source contains Git-LFS placeholder files (run git lfs pull): " + ", ".join(pointers[:10]),
            "LFS_POINTERS_PRESENT",
        )
    _verify_source_manifest(source)
    builtin = package["validated"] and not any((xdc, fmc_drivers, camera_drivers, tuning_files))
    gaps: list[dict[str, str]] = [] if builtin else input_gaps(
        xdc=xdc,
        fmc_drivers=fmc_drivers,
        camera_drivers=camera_drivers,
        tuning_files=tuning_files,
    )

    def add_gap(item: str, action: str) -> None:
        gaps.append({"item": item, "action": action})

    wheels: list[Path] = []
    if wheelhouse is not None and not wheelhouse.is_dir():
        add_gap(
            "wheelhouse",
            f"Provide the release wheelhouse at {wheelhouse}. "
            "ll_sensor_config does not download or install wheels.",
        )
    elif wheelhouse is not None:
        wheels = sorted(path for path in wheelhouse.rglob("*.whl") if path.is_file())
        wheel_names = {_wheel_name(path) for path in wheels}
        missing_wheels = [
            name
            for name in WHEEL_NAMES
            if re.sub(r"[-_.]+", "-", name).lower() not in wheel_names
        ]
        if missing_wheels:
            add_gap(
                "wheelhouse",
                "Add these wheels to the wheelhouse: " + ", ".join(missing_wheels) + ".",
            )
    missing_yocto = _missing_yocto_wheels(reference)
    if missing_yocto:
        add_gap(
            "yocto_wheels",
            "The VEK385 source package must already contain these bundled Yocto files: "
            + ", ".join(missing_yocto)
            + ". ll_sensor_config does not download them and does not set RAI_TA.",
        )
    if oci_archive is not None and not oci_archive.is_file():
        add_gap(
            "oci_archive",
            f"Place the supplied OCI archive at {oci_archive}.",
        )
    requirements = load_catalog()["release"]["environment"]
    expected_version = str(requirements["tool_version"])
    checking(f"Vivado and Vitis {expected_version} (under a minute)")
    settings = toolchain / "Vitis" / "settings64.sh"
    vivado = toolchain / "Vivado" / "settings64.sh"
    if not settings.is_file() or not vivado.is_file():
        add_gap(
            "toolchain",
            f"Install Vivado and Vitis {expected_version} and provide their "
            "settings64.sh files under the toolchain path.",
        )
    else:
        try:
            version_output = _tool_version(toolchain)
        except CameraPipelineError as exc:
            add_gap("toolchain", str(exc))
            version_output = ""
        if version_output and not re.search(
            rf"(?<![\d.]){re.escape(expected_version)}(?![\d.])", version_output
        ):
            add_gap(
                "toolchain",
                f"Install Vivado and Vitis {expected_version}. The selected toolchain differs.",
            )
    patch_roots = [
        Path(item).expanduser().resolve()
        for item in xilinx_path.split(":")
        if item
    ]
    if len(patch_roots) < 2 or any(not root.is_dir() for root in patch_roots):
        add_gap(
            "ar_patches",
            "Extract AR40517 and AR40616 and export XILINX_PATH with both vivado "
            "directories separated by a colon. ll_sensor_config does not search for them.",
        )
    if not skip_license and settings.is_file() and vivado.is_file():
        checking("the Vivado license (about a minute)")
        try:
            _check_license(toolchain, str(requirements["vivado_part"]))
        except CameraPipelineError as exc:
            add_gap("license", str(exc) + " Make that license available, then run the same command again.")
    checking("the build directory, disk, git identity, sysroot, and memory")
    if not work_root.is_dir():
        add_gap(
            "work_root",
            f"Create a local build directory at {work_root}. "
            "ll_sensor_config does not create the build environment.",
        )
        fstype = ""
        disk_gib = 0.0
    else:
        fstype = _fstype(work_root)
        if fstype.startswith(("nfs", "cifs", "smb", "smb3", "fuse.sshfs", "lustre", "gpfs")):
            add_gap(
                "work_root",
                f"Choose local storage for the build directory. {work_root} is {fstype or 'unavailable'}.",
            )
        disk_gib = shutil.disk_usage(work_root).free / 1024**3
        if disk_gib < requirements["min_disk_gib"]:
            add_gap(
                "disk",
                f"Free at least {requirements['min_disk_gib']} GiB on the build directory.",
            )
    name, email = _git_identity()
    if not name or not email:
        add_gap(
            "git_identity",
            'Set the host git identity the VEK385 guide requires: '
            'git config --global user.name "Your Name" and '
            'git config --global user.email "you@example.com". '
            "ll_sensor_config does not change git config.",
        )
    if sysroot is None or not Path(sysroot).expanduser().is_dir():
        add_gap(
            "sysroot",
            "Set sysroot in build.json to the directory where you will install sdk.sh "
            "after the Yocto build (sdk.sh -y -d <directory>).",
        )
    else:
        sysroot = Path(sysroot).expanduser().resolve()
    memory_gib = _memory_gib()
    # MemTotal leaves out memory the kernel reserves, so a 32 GiB host reports less than 32.
    if memory_gib + 2 < requirements["min_ram_gib"]:
        add_gap(
            "memory",
            f"Use a host with at least {requirements['min_ram_gib']} GiB RAM.",
        )

    image_id = ""
    use_container = oci_archive is not None or bool(image) or bool(runtime)
    if use_container:
        runtime = _runtime(runtime)
    if use_container and not runtime:
        add_gap("runtime", "Install Podman or Docker. ll_sensor_config does not install it.")
    elif use_container and oci_archive is not None and oci_archive.is_file() and not _image_present(runtime, image):
        add_gap(
            "oci_image",
            f"Load the image yourself with `{runtime} load -i {oci_archive}` "
            f"and make the tag {image} available. ll_sensor_config does not load or pull images.",
        )
    elif runtime:
        image_id = _image_identity(runtime, image)
        if release_components and image_id != release_components.get("image_id"):
            raise CameraPipelineError(
                "Loaded OCI image does not match the release manifest.",
                "OCI_IMAGE_ID_MISMATCH",
            )
    if gaps:
        actions = " ".join(
            f"{index}. {gap['action']}" for index, gap in enumerate(gaps, start=1)
        )
        raise CameraPipelineError(
            "The environment is not ready. Install the missing items from section 2, then run the same command again. "
            + actions,
            "ENVIRONMENT_INCOMPLETE",
            details={"missing": gaps},
        )

    return {
        "ok": True,
        "configuration_id": package["configuration_id"],
        "validated": package["validated"],
        "source": str(source),
        "xdc": str(Path(xdc).expanduser().resolve()) if xdc else "",
        "fmc_drivers": str(Path(fmc_drivers).expanduser().resolve()) if fmc_drivers else "",
        "camera_drivers": str(Path(camera_drivers).expanduser().resolve()) if camera_drivers else "",
        "tuning_files": str(Path(tuning_files).expanduser().resolve()) if tuning_files else "",
        "wheelhouse": str(wheelhouse) if wheelhouse else "",
        "wheels": [path.name for path in wheels],
        "oci_archive": str(oci_archive) if oci_archive else "",
        "oci_sha256": sha256(oci_archive) if oci_archive and oci_archive.is_file() else "",
        "runtime": runtime,
        "image": image,
        "image_id": image_id,
        "toolchain": str(toolchain),
        "tool_version": expected_version,
        "xilinx_path": xilinx_path,
        "sysroot": str(sysroot) if sysroot else "",
        "work_root": str(work_root),
        "work_fstype": fstype,
        "disk_free_gib": round(disk_gib, 1),
        "memory_gib": round(memory_gib, 1),
    }
