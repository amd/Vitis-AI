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

"""Read the JSON input for the ll_sensor_config commands."""
from __future__ import annotations

import json
import os
from pathlib import Path
from typing import Any

from .catalog import load_catalog, repository_root
from .errors import CameraPipelineError

HOST_FIELDS = ("source",)
GENERATED_FIELDS = ("toolchain", "xilinx_path", "sysroot", "work_root", "output")
CAMERA_FIELDS = (
    "xdc",
    "fmc_drivers",
    "camera_drivers",
    "tuning_files",
)
START_FIELDS = ("design", *HOST_FIELDS)
OPTIONAL_FIELDS = (
    *CAMERA_FIELDS,
    *GENERATED_FIELDS,
    "xilinxd_license_file",
    "run_id",
    "yocto_tmp_dir",
    "wheelhouse",
    "oci_archive",
    "image",
    "runtime",
    "release_manifest",
)
PATH_FIELDS = (
    "source",
    "toolchain",
    "sysroot",
    "work_root",
    "output",
    *CAMERA_FIELDS,
    "yocto_tmp_dir",
    "wheelhouse",
    "oci_archive",
    "release_manifest",
)
CUSTOM_DESIGN = "custom"
VALIDATED_BLANK = "Blank for a validated design."
# Help text shipped in templates/build.json. Leaving it in the file is the same as blank.
PLACEHOLDER_VALUES = frozenset(
    {
        "Place your .xdc file in a folder and set this field to the file or the folder when it contains one .xdc file. Leave blank to use the FMC already in the Vitis source.",
        "Create a folder, place your FMC driver source files in it, and set this field to that folder. Leave blank to use the FMC already in the Vitis source.",
        "Create a folder, place your camera driver source files in it, and set this field to that folder. Leave blank, with tuning_files blank, to use the camera already in the Vitis source.",
        "Create a folder, place one directory per sensor in it, and set this field to that folder. Leave blank, with camera_drivers blank, to use the camera already in the Vitis source.",
    }
)
CAMERA_FIELD_HELP = {
    "xdc": "xdc: place your FMC pin constraints file (.xdc) in a folder, then set xdc to the file or the folder when it contains one .xdc file. Leave blank to use the FMC already in the Vitis source",
    "fmc_drivers": "fmc_drivers: create a folder, place your FMC driver source files in it, and set fmc_drivers to that folder. Leave blank to use the FMC driver sources already in the Vitis source",
    "camera_drivers": "camera_drivers: create a folder, place your camera driver source files in it, and set camera_drivers to that folder. Leave blank, with tuning_files blank, to use the camera already in the Vitis source",
    "tuning_files": (
        "tuning_files: create a folder, place one directory per sensor in it, and set tuning_files to that folder. "
        "Each directory has the calibration file, the automatic tuning file, and the manual tuning file, "
        "such as OX03F10/OX03F10_v1.0.json, OX03F10/auto_OX03F10_v1.0.json, and OX03F10/manual_OX03F10_v1.0.json. "
        "Leave blank, with camera_drivers blank, to use the camera already in the Vitis source"
    ),
}


def validated_designs() -> dict[str, dict[str, Any]]:
    """Map each validated design name to its FMC card and cameras."""
    designs: dict[str, dict[str, Any]] = {}
    for row in load_catalog()["packages"].values():
        designs[str(row["design"])] = {
            "fmc_id": str(row["fmc_id"]),
            "sensor_id": [str(item) for item in row["sensor_id"]],
        }
    return designs


def _path(base: Path, value: str) -> str:
    path = Path(value).expanduser()
    if not path.is_absolute():
        path = base / path
    return str(path)


def load_config(path: Path) -> dict[str, Any]:
    """Parse one JSON input file. Relative paths are relative to that file."""
    path = path.expanduser()
    if not path.is_file():
        raise CameraPipelineError(
            f"JSON input file not found: {path}",
            "CONFIG_NOT_FOUND",
            3,
        )
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        raise CameraPipelineError(
            f"JSON input is not valid JSON: {exc.msg} (line {exc.lineno}).",
            "CONFIG_INVALID",
            3,
        ) from exc
    if not isinstance(data, dict):
        raise CameraPipelineError(
            "JSON input must be an object.",
            "CONFIG_INVALID",
            3,
        )
    unknown = sorted(set(data) - set(START_FIELDS) - set(OPTIONAL_FIELDS))
    if unknown:
        raise CameraPipelineError(
            "JSON input has unknown fields: " + ", ".join(unknown) + ".",
            "CONFIG_INVALID",
            3,
        )
    base = path.resolve().parent
    config: dict[str, Any] = {}
    for key in (*START_FIELDS, *OPTIONAL_FIELDS):
        value = data.get(key, "")
        if value is None:
            value = ""
        if not isinstance(value, str):
            raise CameraPipelineError(
                f"JSON field {key} must be a string.",
                "CONFIG_INVALID",
                3,
            )
        value = value.strip()
        if key in CAMERA_FIELDS and (value in PLACEHOLDER_VALUES or value.startswith(VALIDATED_BLANK)):
            value = ""
        if key == "xilinx_path" and value:
            value = ":".join(
                _path(base, part.strip()) for part in value.split(":") if part.strip()
            )
        elif key == "source" and value:
            value = str(repository_root(Path(_path(base, value))))
        elif key in PATH_FIELDS and value:
            value = _path(base, value)
        elif key == "xilinxd_license_file" and value:
            value = str(Path(value).expanduser())
        elif key == "design":
            value = value.lower()
        config[key] = value
    config["config_path"] = str(path.resolve())
    return config


