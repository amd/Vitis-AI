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

"""Load and validate the immutable release catalog."""
from __future__ import annotations

import json
from importlib.resources import files
from pathlib import Path
from typing import Any

from .errors import CameraPipelineError


def load_catalog() -> dict[str, Any]:
    resource = files("camera_pipeline").joinpath("data/packages.json")
    try:
        data = json.loads(resource.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise CameraPipelineError(str(exc), "CATALOG_INVALID") from exc
    if data.get("schema_version") != 1:
        raise CameraPipelineError("Unsupported catalog schema.", "CATALOG_SCHEMA")
    if set(data.get("packages") or {}) != {"M1-C01", "M1-C03", "M1-M02"}:
        raise CameraPipelineError(
            "Release catalog must contain exactly M1-C01, M1-C03, and M1-M02.",
            "CATALOG_SCOPE",
        )
    return data


def repository_root(source: Path) -> Path:
    """Return the clone root for a build.json source path.

    source is versal_2ve/reference_design/vek385/rev-b inside the Vitis AI
    source, or the clone root that contains that directory.
    """
    source = Path(source).expanduser().resolve()
    relative = Path(str(load_catalog()["release"]["reference_design"]))
    if (source / relative).is_dir():
        return source
    parts = relative.parts
    if (
        source.is_dir()
        and len(source.parts) >= len(parts)
        and tuple(source.parts[-len(parts) :]) == parts
    ):
        root = source
        for _part in parts:
            root = root.parent
        return root
    raise CameraPipelineError(
        "Set source to "
        f"{relative.as_posix()} inside the Vitis AI source. "
        f"{source} is not that directory.",
        "SOURCE_INVALID",
    )
