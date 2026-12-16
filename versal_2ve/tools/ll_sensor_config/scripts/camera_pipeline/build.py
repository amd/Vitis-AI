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

"""Start and inspect resumable offline builds."""
from __future__ import annotations

import hashlib
import os
import re
import signal
import subprocess
import sys
import time
import uuid
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Callable

from .catalog import repository_root
from .errors import CameraPipelineError
from .environment import prepare, resolve_inputs
from .inputs import input_gaps
from .manifest import read_json, state_lock, write_json
from .progress import STAGE_LABELS, STAGE_ORDER, describe_progress, launcher_command

RUN_ID = re.compile(r"^[A-Za-z0-9][A-Za-z0-9_-]{0,127}$")
STAGES = STAGE_ORDER


def _now() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _run_dir(work_root: Path, run_id: str) -> Path:
    if not RUN_ID.fullmatch(run_id):
        raise CameraPipelineError("Invalid run ID.", "RUN_ID_INVALID", 3)
    return work_root.expanduser().resolve() / run_id


def _process_alive(run_dir: Path, state: dict[str, Any]) -> bool:
    pid = state.get("pid")
    expected_start_time = None
    process_path = run_dir / "runner-process.json"
    if process_path.is_file():
        process = read_json(process_path)
        if not isinstance(pid, int):
            pid = process.get("pid")
        expected_start_time = process.get("start_time")
    if not isinstance(pid, int):
        return False
    stat_path = Path(f"/proc/{pid}/stat")
    try:
        fields = stat_path.read_text(encoding="utf-8").split()
    except OSError:
        return False
    if len(fields) < 22 or fields[2] == "Z":
        return False
    return expected_start_time is None or fields[21] == str(expected_start_time)


def _attach_running(work_root: Path, run_id: str) -> dict[str, Any] | None:
    """Return the running build so the caller can show it, without starting another."""
    run_dir = _run_dir(work_root, run_id)
    state_path = run_dir / "state.json"
    if not state_path.is_file():
        return None
    state = read_json(state_path)
    if state.get("status") not in {"starting", "running"} or not _process_alive(run_dir, state):
        return None
    request = read_json(run_dir / "request.json") if (run_dir / "request.json").is_file() else {}
    return {
        "ok": True,
        "run_id": run_id,
        "status": "running",
        "resumed": False,
        "attached": True,
        "run_dir": str(run_dir),
        "pid": state.get("pid"),
        "output": str(request.get("output") or ""),
        "fmc_id": str(request.get("fmc_id") or ""),
        "sensor_id": str(request.get("sensor_id") or ""),
    }


def _inputs_fingerprint(*paths: Path | None) -> str:
    """Hash the supplied camera files so edits start a fresh build."""
    if not any(paths):
        return ""
    digest = hashlib.sha256()
    for root in paths:
        if not root:
            digest.update(b"-\0")
            continue
        root = root.expanduser()
        files = [root] if root.is_file() else sorted(p for p in root.rglob("*") if p.is_file()) if root.is_dir() else []
        for path in files:
            digest.update(str(path.relative_to(root) if path != root else path.name).encode() + b"\0")
            try:
                digest.update(path.read_bytes())
            except OSError:
                pass
        digest.update(b"\1")
    return digest.hexdigest()


def _same_request(old: dict[str, Any], new: dict[str, Any]) -> bool:
    """Compare two requests; builds recorded before input fingerprints still match by path."""
    ignore = {"run_id", "output", "source"} | (
        {"inputs_sha256"} if "inputs_sha256" not in old else set()
    )
    if _source_key(Path(str(old.get("source") or ""))) != _source_key(
        Path(str(new.get("source") or ""))
    ):
        return False
    return {k: v for k, v in old.items() if k not in ignore} == {
        k: v for k, v in new.items() if k not in ignore
    }


