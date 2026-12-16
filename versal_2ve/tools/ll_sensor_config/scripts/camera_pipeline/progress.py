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

"""Overall progress, the current stage, and a short status report."""
from __future__ import annotations

import os
import re
from datetime import datetime, timezone
from pathlib import Path
from typing import Any


def launcher_command(*args: str) -> str:
    """The ll_sensor_config.sh command as it should be typed from the current folder."""
    launcher = Path(__file__).resolve().parents[2] / "ll_sensor_config.sh"
    try:
        shown = os.path.relpath(launcher, Path.cwd())
    except (OSError, ValueError):
        shown = str(launcher)
    return " ".join([shown, *args])

STAGE_ORDER = (
    "materialize",
    "rpu",
    "hardware",
    "software",
    "ufs",
    "vitis",
    "project_files",
    "collect",
)

STAGE_LABELS = {
    "materialize": "Prepare the design files",
    "rpu": "RPU firmware",
    "hardware": "Hardware",
    "software": "Software",
    "ufs": "UFS image",
    "vitis": "Vitis application",
    "project_files": "Project files",
    "collect": "Collect the output",
}

# Minutes of active build time from the 2026-10-19 VEK385 run. Stopped time
# is not included: the software stage waited about three hours between
# resumes, and that wait is not part of these figures. Hardware ran 110
# minutes, software about 120, and the Vitis application 185. Prepare, RPU,
# project files, and collect finished within a few minutes. The UFS image
# was not built, so its allowance stays the time to compress that image.
STAGE_ALLOWANCE_MINUTES = {
    "materialize": 5,
    "rpu": 5,
    "hardware": 110,
    "software": 120,
    "ufs": 40,
    "vitis": 185,
    "project_files": 5,
    "collect": 5,
}

# The runner writes this line at the top of each stage attempt. Progress is
# read only after the last one, so a resumed stage ignores the stopped run.
STAGE_MARK = "=== vitis-ai-camera-build: stage started"

BAR_WIDTH = 30

_TASK = re.compile(r"Running task\s+(\d+)\s+of\s+(\d+)", re.IGNORECASE)
_YOCTO_SETUP = re.compile(
    r"Loading cache|Parsing recipes|Initialising tasks|Sstate summary|Initializing yocto repo|repo init",
    re.IGNORECASE,
)
_RECIPE_FAILED = re.compile(
    r"recipe\s+(\S+):\s+task\s+(do_\w+):\s+Failed", re.IGNORECASE
)
_TASK_FAILED = re.compile(
    r"ERROR:\s+Task\s+\([^)]*/([^/]+)\.bb:(do_\w+)\)\s+failed", re.IGNORECASE
)
_ARG_TOO_LONG = re.compile(r"Argument list too long", re.IGNORECASE)
# pip writes the interpreter it ran under on the first line of each script it
# installs when that line fits in 127 characters, and a /bin/sh wrapper when it
# does not. Under a short YOCTO_TMP_DIR the interpreter is the host's
# python3-native, RPM records it as a requirement, and do_rootfs cannot install
# the package.
_HOST_PYTHON_RDEP = re.compile(
    r"nothing provides (/\S+/recipe-sysroot-native/usr/bin/python3-native/python3)"
    r" needed by (\S+?)-\d"
)
_LINK_ERROR = re.compile(
    r"undefined reference to\s+[`'\u2018\"]?(\w+)|multiple definition of\s+[`'\u2018\"]?(\w+)",
    re.IGNORECASE,
)
_NO_SUCH_FILE = re.compile(r"^.*?:\s*(\S+):\s*No such file or directory\s*$", re.MULTILINE)
_ERROR_LINE = re.compile(r"^\s*\|?\s*ERROR:\s+(.+)$", re.MULTILINE)
_SKIP_ERROR = re.compile(
    r"^(Logfile of failure|ExecutionError|Task \(|oe_runmake failed)",
    re.IGNORECASE,
)
# Vivado echoes sourced Tcl with a leading "#"; those lines are not progress.
# Later entries win, so this stays in the order Vivado actually runs.
_HARDWARE = (
    (re.compile(r"create_project"), 5, "creating the Vivado project"),
    (re.compile(r"validate_bd_design|mipi_rx_ss_hier"), 10, "building the camera design"),
    (re.compile(r"Running NoC Placement"), 15, "placing the on-chip network"),
    (re.compile(r"\] Launched .*synth_1"), 25, "running synthesis"),
    (re.compile(r"\] synth_1 finished"), 40, "synthesis finished"),
    (re.compile(r"\] Launched impl_1"), 50, "running implementation"),
    (re.compile(r"Starting Placer Task|Phase 1 Placer Initialization"), 65, "placing the design"),
    (re.compile(r"Starting Routing Task|Phase 1 Build RT Design"), 80, "routing the design"),
    (re.compile(r"Starting write_device_image|write_device_image completed"), 92, "writing the device image"),
    (re.compile(r"\] impl_1 finished"), 97, "implementation finished"),
)


