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

"""Stable command-line interface for humans, CI, and agents."""
from __future__ import annotations

import argparse
import json
import shutil
import sys
import time
from pathlib import Path
from typing import Any, Callable

from .build import (
    _inputs_fingerprint,
    build_ufs,
    builds_in,
    current_build,
    find_run,
    latest_run,
    remembered_builds,
    remember_build,
    resume_build,
    run_for_inputs,
    run_summary,
    running_builds,
    start_build,
    status_at,
    stop_build,
)
from .config import (
    HOST_FIELDS,
    apply_host_defaults,
    apply_settings,
    host_layout,
    load_config,
    require_fields,
    resolve_design,
)
from .environment import prepare
from .errors import CameraPipelineError
from .progress import live_block, live_line, render_status, stage_plan_text
from .resolver import public_package_list, public_resolution


def emit(value: dict[str, Any], human: bool = False) -> None:
    if human:
        if value.get("message"):
            print(value["message"])
        else:
            print(json.dumps(value, indent=2))
    else:
        print(json.dumps(value, indent=2))


def package_inputs(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("--fmc-id", required=True)
    parser.add_argument(
        "--camera-id",
        "--sensor-id",
        dest="sensor_id",
        action="append",
        required=True,
    )


def add_input_options(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--config",
        type=path,
        help="Build file. Defaults to build.json in the current folder.",
    )


def path(value: str) -> Path:
    return Path(value).expanduser()


def cmd_list(_: argparse.Namespace) -> dict:
    return public_package_list()


def cmd_resolve(args: argparse.Namespace) -> dict:
    return public_resolution(args.fmc_id, args.sensor_id)


def _optional(config: dict[str, Any], key: str) -> Path | None:
    value = config.get(key) or ""
    return Path(value) if value else None


def _camera_inputs(config: dict[str, Any]) -> dict[str, Any]:
    return {
        "xdc": _optional(config, "xdc"),
        "fmc_drivers": _optional(config, "fmc_drivers"),
        "camera_drivers": _optional(config, "camera_drivers"),
        "tuning_files": _optional(config, "tuning_files"),
    }


def prepare_from_config(config_path: Path) -> dict:
    config = load_config(config_path)
    camera = _camera_inputs(config)
    require_fields(config, HOST_FIELDS)
    apply_host_defaults(config, create=True)
    apply_settings(config)
    return prepare(
        source=Path(config["source"]),
        wheelhouse=_optional(config, "wheelhouse"),
        oci_archive=_optional(config, "oci_archive"),
        image=config.get("image") or "",
        toolchain=Path(config["toolchain"]),
        work_root=Path(config["work_root"]),
        release_manifest=_optional(config, "release_manifest"),
        xilinx_path=config.get("xilinx_path") or "",
        runtime=config.get("runtime") or None,
        sysroot=Path(config["sysroot"]),
        **camera,
    )


def confirm_inputs(package: dict[str, Any], chosen: dict[str, str]) -> bool:
    """Ask before a build uses the source FMC and cameras, or the custom paths."""
    fmc = package.get("fmc_id") or ""
    sensors = str(package.get("sensor_id") or "").replace(",", " and ")
    custom = any(chosen.values())
    if custom:
        say("Custom inputs:")
        labels = {
            "xdc": "using FMC pin constraints already in the Vitis source",
            "fmc_drivers": "using FMC driver already in the Vitis source",
            "camera_drivers": "using cameras already in the Vitis source",
            "tuning_files": "using tuning already in the Vitis source",
        }
        for field, fallback in labels.items():
            value = chosen.get(field) or ""
            say(f"  {field}: {value or fallback}")
        if fmc and sensors:
            say(f"  FMC {fmc} with {sensors}.")
        question = "Proceed with these inputs?"
    else:
        say("No custom FMC or camera paths are set.")
        say(
            "The build will use the FMC and cameras already in the Vitis source: "
            f"FMC {fmc} with {sensors}."
        )
        question = "Proceed with that FMC and those cameras?"
    if not sys.stdin.isatty():
        say("This command is not connected to a terminal, so the build will use these inputs.")
        return True
    say(question)
    while True:
        try:
            answer = input("[y/N]: ").strip().lower()
        except EOFError:
            say("Stopped before the build started. Nothing is running.")
            return False
        if answer in {"y", "yes"}:
            return True
        if answer in {"n", "no", ""}:
            return False
        say("Enter y or n.")


def start_from_config(
    config_path: Path,
    report: Callable[[str], None] | None = None,
    on_finished: Callable[[dict[str, str]], bool] | None = None,
    on_running: Callable[[dict[str, Any]], bool] | None = None,
) -> dict:
    config = load_config(config_path)
    camera = _camera_inputs(config)
    require_fields(config, HOST_FIELDS)
    apply_host_defaults(config, create=True)
    apply_settings(config)
    design = str(config.get("design") or "")
    fmc_id = None
    sensor_id = None
    if design:
        chosen = resolve_design(config)
        if chosen:
            fmc_id = chosen["fmc_id"]
            sensor_id = chosen["sensor_id"]
    return start_build(
        report=report,
        source=Path(config["source"]),
        wheelhouse=_optional(config, "wheelhouse"),
        oci_archive=_optional(config, "oci_archive"),
        release_manifest=_optional(config, "release_manifest"),
        image=config.get("image") or "",
        runtime=config.get("runtime") or "",
        toolchain=Path(config["toolchain"]),
        work_root=Path(config["work_root"]),
        output=Path(config["output"]),
        xilinx_path=config.get("xilinx_path") or "",
        sysroot=Path(config["sysroot"]),
        on_finished=on_finished,
        on_running=on_running,
        on_inputs=confirm_inputs,
        design=design,
        fmc_id=fmc_id,
        sensor_id=sensor_id,
        **camera,
    )


def status_from_config(config_path: Path) -> dict:
    config = load_config(config_path)
    require_fields(config, HOST_FIELDS)
    work_root = Path(config.get("work_root") or host_layout(config)["work_root"])
    if config.get("run_id"):
        return status_at(work_root / config["run_id"])
    fingerprint = _inputs_fingerprint(
        _optional(config, "xdc"),
        _optional(config, "fmc_drivers"),
        _optional(config, "camera_drivers"),
        _optional(config, "tuning_files"),
    )
    return status_at(run_for_inputs(work_root, Path(config["source"]), fingerprint))


def _configured_work_root(config: Path | None) -> Path | None:
    """The work folder from --config or ./build.json. None when neither exists."""
    if not config and not (Path.cwd() / "build.json").is_file():
        return None
    cfg = load_config(config_file(config))
    require_fields(cfg, HOST_FIELDS)
    return Path(cfg.get("work_root") or host_layout(cfg)["work_root"])


def _candidate_builds(config: Path | None) -> list[Path]:
    root = _configured_work_root(config)
    if root is not None:
        return builds_in(root)
    return remembered_builds()


def _prompt_one(intro: list[str], options: list[tuple[str, str]]) -> str | None:
    """Ask for one numbered option. Returns its token, or None when cancelled."""
    for line in intro:
        say(line)
    for index, (_token, label) in enumerate(options, start=1):
        say(f"  {index}) {label}")
    cancel = len(options) + 1
    say(f"  {cancel}) Cancel")
    while True:
        try:
            answer = input("Choose: ").strip().lower()
        except EOFError:
            return None
        if answer in {str(cancel), "c", "cancel", ""}:
            return None
        if answer.isdigit() and 1 <= int(answer) <= len(options):
            return options[int(answer) - 1][0]
        say("Enter one of the numbers shown.")


def _nothing(message: str, run_id: str = "") -> dict:
    result = {"ok": True, "deleted": False, "stopped": False, "message": message}
    if run_id:
        result["run_id"] = run_id
    return result


def cmd_stop(args: argparse.Namespace) -> dict:
    if args.run_id and args.all:
        raise CameraPipelineError(
            "Pass a run ID or --all, not both.",
            "STOP_CHOICE_REQUIRED",
            3,
        )
    if args.run_id:
        return stop_build(find_run(args.run_id))
    alive = running_builds(_candidate_builds(args.config))
    if not alive:
        return _nothing("No build is running, so there is nothing to stop.")
    if args.all or len(alive) == 1:
        results = [stop_build(run_dir) for run_dir in alive]
        if len(results) == 1:
            return results[0]
        return {
            "ok": True,
            "stopped": any(item.get("stopped") for item in results),
            "run_id": [item.get("run_id") for item in results],
            "message": "\n".join(item["message"] for item in results),
        }
    if not sys.stdin.isatty():
        names = "\n".join(run_summary(run_dir) for run_dir in alive)
        raise CameraPipelineError(
            "Several builds are running. Pass a run ID, or --all.\n" + names,
            "STOP_CHOICE_REQUIRED",
            3,
        )
    choice = _prompt_one(
        ["These builds are running:"],
        [(str(run_dir), run_summary(run_dir)) for run_dir in alive] + [("all", "All of them")],
    )
    if choice is None:
        return _nothing("Nothing was stopped.")
    if choice == "all":
        results = [stop_build(run_dir) for run_dir in alive]
        return {
            "ok": True,
            "stopped": True,
            "run_id": [item.get("run_id") for item in results],
            "message": "\n".join(item["message"] for item in results),
        }
    return stop_build(Path(choice))


def config_file(explicit: Path | None) -> Path:
    """Use the given build file, or build.json in the current folder."""
    if explicit:
        return explicit
    local = Path.cwd() / "build.json"
    if local.is_file():
        return local
    raise CameraPipelineError(
        "No build.json in this folder. Copy a template's build.json here, fill in the paths, and run this command again.",
        "CONFIG_NOT_FOUND",
        3,
    )


def cmd_prepare(args: argparse.Namespace) -> dict:
    return prepare_from_config(config_file(args.config))


def say(message: str) -> None:
    print(message, flush=True)


def _reporter() -> Callable[[str], None]:
    announced = False

    def report(item: str) -> None:
        nonlocal announced
        if not announced:
            say("Checking prerequisites...")
            announced = True
        if "license" in item.lower():
            say("Checking the Vivado license. This takes about a minute.")

    return report


def format_time(value: str) -> str:
    text = value.strip()
    if not text:
        return "time unavailable"
    utc = text.endswith("Z")
    if utc:
        text = text[:-1]
    text = text.replace("T", " ")
    if utc:
        text += " UTC"
    return text


def choose_finished(info: dict[str, str], mode: str) -> bool:
    """Ask whether to keep a finished build. True keeps the artifacts."""
    say("A finished build is already available.")
    if info.get("configuration_id"):
        say(f"Configuration: {info['configuration_id']}")
    say(f"Artifacts: {info.get('output') or 'unknown'}")
    say(f"Built: {format_time(info.get('built') or '')}")
    if mode == "use":
        return True
    if mode == "new":
        say("Starting a new build. The artifacts above stay where they are.")
        return False
    if not sys.stdin.isatty():
        say("This command is not connected to a terminal, so these artifacts will be used.")
        say("Run ll_sensor_config.sh build-start --new to build again.")
        return True
    say("Use these artifacts, or start a new build?")
    while True:
        try:
            answer = input("[use/new]: ").strip().lower()
        except EOFError:
            say("These artifacts will be used.")
            return True
        if answer in {"u", "use", ""}:
            return True
        if answer in {"n", "new"}:
            say("Starting a new build. The artifacts above stay where they are.")
            return False
        say("Enter use or new.")


def choose_running(info: dict[str, Any], mode: str) -> bool:
    """Ask whether to stay with a running build. True continues it."""
    say("A build for this configuration is already in progress.")
    fmc = info.get("fmc_id") or ""
    sensors = str(info.get("sensor_id") or "").replace(",", " and ")
    if fmc and sensors:
        say(f"FMC {fmc} with {sensors}.")
    say(f"Output: {info.get('output') or 'unknown'}")
    if mode == "use":
        return True
    if mode == "new":
        say("Starting a new build. The build above keeps running.")
        return False
    if not sys.stdin.isatty():
        say("This command is not connected to a terminal, so that build will continue.")
        say("Run ll_sensor_config.sh build-start --new to start another build.")
        return True
    say("Continue this build, or start a new one?")
    while True:
        try:
            answer = input("[continue/new]: ").strip().lower()
        except EOFError:
            say("That build will continue.")
            return True
        if answer in {"c", "continue", ""}:
            return True
        if answer in {"n", "new"}:
            say("Starting a new build. The build above keeps running.")
            return False
        say("Enter continue or new.")


def cmd_start(args: argparse.Namespace) -> dict:
    if args.run_id and (args.new or args.use_existing):
        raise CameraPipelineError(
            "Pass a run ID or --new, not both.",
            "START_CHOICE_REQUIRED",
            3,
        )
    if args.run_id:
        result = resume_build(args.run_id, report=_reporter())
        result["selected"] = True
        if result.get("run_dir"):
            remember_build(Path(result["run_dir"]))
        return result
    if args.new:
        mode = "new"
    elif args.use_existing:
        mode = "use"
    else:
        mode = "ask"
    result = start_from_config(
        config_file(args.config),
        report=_reporter(),
        on_finished=lambda info: choose_finished(info, mode),
        on_running=lambda info: choose_running(info, mode),
    )
    if result.get("run_dir"):
        remember_build(Path(result["run_dir"]))
    return result


def cmd_resume(args: argparse.Namespace) -> dict:
    return resume_build(args.run_id, report=_reporter())


def cmd_ufs(args: argparse.Namespace) -> dict:
    return build_ufs(args.run_id or Path.cwd())


def cmd_status(args: argparse.Namespace) -> dict:
    if args.config and args.run_id:
        raise CameraPipelineError(
            "Pass a build folder or --config, not both.",
            "CONFIG_INVALID",
            3,
        )
    if args.run_id:
        return status_at(args.run_id)
    if args.config or (Path.cwd() / "build.json").is_file():
        return status_from_config(config_file(args.config))
    remembered = current_build()
    if remembered:
        return status_at(remembered)
    return status_at(Path.cwd())


def started_text(result: dict[str, Any], following: bool = False) -> str:
    if result.get("complete"):
        text = ""
    elif result.get("attached"):
        text = "Continuing the build that is already in progress."
        fmc = result.get("fmc_id") or ""
        sensors = str(result.get("sensor_id") or "").replace(",", " and ")
        if fmc and sensors:
            text += f"\nFMC {fmc} with {sensors}."
    elif result.get("selected"):
        text = f"Continuing build {result.get('run_id')}."
    elif result.get("resumed"):
        text = (
            "Continuing the build, since the previous build with the same "
            "configuration is not completed."
        )
    elif result.get("inputs_changed"):
        text = "Your camera files changed since the last build, so a new build started."
    else:
        text = "Build started."
    if not result.get("complete") and result.get("output"):
        text += f"\nOutput: {result['output']}"
    if not following and not result.get("complete"):
        text += "\nSee it again with: ll_sensor_config.sh build-status"
    return text


def _bar_chars() -> tuple[str, str]:
    encoding = getattr(sys.stdout, "encoding", "") or ""
    try:
        "\u2588\u2591".encode(encoding or "ascii")
    except (LookupError, UnicodeEncodeError):
        return "#", "-"
    return "\u2588", "\u2591"


def _should_follow(args: argparse.Namespace) -> bool:
    if getattr(args, "no_follow", False):
        return False
    return True


def finished_text(progress: dict[str, Any], fill: str = "#", empty: str = "-") -> str:
    """The text for a build that is not running.

    A stopped or failed build keeps the main bar and the stage bars on screen,
    so you can see which stages finished and where it stopped. The reason and
    the next step follow.
    """
    text = render_status(progress, fill, empty)
    if progress["state"] != "stopped":
        return text
    width = max(20, shutil.get_terminal_size((120, 24)).columns - 1) if sys.stdout.isatty() else 0
    block = [line[:width] if width else line for line in live_block(progress, fill, empty)]
    return "\n".join([*block, "", text])


def follow(reference: str | Path, interval: float = 5.0) -> int:
    """Draw a live display until the build finishes or stops.

    The display is the main progress bar and, under it, one bar for each stage.
    Finished stages stay on screen as completed. Without a terminal, a line is
    printed when the main bar changes and when a stage starts or finishes.
    """
    tty = sys.stdout.isatty()
    fill, empty = _bar_chars()
    previous = ""
    stage_states: dict[str, str] = {}
    drawn = 0

    def clear() -> None:
        nonlocal drawn
        if tty and drawn:
            up = f"\033[{drawn - 1}A" if drawn > 1 else ""
            sys.stdout.write("\r" + up + "\033[J")
            sys.stdout.flush()
            drawn = 0

    try:
        while True:
            progress = status_at(reference)["progress"]
            if progress["state"] != "running":
                clear()
                say(finished_text(progress, fill, empty))
                return 0 if progress["state"] == "complete" else 1
            if tty:
                size = shutil.get_terminal_size((120, 24))
                width = max(20, size.columns - 1)
                block = [line[:width] for line in live_block(progress, fill, empty)]
                if size.lines <= len(block):
                    # A short window cannot hold every bar, so show the main bar only.
                    block = block[:1]
                # Overwrite the lines in place, so the display does not flicker.
                up = f"\033[{drawn - 1}A" if drawn > 1 else ""
                sys.stdout.write("\r" + up + "".join(
                    ("\n" if index else "") + "\033[K" + line for index, line in enumerate(block)
                ) + "\033[J")
                sys.stdout.flush()
                drawn = len(block)
            else:
                line = live_line(progress, fill, empty)
                rows = progress.get("stages") or []
                for number, row in enumerate(rows, 1):
                    if stage_states.get(row["key"]) != row["state"] and row["state"] in {"running", "done"}:
                        word = "completed" if row["state"] == "done" else "running"
                        say(f"Stage {number} of {len(rows)}: {row['label']} {word}")
                    stage_states[row["key"]] = row["state"]
                if line != previous:
                    say(line)
                previous = line
            time.sleep(interval)
    except KeyboardInterrupt:
        clear()
        say("The build keeps running. Run the same command to see it again.")
        return 0


def follow_ufs(reference: str | Path, interval: float = 5.0) -> int:
    tty = sys.stdout.isatty()
    started = time.monotonic()
    try:
        while True:
            state = status_at(reference)
            status = state.get("ufs_status")
            if status != "running":
                if tty:
                    sys.stdout.write("\r\033[K")
                say(render_status(state["progress"]))
                return 0 if status == "built" else 1
            minutes = int((time.monotonic() - started) // 60)
            line = f"Building the UFS image ({minutes} min)"
            if tty:
                sys.stdout.write("\r\033[K" + line)
                sys.stdout.flush()
            time.sleep(interval)
    except KeyboardInterrupt:
        if tty:
            sys.stdout.write("\n")
        say("Stopped watching. The UFS image keeps building. Check it with: ll_sensor_config.sh build-status")
        return 0


def list_text(result: dict[str, Any]) -> str:
    lines = [
        f"Camera support: {result['cameras_connected']} cameras (maximum {result['max_camera_support']})",
        "Validated cameras (leave xdc, fmc_drivers, camera_drivers, and tuning_files blank):",
    ]
    for row in result.get("packages") or []:
        cameras = " + ".join(str(row["camera_id"]).split(","))
        lines.append(f"- FMC {row['fmc_id']} with {cameras}")
    lines.append(
        "Your own FMC: set xdc and fmc_drivers. Your own camera: set camera_drivers and tuning_files. "
        "A pair left blank uses that part from the Vitis source."
    )
    return "\n".join(lines)


TEXT_COMMANDS = {"build-start", "build-status"}
MESSAGE_COMMANDS = {"build-stop"}


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="ll_sensor_config.sh",
        description="Build the VEK385 Vitis AI camera reference design.",
    )
    parser.add_argument("--human", action="store_true", help=argparse.SUPPRESS)
    sub = parser.add_subparsers(dest="command", required=True, metavar="command")

    no_follow = "Print the build folder and return instead of showing the live progress bar."

    command = sub.add_parser(
        "build-start",
        help="Check the build file and start the build. Pass a run ID to restart that stopped build.",
        description=(
            "Check build.json in this folder and start the build. "
            "Run this command again to continue the newest build that stopped, to watch one that is running, "
            "or to use a finished build. Pass a run ID to restart that build."
        ),
    )
    command.add_argument(
        "run_id",
        nargs="?",
        default="",
        help="Restart this stopped build. The run ID is printed by build-stop.",
    )
    add_input_options(command)
    command.add_argument("--no-follow", action="store_true", help=no_follow)
    choice = command.add_mutually_exclusive_group()
    choice.add_argument(
        "--new",
        action="store_true",
        help="Start a new build when one is already running or finished artifacts already exist.",
    )
    choice.add_argument(
        "--use-existing",
        action="store_true",
        help="Continue a running build, or use finished artifacts, without asking.",
    )
    command.set_defaults(handler=cmd_start)

    command = sub.add_parser(
        "build-status",
        help="Show the progress of the current build, or the finished files.",
        description=(
            "Show the progress of the build started from this folder, or the finished files. "
            "While the build is running, a progress bar stays on screen. "
            "Run this command from the folder that contains build.json."
        ),
    )
    command.add_argument("run_id", nargs="?", default="", help=argparse.SUPPRESS)
    command.add_argument("--config", type=path, help=argparse.SUPPRESS)
    command.add_argument("--watch", action="store_true", help=argparse.SUPPRESS)
    command.set_defaults(handler=cmd_status)

    command = sub.add_parser(
        "build-stop",
        help="Stop a running build. Completed stages and built files are kept.",
        description=(
            "Stop a running build. Completed stages and built files are kept. "
            "When several builds are running, you choose which one, or all of them. "
            "Run build-start to continue a stopped build."
        ),
    )
    command.add_argument("run_id", nargs="?", default="", help="Stop this run ID. Omit it to choose from the running builds.")
    command.add_argument("--all", action="store_true", help="Stop every running build in this work folder.")
    command.add_argument("--config", type=path, help=argparse.SUPPRESS)
    command.set_defaults(handler=cmd_stop)

    command = sub.add_parser(
        "list",
        help="Show the FMC cards and cameras the Vitis source supports.",
        description=(
            "Show the FMC cards and cameras the Vitis source supports. "
            "For another FMC card or camera, set its fields in build.json."
        ),
    )
    command.set_defaults(handler=cmd_list)
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    handler: Callable[[argparse.Namespace], dict] = args.handler
    try:
        result = handler(args)
        if args.command == "list":
            print(list_text(result))
        elif args.command in MESSAGE_COMMANDS:
            say(result["message"])
        elif args.command == "build-status":
            if result.get("progress", {}).get("state") == "running":
                return follow(result["run_dir"])
            fill, empty = _bar_chars()
            print(finished_text(result["progress"], fill, empty))
            return 0 if result.get("progress", {}).get("state") == "complete" else 1
        elif args.command in TEXT_COMMANDS:
            following = _should_follow(args)
            text = started_text(result, following)
            is_new_build = not (
                result.get("attached") or result.get("selected") or result.get("resumed")
            )
            plan = ""
            if is_new_build and not result.get("complete") and result.get("run_dir"):
                try:
                    plan = stage_plan_text(status_at(result["run_dir"])["progress"])
                except (CameraPipelineError, OSError):
                    # The build has started. A failed read must not look like a failed start.
                    plan = ""
            if plan:
                say(plan)
            if text:
                say(text)
            if result.get("complete") and not result.get("run_dir"):
                return 0
            if following or result.get("complete"):
                return follow(result["run_dir"])
        else:
            emit(result, args.human)
        return 0
    except CameraPipelineError as exc:
        if getattr(args, "command", "") in TEXT_COMMANDS | MESSAGE_COMMANDS or getattr(args, "command", "") == "list":
            # build-start names the error code, because the README lists its checks by code.
            # Answering n at the prompt is not an error, so it keeps its plain message.
            if getattr(args, "command", "") == "build-start" and exc.code != "INPUTS_DECLINED":
                print(f"{exc.code}: {exc}")
            else:
                print(str(exc))
        else:
            emit(exc.to_dict(), args.human)
        return exc.exit_code
    except KeyboardInterrupt:
        command = getattr(args, "command", "")
        if command == "build-start":
            print(
                "\nStopped before the build started. Nothing is running. "
                "Run the same command again to start it.",
                flush=True,
            )
        elif command in TEXT_COMMANDS:
            print("\nStopped.", flush=True)
        else:
            emit(
                CameraPipelineError("Interrupted.", "INTERRUPTED", 130).to_dict(),
                args.human,
            )
        return 130


if __name__ == "__main__":
    sys.exit(main())