def _request(
    package: dict[str, Any],
    *,
    source: Path,
    xdc: Path | None,
    fmc_drivers: Path | None,
    camera_drivers: Path | None,
    tuning_files: Path | None = None,
    wheelhouse: Path | None,
    sysroot: Path | None,
    oci_archive: Path | None,
    release_manifest: Path | None,
    image: str,
    runtime: str,
    toolchain: Path,
    output: Path,
    xilinx_path: str,
    design: str = "",
) -> dict[str, Any]:
    def text(path: Path | None) -> str:
        return str(path.expanduser().resolve()) if path else ""

    return {
        "schema_version": 1,
        "run_id": "",
        "configuration_id": package["configuration_id"],
        "fmc_id": package["fmc_id"],
        "sensor_id": package["sensor_id"],
        "source": str(source.expanduser().resolve()),
        "xdc": text(xdc),
        "fmc_drivers": text(fmc_drivers),
        "camera_drivers": text(camera_drivers),
        "tuning_files": text(tuning_files),
        "inputs_sha256": _inputs_fingerprint(xdc, fmc_drivers, camera_drivers, tuning_files),
        "validated": package["validated"],
        "wheelhouse": text(wheelhouse),
        "sysroot": text(sysroot),
        "oci_archive": text(oci_archive),
        "release_manifest": text(release_manifest),
        "image": image,
        "runtime": runtime,
        "toolchain": str(toolchain.expanduser().resolve()),
        "output": str(output.expanduser().resolve()),
        "xilinx_path": xilinx_path,
        "design": design,
        "build_config": package["build_config"],
    }


def start_build(**kwargs: Any) -> dict[str, Any]:
    """Serialize the start decision so two commands cannot launch the same build."""
    work_root = Path(kwargs["work_root"]).expanduser()
    work_root.mkdir(parents=True, exist_ok=True)
    kwargs["work_root"] = work_root
    with state_lock(work_root):
        return _start_build_locked(**kwargs)


