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

"""Place camera inputs into a private copy of the Vitis AI source."""
from __future__ import annotations

import json
import re
import shutil
from importlib.resources import files
from pathlib import Path
from typing import Any

from .catalog import load_catalog, repository_root
from .errors import CameraPipelineError
from .isp_firmware import (
    fmc_number_for,
    fmc_select_id,
    fmc_symbol,
    strip_c_comments,
)

REFERENCE = "versal_2ve/reference_design/vek385/rev-b"
# Newer sources keep the MIPI hardware scripts in hw/<DDR_LAYOUT>/, older sources in hw/.
XDC_SELECTOR = "mipi_rx_ss_hier_connections.tcl"
# The MIPI doc's 6-camera design: 96716A pins MIPI1, MIPI3 and MIPI5, with DDR_LAYOUT=x1x4.
# A custom pin file with these ports is built as FMC_CARD=96716A, so the validated 6-camera
# hardware path is used, and its pins come from SIX_CAM_XDC.
SIX_CAM_PINOUT = "96716A-6CAM"
SIX_CAM_XDC = "vek385_fmc_96716a_6cam.xdc"
YOCTO_HOOK = 'IMAGE_INSTALL:append = " isp-firmware"'
CAMERA_RECIPE = "sw/yocto/meta-vek385/recipes-camera/camera-inputs"
ISP_FIRMWARE_APPEND = "isp-firmware_%.bbappend"
# Written only for the custom part of a build; the recipe installs whichever exist.
SUPPORTED_LISTS = ("supported_cameras.txt", "supported_fmc.txt", "supported_sensorid.txt")
GENERATED_TREES = {
    ".git",
    "example_design",
    "example_design.cache",
    "example_design.gen",
    "example_design.hw",
    "example_design.ip_user_files",
    "example_design.runs",
    "example_design.sim",
    "example_design.srcs",
    "example_design_pfm_fixed.xsa",
    "example_design_pfm_extensible.xsa",
    "sdt_outdir",
}
KNOWN_XDC_ELSE = (
    '} else {\n  set fmc_xdc "$constrs_dir/vek385_fmc_9296a.xdc"\n}'
)
# The block design picks the MIPI ports and FMC I2C controllers by card name. Where
# 96716A is the two-link design, it gets MIPI2 + MIPI3 and every other name MIPI2 + MIPI6.
# The infra script is mipi_video_common_infra_bd.tcl in newer sources and
# mipi_hdmi_common_infra_bd.tcl in older ones.
PINOUT_SCRIPTS = (
    ("mipi_rx_ss_hier.tcl",),
    ("mipi_video_common_infra_bd.tcl", "mipi_hdmi_common_infra_bd.tcl"),
    ("mipi_rx_ss_hier_connections.tcl",),
)
_PINOUT_TEST = re.compile(r'if \{\$fmc_card eq "96716A"\} \{\n(?!\s*set fmc_xdc)')
_STOCK_96716A_XDC = re.compile(
    r'if \{\$fmc_card eq "96716A"\} \{\n\s*set fmc_xdc "\$constrs_dir/([^"]+)"'
)
_XDC_PORT = re.compile(r"(MIPI\d+)_(?:clk|data)_[np]")
_XDC_IIC = re.compile(r"FMC_IIC_(\d+)_s(?:cl|da)_io")


def xdc_filename(fmc_id: str) -> str:
    return f"vek385_fmc_{fmc_id.lower()}.xdc"


def _existing_file(value: Path | str | None) -> Path | None:
    if value is None or str(value) == "":
        return None
    path = Path(value).expanduser()
    return path if path.is_file() else None


def resolve_xdc(value: Path | str | None) -> Path | None:
    """Return an XDC file, accepting a folder that contains exactly one."""
    path = _existing_file(value)
    if path is not None:
        return path
    if value is None or str(value) == "":
        return None
    directory = Path(value).expanduser()
    if not directory.is_dir():
        return None
    matches = sorted(
        path for path in directory.rglob("*.xdc") if path.is_file() and not path.is_symlink()
    )
    if len(matches) == 1:
        return matches[0]
    if not matches:
        raise CameraPipelineError(
            f"The xdc folder has no .xdc file: {directory}.",
            "XDC_NOT_FOUND",
            3,
        )
    raise CameraPipelineError(
        f"The xdc folder has more than one .xdc file: {directory}. Set xdc to one file.",
        "XDC_AMBIGUOUS",
    )


def _existing_dir(value: Path | str | None) -> Path | None:
    if value is None or str(value) == "":
        return None
    path = Path(value).expanduser()
    if not path.is_dir():
        return None
    if not any(item.is_file() for item in path.rglob("*")):
        return None
    return path


def check_input_paths(
    xdc: Path | str | None,
    fmc_drivers: Path | str | None,
    camera_drivers: Path | str | None,
    tuning_files: Path | str | None,
) -> None:
    """A custom path must exist and be the kind of path that field takes.

    A blank field is left for the FMC or cameras already in the Vitis source.
    A path that was set and does not exist stops the build before any file is read.
    """
    problems: list[str] = []
    if xdc:
        path = Path(xdc).expanduser()
        if not path.exists():
            problems.append(f"xdc does not exist: {path}")
        elif path.is_dir():
            try:
                resolve_xdc(path)
            except CameraPipelineError as exc:
                problems.append(str(exc))
        elif path.suffix.lower() != ".xdc":
            problems.append(f"xdc is not an .xdc file: {path}")
    for field, value in (
        ("fmc_drivers", fmc_drivers),
        ("camera_drivers", camera_drivers),
        ("tuning_files", tuning_files),
    ):
        if not value:
            continue
        path = Path(value).expanduser()
        if not path.exists():
            problems.append(f"{field} does not exist: {path}")
        elif not path.is_dir():
            problems.append(f"{field} must be a folder: {path}")
        elif _existing_dir(path) is None:
            problems.append(f"{field} folder has no files: {path}")
    if problems:
        raise CameraPipelineError(
            "A custom input path is not valid. " + " ".join(problems),
            "CUSTOMER_PATH_INVALID",
            3,
        )


