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

"""Path-safe hashing and manifest verification."""
from __future__ import annotations

import fcntl
import hashlib
import json
import os
from contextlib import contextmanager
import tempfile
from pathlib import Path
from typing import Iterable

from .errors import CameraPipelineError


@contextmanager
def state_lock(directory: Path):
    """One writer at a time for a build directory and its run folders."""
    directory.mkdir(parents=True, exist_ok=True)
    handle = (directory / ".state.lock").open("a+")
    try:
        fcntl.flock(handle.fileno(), fcntl.LOCK_EX)
        yield
    finally:
        fcntl.flock(handle.fileno(), fcntl.LOCK_UN)
        handle.close()


def safe_path(root: Path, relative: str) -> Path:
    path = (root / relative).resolve()
    try:
        path.relative_to(root.resolve())
    except ValueError as exc:
        raise CameraPipelineError(
            f"Path escapes release root: {relative}", "UNSAFE_PATH"
        ) from exc
    return path


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(8 * 1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def files_under(path: Path) -> list[Path]:
    if path.is_file():
        return [path]
    if path.is_dir():
        return sorted(item for item in path.rglob("*") if item.is_file())
    return []


def verify_hashes(root: Path, paths: Iterable[Path], hashes: dict[str, str]) -> None:
    for path in sorted(set(paths)):
        relative = path.relative_to(root).as_posix()
        expected = hashes.get(relative)
        if not expected:
            raise CameraPipelineError(
                f"Missing SHA-256 for {relative}.", "CHECKSUM_MISSING"
            )
        if sha256(path).lower() != str(expected).lower():
            raise CameraPipelineError(
                f"SHA-256 mismatch for {relative}.", "CHECKSUM_MISMATCH"
            )


def read_json(path: Path) -> dict:
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise CameraPipelineError(str(exc), "MANIFEST_INVALID") from exc


def write_json(path: Path, value: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    descriptor, temporary = tempfile.mkstemp(
        prefix=f".{path.name}.", suffix=".tmp", dir=path.parent
    )
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8") as stream:
            stream.write(json.dumps(value, indent=2) + "\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, path)
    except Exception:
        Path(temporary).unlink(missing_ok=True)
        raise


def _known_configuration(configuration_id: str) -> bool:
    return configuration_id in {"M1-C01", "M1-C03", "M1-M02"} or configuration_id.startswith("custom-")


def verify_output(root: Path) -> dict:
    root = root.expanduser().resolve()
    manifest_path = root / "output-manifest.json"
    if not manifest_path.is_file():
        raise CameraPipelineError(
            "The output is not ready to verify. Wait until build-status says the build is complete.",
            "OUTPUT_NOT_READY",
        )
    data = read_json(manifest_path)
    required = {"example_design", "xsa", "boot_bin", "rootfs"}
    allowed = required | {"test_package", "overlay"}
    artifacts = data.get("artifacts") or {}
    missing = sorted(required - set(artifacts))
    extra = sorted(set(artifacts) - allowed)
    if (
        data.get("schema_version") != 1
        or missing
        or extra
        or not _known_configuration(str(data.get("configuration_id") or ""))
        or not {"image", "toolchain", "run_id"}.issubset(
            data.get("provenance") or {}
        )
    ):
        raise CameraPipelineError(
            "Output manifest is incomplete"
            + (": " + ", ".join(missing) if missing else "."),
            "OUTPUT_MANIFEST_INVALID",
        )
    relative_artifacts = [str(relative) for relative in artifacts.values()]
    if len(set(relative_artifacts)) != len(relative_artifacts):
        raise CameraPipelineError(
            "Output artifacts must use distinct paths.", "OUTPUT_MANIFEST_INVALID"
        )
    for relative in artifacts.values():
        path = safe_path(root, str(relative))
        found = files_under(path)
        if not found:
            raise CameraPipelineError(
                f"Output artifact is missing: {relative}", "OUTPUT_INCOMPLETE"
            )
    hashes = data.get("sha256") or {}
    recorded = set(hashes)
    actual = {
        path.relative_to(root).as_posix()
        for path in root.rglob("*")
        if path.is_file() and path != manifest_path
    }
    if recorded != actual:
        raise CameraPipelineError(
            "Output checksum inventory does not match output files.",
            "OUTPUT_MANIFEST_INVALID",
        )
    verify_hashes(root, [safe_path(root, relative) for relative in hashes], hashes)
    return {
        "ok": True,
        "configuration_id": data.get("configuration_id"),
        "artifacts": artifacts,
        "provenance": data.get("provenance") or {},
    }
