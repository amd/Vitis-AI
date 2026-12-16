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

"""Resolve supplied inputs without model interpretation."""
from __future__ import annotations

from typing import Any

from .catalog import load_catalog
from .errors import CameraPipelineError


def normalize_fmc(value: str | None) -> str | None:
    if not value:
        return None
    return value.strip().upper().replace("FMC-", "").replace("FMC_", "")


def normalize_sensors(values: str | list[str] | None) -> list[str]:
    if isinstance(values, str):
        values = [values]
    result: set[str] = set()
    for value in values or []:
        for part in value.replace("+", ",").split(","):
            sensor = part.strip().upper().replace("-", "").replace("_", "")
            if sensor:
                result.add(sensor)
    return sorted(result)


def list_packages() -> dict[str, Any]:
    catalog = load_catalog()
    release = catalog["release"]
    packages = []
    for package_id, row in catalog["packages"].items():
        packages.append(
            {
                "package": row["package"],
                "id": package_id,
                "design": str(row["design"]),
                "fmc_id": str(row["fmc_id"]),
                "sensor_id": ",".join(row["sensor_id"]),
            }
        )
    return {
        "ok": True,
        "board": release["board"],
        "max_camera_support": release["max_camera_support"],
        "cameras_connected": release["cameras_connected"],
        "packages": packages,
    }


def resolve(fmc_id: str | None, sensor_id: str | list[str] | None) -> dict[str, Any]:
    fmc = normalize_fmc(fmc_id)
    sensors = normalize_sensors(sensor_id)
    if not fmc:
        raise CameraPipelineError(
            "FMC ID is required.",
            "FMC_ID_REQUIRED",
            3,
        )
    if not sensors:
        raise CameraPipelineError(
            "Camera ID is required.",
            "SENSOR_ID_REQUIRED",
            3,
        )
    catalog = load_catalog()
    release = catalog["release"]
    matched = None
    for package_id, row in catalog["packages"].items():
        if fmc == str(row["fmc_id"]) and sensors == sorted(str(item) for item in row["sensor_id"]):
            matched = (package_id, row)
            break
    if matched:
        package_id, row = matched
        configuration_id = package_id
        package_number = row["package"]
        validated = True
    else:
        configuration_id = "custom-" + fmc + "-" + "-".join(sensors)
        package_number = None
        validated = False
    build_config = dict(release["build_config"])
    build_config["FMC_CARD"] = fmc
    return {
        "ok": True,
        "supported": True,
        "validated": validated,
        "configuration_id": configuration_id,
        "package": package_number,
        "fmc_id": fmc,
        "sensor_id": ",".join(sensors),
        "board": release["board"],
        "max_camera_support": release["max_camera_support"],
        "build_config": build_config,
        "metadata": release["fixed_metadata"] if validated else {},
        "required_inputs": ["source"],
    }


def public_resolution(
    fmc_id: str | None, sensor_id: str | list[str] | None
) -> dict[str, Any]:
    """Return the public result without internal validation labels."""
    result = dict(resolve(fmc_id, sensor_id))
    result.pop("configuration_id", None)
    result.pop("package", None)
    result["camera_id"] = result.pop("sensor_id")
    return result


def public_package_list() -> dict[str, Any]:
    """List validated FMC/camera combinations without internal package names."""
    result = dict(list_packages())
    packages = []
    for row in result["packages"]:
        public = {
            key: value
            for key, value in row.items()
            if key not in {"id", "package", "sensor_id"}
        }
        public["camera_id"] = row["sensor_id"]
        packages.append(public)
    result["packages"] = packages
    return result
