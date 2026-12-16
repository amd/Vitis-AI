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

"""Detached stage runner for a VEK385 camera build."""
from __future__ import annotations

import argparse
import os
import shlex
import shutil
import subprocess
import traceback
from datetime import datetime, timezone
from pathlib import Path
from typing import Callable

from .catalog import load_catalog, repository_root
from .inputs import (
    _write_camera_recipe,
    ignore_generated,
    install_inputs,
    install_camera_examples,
    select_fmc_pinout,
    write_supported_fmc,
)
from .known_fixes import (
    apply_hls_config_symlinks,
    hls_header_failure,
    install_bitbake_root_fix,
    install_camera_inputs_rdeps,
    install_platform_hook,
    install_repo_version_fix,
    software_fixes_needed,
)
from .environment import _missing_yocto_wheels, link_is_inside, shared_folder
from .errors import CameraPipelineError
from .isp_firmware import (
    ca_exports,
    collect_elfs,
    find_elfs,
    fmc_select_id,
    install_elfs,
    needs_custom_elf,
    prepare_firmware_tree,
    source_stamp,
    vitis_script,
)
from .manifest import files_under, read_json, sha256, state_lock, verify_output, write_json
from .progress import STAGE_MARK

RELEASE_DOC = (
    "https://github.com/amd/Vitis-AI/blob/release/6.4/"
    "versal_2ve/reference_design/vek385/docs/"
    "VEK385_MIPI_Streaming_AI_Reference_Design.md"
)

def now() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