_FMC_TOKEN = re.compile(r"(?i)fmc[_-]([0-9]{4}[a-z0-9]*)")
_SENSOR_NAME = re.compile(
    r'static\s+const\s+char\s+SensorName\s*(?:\[\s*\d*\s*\])?\s*=\s*"([A-Za-z][A-Za-z0-9_]*[0-9][A-Za-z0-9_]*)"'
)
_DRIVER_SOURCE = {".c", ".cc", ".cpp", ".h", ".hpp"}
_SIZE_BLOCK = re.compile(r"\.size\s*=\s*\{([^{}]*)\}")
_MODE_WIDTH = re.compile(r"\.width\s*=\s*(\d+)")
_MODE_HEIGHT = re.compile(r"\.height\s*=\s*(\d+)")


def _text_of(path: Path) -> str:
    if not path.is_file() or path.stat().st_size > 1_000_000:
        return ""
    try:
        return strip_c_comments(path.read_text(encoding="utf-8", errors="ignore"))
    except OSError:
        return ""


def _files(root: Path | None) -> list[Path]:
    if root is None or not root.is_dir():
        return []
    return [path for path in root.rglob("*") if path.is_file() and not path.is_symlink()]


def supported_fmc() -> str:
    """Catalog fallback. The Vitis source build.cfg wins when it sets FMC_CARD."""
    return str(load_catalog()["release"]["build_config"]["FMC_CARD"])


def fmc_in_repo(source: Path | None) -> str:
    """The FMC the Vitis reference design already builds.

    run_vivado.sh uses FMC_CARD from build.cfg, and 96716A when that line is absent.
    """
    if source is not None:
        try:
            root = repository_root(Path(source))
        except CameraPipelineError:
            root = None
        cfg = (
            root / load_catalog()["release"]["reference_design"] / "build.cfg"
            if root is not None
            else None
        )
        if cfg is not None and cfg.is_file():
            for line in cfg.read_text(encoding="utf-8", errors="replace").splitlines():
                stripped = line.split("#", 1)[0].strip()
                if stripped.startswith("FMC_CARD="):
                    value = stripped.split("=", 1)[1].strip().strip("\"'")
                    if value:
                        return value.upper()
    return supported_fmc()


def identify_sensors(camera_drivers: Path | str | None) -> list[str]:
    """Read each camera sensor name from SensorName in the driver source."""
    camera_ids: set[str] = set()
    for path in _files(_existing_dir(camera_drivers)):
        if path.suffix.lower() not in _DRIVER_SOURCE:
            continue
        camera_ids.update(
            match.group(1).upper() for match in _SENSOR_NAME.finditer(_text_of(path))
        )
    if not camera_ids:
        where = f" in {camera_drivers}" if camera_drivers else ""
        raise CameraPipelineError(
            f"No sensor name was found{where}. "
            'The camera driver must set the sensor name, for example static const char SensorName[16] = "Ox03f10";.',
            "CAMERA_ID_UNREADABLE",
        )
    return sorted(camera_ids)


def cameras_in_repo() -> list[str]:
    """Cameras the Vitis source already builds, from the release catalog."""
    sensors: set[str] = set()
    for row in load_catalog()["packages"].values():
        sensors.update(str(item) for item in row["sensor_id"])
    return sorted(sensors)


def supported_camera_names(custom: list[str] | None = None) -> list[str]:
    """Validated VEK385 cameras, plus any custom camera in this build."""
    return sorted(set(cameras_in_repo()) | set(custom or []))


def hw_mcm_for(name: str) -> int:
    """Every card uses the MCM deserializer except 9296A."""
    return 0 if name == "9296A" else 1


def supported_fmc_text(custom: tuple[str, int]) -> str:
    """The custom card only: name, FMC id for visp_lilo, HW_MCM."""
    name, number = custom
    return f"{name} {number} {hw_mcm_for(name)}\n"


def _write_supported_cameras(
    reference: Path,
    custom: list[str],
    recipe_files: Path | None = None,
) -> None:
    listing = "".join(f"{name}\n" for name in supported_camera_names(custom))
    camera = reference / "sw/camera"
    camera.mkdir(parents=True, exist_ok=True)
    (camera / "supported_cameras.txt").write_text(listing, encoding="utf-8")
    if recipe_files is not None:
        (recipe_files / "supported_cameras.txt").write_text(listing, encoding="utf-8")


def _write_supported_fmcs(
    reference: Path,
    custom: tuple[str, int],
    recipe_files: Path | None = None,
) -> None:
    listing = supported_fmc_text(custom)
    camera = reference / "sw/camera"
    camera.mkdir(parents=True, exist_ok=True)
    (camera / "supported_fmc.txt").write_text(listing, encoding="utf-8")
    if recipe_files is not None:
        (recipe_files / "supported_fmc.txt").write_text(listing, encoding="utf-8")


def write_supported_fmc(reference: Path, card: str, number: int) -> None:
    """Rewrite supported_fmc.txt with the FMC id that selects the bound firmware."""
    _write_supported_fmcs(reference, (card, number), reference / CAMERA_RECIPE / "files")
    _install_supported_file(reference, "supported_fmc.txt")