def describe_progress(
    state: dict[str, Any], run_dir: Path, *, clock: datetime | None = None
) -> dict[str, Any]:
    """Return the progress for one build."""
    now = clock or datetime.now(timezone.utc)
    completed = [name for name in (state.get("completed_stages") or []) if name in STAGE_ORDER]
    skipped = _skipped_names(state)
    status = str(state.get("status") or "")
    run_id = str(state.get("run_id") or run_dir.name)
    if status == "complete" or len(completed) == len(STAGE_ORDER):
        return _finish(_complete(state, run_dir, run_id))

    planned = [name for name in STAGE_ORDER if name not in skipped]
    current = state.get("stage") if state.get("stage") in STAGE_ORDER else ""
    if not current or current in completed or current in skipped:
        current = next((name for name in planned if name not in completed), "")
    percent, detail, basis = _stage_percent(current, run_dir, state, now)
    overall = _overall_percent(planned, completed, current, percent)
    later = [name for name in planned if name not in completed and name != current]

    stopped = status in {"failed", "stopped"}
    progress: dict[str, Any] = {
        "state": "stopped" if stopped else "running",
        "run_id": run_id,
        "percent": overall,
        "stage_key": current,
        "stage": STAGE_LABELS.get(current, "Starting"),
        "stage_number": planned.index(current) + 1 if current in planned else 0,
        "stage_count": len(planned),
        "stage_percent": percent,
        "stage_detail": detail,
        "percent_basis": basis,
        "stages": _stage_rows(
            planned,
            completed,
            current,
            percent,
            detail,
            ("stopped" if state.get("error") == "STOPPED_BY_USER" else "failed") if stopped else "",
        ),
        "completed": [STAGE_LABELS[name] for name in completed if name not in skipped],
        "remaining": [STAGE_LABELS[name] for name in ([current] if current else []) + later],
        "time_left": "",
        "log": _log_path(run_dir, current, state if stopped else None),
        "resumed_from": "",
        "reason": "",
        "action": "",
        "resume": "",
        "ufs": "",
        "user_stopped": state.get("error") == "STOPPED_BY_USER",
    }
    if state.get("resumed_from") == current and not stopped:
        done = [STAGE_LABELS[name] for name in planned if name in completed]
        progress["resumed_from"] = STAGE_LABELS.get(current, "")
        progress["already_done"] = done
    if stopped:
        reason, action = _stopped_reason(state, run_dir)
        progress["reason"] = reason
        progress["action"] = action
        if state.get("resumable", True):
            progress["resume"] = launcher_command("build-start", run_id)
    return _finish(progress)


def _complete(state: dict[str, Any], run_dir: Path, run_id: str) -> dict[str, Any]:
    output = _output_path(run_dir)
    return {
        "state": "complete",
        "run_id": run_id,
        "percent": 100,
        "stage_key": "",
        "stage": "Complete",
        "stage_number": 0,
        "stage_count": 0,
        "stage_percent": 100,
        "stage_detail": "",
        "percent_basis": "complete",
        "stages": _stage_rows(
            [name for name in STAGE_ORDER if name not in _skipped_names(state)],
            list(STAGE_ORDER),
            "",
            100,
            "",
            "",
        ),
        "completed": [STAGE_LABELS[name] for name in STAGE_ORDER if name not in _skipped_names(state)],
        "remaining": [],
        "time_left": "",
        "log": _log_path(run_dir, ""),
        "output": output,
        "built": _built_lines(output),
        "resumed_from": "",
        "reason": "",
        "action": "",
        "resume": "",
        "ufs": ufs_followup(state, run_dir),
    }