class Runner:
    def __init__(self, run_dir: Path):
        self.run_dir = run_dir.resolve()
        self.request = read_json(self.run_dir / "request.json")
        self.state_path = self.run_dir / "state.json"
        self.state = read_json(self.state_path)
        self.source = self.run_dir / "source"
        self.reference = self.source / load_catalog()["release"]["reference_design"]
        self.logs = self.run_dir / "logs"
        self.logs.mkdir(exist_ok=True)

    def save(self, **updates: object) -> None:
        with state_lock(self.run_dir.parent):
            self.state = read_json(self.state_path)
            if updates.get("status") == "running":
                for key in ("error", "message", "traceback", "user_action"):
                    self.state.pop(key, None)
            self.state.update(updates)
            self.state["updated_utc"] = now()
            write_json(self.state_path, self.state)

    def command(self, stage: str, command: list[str], cwd: Path) -> None:
        log_path = self.logs / f"{stage}.log"
        with log_path.open("ab") as log:
            completed = subprocess.run(
                command,
                cwd=cwd,
                stdin=subprocess.DEVNULL,
                stdout=log,
                stderr=subprocess.STDOUT,
                check=False,
                env=os.environ.copy(),
            )
        if completed.returncode:
            action = (
                f"Read logs/{stage}.log and fix the {stage} failure. "
                "Then run ll_sensor_config.sh build-start again."
            )
            raise CameraPipelineError(
                f"{stage} failed with exit code {completed.returncode}; see {log_path}.",
                f"STAGE_{stage.upper()}_FAILED",
                exit_code=completed.returncode,
                details={"user_action": action},
            )

    def host_script(self, stage: str, script: str) -> None:
        toolchain = Path(self.request["toolchain"])
        ref = shlex.quote(str(self.reference))
        command = (
            "set -eo pipefail; "
            f"source {shlex.quote(str(toolchain / 'Vitis/settings64.sh'))}; "
            f"source {shlex.quote(str(toolchain / 'Vivado/settings64.sh'))}; "
            + (
                f"export XILINX_PATH={shlex.quote(self.request['xilinx_path'])}; "
                if self.request.get("xilinx_path")
                else ""
            )
            + (self.git_setup_for_build_info() if script == "build_info.sh" else "")
            + f"cd {ref}; source ./{script}"
        )
        self.command(stage, ["/bin/bash", "-lc", command], self.reference)

    def git_setup_for_build_info(self) -> str:
        """Let build_info.sh read git metadata from a copy that has no .git.

        A clone is recorded as itself. A release folder copied without git gets
        a repository in the private work copy, so the script does not stop.
        """
        original = Path(self.request["source"]).expanduser()
        found = subprocess.run(
            ["git", "-C", str(original), "rev-parse", "--absolute-git-dir"],
            capture_output=True,
            text=True,
            check=False,
        )
        gitdir = found.stdout.strip()
        top = subprocess.run(
            ["git", "-C", str(original), "rev-parse", "--show-toplevel"],
            capture_output=True,
            text=True,
            check=False,
        )
        # A folder inside some other repository (for example under $HOME) must
        # not record that repository's commit, so only an exact top level counts.
        is_own_repo = (
            top.returncode == 0
            and Path(top.stdout.strip()).resolve() == original.resolve()
        )
        if (
            found.returncode == 0
            and is_own_repo
            and gitdir
            and self._git_has_commit(gitdir)
        ):
            return (
                f"export GIT_DIR={shlex.quote(gitdir)}; "
                f"export GIT_WORK_TREE={shlex.quote(str(original.resolve()))}; "
            )
        self._init_work_repository()
        return ""

    def _git_has_commit(self, gitdir: str) -> bool:
        found = subprocess.run(
            ["git", "--git-dir", gitdir, "rev-parse", "--verify", "HEAD"],
            capture_output=True,
            text=True,
            check=False,
        )
        return found.returncode == 0

    def _init_work_repository(self) -> None:
        source = self.source
        source.mkdir(parents=True, exist_ok=True)
        top = subprocess.run(
            ["git", "-C", str(source), "rev-parse", "--show-toplevel"],
            capture_output=True,
            text=True,
            check=False,
        )
        if top.returncode != 0 or Path(top.stdout.strip()).resolve() != source.resolve():
            self._git(source, ["init", "-q"])
        if self._git_has_commit(str(source / ".git")):
            return
        self._git(
            source,
            [
                "-c",
                "user.name=ll_sensor_config",
                "-c",
                "user.email=ll_sensor_config@local",
                "-c",
                "commit.gpgsign=false",
                "-c",
                "core.hooksPath=/dev/null",
                "commit",
                "-q",
                "--no-verify",
                "--allow-empty",
                "-m",
                "ll_sensor_config build snapshot",
            ],
        )

    def _git(self, cwd: Path, args: list[str]) -> None:
        completed = subprocess.run(
            ["git", "-C", str(cwd), *args],
            capture_output=True,
            text=True,
            check=False,
        )
        if completed.returncode:
            detail = (completed.stderr or completed.stdout).strip()
            raise CameraPipelineError(
                "Could not create a git repository for the project-files step. "
                + detail,
                "GIT_INIT_FAILED",
            )

    def stage_materialize(self) -> None:
        original = repository_root(Path(self.request["source"]))
        marker = self.source / ".vitis-ai-camera-build-materialized.json"
        if marker.is_file():
            materialized = read_json(marker)
            if materialized.get("configuration_id") == self.request["configuration_id"]:
                return
        partial = self.run_dir / "source.partial"
        if partial.exists():
            shutil.rmtree(partial)
        if self.source.exists():
            shutil.rmtree(self.source)
        relative = Path(load_catalog()["release"]["reference_design"])
        origin = original / relative
        if not origin.is_dir():
            raise CameraPipelineError(
                "Set source to "
                f"{relative.as_posix()} inside the Vitis AI source.",
                "SOURCE_INVALID",
            )
        copy_reference_tree(original, partial, relative)
        kernels = original / "vitis_kernels"
        if kernels.is_dir():
            shutil.copytree(
                kernels,
                partial / "vitis_kernels",
                symlinks=True,
                ignore=ignore_generated,
            )
        install_inputs(partial, self.request)
        install_camera_examples(partial)
        write_json(
            partial / ".vitis-ai-camera-build-materialized.json",
            {
                "schema_version": 1,
                "configuration_id": self.request["configuration_id"],
            },
        )
        os.replace(partial, self.source)

    def stage_rpu(self) -> None:
        drivers = self.reference / "sw/camera/fmc_drivers"
        destination = self.reference / "hw/firmware/rpu" / str(self.request["fmc_id"])
        if (drivers / "Makefile").is_file():
            toolchain = Path(self.request["toolchain"])
            command = (
                "set -eo pipefail; "
                f"source {shlex.quote(str(toolchain / 'Vitis/settings64.sh'))}; "
                f"source {shlex.quote(str(toolchain / 'Vivado/settings64.sh'))}; "
                "make"
            )
            self.command("rpu", ["/bin/bash", "-lc", command], drivers)
        elfs = [
            path
            for path in drivers.rglob("*.elf")
            if path.is_file() and not path.is_symlink()
        ]
        recipe_rpu = (
            self.reference / "sw/yocto/meta-vek385/recipes-camera/camera-inputs/files/rpu"
        )
        recipe_rpu.mkdir(parents=True, exist_ok=True)
        destination.mkdir(parents=True, exist_ok=True)
        if not elfs:
            write_json(
                destination / "rpu.json",
                {
                    "fmc_id": self.request["fmc_id"],
                    "elf": [],
                    "status": "not_provided",
                },
            )
            return
        names: list[str] = []
        for elf in elfs:
            if elf.name in names:
                raise CameraPipelineError(
                    f"Duplicate RPU ELF name: {elf.name}",
                    "RPU_ELF_AMBIGUOUS",
                )
            shutil.copy2(elf, destination / elf.name)
            shutil.copy2(elf, recipe_rpu / elf.name)
            names.append(elf.name)
        write_json(
            destination / "rpu.json",
            {"fmc_id": self.request["fmc_id"], "elf": sorted(names)},
        )

    def _xsas_present(self, hardware: Path) -> bool:
        return (hardware / "example_design_pfm_fixed.xsa").is_file() and (
            hardware / "example_design_pfm_extensible.xsa"
        ).is_file()

    def _resume_hls_synth(self, hardware: Path) -> None:
        linked = apply_hls_config_symlinks(hardware)
        if linked:
            write_json(
                self.logs / "hls_header_links.json",
                {"linked": linked},
            )
        script = hardware / "camera_pipeline_resume_synth.tcl"
        script.write_text(
            "open_project example_design.xpr\n"
            "foreach run [get_runs * -filter {STATUS =~ \"*ERROR*\"}] {\n"
            "  puts \"vitis-ai-camera-build reset $run\"\n"
            "  reset_run $run\n"
            "}\n"
            "launch_runs synth_1 -jobs 20\n"
            "wait_on_run synth_1\n"
            "if {[string match *ERROR* [get_property STATUS [get_runs synth_1]]]} {\n"
            "  exit 1\n"
            "}\n"
            "set_param noc.enableNOCClockGating false\n"
            "launch_runs impl_1 -to_step write_device_image\n"
            "wait_on_run impl_1\n"
            "if {[string match *ERROR* [get_property STATUS [get_runs impl_1]]]} {\n"
            "  exit 1\n"
            "}\n"
            "open_run impl_1\n"
            "set_property lock true [get_noc_net_routes -of "
            "[get_noc_logical_path -filter initial_boot]]\n"
            "write_hw_platform -fixed -include_bit -force "
            "-file ./example_design_pfm_fixed.xsa\n"
            "write_hw_platform -hw -force -file ./example_design_pfm_extensible.xsa\n"
            "exit\n",
            encoding="utf-8",
        )
        toolchain = Path(self.request["toolchain"])
        command = (
            "set -eo pipefail; "
            f"source {shlex.quote(str(toolchain / 'Vivado/settings64.sh'))}; "
            "vivado -mode batch -source camera_pipeline_resume_synth.tcl"
        )
        self.command("hardware", ["/bin/bash", "-lc", command], hardware)

    def stage_hardware(self) -> None:
        hardware = self.reference / "hw"
        install_platform_hook(hardware / "create_platform.tcl")
        select_fmc_pinout(
            self.reference, str(self.request["fmc_id"]), self.request.get("build_config")
        )
        project = hardware / "example_design.xpr"
        known_failure = hls_header_failure(
            self.logs / "hardware.log",
            hardware / "vivado.log",
            hardware / "cmd.log",
        )
        if self._xsas_present(hardware):
            self.host_script("hardware", "create_pfm_hw.sh")
            return
        if project.is_file() and known_failure:
            self._resume_hls_synth(hardware)
            self.host_script("hardware", "create_pfm_hw.sh")
            return
        for name in (
            "example_design_pfm_fixed.xsa",
            "example_design_pfm_extensible.xsa",
            "sdt_outdir",
        ):
            path = hardware / name
            if path.is_dir() and not path.is_symlink():
                shutil.rmtree(path)
            elif path.is_file() and not path.is_symlink():
                path.unlink()
        for path in hardware.glob("example_design*"):
            if path.is_symlink():
                continue
            if path.is_dir():
                shutil.rmtree(path)
            elif path.is_file():
                path.unlink()
        self.host_script("hardware", "create_pfm_hw.sh")

    def _build_custom_elf(self) -> None:
        """Compile the custom FMC and sensor drivers into the RPU ELF files."""
        fmc = _optional_path(self.request.get("fmc_drivers"))
        camera = _optional_path(self.request.get("camera_drivers"))
        if not needs_custom_elf(fmc, camera):
            return
        xsa = self.reference / "hw" / "example_design_pfm_extensible.xsa"
        if not xsa.is_file():
            raise CameraPipelineError(
                f"The hardware stage did not produce {xsa}.",
                "ISP_XSA_MISSING",
            )
        work = self.run_dir / "isp_firmware"
        work.mkdir(parents=True, exist_ok=True)
        stamp = source_stamp(fmc, camera)
        stamp_path = work / "stamp"
        output = work / "elf"
        ready = find_elfs(output)
        binding = work / "fmc_binding.txt"
        if stamp_path.is_file() and stamp_path.read_text(encoding="utf-8") == stamp and ready:
            self._apply_fmc_binding(binding)
            self._install_custom_elfs(ready)
            return
        checkout = work / "ISP_Firmware"
        card = str(self.request["fmc_id"])
        bound = prepare_firmware_tree(checkout, fmc, camera, card=card)
        if bound is not None:
            binding.write_text(f"{card} {bound}\n", encoding="utf-8")
            self._apply_fmc_binding(binding)
        script = work / "build_isp_firmware.py"
        script.write_text(vitis_script(), encoding="utf-8")
        workspace = work / "vitis"
        if workspace.exists() and not any(workspace.rglob("xparameters.h")):
            shutil.rmtree(workspace)
        toolchain = Path(self.request["toolchain"])
        env = (
            f"export ISP_WORKSPACE={shlex.quote(str(workspace))} "
            f"ISP_XSA={shlex.quote(str(xsa))} "
            f"ISP_REPO={shlex.quote(str(checkout))}; "
        )
        command = (
            "set -eo pipefail; "
            + ca_exports()
            + "set +u; "
            + f"source {shlex.quote(str(toolchain / 'Vitis/settings64.sh'))}; "
            + f"source {shlex.quote(str(toolchain / 'Vivado/settings64.sh'))}; "
            + "set -u; "
            + (
                f"export XILINX_PATH={shlex.quote(self.request['xilinx_path'])}; "
                if self.request.get("xilinx_path")
                else ""
            )
            + env
            + f"vitis -s {shlex.quote(str(script))}"
        )
        # The log is appended to on every attempt. The marker lets the stop screen
        # read only the latest attempt, as it does for the stage logs.
        with (self.logs / "isp_firmware.log").open("a", encoding="utf-8") as log:
            log.write(f"\n{STAGE_MARK} isp_firmware {now()} ===\n")
        self.command("isp_firmware", ["/bin/bash", "-lc", command], work)
        elfs = collect_elfs(workspace)
        output.mkdir(parents=True, exist_ok=True)
        install_elfs(elfs, output)
        stamp_path.write_text(stamp, encoding="utf-8")
        self._install_custom_elfs(collect_elfs(output))

    def _apply_fmc_binding(self, binding: Path) -> None:
        """Put the id that selects the custom card's firmware into supported_fmc.txt."""
        if not binding.is_file():
            return
        parts = binding.read_text(encoding="utf-8").split()
        if len(parts) < 2 or not parts[1].isdigit():
            return
        write_supported_fmc(self.reference, parts[0], fmc_select_id(int(parts[1])))

    def _install_custom_elfs(self, elfs: list[Path]) -> None:
        recipe = (
            self.reference
            / "sw/yocto/meta-vek385/recipes-camera/camera-inputs/files/rpu"
        )
        firmware = self.reference / "hw/firmware/rpu" / str(self.request["fmc_id"])
        drivers = self.reference / "sw/camera/fmc_drivers"
        install_elfs(elfs, recipe, firmware, drivers)
        write_json(
            firmware / "rpu.json",
            {"fmc_id": self.request["fmc_id"], "elf": [path.name for path in elfs]},
        )

    def stage_software(self) -> None:
        """Build the Yocto image on the host with create_pfm_sw.sh."""
        self._build_custom_elf()
        required = (
            "curl",
            "chrpath",
            "cpio",
            "diffstat",
            "file",
            "gawk",
            "gcc",
            "git",
            "lz4",
            "lz4c",
            "makeinfo",
            "python3",
            "socat",
            "unzip",
            "wget",
            "xz",
            "zstd",
        )
        missing = [name for name in required if shutil.which(name) is None]
        if missing:
            action = (
                "Install the Yocto host packages from the Vitis AI 6.4 release "
                "document (" + RELEASE_DOC + "). Missing: "
                + ", ".join(missing)
                + "."
            )
            raise CameraPipelineError(
                action,
                "YOCTO_HOST_TOOLS_MISSING",
                details={"user_action": action},
            )
        log_path = self.logs / "software.log"
        applied: set[str] = set()
        retryable = {"repo_version", "bitbake_root", "camera_inputs_rdeps"}
        pending = software_fixes_needed(self._log_text(log_path)) & retryable
        while True:
            self._apply_software_fixes(pending - applied)
            applied |= pending
            start = log_path.stat().st_size if log_path.is_file() else 0
            _write_camera_recipe(self.reference)
            missing_wheels = _missing_yocto_wheels(self.reference)
            if missing_wheels:
                action = (
                    "The VEK385 source package is missing bundled Yocto files: "
                    + ", ".join(missing_wheels)
                    + ". Put the release files in those paths, then resume "
                    "this same build. ll_sensor_config does not set RAI_TA. "
                    "Completed stages are kept."
                )
                raise CameraPipelineError(
                    action, "YOCTO_WHEELS_MISSING", details={"user_action": action}
                )
            ref = shlex.quote(str(self.reference))
            command = (
                "set -e; "
                + ca_exports()
                + "export LANG=en_US.UTF-8 LC_ALL=en_US.UTF-8 SHELL=/bin/bash; "
                # gen-machineconf skips BitBake when a PetaLinux setup script exported
                # PETALINUX. Vitis puts an older libsqlite3 on LD_LIBRARY_PATH, and
                # the Yocto host Python then fails to import sqlite3.
                "unset PETALINUX RAI_TA LD_LIBRARY_PATH; "
                + f"cd {ref}; source ./create_pfm_sw.sh"
            )
            try:
                self.command("software", ["/bin/bash", "-c", command], self.reference)
                return
            except CameraPipelineError as exc:
                if exc.code != "STAGE_SOFTWARE_FAILED":
                    raise
                fresh_text = self._log_text(log_path, start)
                fresh = software_fixes_needed(fresh_text, exc.exit_code) & retryable
                if not fresh - applied:
                    raise
                pending = fresh

    def _log_text(self, log_path: Path, start: int = 0) -> str:
        if not log_path.is_file():
            return ""
        data = log_path.read_bytes()
        return data[start:].decode("utf-8", errors="replace")

    def _repopull_script(self) -> Path:
        """The repopull script the software stage sources.

        Newer sources read the shared copy in versal_2ve/reference_design/common, and
        the release source keeps its own copy next to create_pfm_sw.sh.
        """
        shared = shared_folder(self.reference) / "sw/yocto/repopull_default-edf.sh"
        if shared.is_file():
            return shared
        return self.reference / "repopull_default-edf.sh"

    def _apply_software_fixes(self, names: set[str]) -> None:
        if "repo_version" in names:
            install_repo_version_fix(self._repopull_script())
        if "bitbake_root" in names:
            install_bitbake_root_fix(self.reference / "create_pfm_sw.sh")
        if "camera_inputs_rdeps" in names:
            install_camera_inputs_rdeps(self.reference)

    def _install_sdk(self) -> Path:
        """Install sdk.sh into the sysroot when that environment is not there yet."""
        sysroot = Path(str(self.request.get("sysroot") or ""))
        if not str(self.request.get("sysroot") or ""):
            raise CameraPipelineError(
                "The build has no sysroot directory.",
                "SDK_SYSROOT_MISSING",
            )
        sysroot.mkdir(parents=True, exist_ok=True)
        setups = sorted(
            path for path in sysroot.glob("environment-setup-*") if path.is_file()
        )
        if setups:
            return setups[0]
        sdk = self.reference / "artifacts/amd/boot_images/sdk.sh"
        if not sdk.is_file():
            raise CameraPipelineError(
                f"The software stage did not produce {sdk}.",
                "SDK_NOT_BUILT",
            )
        command = (
            "set -e; unset LD_LIBRARY_PATH; "
            f"{shlex.quote(str(sdk))} -y -d {shlex.quote(str(sysroot))}"
        )
        self.command("sdk", ["/bin/bash", "-c", command], self.reference)
        setups = sorted(
            path for path in sysroot.glob("environment-setup-*") if path.is_file()
        )
        if not setups:
            raise CameraPipelineError(
                f"sdk.sh finished but did not install an environment into {sysroot}.",
                "SDK_INSTALL_FAILED",
            )
        return setups[0]

    def stage_ufs(self) -> None:
        """Install the SDK, then package the UFS boot image."""
        setup = shlex.quote(str(self._install_sdk()))
        ref = shlex.quote(str(self.reference))
        command = (
            "set -e; unset LD_LIBRARY_PATH PETALINUX; "
            f"source {setup}; cd {ref}; source ./create_ufs_image.sh"
        )
        self.command("ufs", ["/bin/bash", "-c", command], self.reference)

    def run_ufs(self) -> None:
        """Build the optional UFS image after the software stage."""
        if "software" not in (self.state.get("completed_stages") or []):
            raise CameraPipelineError(
                "The software stage has not finished. The UFS image is built from its BOOT.bin and root filesystem.",
                "UFS_NOT_READY",
            )
        self.save(ufs_status="running", ufs_message="")
        try:
            self.stage_ufs()
        except CameraPipelineError as exc:
            self.save(ufs_status="failed", ufs_message=str(exc))
            raise
        skipped = [
            name
            for name in (self.state.get("skipped_stages") or [])
            if name != "ufs"
        ]
        self.save(skipped_stages=skipped, ufs_status="built", ufs_message="")
        self._publish_ufs()

    def _publish_ufs(self) -> None:
        """Copy a late UFS image into an output directory that was already collected."""
        output = Path(self.request["output"])
        manifest_path = output / "output-manifest.json"
        if not manifest_path.is_file():
            return
        boot = self.reference / "artifacts/amd/boot_images"
        dest = output / "rootfs"
        dest.mkdir(parents=True, exist_ok=True)
        for name in ("rootfs.wic.ufs.xz", "rootfs.wic.ufs.bmap"):
            source = boot / name
            if source.is_file():
                shutil.copy2(source, dest / name)
        stale = dest / "rootfs.wic.ufs"
        if stale.is_file():
            stale.unlink()
        data = read_json(manifest_path)
        data["sha256"] = {
            path.relative_to(output).as_posix(): sha256(path)
            for path in output.rglob("*")
            if path.is_file() and path != manifest_path
        }
        artifacts = data.get("artifacts") or {}
        artifacts["rootfs"] = "rootfs"
        data["artifacts"] = artifacts
        write_json(manifest_path, data)
        verify_output(output)

    def stage_vitis(self) -> None:
        self.host_script("vitis", "create_vitis_app.sh")

    def stage_project_files(self) -> None:
        scripts = [
            name
            for name in ("create_project_files.sh", "build_info.sh")
            if (self.reference / name).is_file()
        ]
        if not scripts:
            note = (
                "Project files skipped. This release design does not include "
                "create_project_files.sh or build_info.sh. The Vitis overlay is in "
                "artifacts/amd/boot_images/overlay/."
            )
            with (self.logs / "project_files.log").open("a", encoding="utf-8") as log:
                log.write(note + "\n")
            return
        for script in scripts:
            stage = "project_files" if script == "create_project_files.sh" else "build_info"
            self.host_script(stage, script)

    def stage_collect(self) -> None:
        output = Path(self.request["output"])
        manifest = output / "output-manifest.json"
        if manifest.is_file():
            try:
                published = read_json(manifest)
            except (OSError, ValueError):
                published = {}
            if str((published.get("provenance") or {}).get("run_id") or "") == str(
                self.request["run_id"]
            ):
                return
        if output.exists() and any(output.iterdir()):
            raise CameraPipelineError(
                f"The output folder already has files: {output}",
                "OUTPUT_NOT_EMPTY",
                details={"user_action": "Empty that folder, or set output to a new folder."},
            )
        if output.exists():
            output.rmdir()
        partial = output.parent / f".{output.name}.{self.request['run_id']}.partial"
        if partial.exists():
            shutil.rmtree(partial)
        partial.mkdir(parents=True)
        globs = load_catalog()["release"]["output_globs"]
        artifacts: dict[str, str] = {}
        hashes: dict[str, str] = {}
        for logical, patterns in globs.items():
            matches: list[Path] = []
            for pattern in patterns:
                matches.extend(self.reference.glob(pattern))
            matches = _select_generated(
                logical, sorted({path for path in matches if path.exists()})
            )
            if not matches:
                if logical in {"test_package", "overlay"}:
                    continue
                raise CameraPipelineError(
                    f"Missing generated artifact: {logical}", "OUTPUT_INCOMPLETE"
                )
            copied: list[Path] = []
            for source in matches:
                target = partial / logical / source.name
                target.parent.mkdir(parents=True, exist_ok=True)
                if source.is_dir():
                    shutil.copytree(source, target)
                else:
                    shutil.copy2(source, target)
                copied.append(target)
            artifacts[logical] = (
                logical
                if len(copied) > 1
                else copied[0].relative_to(partial).as_posix()
            )
            for path in copied:
                for found in files_under(path):
                    hashes[found.relative_to(partial).as_posix()] = sha256(found)
        write_json(
            partial / "output-manifest.json",
            {
                "schema_version": 1,
                "configuration_id": self.request["configuration_id"],
                "artifacts": artifacts,
                "sha256": hashes,
                "provenance": {
                    "image": self.request["image"],
                    "toolchain": self.request["toolchain"],
                    "run_id": self.request["run_id"],
                    "inputs_sha256": self.request.get("inputs_sha256") or "",
                },
            },
        )
        verify_output(partial)
        os.replace(partial, output)

    def run(self) -> None:
        stages: list[tuple[str, Callable[[], None]]] = [
            ("materialize", self.stage_materialize),
            ("rpu", self.stage_rpu),
            ("hardware", self.stage_hardware),
            ("software", self.stage_software),
            ("ufs", self.stage_ufs),
            ("vitis", self.stage_vitis),
            ("project_files", self.stage_project_files),
            ("collect", self.stage_collect),
        ]
        completed = list(self.state.get("completed_stages") or [])
        try:
            self.save(status="running", pid=os.getpid())
            for name, operation in stages:
                if name in completed:
                    continue
                started = now()
                with (self.logs / f"{name}.log").open("a", encoding="utf-8") as log:
                    log.write(f"\n{STAGE_MARK} {name} {started} ===\n")
                self.save(status="running", stage=name, stage_started_utc=started)
                operation()
                completed.append(name)
                self.save(completed_stages=completed)
            self.save(status="complete", stage="complete", completed_utc=now())
        except Exception as exc:
            code = exc.code if isinstance(exc, CameraPipelineError) else "UNEXPECTED"
            resumable = code not in {
                "OUTPUT_AMBIGUOUS",
                "RUNTIME_INVALID",
            }
            failure: dict[str, object] = {
                "status": "failed",
                "stage": self.state.get("stage"),
                "error": code,
                "message": str(exc),
                "traceback": traceback.format_exc(),
                "resumable": resumable,
            }
            if isinstance(exc, CameraPipelineError) and exc.details.get("user_action"):
                failure["user_action"] = exc.details["user_action"]
            self.save(**failure)
            raise