def resolve_design(config: dict[str, Any]) -> dict[str, Any]:
    """Return the FMC card and cameras for a validated design, or {} for custom."""
    design = config.get("design") or ""
    designs = validated_designs()
    names = ", ".join([*designs, CUSTOM_DESIGN])
    if not design:
        raise CameraPipelineError(
            f"The JSON input is missing: design. Set it to one of: {names}.",
            "CONFIG_INCOMPLETE",
            3,
        )
    if design == CUSTOM_DESIGN:
        has_fmc = bool(config.get("xdc") or config.get("fmc_drivers"))
        has_camera = bool(config.get("camera_drivers") or config.get("tuning_files"))
        if not has_fmc and not has_camera:
            raise CameraPipelineError(
                "A custom design takes xdc, fmc_drivers, camera_drivers, and tuning_files. "
                "Leave xdc and fmc_drivers blank to use the FMC already in the Vitis source. "
                "Leave camera_drivers and tuning_files blank to use the camera already in the Vitis source. "
                "Set at least one of those pairs.",
                "CUSTOM_INPUT_MISSING",
                3,
            )
        return {}
    if design not in designs:
        raise CameraPipelineError(
            f"Unknown design: {design}. Use one of: {names}.",
            "DESIGN_UNKNOWN",
            3,
        )
    extra = [field for field in CAMERA_FIELDS if config.get(field)]
    if extra:
        raise CameraPipelineError(
            f"The validated design {design} already includes its FMC and camera files. "
            "Remove " + ", ".join(extra) + ", or set design to custom to use your own files.",
            "CONFIG_INVALID",
            3,
        )
    return designs[design]


def toolchain_from_environment() -> Path:
    """The toolchain is the parent of $XILINX_VIVADO after the release document's setup."""
    raw = os.environ.get("XILINX_VIVADO", "").strip()
    if not raw:
        raise CameraPipelineError(
            "Source the Vitis tools as the release document describes, then run this command again.",
            "TOOLCHAIN_UNSET",
            3,
        )
    vivado = Path(raw).expanduser().resolve()
    toolchain = vivado.parent if (vivado / "settings64.sh").is_file() else vivado
    settings = (
        toolchain / "Vivado" / "settings64.sh",
        toolchain / "Vitis" / "settings64.sh",
    )
    if not all(path.is_file() for path in settings):
        raise CameraPipelineError(
            "Source the Vitis tools as the release document describes. "
            f"{toolchain} does not contain Vivado/settings64.sh and Vitis/settings64.sh.",
            "TOOLCHAIN_INVALID",
            3,
        )
    return toolchain


def host_layout(config: dict[str, Any]) -> dict[str, str]:
    """Work, output, and sysroot sit beside the source the user provided.

    The directory name has no '.'. Vivado HLS fails when a folder name in
    the project path contains one. A '.' in the source directory name is
    replaced with '_'.
    """
    source = repository_root(Path(config["source"]))
    bundle = source.parent / f"{source.name.replace('.', '_')}_ll_sensor_config"
    names = {
        "work_root": "work",
        "output": "output",
        "sysroot": "sysroot",
    }
    layout: dict[str, str] = {}
    for key, name in names.items():
        layout[key] = config[key] if config.get(key) else str(bundle / name)
    return layout


def apply_host_defaults(config: dict[str, Any], *, create: bool) -> None:
    """Fill toolchain, patches, and the directories the script owns."""
    if not config.get("toolchain"):
        config["toolchain"] = str(toolchain_from_environment())
    if not config.get("xilinx_path"):
        patches = os.environ.get("XILINX_PATH", "").strip()
        if not patches:
            raise CameraPipelineError(
                "Export XILINX_PATH as the release document describes, then run this command again.",
                "XILINX_PATH_UNSET",
                3,
            )
        config["xilinx_path"] = patches
    for key, path in host_layout(config).items():
        config[key] = path
        # The artifact folder is created later as output-<UTC time>.
        if create and key != "output":
            Path(path).mkdir(parents=True, exist_ok=True)


def require_fields(config: dict[str, Any], fields: tuple[str, ...]) -> None:
    """Stop when the JSON input does not contain the fields a command needs."""
    missing = [field for field in fields if not config.get(field)]
    if missing:
        raise CameraPipelineError(
            "The JSON input is missing: " + ", ".join(missing) + ".",
            "CONFIG_INCOMPLETE",
            3,
        )


def apply_settings(config: dict[str, Any]) -> None:
    """Apply host settings from the JSON input to this process."""
    license_file = config.get("xilinxd_license_file") or ""
    if license_file:
        os.environ["XILINXD_LICENSE_FILE"] = license_file
    yocto_tmp = config.get("yocto_tmp_dir") or ""
    if yocto_tmp:
        os.environ["YOCTO_TMP_DIR"] = yocto_tmp