def _finish(progress: dict[str, Any]) -> dict[str, Any]:
    progress["summary"] = render_status(progress)
    return progress


def progress_bar(percent: int, width: int = BAR_WIDTH, fill: str = "#", empty: str = "-") -> str:
    percent = max(0, min(100, int(percent)))
    filled = round(width * percent / 100)
    return "[" + fill * filled + empty * (width - filled) + "]"


def stage_text(progress: dict[str, Any]) -> str:
    """Return the current work, such as: Software, Yocto task 900 of 2140."""
    text = progress["stage"]
    if progress.get("stage_detail"):
        text += f", {progress['stage_detail']}"
    return text


def live_line(progress: dict[str, Any], fill: str = "#", empty: str = "-") -> str:
    """One line for the main progress bar: the high-level stage, such as Hardware.

    The detail for the running phase, such as "Yocto task 900 of 2140", is
    shown on that stage's own bar in the stage list.
    """
    return (
        f"{progress_bar(progress['percent'], fill=fill, empty=empty)} "
        f"{progress['percent']:3d}%   {progress['stage']}"
    )


def _stage_rows(
    planned: list[str],
    completed: list[str],
    current: str,
    percent: int | None,
    detail: str,
    halted: str,
) -> list[dict[str, Any]]:
    """One row per planned stage, in build order.

    A finished stage is done at 100 percent, the current stage carries its own
    percent and phase, and every later stage is waiting at 0 percent. A stage
    that finished in an earlier run of a restarted build is done as well.
    When the build stopped, halted is "stopped" if you stopped it or "failed"
    if the stage hit an error, and the current stage carries that state.
    """
    rows: list[dict[str, Any]] = []
    for name in planned:
        if name in completed:
            state, value, text = "done", 100, ""
        elif name == current:
            state = halted or "running"
            value, text = int(percent or 0), detail
        else:
            state, value, text = "waiting", 0, ""
        rows.append(
            {
                "key": name,
                "label": STAGE_LABELS[name],
                "state": state,
                "percent": value,
                "detail": text,
            }
        )
    return rows


def stage_plan_text(progress: dict[str, Any]) -> str:
    """The stages a new build runs, in order, one per line."""
    rows = progress.get("stages") or []
    if not rows:
        return ""
    lines = ["Stages to build, in order:"]
    for number, row in enumerate(rows, 1):
        lines.append(f"  {number}. {row['label']}")
    return "\n".join(lines)


STAGE_BAR_WIDTH = 20


def stage_lines(progress: dict[str, Any], fill: str = "#", empty: str = "-") -> list[str]:
    """One progress bar per stage: done, the running phase, or waiting."""
    rows = progress.get("stages") or []
    if not rows:
        return []
    total = len(rows)
    width = max(len(row["label"]) for row in rows)
    lines = []
    for number, row in enumerate(rows, 1):
        bar = progress_bar(row["percent"], STAGE_BAR_WIDTH, fill, empty)
        if row["state"] == "done":
            tail = "completed"
        elif row["state"] == "waiting":
            tail = "waiting"
        elif row["state"] in {"stopped", "failed"}:
            tail = f"{row['percent']:3d}%  {row['state']}"
        else:
            tail = f"{row['percent']:3d}%  {row['detail'] or 'running'}"
        lines.append(f"  {number}/{total} {row['label']:<{width}} {bar} {tail}")
    return lines


def live_block(progress: dict[str, Any], fill: str = "#", empty: str = "-") -> list[str]:
    """The live display: the main bar, then one bar for each stage."""
    return [live_line(progress, fill, empty), *stage_lines(progress, fill, empty)]


def render_status(progress: dict[str, Any], fill: str = "#", empty: str = "-") -> str:
    """The text shown for one build."""
    if progress["state"] == "complete":
        lines = ["Build complete."]
        if progress.get("output"):
            lines.append(f"Output: {progress['output']}")
        lines.extend(progress.get("built") or [])
        if progress.get("ufs"):
            lines.append(progress["ufs"])
        return "\n".join(lines)
    if progress["state"] == "stopped":
        lines = [f"Stopped during {stage_text(progress)}."]
        if progress.get("reason"):
            lines.append(progress["reason"])
        if progress.get("action"):
            lines.append(progress["action"])
        lines.append(f"Log: {progress['log']}")
        if progress.get("user_stopped"):
            lines.append("Completed stages are kept.")
        else:
            lines.append("Completed stages are kept. Run ll_sensor_config.sh build-start again after the fix.")
        return "\n".join(lines)
    return live_line(progress, fill, empty)