def copy_reference_tree(original: Path, partial: Path, relative: Path) -> None:
    """Copy the reference design folder, and the shared folder when the source has one.

    Newer sources keep repopull_default-edf.sh, create_yocto.sh and meta-vitis-ai in
    versal_2ve/reference_design/common/sw/yocto. The rev-b scripts read
    ../../common/sw/yocto, and rev-b/sw/yocto/create_yocto.sh is a symlink into it.
    The release source has no common folder because rev-b holds those files itself,
    so a missing common folder is not an error.

    The copy ends with no symlinks and with meta-vitis-ai inside rev-b/sw/yocto, so
    the recipe edits below and create_yocto.sh (which finds meta-vitis-ai next to
    itself) work the same on both layouts.
    """
    origin = original / relative
    destination = partial / relative
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copytree(origin, destination, symlinks=True, ignore=ignore_generated)
    shared = relative.parents[1] / "common"
    folders = [(origin, destination)]
    if (original / shared).is_dir():
        shutil.copytree(
            original / shared,
            partial / shared,
            symlinks=True,
            ignore=ignore_generated,
        )
        folders.append((original / shared, partial / shared))
    for _origin, copy in folders:
        retarget_links(copy, folders)
    replace_links_with_files(destination)
    if len(folders) > 1:
        merge_shared_yocto(destination, partial / shared)