def write_supported_sensorid(reference: Path, recipe_files: Path) -> None:
    """Write supported_sensorid.txt with the SENSOR_ID header and no value."""
    camera = reference / "sw/camera"
    camera.mkdir(parents=True, exist_ok=True)
    recipe_files.mkdir(parents=True, exist_ok=True)
    for folder in (camera, recipe_files):
        (folder / "supported_sensorid.txt").write_text("SENSOR_ID :\n", encoding="utf-8")


def identify_fmc(xdc: Path | str | None, fmc_drivers: Path | str | None) -> str:
    """Read the one FMC card named by the XDC and FMC driver files."""
    fmc_files = _files(_existing_dir(fmc_drivers))
    xdc_file = resolve_xdc(xdc)
    if xdc_file is not None:
        fmc_files.append(xdc_file)
    fmc_ids = {
        match.group(1).upper()
        for path in fmc_files
        for match in _FMC_TOKEN.finditer(path.name + "\n" + _text_of(path))
    }
    if len(fmc_ids) != 1:
        found = ", ".join(sorted(fmc_ids)) or "none"
        raise CameraPipelineError(
            "The FMC drivers and XDC must name one FMC card. "
            f"xdc: {xdc or 'not set'}. fmc_drivers: {fmc_drivers or 'not set'}. Found: {found}.",
            "FMC_ID_UNREADABLE",
        )
    return fmc_ids.pop()


def identify_design(
    xdc: Path | str | None,
    fmc_drivers: Path | str | None,
    camera_drivers: Path | str | None,
) -> tuple[str, list[str]]:
    """Read the FMC card and camera sensors from the supplied files."""
    return identify_fmc(xdc, fmc_drivers), identify_sensors(camera_drivers)


def input_gaps(
    *,
    xdc: Path | str | None,
    fmc_drivers: Path | str | None,
    camera_drivers: Path | str | None,
    tuning_files: Path | str | None,
) -> list[dict[str, str]]:
    """Return setup actions for inputs that are missing.

    A custom design takes xdc, fmc_drivers, camera_drivers, and tuning_files.
    Leave xdc and fmc_drivers blank to use the FMC already in the Vitis source.
    Leave camera_drivers and tuning_files blank to use the camera already in the Vitis source.
    """
    gaps: list[dict[str, str]] = []
    if not any((xdc, fmc_drivers, camera_drivers, tuning_files)):
        gaps.append(
            {
                "item": "custom",
                "action": (
                    "Set xdc and fmc_drivers, or camera_drivers and tuning_files, or both. "
                    "Leave a pair blank to use that part from the Vitis source."
                ),
            }
        )
    if xdc:
        xdc_file = resolve_xdc(xdc)
        if xdc_file is None or xdc_file.suffix.lower() != ".xdc":
            gaps.append(
                {
                    "item": "xdc",
                    "action": f"Place your FMC pin constraints .xdc file and set xdc to that file. Not found: {xdc}",
                }
            )
    elif fmc_drivers:
        gaps.append(
            {
                "item": "xdc",
                "action": (
                    "A custom FMC needs pin constraints. Set xdc to the .xdc file, "
                    "or leave both xdc and fmc_drivers blank to use the FMC already in the Vitis source."
                ),
            }
        )
    if xdc and not fmc_drivers:
        gaps.append(
            {
                "item": "fmc_drivers",
                "action": (
                    "A custom FMC needs a driver. Set fmc_drivers to the folder of driver sources, "
                    "or leave both xdc and fmc_drivers blank to use the FMC already in the Vitis source."
                ),
            }
        )
    if fmc_drivers and _existing_dir(fmc_drivers) is None:
        gaps.append(
            {
                "item": "fmc_drivers",
                "action": (
                    "Create a folder, place your FMC driver source files in it, and set fmc_drivers to that folder. "
                    f"Not found: {fmc_drivers}"
                ),
            }
        )
    if camera_drivers and _existing_dir(camera_drivers) is None:
        gaps.append(
            {
                "item": "camera_drivers",
                "action": f"Create a folder, place your camera driver source files in it, and set camera_drivers to that folder. Not found: {camera_drivers}",
            }
        )
    elif tuning_files and not camera_drivers:
        gaps.append(
            {
                "item": "camera_drivers",
                "action": (
                    "Tuning files need a camera driver. Set camera_drivers, "
                    "or leave both camera_drivers and tuning_files blank to use the camera already in the Vitis source."
                ),
            }
        )
    if tuning_files and _existing_dir(tuning_files) is None:
        gaps.append(
            {
                "item": "tuning_files",
                "action": (
                    "Create a folder, place one directory per sensor in it, and set tuning_files to that folder. "
                    "OX03F10 contains OX03F10_v1.0.json, auto_OX03F10_v1.0.json, and "
                    f"manual_OX03F10_v1.0.json. Not found: {tuning_files}"
                ),
            }
        )
    elif camera_drivers and not tuning_files:
        gaps.append(
            {
                "item": "tuning_files",
                "action": (
                    "A custom camera needs tuning files. Set tuning_files, "
                    "or leave both camera_drivers and tuning_files blank to use the camera already in the Vitis source."
                ),
            }
        )
    return gaps


def _reject_symlinks(root: Path) -> None:
    links = sorted(
        path.relative_to(root).as_posix()
        for path in root.rglob("*")
        if path.is_symlink()
    )
    if links:
        raise CameraPipelineError(
            "Input contains symlinks: " + ", ".join(links[:10]),
            "CUSTOMER_INPUT_SYMLINK",
        )