def _start_build_locked(
    *,
    fmc_id: str | None = None,
    sensor_id: str | list[str] | None = None,
    source: Path,
    release_manifest: Path | None,
    toolchain: Path,
    work_root: Path,
    output: Path,
    wheelhouse: Path | None = None,
    oci_archive: Path | None = None,
    image: str = "",
    runtime: str = "",
    xilinx_path: str = "",
    design: str = "",
    resume_run_id: str | None = None,
    on_finished: Callable[[dict[str, str]], bool] | None = None,
    on_running: Callable[[dict[str, Any]], bool] | None = None,
    on_inputs: Callable[[dict[str, Any], dict[str, str]], bool] | None = None,
    xdc: Path | None = None,
    fmc_drivers: Path | None = None,
    camera_drivers: Path | None = None,
    tuning_files: Path | None = None,
    sysroot: Path | None = None,
    report: Callable[[str], None] | None = None,
) -> dict[str, Any]:
    if runtime and runtime not in {"podman", "docker"}:
        raise CameraPipelineError(
            "Container runtime must be podman or docker.", "RUNTIME_INVALID", 3
        )
    package = resolve_inputs(
        fmc_id, sensor_id, xdc, fmc_drivers, camera_drivers, source, tuning_files
    )
    request = _request(
        package,
        source=source,
        xdc=xdc,
        fmc_drivers=fmc_drivers,
        camera_drivers=camera_drivers,
        tuning_files=tuning_files,
        wheelhouse=wheelhouse,
        sysroot=sysroot,
        oci_archive=oci_archive,
        release_manifest=release_manifest,
        image=image,
        runtime=runtime,
        toolchain=toolchain,
        output=output,
        xilinx_path=xilinx_path,
        design=design,
    )
    if any((xdc, fmc_drivers, camera_drivers, tuning_files)):
        gaps = input_gaps(
            xdc=xdc,
            fmc_drivers=fmc_drivers,
            camera_drivers=camera_drivers,
            tuning_files=tuning_files,
        )
        if gaps:
            missing = ", ".join(str(gap["item"]) for gap in gaps)
            raise CameraPipelineError(
                f"Inputs are missing: {missing}.",
                "CUSTOMER_INPUT_MISSING",
                3,
                details={"missing": gaps},
            )
    inputs_changed = False
    output_relocated = False
    if resume_run_id:
        attached = _attach_running(work_root, resume_run_id)
        if attached:
            return attached
    else:
        running = _running_match(work_root, request)
        skipped_running = None
        if running:
            carry_on = True if on_running is None else on_running(running)
            if carry_on:
                return running
            skipped_running = running.get("run_id")
        existing, status = _matching_run(work_root, request)
        if existing == skipped_running:
            existing = None
        asked_finished = False
        if existing and status == "complete":
            asked_finished = True
            run_dir = _run_dir(work_root, existing)
            info = finished_info(run_dir)
            reuse = True if on_finished is None else on_finished(info)
            if reuse:
                register_run(run_dir)
                return {
                    "ok": True,
                    "run_id": existing,
                    "status": "complete",
                    "complete": True,
                    "resumed": False,
                    "run_dir": str(run_dir),
                    "output": info["output"],
                    "built": info["built"],
                }
            existing = None
        if existing:
            attached = _attach_running(work_root, existing)
            if attached:
                return attached
            resume_run_id = existing
        else:
            inputs_changed = (
                _unfinished_run(
                    work_root,
                    request,
                    ignore_inputs=True,
                    ignore_run_id=skipped_running,
                )
                is not None
            )
    if not resume_run_id and on_inputs is not None:
        chosen = {
            "xdc": str(xdc) if xdc else "",
            "fmc_drivers": str(fmc_drivers) if fmc_drivers else "",
            "camera_drivers": str(camera_drivers) if camera_drivers else "",
            "tuning_files": str(tuning_files) if tuning_files else "",
        }
        if not on_inputs(package, chosen):
            raise CameraPipelineError(
                "Stopped before the build started. Nothing is running.",
                "INPUTS_DECLINED",
                1,
            )
    if not resume_run_id and not asked_finished:
        built = _built_match(
            Path(request["output"]),
            str(request["configuration_id"]),
            str(request.get("inputs_sha256") or ""),
        )
        if built:
            reuse = True if on_finished is None else on_finished(built)
            if reuse:
                return {
                    "ok": True,
                    "run_id": built.get("run_id") or "",
                    "status": "complete",
                    "complete": True,
                    "resumed": False,
                    "run_dir": "",
                    "output": built["output"],
                    "built": built.get("built") or "",
                }
    prepare(
        report=report,
        fmc_id=fmc_id,
        sensor_id=sensor_id,
        source=source,
        wheelhouse=wheelhouse,
        oci_archive=oci_archive,
        image=image,
        toolchain=toolchain,
        work_root=work_root,
        release_manifest=release_manifest,
        xilinx_path=xilinx_path,
        runtime=runtime,
        xdc=xdc,
        fmc_drivers=fmc_drivers,
        camera_drivers=camera_drivers,
        tuning_files=tuning_files,
        sysroot=sysroot,
    )
    if not resume_run_id:
        output = fresh_output(Path(request["output"]))
        request["output"] = str(output)
        output_relocated = True
    run_id = resume_run_id or (
        datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
        + "-"
        + uuid.uuid4().hex[:8]
    )
    request["run_id"] = run_id
    run_dir = _run_dir(work_root, run_id)
    run_dir.mkdir(parents=True, exist_ok=True)
    request_path = run_dir / "request.json"
    state_path = run_dir / "state.json"
    if request_path.exists() and not resume_run_id:
        raise CameraPipelineError(f"Run already exists: {run_id}", "RUN_EXISTS")
    if resume_run_id:
        old = read_json(request_path)
        if not _same_request(old, request):
            raise CameraPipelineError(
                "The build inputs changed since this build started. "
                "Run build-start with your build file; it starts a new build with the new inputs.",
                "RESUME_INPUT_MISMATCH",
                3,
            )
        request["output"] = old.get("output") or request["output"]
        state = read_json(state_path)
        if state.get("status") == "complete":
            raise CameraPipelineError(
                "This build is already complete and its output was verified.",
                "RUN_ALREADY_COMPLETE",
                3,
            )
        if state.get("status") in {"starting", "running"} and _process_alive(
            run_dir, state
        ):
            return _attach_running(work_root, run_id) or {
                "ok": True,
                "run_id": run_id,
                "status": "running",
                "attached": True,
                "resumed": False,
                "run_dir": str(run_dir),
            }
        if state.get("resumable") is False:
            raise CameraPipelineError(
                "This build cannot be resumed. Choose a new output directory and run build-start.",
                "RUN_NOT_RESUMABLE",
                3,
            )
    else:
        write_json(request_path, request)
        write_json(
            state_path,
            {
                "schema_version": 1,
                "run_id": run_id,
                "status": "queued",
                "stage": "queued",
                "completed_stages": [],
                "created_utc": _now(),
                "updated_utc": _now(),
            },
        )
    state = read_json(state_path)
    if resume_run_id:
        state["resumed_from"] = state.get("stage") or ""
        state["resumed_utc"] = _now()
    state["status"] = "starting"
    state.pop("pid", None)
    state["updated_utc"] = _now()
    write_json(state_path, state)
    log = (run_dir / "runner.log").open("ab")
    try:
        process = subprocess.Popen(
            [
                sys.executable,
                "-m",
                "camera_pipeline.runner",
                "--run-dir",
                str(run_dir),
            ],
            stdin=subprocess.DEVNULL,
            stdout=log,
            stderr=subprocess.STDOUT,
            start_new_session=True,
            env={**os.environ, "PYTHONUNBUFFERED": "1"},
        )
    except OSError as exc:
        state = read_json(state_path)
        state.update(
            status="failed",
            error="RUNNER_START_FAILED",
            message=str(exc),
            updated_utc=_now(),
        )
        write_json(state_path, state)
        raise CameraPipelineError(
            "Unable to start the build runner.", "RUNNER_START_FAILED"
        ) from exc
    finally:
        log.close()
    try:
        start_time = Path(f"/proc/{process.pid}/stat").read_text().split()[21]
    except (OSError, IndexError):
        start_time = None
    write_json(
        run_dir / "runner-process.json",
        {"pid": process.pid, "start_time": start_time},
    )
    write_json(
        run_dir / "settings.json",
        {
            name: os.environ[name]
            for name in ("XILINXD_LICENSE_FILE", "YOCTO_TMP_DIR")
            if os.environ.get(name)
        },
    )
    register_run(run_dir)
    return {
        "ok": True,
        "run_id": run_id,
        "status": "starting",
        "resumed": bool(resume_run_id),
        "inputs_changed": inputs_changed,
        "output_relocated": output_relocated,
        "run_dir": str(run_dir),
        "output": request["output"],
        "pid": process.pid,
    }