def retarget_links(copy: Path, folders: list[tuple[Path, Path]]) -> None:
    """Point an absolute link that targets the original source at the same file in the copy.

    Without this the copy would keep a link into the user's own clone, and the build
    would write there.
    """
    for directory, dirnames, filenames in os.walk(copy, followlinks=False):
        for name in (*dirnames, *filenames):
            link = Path(directory) / name
            if not link.is_symlink() or not Path(os.readlink(link)).is_absolute():
                continue
            target = Path(os.path.realpath(link))
            for original, destination in folders:
                root = Path(os.path.realpath(original))
                if target == root or root in target.parents:
                    link.unlink()
                    link.symlink_to(destination / target.relative_to(root))
                    break


def replace_links_with_files(reference: Path) -> None:
    """Replace each symlink in the copy with the file or folder it points to."""
    for _round in range(5):
        links = [
            Path(directory) / name
            for directory, dirnames, filenames in os.walk(reference, followlinks=False)
            for name in (*dirnames, *filenames)
            if (Path(directory) / name).is_symlink()
        ]
        if not links:
            return
        for link in links:
            if not link_is_inside(link, reference):
                raise CameraPipelineError(
                    f"The copied source has a symlink that does not point inside it: {link.relative_to(reference)}",
                    "SOURCE_SYMLINKS_PRESENT",
                )
            target = Path(os.path.realpath(link))
            link.unlink()
            if target.is_dir():
                shutil.copytree(target, link, symlinks=True)
            else:
                shutil.copy2(target, link)
    raise CameraPipelineError(
        "The copied source still has symlinks after five rounds.", "SOURCE_SYMLINKS_PRESENT"
    )