def _overall_percent(
    planned: list[str], completed: list[str], current: str, percent: int | None
) -> int:
    total = sum(STAGE_ALLOWANCE_MINUTES[name] for name in planned) or 1
    done = sum(STAGE_ALLOWANCE_MINUTES[name] for name in planned if name in completed)
    if current and current not in completed:
        done += STAGE_ALLOWANCE_MINUTES[current] * (percent or 0) / 100
    return max(0, min(99, int(100 * done / total)))


def _stage_percent(
    stage: str, run_dir: Path, state: dict[str, Any], now: datetime
) -> tuple[int | None, str, str]:
    if not stage:
        return 0, "", "not_started"
    reported = _reported_percent(stage, run_dir, state)
    if reported is not None:
        percent, detail = reported
        return min(percent, 99), detail, "reported"
    elapsed = _elapsed_minutes(state, now)
    allowance = STAGE_ALLOWANCE_MINUTES[stage]
    if elapsed is None:
        return 0, "", "not_started"
    if elapsed <= 0:
        return 0, "", "estimated"
    percent = min(95, round(100 * elapsed / allowance))
    return percent, "", "estimated"


def _reported_percent(
    stage: str, run_dir: Path, state: dict[str, Any] | None = None
) -> tuple[int, str] | None:
    if stage == "software":
        log = run_dir / "logs" / "software.log"
        task = _last_yocto_task(log)
        if task is not None:
            done, total = task
            return round(100 * done / total), f"Yocto task {done} of {total}"
        if _YOCTO_SETUP.search(_since_mark(_tail(log))):
            return 0, "preparing the Yocto build"
        return None
    if stage == "hardware":
        hardware = _hardware_dir(run_dir)
        started = _parse_time((state or {}).get("stage_started_utc"))
        parts = [_since_mark(_tail(run_dir / "logs" / "hardware.log"))]
        for path in (
            hardware / "vivado.log",
            hardware / "example_design.runs" / "impl_1" / "runme.log",
        ):
            if started is None or _modified_since(path, started):
                parts.append(_tail(path))
        text = "\n".join(
            line for line in "\n".join(parts).splitlines() if not line.lstrip().startswith("#")
        )
        found: tuple[int, str] | None = None
        for pattern, percent, detail in _HARDWARE:
            if pattern.search(text):
                found = (percent, detail)
        if found:
            return found
        if "run_vivado" in text or "Hardware platform generation has started" in text:
            return 2, "starting Vivado"
        return None
    return None


def _modified_since(path: Path, moment: datetime) -> bool:
    try:
        return path.stat().st_mtime >= moment.timestamp()
    except OSError:
        return False


def _since_mark(text: str) -> str:
    cut = text.rfind(STAGE_MARK)
    return text[cut:] if cut >= 0 else text


def _hardware_dir(run_dir: Path) -> Path:
    from .catalog import load_catalog

    relative = load_catalog()["release"]["reference_design"]
    return run_dir / "source" / relative / "hw"


def _last_yocto_task(path: Path) -> tuple[int, int] | None:
    """Return the latest Yocto task count of the current stage attempt."""
    if not path.is_file():
        return None
    chunk = 1_000_000
    with path.open("rb") as handle:
        handle.seek(0, 2)
        position = handle.tell()
        overlap = b""
        while position > 0:
            start = max(0, position - chunk)
            handle.seek(start)
            block = handle.read(position - start)
            text = (block + overlap).decode("utf-8", errors="replace")
            cut = text.rfind(STAGE_MARK)
            segment = text[cut:] if cut >= 0 else text
            matches = [m for m in _TASK.finditer(segment) if m.group(2) != "0"]
            if matches:
                return int(matches[-1].group(1)), int(matches[-1].group(2))
            if cut >= 0:
                return None
            overlap = block[:400]
            position = start
    return None