def finished_info(run_dir: Path) -> dict[str, str]:
    """Artifact folder and build time for a finished run."""
    request = read_json(run_dir / "request.json")
    state = read_json(run_dir / "state.json")
    built = str(state.get("completed_utc") or state.get("updated_utc") or "")
    return {
        "output": str(request.get("output") or ""),
        "built": built,
        "run_id": run_dir.name,
        "configuration_id": str(request.get("configuration_id") or ""),
    }


def _output_folders(output: Path) -> list[Path]:
    """Dated builds sit next to the output folder, inside the same parent."""
    output = output.expanduser().resolve()
    folders: list[Path] = []
    parent = output.parent
    if parent.is_dir():
        prefix = output.name + "-"
        for path in parent.iterdir():
            if path.is_dir() and (path.name == output.name or path.name.startswith(prefix)):
                folders.append(path)
    if output.is_dir() and not (output / "output-manifest.json").is_file():
        for path in output.iterdir():
            if path.is_dir():
                folders.append(path)
    return folders


def _built_match(
    output: Path, configuration_id: str, inputs_sha256: str = ""
) -> dict[str, str] | None:
    """The newest finished folder for this configuration and these input files."""
    newest: dict[str, str] | None = None
    newest_mtime = -1.0
    for folder in _output_folders(output):
        manifest = folder / "output-manifest.json"
        if not manifest.is_file():
            continue
        try:
            data = read_json(manifest)
        except (OSError, ValueError):
            continue
        if str(data.get("configuration_id") or "") != configuration_id:
            continue
        recorded = str((data.get("provenance") or {}).get("inputs_sha256") or "")
        if inputs_sha256 and recorded != inputs_sha256:
            continue
        artifacts = data.get("artifacts") or {}
        if not any((folder / str(relative)).exists() for relative in artifacts.values()):
            continue
        mtime = manifest.stat().st_mtime
        if mtime < newest_mtime:
            continue
        newest_mtime = mtime
        run_id = str((data.get("provenance") or {}).get("run_id") or "")
        built = run_id.split("-", 1)[0] if "T" in run_id else ""
        newest = {
            "output": str(folder),
            "built": built,
            "run_id": run_id,
            "configuration_id": configuration_id,
        }
    return newest


def fresh_output(output: Path) -> Path:
    """A new empty artifact folder beside the previous one."""
    output = output.expanduser().resolve()
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    candidate = output.parent / f"{output.name}-{stamp}"
    if candidate.exists() and any(candidate.iterdir()):
        candidate = output.parent / f"{output.name}-{stamp}-{uuid.uuid4().hex[:4]}"
    candidate.mkdir(parents=True, exist_ok=True)
    return candidate