def merge_shared_yocto(reference: Path, shared: Path) -> None:
    """Add the shared meta-vitis-ai files to rev-b/sw/yocto/meta-vitis-ai, keeping rev-b's own."""
    origin = shared / "sw/yocto/meta-vitis-ai"
    if not origin.is_dir():
        return
    destination = reference / "sw/yocto/meta-vitis-ai"
    for directory, _dirnames, filenames in os.walk(origin):
        folder = destination / Path(directory).relative_to(origin)
        folder.mkdir(parents=True, exist_ok=True)
        for name in filenames:
            if not (folder / name).exists():
                shutil.copy2(Path(directory) / name, folder / name)


def _select_generated(logical: str, matches: list[Path]) -> list[Path]:
    """Keep the build products when a glob also matches intermediate files."""
    if logical == "example_design" and len(matches) > 1:
        projects = [path for path in matches if path.name == "example_design.xpr"]
        if projects:
            return [min(projects, key=lambda path: len(path.parts))]
    if logical == "xsa" and len(matches) > 1:
        platforms = [path for path in matches if path.parent.name == "hw"]
        if platforms:
            return platforms
    return matches


def _optional_path(value: object) -> Path | None:
    text = str(value or "").strip()
    if not text:
        return None
    return Path(text).expanduser()


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--run-dir", required=True)
    parser.add_argument("--only", choices=["ufs"])
    args = parser.parse_args()
    runner = Runner(Path(args.run_dir))
    if args.only == "ufs":
        runner.run_ufs()
    else:
        runner.run()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