def _copy_tree(source: Path, destination: Path) -> None:
    _reject_symlinks(source)
    if destination.exists():
        shutil.rmtree(destination)
    shutil.copytree(source, destination, symlinks=False)


def _json_for_sensor(sensor: str, root: Path, *, only_sensor: bool) -> list[Path]:
    """Tuning JSON files that belong to one sensor. Other sensor folders are left alone."""
    named = [
        path
        for path in _files(root)
        if path.suffix.lower() == ".json"
        and any(part.upper() == sensor for part in path.relative_to(root).parts[:-1])
    ]
    if named:
        return named
    pattern = re.compile(rf"(?i)^(?:auto_|manual_)?{re.escape(sensor)}(?:_v[0-9.]+)?\.json$")
    named = [path for path in _files(root) if pattern.match(path.name)]
    if named or not only_sensor:
        return named
    return [path for path in _files(root) if path.suffix.lower() == ".json"]


def sensor_modes(camera_drivers: Path | str | None) -> dict[str, set[tuple[int, int]]]:
    """The width x height of each IsiSensorMode_t size block, per sensor name."""
    modes: dict[str, set[tuple[int, int]]] = {}
    for path in _files(_existing_dir(camera_drivers)):
        if path.suffix.lower() not in _DRIVER_SOURCE:
            continue
        text = _text_of(path)
        names = {match.group(1).upper() for match in _SENSOR_NAME.finditer(text)}
        sizes = set()
        for block in _SIZE_BLOCK.findall(text):
            width = _MODE_WIDTH.search(block)
            height = _MODE_HEIGHT.search(block)
            if width and height:
                sizes.add((int(width.group(1)), int(height.group(1))))
        for name in names:
            modes.setdefault(name, set()).update(sizes)
    return modes


def _calibration_problems(path: Path, data: Any, modes: set[tuple[int, int]]) -> list[str]:
    if not isinstance(data, dict) or not isinstance(data.get("sensor"), dict) or not data["sensor"]:
        return [f"{path.name} has no sensor calibration section"]
    header = data.get("header")
    rows = header.get("resolution") if isinstance(header, dict) else None
    resolutions = {
        (row.get("width"), row.get("height"))
        for row in rows or []
        if isinstance(row, dict)
    }
    if not resolutions:
        return [f"{path.name} lists no resolution in header.resolution"]
    if modes and not resolutions & modes:
        listed = ", ".join(f"{w}x{h}" for w, h in sorted(resolutions, key=str))
        driver = ", ".join(f"{w}x{h}" for w, h in sorted(modes))
        return [f"{path.name} lists {listed}, but the camera driver runs {driver}"]
    return []


def check_tuning_files(
    source: Path, sensors: list[str], modes: dict[str, set[tuple[int, int]]]
) -> None:
    """Stop before the build when a sensor's tuning files cannot be used by the ISP."""
    problems: list[str] = []
    only_sensor = len(sensors) == 1
    for sensor in sensors:
        calibrations = 0
        for path in _json_for_sensor(sensor, source, only_sensor=only_sensor):
            is_calibration = not path.name.lower().startswith(("auto_", "manual_"))
            if is_calibration:
                # Count the file before it is parsed, so a broken calibration file is
                # reported once as invalid and not also as missing.
                calibrations += 1
            try:
                data = json.loads(path.read_text(encoding="utf-8"))
            except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
                problems.append(f"{sensor}: {path.name} is not valid JSON ({error})")
                continue
            if not is_calibration:
                continue
            problems.extend(
                f"{sensor}: {problem}"
                for problem in _calibration_problems(path, data, modes.get(sensor, set()))
            )
        if calibrations == 0:
            problems.append(f"{sensor}: there is no calibration file such as {sensor}_v1.0.json")
    if problems:
        raise CameraPipelineError(
            "The tuning files cannot be used by the ISP. "
            + "; ".join(problems)
            + ". Use the calibration, automatic, and manual tuning files made for that sensor.",
            "TUNING_FILE_INVALID",
            3,
        )


def _add_tuning_folders(source: Path, destination: Path, sensors: list[str]) -> None:
    """Add one folder per custom sensor. Folders already present are kept."""
    _reject_symlinks(source)
    destination.mkdir(parents=True, exist_ok=True)
    missing: list[str] = []
    only_sensor = len(sensors) == 1
    for sensor in sensors:
        files_for_sensor = _json_for_sensor(sensor, source, only_sensor=only_sensor)
        if not files_for_sensor:
            missing.append(sensor)
            continue
        folder = destination / sensor
        folder.mkdir(parents=True, exist_ok=True)
        for item in files_for_sensor:
            target = folder / item.name
            if target.exists() and target.read_bytes() != item.read_bytes():
                raise CameraPipelineError(
                    f"{item.name} appears more than once for {sensor} and the copies differ. "
                    "Keep one file of that name.",
                    "TUNING_FILE_CONFLICT",
                )
            shutil.copy2(item, target)
    if missing:
        raise CameraPipelineError(
            "Each custom sensor needs tuning files in a folder named for that sensor. Missing: "
            + ", ".join(missing)
            + ".",
            "TUNING_FILES_MISSING",
        )