def _same_configuration(old: dict[str, Any], new: dict[str, Any]) -> bool:
    """Same source and camera inputs. Host tool paths are not part of the configuration."""
    keys = (
        "source",
        "xdc",
        "fmc_drivers",
        "camera_drivers",
        "tuning_files",
        "configuration_id",
        "fmc_id",
        "sensor_id",
        "validated",
        "design",
        "build_config",
        "schema_version",
    )
    if "inputs_sha256" in old:
        keys = keys + ("inputs_sha256",)
    for key in keys:
        if key == "source":
            if _source_key(Path(str(old.get(key) or ""))) != _source_key(
                Path(str(new.get(key) or ""))
            ):
                return False
        elif old.get(key) != new.get(key):
            return False
    return True


def _running_match(work_root: Path, request: dict[str, Any]) -> dict[str, Any] | None:
    """Return a build of this configuration that is still running."""
    for name, old, state in _runs(work_root):
        if not _same_configuration(old, request):
            continue
        if state.get("status") not in {"starting", "running"}:
            continue
        attached = _attach_running(work_root, name)
        if attached:
            return attached
    return None


def _matching_run(work_root: Path, request: dict[str, Any]) -> tuple[str | None, str]:
    """Return the newest build with the same inputs that is complete or can continue."""
    for name, old, state in _runs(work_root):
        if not _same_request(old, request):
            continue
        if state.get("status") == "complete":
            return name, "complete"
        if state.get("resumable") is False:
            continue
        return name, str(state.get("status") or "")
    return None, ""


def _unfinished_run(
    work_root: Path,
    request: dict[str, Any],
    ignore_inputs: bool = False,
    ignore_run_id: str | None = None,
) -> str | None:
    """Return the newest unfinished build in work_root that used the same inputs."""
    if ignore_inputs:
        request = {k: v for k, v in request.items() if k != "inputs_sha256"}
    for name, old, state in _runs(work_root):
        if ignore_run_id and name == ignore_run_id:
            continue
        if ignore_inputs:
            old = {k: v for k, v in old.items() if k != "inputs_sha256"}
        if not _same_request(old, request):
            continue
        if state.get("status") == "complete" or state.get("resumable") is False:
            continue
        return name
    return None


def _runs(work_root: Path):
    root = work_root.expanduser().resolve()
    if not root.is_dir():
        return
    for run_dir in sorted(root.iterdir(), reverse=True):
        if not RUN_ID.fullmatch(run_dir.name):
            continue
        request_path = run_dir / "request.json"
        state_path = run_dir / "state.json"
        if not request_path.is_file() or not state_path.is_file():
            continue
        try:
            old = read_json(request_path)
            state = read_json(state_path)
        except (OSError, ValueError):
            continue
        yield run_dir.name, old, state


def _source_key(source: Path) -> Path:
    """The Vitis AI root for a source path, so the root and the rev-b directory match."""
    try:
        return repository_root(source)
    except CameraPipelineError:
        return source.expanduser().resolve()


def run_for_inputs(work_root: Path, source: Path, inputs_sha256: str) -> Path:
    """The newest build in work_root started from this source and these files."""
    source = _source_key(source)
    root = work_root.expanduser().resolve()
    for name, old, _state in _runs(root):
        try:
            same_source = _source_key(Path(str(old.get("source") or ""))) == source
        except OSError:
            same_source = False
        if not same_source:
            continue
        if str(old.get("inputs_sha256") or "") != inputs_sha256:
            continue
        return _run_dir(root, name)
    raise CameraPipelineError(
        f"No build for this build file was found in {root}. Start one with build-start.",
        "RUN_NOT_FOUND",
        4,
    )


def run_summary(run_dir: Path) -> str:
    """One line naming a build: run ID, status, stage, and output folder."""
    state = read_json(run_dir / "state.json")
    request_path = run_dir / "request.json"
    request = read_json(request_path) if request_path.is_file() else {}
    status = str(state.get("status") or "unknown")
    stage = STAGE_LABELS.get(str(state.get("stage") or ""), "")
    output = Path(str(request.get("output") or "")).name
    parts = [run_dir.name, status]
    if stage and status != "complete":
        parts.append(stage)
    if output:
        parts.append(output)
    return "  ".join(parts)