def _tail(path: Path, limit: int = 2_000_000) -> str:
    if not path.is_file():
        return ""
    with path.open("rb") as handle:
        handle.seek(0, 2)
        size = handle.tell()
        handle.seek(max(0, size - limit))
        return handle.read().decode("utf-8", errors="replace")


def _elapsed_minutes(state: dict[str, Any], now: datetime) -> float | None:
    if state.get("status") not in {"running", "starting"}:
        return None
    started = _parse_time(state.get("stage_started_utc"))
    if started is None:
        return None
    return max(0.0, (now - started).total_seconds() / 60)


def _parse_time(value: object) -> datetime | None:
    if not isinstance(value, str) or not value:
        return None
    try:
        parsed = datetime.strptime(value, "%Y-%m-%dT%H:%M:%SZ")
    except ValueError:
        return None
    return parsed.replace(tzinfo=timezone.utc)


def _log_path(run_dir: Path, stage: str, state: dict[str, Any] | None = None) -> str:
    """Absolute path of the stage log, or the logs directory when no stage is current."""
    logs = (run_dir / "logs").resolve()
    if stage == "software" and _isp_firmware_failed(state):
        return str(logs / "isp_firmware.log")
    if stage == "project_files":
        found = [path for path in (logs / "project_files.log", logs / "build_info.log") if path.is_file()]
        if found:
            return str(max(found, key=lambda path: path.stat().st_mtime))
    if stage in STAGE_ORDER:
        return str(logs / f"{stage}.log")
    return str(logs)


def _isp_firmware_failed(state: dict[str, Any] | None) -> bool:
    """The ISP firmware step runs inside Software but writes its own log."""
    return str((state or {}).get("error") or "") == "STAGE_ISP_FIRMWARE_FAILED"


_BUILT_LABELS = (
    ("example_design", "Vivado project"),
    ("xsa", "Hardware platforms"),
    ("boot_bin", "Boot image"),
    ("rootfs", "Root filesystem"),
    ("overlay", "Camera overlay"),
    ("test_package", "Test package"),
)
_FILE_ORDER = (
    "example_design.xpr",
    "example_design_pfm_fixed.xsa",
    "example_design_pfm_extensible.xsa",
    "BOOT.bin",
    "Image",
    "edf-ospi-versal-2ve-2vm-vek385-revb-multidomain.bin",
    "rootfs.wic.xz",
    "rootfs.wic.bmap",
    "rootfs.wic.ufs.xz",
    "rootfs.wic.ufs.bmap",
    "x_plus_ml.pdi",
    "x_plus_ml.dtbo",
    "x_plus_ml.xclbin",
    "image_processing.cfg",
)


_UFS_FILES = ("rootfs.wic.ufs.xz", "rootfs.wic.ufs.bmap")


def output_contents(output: str) -> list[dict[str, Any]]:
    """Built-file groups that exist in the output folder.

    Each item has key, label, paths, and line. The UFS image is its own group
    even though its files sit in the root filesystem folder.
    """
    if not output:
        return []
    root = Path(output)
    artifacts = _manifest_artifacts(root)
    groups: list[tuple[str, str, list[Path]]] = []
    if artifacts:
        for key, label in _BUILT_LABELS:
            if key not in artifacts:
                continue
            files = _files_under(root / str(artifacts[key]))
            if key == "rootfs":
                plain = [item for item in files if item.name not in _UFS_FILES]
                ufs = [item for item in files if item.name in _UFS_FILES]
                if plain:
                    groups.append((key, label, plain))
                if ufs:
                    groups.append(("ufs", "UFS image", ufs))
            elif files:
                groups.append((key, label, files))
    elif root.is_dir():
        for entry in sorted((item for item in root.iterdir() if item.name != "output-manifest.json"), key=lambda item: item.name):
            files = _files_under(entry)
            if files:
                groups.append((entry.name, entry.name, files))
    described: list[dict[str, Any]] = []
    for key, label, files in groups:
        files.sort(key=_file_sort)
        described.append(
            {
                "key": key,
                "label": label,
                "paths": files,
                "line": f"{label}: {_describe_files(root, key, files)}",
            }
        )
    return described