def _select_xdc(selector: Path, fmc_id: str, filename: str) -> None:
    if not selector.is_file():
        raise CameraPipelineError(
            f"The Vitis AI source has no XDC selector at {selector}, so the custom XDC cannot be used.",
            "XDC_SELECTOR_UNKNOWN",
            3,
        )
    text = selector.read_text(encoding="utf-8")
    quoted = f'$fmc_card eq "{fmc_id}"'
    if quoted in text:
        return
    branch = (
        f'}} elseif {{$fmc_card eq "{fmc_id}"}} {{\n'
        f'  set fmc_xdc "$constrs_dir/{filename}"\n'
        '} else {\n'
        '  set fmc_xdc "$constrs_dir/vek385_fmc_9296a.xdc"\n}'
    )
    if KNOWN_XDC_ELSE not in text:
        raise CameraPipelineError(
            "The Vitis AI source XDC selector does not have the expected FMC branch.",
            "XDC_SELECTOR_UNKNOWN",
            3,
        )
    selector.write_text(text.replace(KNOWN_XDC_ELSE, branch, 1), encoding="utf-8")


def _xdc_code(xdc: Path) -> str:
    """The XDC text without comments."""
    return "\n".join(line.split("#", 1)[0] for line in xdc.read_text(encoding="utf-8", errors="ignore").splitlines())


def _build_cfg_value(path: Path, key: str) -> str | None:
    """The value a build.cfg line sets for key, or None when it does not set it."""
    if not path.is_file():
        return None
    value = None
    for line in path.read_text(encoding="utf-8").splitlines():
        name, separator, text = line.strip().partition("=")
        if separator and name.strip() == key and not name.startswith("#"):
            value = text.split("#", 1)[0].strip()
    return value


def ddr_layout(reference: Path, build_config: dict[str, Any] | None) -> str:
    """DDR_LAYOUT from the build config, or from build.cfg in the Vitis source. The default is x1x4."""
    return str(
        (build_config or {}).get("DDR_LAYOUT")
        or _build_cfg_value(reference / "build.cfg", "DDR_LAYOUT")
        or "x1x4"
    )


def hw_scripts(reference: Path, build_config: dict[str, Any] | None) -> Path:
    """The folder with the MIPI hardware scripts this build runs.

    Newer sources keep one folder per DDR_LAYOUT (hw/x1x4, hw/x1x2x2). Older sources
    keep the scripts in hw/.
    """
    layout = ddr_layout(reference, build_config)
    for folder in (reference / "hw" / layout, reference / "hw"):
        if (folder / XDC_SELECTOR).is_file():
            return folder
    raise CameraPipelineError(
        f"The Vitis AI source has no {XDC_SELECTOR} in hw/{layout} or hw, "
        "so the custom XDC cannot be used.",
        "XDC_SELECTOR_UNKNOWN",
        3,
    )


def _layout_note(reference: Path, build_config: dict[str, Any] | None) -> str:
    """How the hardware scripts were chosen, for error messages."""
    scripts = hw_scripts(reference, build_config)
    if scripts == reference / "hw":
        return "an older source that keeps the scripts in hw/"
    return f"DDR_LAYOUT={scripts.name}"


def stock_96716a_xdc(scripts: Path) -> str:
    """The XDC the hardware scripts use for 96716A: the 6-camera or the two-link pin file."""
    match = _STOCK_96716A_XDC.search((scripts / XDC_SELECTOR).read_text(encoding="utf-8"))
    if match is None:
        raise CameraPipelineError(
            "The Vitis AI source XDC selector does not have the expected FMC branch.",
            "XDC_SELECTOR_UNKNOWN",
            3,
        )
    return match.group(1)


def fmc_pinout(xdc: Path) -> str:
    """The pinout the custom XDC places: a built-in card name, or SIX_CAM_PINOUT for the 6-camera design."""
    ports = set(_XDC_PORT.findall(_xdc_code(xdc)))
    if ports == {"MIPI1", "MIPI3", "MIPI5"}:
        return SIX_CAM_PINOUT
    if ports == {"MIPI2", "MIPI3"}:
        return "96716A"
    if ports == {"MIPI2", "MIPI6"}:
        return "9296A"
    raise CameraPipelineError(
        f"{xdc.name} must place MIPI1, MIPI3 and MIPI5 (the 6-camera 96716A design), "
        f"MIPI2 and MIPI3 (96716A), or MIPI2 and MIPI6 (9296A). "
        f"It places: {', '.join(sorted(ports)) or 'no MIPI ports'}.",
        "XDC_PINOUT_UNKNOWN",
        3,
    )


def check_six_cam_xdc(xdc: Path, reference: Path, build_config: dict[str, Any] | None) -> None:
    """Stop before the build when a 6-camera pin file cannot build the 6-camera design.

    The design needs the FMC I2C pins for the three deserializer pairs, and hardware
    scripts that build 96716A as the 6-camera design (DDR_LAYOUT=x1x4 in newer sources).
    """
    found = set(_XDC_IIC.findall(_xdc_code(xdc)))
    missing = [f"FMC_IIC_{number}" for number in ("2", "3", "5") if number not in found]
    if missing:
        raise CameraPipelineError(
            f"{xdc.name} places MIPI1, MIPI3 and MIPI5, the 6-camera design, "
            f"but not the I2C pins {', '.join(missing)} that design needs.",
            "XDC_I2C_MISSING",
            3,
        )
    stock = stock_96716a_xdc(hw_scripts(reference, build_config))
    if stock != SIX_CAM_XDC:
        raise CameraPipelineError(
            f"{xdc.name} places MIPI1, MIPI3 and MIPI5, the 6-camera design, which needs "
            f"DDR_LAYOUT=x1x4. This Vitis AI source builds 96716A with {stock} "
            f"({_layout_note(reference, build_config)}).",
            "SIX_CAM_LAYOUT",
            3,
        )