def builds_in(work_root: Path) -> list[Path]:
    """Every build folder under work_root, newest first."""
    root = work_root.expanduser().resolve()
    return [_run_dir(root, name) for name, _old, _state in _runs(root)]


def remembered_builds() -> list[Path]:
    """Builds recorded on this machine, newest run ID first."""
    registry = _registry()
    found: list[Path] = []
    if registry.is_dir():
        for link in sorted(registry.iterdir(), reverse=True):
            try:
                run_dir = link.resolve()
            except OSError:
                continue
            if (run_dir / "state.json").is_file():
                found.append(run_dir)
    if not found:
        current = current_build()
        if current:
            found.append(current)
    return found


def running_builds(candidates: list[Path]) -> list[Path]:
    """The candidates whose build process is still alive."""
    found = []
    for run_dir in candidates:
        try:
            state = read_json(run_dir / "state.json")
        except (OSError, ValueError):
            continue
        if state.get("status") in {"starting", "running"} and _process_alive(run_dir, state):
            found.append(run_dir)
    return found


def latest_run(work_root: Path) -> Path:
    """Return the newest build folder in work_root."""
    root = work_root.expanduser().resolve()
    runs = (
        sorted(
            path
            for path in root.iterdir()
            if RUN_ID.fullmatch(path.name) and (path / "state.json").is_file()
        )
        if root.is_dir()
        else []
    )
    if not runs:
        raise CameraPipelineError(
            f"No build was found in {root}. Start one with build-start.",
            "RUN_NOT_FOUND",
            4,
        )
    return runs[-1]


def _home() -> Path:
    home = os.environ.get("CAMERA_PIPELINE_HOME") or "~/.local/share/vitis-ai-camera-build"
    return Path(home).expanduser()


def _registry() -> Path:
    return _home() / "runs"


def remember_build(run_dir: Path) -> None:
    """Remember the build so build-status can find it without a build file."""
    home = _home()
    home.mkdir(parents=True, exist_ok=True)
    (_home() / "current").write_text(str(run_dir.resolve()) + "\n", encoding="utf-8")


def current_build() -> Path | None:
    """Return the build last started on this machine."""
    pointer = _home() / "current"
    try:
        run_dir = Path(pointer.read_text(encoding="utf-8").strip())
    except OSError:
        return None
    if (run_dir / "state.json").is_file():
        return run_dir
    return None


def register_run(run_dir: Path) -> None:
    """Record the build folder under its run ID so commands accept the run ID alone."""
    registry = _registry()
    registry.mkdir(parents=True, exist_ok=True)
    link = registry / run_dir.name
    target = run_dir.resolve()
    if link.is_symlink() and Path(os.readlink(link)) == target:
        return
    staged = registry / f".{run_dir.name}.{os.getpid()}"
    if staged.is_symlink() or staged.exists():
        staged.unlink()
    staged.symlink_to(target)
    os.replace(staged, link)


def find_run(reference: str | Path | None = None) -> Path:
    """Return the build folder for a run ID, a build folder, or the current directory."""
    text = str(reference or "")
    candidate = Path(text).expanduser() if text else Path.cwd()
    if (candidate / "state.json").is_file():
        directory = candidate.resolve()
        register_run(directory)
        return directory
    if text and RUN_ID.fullmatch(text):
        link = _registry() / text
        if (link / "state.json").is_file():
            return link.resolve()
        raise CameraPipelineError(
            f"Unknown run ID: {text}. Pass the run ID printed by build-start, or its build folder.",
            "RUN_NOT_FOUND",
            4,
        )
    raise CameraPipelineError(
        "No build was found. Run this command from the folder that contains build.json.",
        "RUN_NOT_FOUND",
        4,
    )


def _pid_alive(pid: object) -> bool:
    if not isinstance(pid, int) or pid <= 0:
        return False
    try:
        os.kill(pid, 0)
    except OSError:
        return False
    return True


STOP_WAIT_SECONDS = 30


def _runner_pid(run_dir: Path, state: dict[str, Any]) -> int | None:
    pid = state.get("pid")
    if isinstance(pid, int):
        return pid
    process_path = run_dir / "runner-process.json"
    if process_path.is_file():
        pid = read_json(process_path).get("pid")
        if isinstance(pid, int):
            return pid
    return None