def _manifest_artifacts(root: Path) -> dict[str, Any]:
    manifest = root / "output-manifest.json"
    if not manifest.is_file():
        return {}
    try:
        import json

        artifacts = json.loads(manifest.read_text(encoding="utf-8")).get("artifacts") or {}
    except (OSError, ValueError):
        return {}
    return artifacts if isinstance(artifacts, dict) else {}


def _describe_files(root: Path, key: str, files: list[Path]) -> str:
    names = []
    shared = {item.parent for item in files}
    for index, item in enumerate(files):
        try:
            name = item.relative_to(root).as_posix() if index == 0 or len(shared) > 1 else item.name
        except ValueError:
            name = item.name
        if key == "rootfs" or (key == "ufs" and item.suffix == ".xz"):
            name += f" ({_about_size(item)})"
        names.append(name)
    return _join_names(names)


def _built_lines(output: str) -> list[str]:
    """Name each finished file, relative to the output folder."""
    return [item["line"] for item in output_contents(output) if item["key"] != "ufs"]


def _files_under(path: Path) -> list[Path]:
    if path.is_file():
        return [path]
    if path.is_dir():
        return [item for item in path.rglob("*") if item.is_file()]
    return []


def _file_sort(path: Path) -> tuple[int, str]:
    try:
        return (0, f"{_FILE_ORDER.index(path.name):04d}")
    except ValueError:
        return (1, path.name)


def _join_names(names: list[str]) -> str:
    if len(names) == 1:
        return names[0]
    if len(names) == 2:
        return f"{names[0]} and {names[1]}"
    return ", ".join(names[:-1]) + ", and " + names[-1]


def _about_size(path: Path) -> str:
    try:
        size = path.stat().st_size
    except OSError:
        return "size unknown"
    megabytes = size / (1024 * 1024)
    if megabytes >= 1024:
        gigabytes = megabytes / 1024
        shown = round(gigabytes, 1) if gigabytes < 10 else round(gigabytes)
        unit = "GB"
        value = shown
    else:
        unit = "MB"
        value = max(1, round(megabytes))
    return f"about {value} {unit}"


def _output_path(run_dir: Path) -> str:
    request = run_dir / "request.json"
    if not request.is_file():
        return ""
    try:
        import json

        return str(json.loads(request.read_text(encoding="utf-8")).get("output") or "")
    except (OSError, ValueError):
        return ""


def _stopped_reason(state: dict[str, Any], run_dir: Path) -> tuple[str, str]:
    if state.get("error") == "STOPPED_BY_USER":
        return "", f"Restart this build with: {launcher_command('build-start', run_dir.name)}"
    stage_key = str(state.get("stage") or "")
    log_name = "isp_firmware" if _isp_firmware_failed(state) else stage_key
    reason, parsed = _explain_failure(stage_key, run_dir, log_name)
    action = str(state.get("user_action") or "").strip()
    action = re.sub(r"\s*Then resume (with:|this same build).*$", "", action).strip()
    if not action or action.startswith("Read logs/"):
        action = parsed or ""
    if not action:
        action = "Fix the error at the end of the log below."
    if not reason:
        message = str(state.get("message") or "").strip()
        if message and "see " not in message.lower() and len(message) < 240:
            reason = message
    return reason, action