def check_two_link_xdc(xdc: Path, reference: Path, build_config: dict[str, Any] | None) -> None:
    """Stop before the build when MIPI2 + MIPI3 pins meet hardware that has no such ports.

    With DDR_LAYOUT=x1x4, 96716A is the 6-camera design (MIPI1, MIPI3, MIPI5) and every
    other card gets MIPI2 + MIPI6, so no card name builds MIPI2 + MIPI3.
    """
    if stock_96716a_xdc(hw_scripts(reference, build_config)) == SIX_CAM_XDC:
        raise CameraPipelineError(
            f"{xdc.name} places MIPI2 and MIPI3, the two-link 96716A pinout. With "
            f"{_layout_note(reference, build_config)} the Vitis AI source builds "
            "96716A as the 6-camera design, which has no MIPI2 and MIPI3 pair. "
            "Set DDR_LAYOUT=x1x2x2 in build.cfg, or place MIPI1, MIPI3 and MIPI5.",
            "XDC_PINOUT_LAYOUT",
            3,
        )


def select_fmc_pinout(
    reference: Path, fmc_id: str, build_config: dict[str, Any] | None = None
) -> None:
    """Build a custom card with the MIPI and I2C ports its XDC places."""
    if fmc_id in {"9296A", "96716A"}:
        return
    xdc = reference / "hw/constraints" / xdc_filename(fmc_id)
    if not xdc.is_file() or fmc_pinout(xdc) != "96716A":
        return
    scripts = hw_scripts(reference, build_config)
    test = f'if {{$fmc_card in {{96716A {fmc_id}}}}} {{\n'
    for names in PINOUT_SCRIPTS:
        found = [scripts / name for name in names if (scripts / name).is_file()]
        if not found:
            raise CameraPipelineError(
                f"The Vitis AI source has no {' or '.join(names)} in "
                f"{scripts.relative_to(reference)}, so the MIPI2 and MIPI3 ports cannot "
                f"be selected for {fmc_id}.",
                "PINOUT_SELECTOR_UNKNOWN",
            )
        for script in found:
            text = script.read_text(encoding="utf-8")
            updated = _PINOUT_TEST.sub(lambda _match: test, text)
            if updated != text:
                script.write_text(updated, encoding="utf-8")


def _upsert_build_cfg(path: Path, updates: dict[str, str]) -> None:
    lines = path.read_text(encoding="utf-8").splitlines() if path.is_file() else []
    seen: set[str] = set()
    rewritten: list[str] = []
    for line in lines:
        stripped = line.strip()
        key = stripped.split("=", 1)[0] if "=" in stripped and not stripped.startswith("#") else ""
        if key in updates:
            rewritten.append(f"{key}={updates[key]}")
            seen.add(key)
        else:
            rewritten.append(line)
    for key, value in updates.items():
        if key not in seen:
            rewritten.append(f"{key}={value}")
    path.write_text("\n".join(rewritten).rstrip() + "\n", encoding="utf-8")


def ignore_generated(_directory: str, names: list[str]) -> set[str]:
    """Skip VCS metadata and Vivado products already in a working tree."""
    return {name for name in names if name in GENERATED_TREES}


def _write_camera_recipe(reference: Path) -> Path:
    recipe = reference / CAMERA_RECIPE
    files = recipe / "files"
    for name in ("fmc_drivers", "sensor_drivers", "tuning_files", "rpu"):
        (files / name).mkdir(parents=True, exist_ok=True)
    (recipe / "camera-inputs.bb").write_text(
        """SUMMARY = "FMC drivers, camera drivers, and tuning files"
LICENSE = "CLOSED"
SRC_URI = "file://fmc_drivers file://sensor_drivers file://tuning_files"
S = "${WORKDIR}"
DEPENDS += "base-passwd"
RDEPENDS:${PN} += "bash"
INHIBIT_PACKAGE_STRIP = "1"
INHIBIT_PACKAGE_DEBUG_SPLIT = "1"
INSANE_SKIP:${PN} += "arch"

do_install() {
    install -d ${D}/usr/share/camera
    cp -R --no-preserve=ownership ${WORKDIR}/fmc_drivers ${D}/usr/share/camera/
    cp -R --no-preserve=ownership ${WORKDIR}/sensor_drivers ${D}/usr/share/camera/
    install -d ${D}/usr/share/Tuning_files
    cp -R --no-preserve=ownership ${WORKDIR}/tuning_files/. ${D}/usr/share/Tuning_files/
}

FILES:${PN} += "/usr/share/camera /usr/share/Tuning_files"
""",
        encoding="utf-8",
    )
    _write_isp_firmware_append(recipe)
    for name in SUPPORTED_LISTS:
        if (files / name).is_file():
            _install_supported_file(reference, name)
    return files


def _write_isp_firmware_append(recipe: Path) -> None:
    """Replace the stock ISP firmware with the custom ELFs in files/rpu.

    visp_mbox loads isp-r52-N-firmware.elf from /lib/firmware, where isp-firmware
    installs the stock copies, so the custom ELFs must replace those files in that
    package. A second package installing the same paths fails the image build.
    """
    append = recipe / ISP_FIRMWARE_APPEND
    if not any((recipe / "files/rpu").glob("isp-r52-*-firmware.elf")):
        append.unlink(missing_ok=True)
        return
    append.write_text(
        """FILESEXTRAPATHS:prepend := "${THISDIR}/files:"
SRC_URI += "file://rpu"

do_install:append() {
    for elf in ${WORKDIR}/rpu/isp-r52-*-firmware.elf; do
        if [ -f "$elf" ]; then
            install -m 0644 "$elf" ${D}${base_libdir}/firmware/
        fi
    done
}
""",
        encoding="utf-8",
    )