def _group_alive(pgid: int) -> bool:
    try:
        os.killpg(pgid, 0)
    except OSError:
        return False
    return True


def stop_build(reference: str | Path | None = None) -> dict[str, Any]:
    """Stop a running build. Finished stages and built files are kept; build-start continues it."""
    run_dir = find_run(reference)
    state_path = run_dir / "state.json"
    state = read_json(state_path)
    if state.get("status") not in {"starting", "running"} or not _process_alive(run_dir, state):
        return {
            "ok": True,
            "run_id": run_dir.name,
            "stopped": False,
            "run_dir": str(run_dir),
            "message": "No build is running, so there is nothing to stop.",
        }
    pid = _runner_pid(run_dir, state)
    # The runner starts in its own session, so its process group holds the build's tools too.
    pgid = pid
    try:
        if os.getpgid(pid) != pid:
            pgid = None
    except OSError:
        pgid = None
    if pgid is None:
        os.kill(pid, signal.SIGTERM)
    else:
        os.killpg(pgid, signal.SIGTERM)
    deadline = time.monotonic() + STOP_WAIT_SECONDS
    while time.monotonic() < deadline and (
        _process_alive(run_dir, state) or (pgid is not None and _group_alive(pgid))
    ):
        time.sleep(0.5)
    if _process_alive(run_dir, state) or (pgid is not None and _group_alive(pgid)):
        if pgid is None:
            os.kill(pid, signal.SIGKILL)
        else:
            os.killpg(pgid, signal.SIGKILL)
        time.sleep(1)
    with state_lock(run_dir.parent):
        state = read_json(state_path)
        stage = STAGE_LABELS.get(str(state.get("stage") or ""), "")
        where = f" during {stage}" if stage else ""
        state.update(
            status="stopped",
            error="STOPPED_BY_USER",
            message=f"Stopped{where}. Completed stages are kept.",
            user_action=f"Restart this build with: {launcher_command('build-start', run_dir.name)}",
            resumable=True,
            updated_utc=_now(),
        )
        state.pop("pid", None)
        write_json(state_path, state)
    return {
        "ok": True,
        "run_id": run_dir.name,
        "stopped": True,
        "run_dir": str(run_dir),
        "message": (
            f"Build {run_dir.name} stopped. Completed stages are kept.\n"
            f"Restart this build with: {launcher_command('build-start', run_dir.name)}"
        ),
    }


def build_ufs(reference: str | Path | None = None) -> dict[str, Any]:
    """Build the optional UFS image after the software stage was skipped."""
    run_dir = find_run(reference)
    state_path = run_dir / "state.json"
    state = read_json(state_path)
    run_id = run_dir.name
    if state.get("status") in {"starting", "running"} and _process_alive(run_dir, state):
        raise CameraPipelineError(
            "The build is still running. Run ll_sensor_config.sh build-status to watch it.",
            "RUN_ALREADY_ACTIVE",
            3,
        )
    if state.get("ufs_status") == "running" and _pid_alive(state.get("ufs_pid")):
        raise CameraPipelineError(
            "The UFS image is already building. Check it with: ll_sensor_config.sh build-status",
            "UFS_ALREADY_ACTIVE",
            3,
        )
    if "software" not in (state.get("completed_stages") or []):
        raise CameraPipelineError(
            "The software stage has not finished. The UFS image is built from its BOOT.bin and root filesystem.",
            "UFS_NOT_READY",
            3,
        )
    log_dir = run_dir / "logs"
    log_dir.mkdir(exist_ok=True)
    log = (log_dir / "ufs-runner.log").open("ab")
    try:
        process = subprocess.Popen(
            [
                sys.executable,
                "-m",
                "camera_pipeline.runner",
                "--run-dir",
                str(run_dir),
                "--only",
                "ufs",
            ],
            stdin=subprocess.DEVNULL,
            stdout=log,
            stderr=subprocess.STDOUT,
            start_new_session=True,
            env={**os.environ, "PYTHONUNBUFFERED": "1"},
        )
    except OSError as exc:
        raise CameraPipelineError(
            "Unable to start the UFS image build.", "RUNNER_START_FAILED"
        ) from exc
    finally:
        log.close()
    state = read_json(state_path)
    state.update(ufs_status="running", ufs_pid=process.pid, ufs_message="", updated_utc=_now())
    write_json(state_path, state)
    return {"ok": True, "run_id": run_id, "run_dir": str(run_dir)}