def _explain_failure(stage: str, run_dir: Path, log_name: str = "") -> tuple[str, str]:
    """Read the stage log and return a short reason and the next action."""
    label = STAGE_LABELS.get(stage, "build")
    log_name = log_name or stage
    text = _since_mark(_tail(run_dir / "logs" / f"{log_name}.log")) if log_name else ""
    if not text:
        return "", ""
    if log_name == "isp_firmware":
        link = _LINK_ERROR.search(text)
        if link:
            problem = "undefined reference to" if link.group(1) else "multiple definition of"
            return (
                f"{label} stopped while linking the ISP firmware: {problem} {link.group(1) or link.group(2)}.",
                "The link needs every name defined exactly once. Check that your FMC and camera "
                "drivers do not repeat a name from the stock drivers or the firmware "
                "(README, Custom driver requirements).",
            )
    recipe, task = "", ""
    found = None
    for found in _RECIPE_FAILED.finditer(text):
        pass
    if found:
        recipe, task = _package_name(found.group(1)), found.group(2)
    else:
        for found in _TASK_FAILED.finditer(text):
            pass
        if found:
            recipe, task = _package_name(found.group(1)), found.group(2)
    if recipe and _ARG_TOO_LONG.search(text):
        return (
            f"{label} stopped while building {recipe}. "
            "The command is longer than the shell allows (Argument list too long).",
            f"Shorten the {recipe} build command so it fits the shell limit.",
        )
    host_python = None
    for host_python in _HOST_PYTHON_RDEP.finditer(text):
        pass
    if host_python:
        return _host_python_failure(label, run_dir, host_python.group(1), host_python.group(2))
    detail = ""
    for match in _ERROR_LINE.finditer(text):
        message = " ".join(match.group(1).split())
        if _SKIP_ERROR.match(message):
            continue
        detail = message[:177] + "..." if len(message) > 180 else message
    if recipe and detail:
        return (
            f"{label} stopped while {_task_verb(task)} {recipe}. {detail}",
            f"Fix the {recipe} failure shown above.",
        )
    if detail:
        return f"{label} stopped. {detail}", f"Fix the {label} failure shown above."
    if recipe:
        where = f"{recipe} {task}".strip()
        return f"{label} stopped in {where}.", f"Fix the {recipe} failure."
    missing = None
    for missing in _NO_SUCH_FILE.finditer(text):
        pass
    if missing:
        name = missing.group(1)
        return (
            f"{label} stopped because {name} was not found.",
            f"Make {name} available in the source, then resume.",
        )
    return "", ""


def _host_python_failure(
    label: str, run_dir: Path, interpreter: str, package: str
) -> tuple[str, str]:
    """Name the user's Yocto folder and the recipe file that takes the fix."""
    yocto_tmp = interpreter.split("/work/", 1)[0]
    recipe = _recipe_file(run_dir, package)
    where = str(recipe) if recipe else f"the {package} recipe in {run_dir / 'source'}"
    return (
        f"{label} stopped while building the root file system. {package} requires "
        f"{interpreter}, a Python on this host that the board does not have.",
        f"The Yocto temporary folder {yocto_tmp} is short, so pip wrote that host path "
        f"into the scripts {package} installs. Add the do_install:append from README "
        f"section 6 to {where}, then restart this build with: "
        f"{launcher_command('build-start', run_dir.name)}",
    )


def _recipe_file(run_dir: Path, package: str) -> Path | None:
    """The recipe in the build's private source copy, which a restart keeps."""
    pattern = (
        "versal_2ve/reference_design/*/*/sw/yocto/meta-vitis-ai/"
        f"recipes-*/{package}/{package}_*.bb"
    )
    found = sorted((run_dir / "source").glob(pattern))
    return found[0] if found else None


def _package_name(raw: str) -> str:
    return re.sub(r"-\d.*$", "", raw.strip()) or raw.strip()


def _task_verb(task: str) -> str:
    return {
        "do_compile": "compiling",
        "do_configure": "configuring",
        "do_fetch": "fetching",
        "do_install": "installing",
        "do_package": "packaging",
    }.get(task, task or "building")


def ufs_followup(state: dict[str, Any], run_dir: Path | None = None) -> str:
    """One line about the optional UFS image."""
    status = str(state.get("ufs_status") or "")
    if status == "running":
        log = _log_path(run_dir, "ufs") if run_dir else "logs/ufs.log"
        return f"UFS image: building. Log: {log}"
    if status == "failed":
        message = str(state.get("ufs_message") or "See logs/ufs.log.")
        return f"UFS image: stopped. {message}"
    if status == "built" or "ufs" in (state.get("completed_stages") or []):
        output = _output_path(run_dir) if run_dir else ""
        paths = []
        if output:
            root = Path(output)
            paths = [root / "rootfs" / name for name in _UFS_FILES if (root / "rootfs" / name).is_file()]
        if paths:
            names = [
                item.relative_to(Path(output)).as_posix() if index == 0 else item.name
                for index, item in enumerate(paths)
            ]
        else:
            names = ["rootfs/" + _UFS_FILES[0], _UFS_FILES[1]]
        return "UFS image: " + _join_names(names)
    if "ufs" in _skipped_names(state) or status == "skipped":
        return "UFS image was not built. It is optional."
    return ""


def _skipped_names(state: dict[str, Any]) -> set[str]:
    return {str(name) for name in (state.get("skipped_stages") or []) if name in STAGE_ORDER}