def _install_supported_file(reference: Path, name: str) -> None:
    """Add one generated list to the camera-inputs recipe."""
    recipe = reference / CAMERA_RECIPE / "camera-inputs.bb"
    if not recipe.is_file():
        return
    text = recipe.read_text(encoding="utf-8")
    uri = f"file://{name}"
    marker = 'SRC_URI = "'
    start = text.find(marker)
    end = text.find('"\n', start)
    if start != -1 and end != -1 and uri not in text[start:end]:
        text = text[:end] + " " + uri + text[end:]
    hook = "    install -d ${D}/usr/share/camera\n"
    line = f"    install -m 0644 ${{WORKDIR}}/{name} ${{D}}/usr/share/camera/\n"
    if hook in text and line not in text:
        text = text.replace(hook, hook + line, 1)
    recipe.write_text(text, encoding="utf-8")


def _enable_camera_recipe(reference: Path) -> None:
    """Install camera-inputs in the image for any custom camera, FMC, XDC, or tuning input.

    The line goes after every isp-firmware line. Newer sources share one create_yocto.sh
    between boards and add isp-firmware once per board.
    """
    script = reference / "sw/yocto/create_yocto.sh"
    addition = 'IMAGE_INSTALL:append = " camera-inputs"'
    if not script.is_file():
        raise CameraPipelineError(
            f"The Yocto script was not found, so camera-inputs cannot be added: {script}.",
            "CAMERA_RECIPE_NOT_ENABLED",
        )
    lines = script.read_text(encoding="utf-8").splitlines(keepends=True)
    hooks = [i for i, line in enumerate(lines) if line.strip() == YOCTO_HOOK]
    if not hooks:
        raise CameraPipelineError(
            "create_yocto.sh does not add isp-firmware to the image, "
            "so camera-inputs cannot be added next to it.",
            "CAMERA_RECIPE_NOT_ENABLED",
        )
    changed = False
    for index in reversed(hooks):
        if index + 1 < len(lines) and lines[index + 1].strip() == addition:
            continue
        indent = lines[index][: len(lines[index]) - len(lines[index].lstrip())]
        lines.insert(index + 1, indent + addition + "\n")
        changed = True
    if changed:
        script.write_text("".join(lines), encoding="utf-8")


def uses_builtin_inputs(request: dict[str, Any]) -> bool:
    """A validated design without extra files builds from the release source as shipped."""
    return bool(request.get("validated")) and not any(
        request.get(name) for name in ("xdc", "fmc_drivers", "camera_drivers", "tuning_files")
    )


VVAS_RECIPE = "sw/yocto/meta-vitis-ai/recipes-vaiml-examples/vvas"


# Added only when camera-inputs does not install the list, so it is not installed twice.
CAMERA_LIST_BBAPPEND = """
SRC_URI:append = " file://supported_cameras.txt"

do_install:append() {
    install -d ${D}/usr/share/camera
    install -m 0644 ${WORKDIR}/supported_cameras.txt ${D}/usr/share/camera/supported_cameras.txt
}

FILES:${PN} += "/usr/share/camera"
"""


def install_camera_examples(source: Path) -> None:
    """Add the camera list to the VVAS recipe when camera-inputs does not install it.

    The init and run scripts come from the VVAS release, not from this package.
    """
    reference = source / load_catalog()["release"]["reference_design"]
    listing = reference / "sw/camera/supported_cameras.txt"
    if (reference / CAMERA_RECIPE / "camera-inputs.bb").is_file() or not listing.is_file():
        return
    recipe = reference / VVAS_RECIPE
    destination = recipe / "files"
    destination.mkdir(parents=True, exist_ok=True)
    (destination / "supported_cameras.txt").write_bytes(listing.read_bytes())
    data = files("camera_pipeline").joinpath("data")
    text = data.joinpath("vvas-examples.bbappend").read_text(encoding="utf-8")
    (recipe / "vvas-examples.bbappend").write_text(
        text.rstrip("\n") + "\n" + CAMERA_LIST_BBAPPEND, encoding="utf-8"
    )


def check_custom_inputs(
    reference: Path | None,
    xdc: Path | str | None,
    camera_drivers: Path | str | None,
    tuning_files: Path | str | None,
    build_config: dict[str, Any] | None,
) -> None:
    """Report an unusable pin file or tuning file before the build starts.

    install_inputs makes the same checks when it copies the files into the private
    source copy, which is after the confirmation question. Running them first reports
    a bad input before any stage starts. reference is the reference design in the
    clone. Without it, the checks that read the hardware scripts are left for later.
    """
    if xdc:
        # The build request holds the resolved path, so resolve it here the same way.
        xdc_source = resolve_xdc(Path(xdc).expanduser().resolve())
        if xdc_source is None:
            raise CameraPipelineError(f"The xdc file was not found: {xdc}.", "XDC_NOT_FOUND", 3)
        if xdc_source.is_symlink():
            raise CameraPipelineError("The XDC path is a symlink.", "CUSTOMER_INPUT_SYMLINK", 3)
        xdc_source = xdc_source.resolve()
        pinout = fmc_pinout(xdc_source)
        if reference is not None:
            if pinout == SIX_CAM_PINOUT:
                check_six_cam_xdc(xdc_source, reference, build_config)
            elif pinout == "96716A":
                check_two_link_xdc(xdc_source, reference, build_config)
    if tuning_files and camera_drivers:
        check_tuning_files(
            Path(tuning_files).expanduser().resolve(),
            identify_sensors(camera_drivers),
            sensor_modes(camera_drivers),
        )