def resume_build(
    reference: str | Path, report: Callable[[str], None] | None = None
) -> dict[str, Any]:
    """Resume a stopped build with the inputs it was started with."""
    run_dir = find_run(reference)
    run_id = run_dir.name
    state = read_json(run_dir / "state.json")
    if state.get("status") == "complete":
        raise CameraPipelineError(
            "This build is already complete and its output was verified.",
            "RUN_ALREADY_COMPLETE",
            3,
        )
    if state.get("status") in {"starting", "running"} and _process_alive(run_dir, state):
        return {
            "ok": True,
            "run_id": run_id,
            "status": "running",
            "attached": True,
            "resumed": False,
            "run_dir": str(run_dir),
            "pid": state.get("pid"),
        }
    if state.get("resumable") is False:
        raise CameraPipelineError(
            "This build cannot be resumed. Choose a new output directory and run build-start.",
            "RUN_NOT_RESUMABLE",
            3,
        )
    request = read_json(run_dir / "request.json")
    settings_path = run_dir / "settings.json"
    if settings_path.is_file():
        for name, value in read_json(settings_path).items():
            if value:
                os.environ[name] = str(value)

    def optional(key: str) -> Path | None:
        value = request.get(key) or ""
        return Path(value) if value else None

    return start_build(
        source=Path(request["source"]),
        release_manifest=optional("release_manifest"),
        toolchain=Path(request["toolchain"]),
        work_root=run_dir.parent,
        output=Path(request["output"]),
        wheelhouse=optional("wheelhouse"),
        oci_archive=optional("oci_archive"),
        image=request.get("image") or "",
        runtime=request.get("runtime") or "",
        xilinx_path=request.get("xilinx_path") or "",
        resume_run_id=run_dir.name,
        xdc=optional("xdc"),
        fmc_drivers=optional("fmc_drivers"),
        camera_drivers=optional("camera_drivers"),
        tuning_files=optional("tuning_files"),
        sysroot=optional("sysroot"),
        report=report,
    )


def status_at(run_dir: str | Path) -> dict[str, Any]:
    """Read one build by run ID or build folder."""
    directory = find_run(run_dir)
    return build_status(directory.parent, directory.name)


def build_status(work_root: Path, run_id: str) -> dict[str, Any]:
    run_dir = _run_dir(work_root, run_id)
    state_path = run_dir / "state.json"
    if not state_path.is_file():
        raise CameraPipelineError(f"Unknown run ID: {run_id}", "RUN_NOT_FOUND", 4)
    with state_lock(run_dir.parent):
        state = read_json(state_path)
        if state.get("status") in {"starting", "running"} and not _process_alive(
            run_dir, state
        ):
            state.update(
                status="failed",
                error="RUNNER_EXITED",
                message="Build runner exited without recording a result.",
                resumable=True,
                updated_utc=_now(),
            )
            write_json(state_path, state)
        if state.get("ufs_status") == "running" and not _pid_alive(state.get("ufs_pid")):
            state.update(
                ufs_status="failed",
                ufs_message="The UFS image build exited. See logs/ufs.log.",
                updated_utc=_now(),
            )
            write_json(state_path, state)
    progress = describe_progress(state, run_dir)
    state["ok"] = True
    state["summary"] = progress["summary"]
    state["progress"] = progress
    state["build_ok"] = state.get("status") == "complete"
    state["run_dir"] = str(run_dir)
    state["runner_log"] = str(run_dir / "runner.log")
    state["progress_percent"] = progress["percent"]
    state["logs"] = {
        path.stem: str(path)
        for path in sorted((run_dir / "logs").glob("*.log"))
    }
    if state.get("status") in {"failed", "stopped"} and state.get("resumable", True):
        state["next_action"] = {"operation": "resume_build", "run_id": run_id}
        if state.get("user_action"):
            state["next_action"]["user_action"] = state["user_action"]
    elif state.get("status") in {"failed", "stopped"}:
        state["next_action"] = {"operation": "start_new_build"}
    elif state.get("status") == "complete":
        state["next_action"] = {"operation": "test_on_board"}
    else:
        state["next_action"] = {"operation": "wait"}
    return state