def install_inputs(source: Path, request: dict[str, Any]) -> None:
    """Copy the camera inputs into the private source copy."""
    reference = source / load_catalog()["release"]["reference_design"]
    if uses_builtin_inputs(request):
        build_config = dict(request.get("build_config") or {})
        build_config["FMC_CARD"] = str(request["fmc_id"])
        _upsert_build_cfg(reference / "build.cfg", {key: str(value) for key, value in build_config.items()})
        _write_supported_cameras(reference, [])
        return
    gaps = input_gaps(
        xdc=request.get("xdc"),
        fmc_drivers=request.get("fmc_drivers"),
        camera_drivers=request.get("camera_drivers"),
        tuning_files=request.get("tuning_files"),
    )
    if gaps:
        missing = ", ".join(gap["item"] for gap in gaps)
        raise CameraPipelineError(
            f"Inputs are missing: {missing}.",
            "CUSTOMER_INPUT_MISSING",
            details={"missing": gaps},
        )
    if not reference.is_dir():
        raise CameraPipelineError(
            f"The Vitis AI source is missing {REFERENCE}.",
            "SOURCE_INVALID",
        )
    fmc_id = str(request["fmc_id"])
    six_cam = False
    if request.get("xdc"):
        filename = xdc_filename(fmc_id)
        xdc_destination = reference / "hw/constraints" / filename
        xdc_destination.parent.mkdir(parents=True, exist_ok=True)
        xdc_source = resolve_xdc(request["xdc"])
        if xdc_source is None:
            raise CameraPipelineError(
                f"The xdc file was not found: {request['xdc']}.",
                "XDC_NOT_FOUND",
                3,
            )
        if xdc_source.is_symlink():
            raise CameraPipelineError("The XDC path is a symlink.", "CUSTOMER_INPUT_SYMLINK", 3)
        xdc_source = xdc_source.resolve()
        pinout = fmc_pinout(xdc_source)
        six_cam = pinout == SIX_CAM_PINOUT
        if six_cam:
            check_six_cam_xdc(xdc_source, reference, request.get("build_config"))
        elif pinout == "96716A":
            check_two_link_xdc(xdc_source, reference, request.get("build_config"))
        shutil.copy2(xdc_source, xdc_destination)
        if six_cam:
            shutil.copy2(xdc_source, reference / "hw/constraints" / SIX_CAM_XDC)
        else:
            scripts = hw_scripts(reference, request.get("build_config"))
            _select_xdc(scripts / XDC_SELECTOR, fmc_id, filename)
            select_fmc_pinout(reference, fmc_id, request.get("build_config"))

    files = _write_camera_recipe(reference)
    build_config = dict(request.get("build_config") or {})
    build_config["FMC_CARD"] = fmc_id
    if six_cam:
        # Hardware uses the validated 96716A 6-camera path with the custom pins.
        build_config.update({"FMC_CARD": "96716A", "MIPI": 1})
    if request.get("camera_drivers"):
        camera_drivers = Path(request["camera_drivers"]).expanduser().resolve()
        _copy_tree(camera_drivers, reference / "sw/camera/sensor_drivers")
        _copy_tree(camera_drivers, files / "sensor_drivers")
        build_config["CAMERA_SENSOR_DRIVERS"] = "sw/camera/sensor_drivers"
    custom_sensors = identify_sensors(request["camera_drivers"]) if request.get("camera_drivers") else []
    if request.get("tuning_files"):
        tuning_files = Path(request["tuning_files"]).expanduser().resolve()
        check_tuning_files(tuning_files, custom_sensors, sensor_modes(request.get("camera_drivers")))
        _add_tuning_folders(tuning_files, reference / "sw/camera/tuning_files", custom_sensors)
        _add_tuning_folders(tuning_files, files / "tuning_files", custom_sensors)
        build_config["CAMERA_TUNING_FILES"] = "sw/camera/tuning_files"
    if request.get("fmc_drivers"):
        fmc_drivers = Path(request["fmc_drivers"]).expanduser().resolve()
        _copy_tree(fmc_drivers, reference / "sw/camera/fmc_drivers")
        _copy_tree(fmc_drivers, files / "fmc_drivers")
        build_config["CAMERA_FMC_DRIVERS"] = "sw/camera/fmc_drivers"
    custom_fmc_row: tuple[str, int] | None = None
    if request.get("fmc_drivers") and fmc_id not in {"9296A", "96716A"}:
        symbol = fmc_symbol(request["fmc_drivers"])
        if symbol is None:
            raise CameraPipelineError(
                "The FMC driver must define the firmware object, "
                'for example IsiFmc_t g_fmc_12345a.',
                "FMC_OBJECT_MISSING",
            )
        custom_fmc_row = (fmc_id, fmc_select_id(fmc_number_for(symbol)))
    if request.get("camera_drivers"):
        _write_supported_cameras(reference, custom_sensors, files)
        _install_supported_file(reference, "supported_cameras.txt")
    if custom_fmc_row is not None:
        _write_supported_fmcs(reference, custom_fmc_row, files)
        _install_supported_file(reference, "supported_fmc.txt")
        write_supported_sensorid(reference, files)
        _install_supported_file(reference, "supported_sensorid.txt")
    _enable_camera_recipe(reference)
    _upsert_build_cfg(reference / "build.cfg", {key: str(value) for key, value in build_config.items()})
