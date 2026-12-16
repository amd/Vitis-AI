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

"""Repairs for build failures that ll_sensor_config can correct."""
from __future__ import annotations

import re
from pathlib import Path

# IP generation writes frmbuf_accel_config.h and preprocess_accel_config.h.
# The HLS sources include different names. A clean rebuild has neither link,
# and synth_1 stops in the frame-buffer and preprocess runs. The links must
# exist after generate_target and before launch_runs.
HLS_CONFIG_LINKS = (
    ("frmbuf_accel_config.h", "ai_layout_formatter_wr_config.h"),
    ("preprocess_accel_config.h", "preprocess_config.h"),
)
PLATFORM_HOOK = "vitis-ai-camera-build: hls config header links"


def apply_hls_config_symlinks(hardware: Path) -> list[str]:
    """Link generated HLS config headers to the names the sources include."""
    created: list[str] = []
    root = hardware / "example_design.gen"
    if not root.is_dir():
        return created
    for src in root.rglob("src"):
        if not src.is_dir():
            continue
        for target_name, link_name in HLS_CONFIG_LINKS:
            target = src / target_name
            link = src / link_name
            if not target.is_file() or target.is_symlink():
                continue
            if link.is_symlink() and link.readlink() == Path(target_name):
                continue
            if link.exists() or link.is_symlink():
                continue
            link.symlink_to(target_name)
            created.append(link.relative_to(hardware).as_posix())
    return created


def platform_tcl_hook() -> str:
    lines = [
        f"# {PLATFORM_HOOK}",
        "set camera_pipeline_ip_root $project_name.gen/sources_1/bd/bd/ip",
        "foreach camera_pipeline_src [glob -nocomplain -types d $camera_pipeline_ip_root/*/src] {",
    ]
    for target_name, link_name in HLS_CONFIG_LINKS:
        lines.append(f"  set camera_pipeline_target {target_name}")
        lines.append(f"  set camera_pipeline_link {link_name}")
        lines.append(
            "  if {[file exists $camera_pipeline_src/$camera_pipeline_target] && "
            "![file exists $camera_pipeline_src/$camera_pipeline_link]} {"
        )
        lines.append(
            "    file link -symbolic $camera_pipeline_src/$camera_pipeline_link $camera_pipeline_target"
        )
        lines.append(
            '    puts "vitis-ai-camera-build linked $camera_pipeline_link -> $camera_pipeline_target"'
        )
        lines.append("  }")
    lines.append("}")
    return "\n".join(lines) + "\n"


def install_platform_hook(platform_tcl: Path) -> bool:
    """Insert the header-link step after BD output generation."""
    if not platform_tcl.is_file():
        return False
    text = platform_tcl.read_text(encoding="utf-8")
    if PLATFORM_HOOK in text:
        return False
    needle = "generate_target all [get_files $project_name.srcs/sources_1/bd/bd/bd.bd]\n"
    if needle not in text:
        return False
    platform_tcl.write_text(
        text.replace(needle, needle + "\n" + platform_tcl_hook(), 1),
        encoding="utf-8",
    )
    return True


# Ubuntu's repo package reports launcher 2.36. The build compares that to 2.5
# as text, treats 2.36 as older, and downloads a replacement with curl.
REPO_VERSION_MARKER = "vitis-ai-camera-build: numeric repo version"
REPO_TEXT_COMPARE = (
    "elif [[ $(repo --version 2>&1 | grep -oP "
    "'repo launcher version \\K[0-9.]+') < 2.5 ]]; then"
)
# The Vitis AI release image enters as root. OE-core aborts Bitbake for uid 0,
# and this Podman setup cannot switch to another user.
BITBAKE_ROOT_MARKER = "Running Bitbake as root inside the release container."


def install_repo_version_fix(script: Path) -> bool:
    """Compare the repo launcher version numerically."""
    if not script.is_file():
        return False
    text = script.read_text(encoding="utf-8")
    if REPO_VERSION_MARKER in text or REPO_TEXT_COMPARE not in text:
        return False
    replacement = (
        "elif python3 - <<'PY'\n"
        f"# {REPO_VERSION_MARKER}\n"
        "import re, subprocess, sys\n"
        "text = subprocess.check_output("
        '["repo", "--version"], stderr=subprocess.STDOUT, universal_newlines=True)\n'
        'match = re.search(r"repo launcher version ([0-9.]+)", text)\n'
        "version = tuple(int(part) for part in "
        '(match.group(1) if match else "0").split("."))\n'
        "sys.exit(0 if version < (2, 5) else 1)\n"
        "PY\n"
        "then"
    )
    script.write_text(text.replace(REPO_TEXT_COMPARE, replacement, 1), encoding="utf-8")
    return True


def install_bitbake_root_fix(script: Path) -> bool:
    """Let Bitbake continue when the release image is entered as root."""
    if not script.is_file():
        return False
    text = script.read_text(encoding="utf-8")
    if BITBAKE_ROOT_MARKER in text:
        return False
    # main's create_pfm_sw.sh reads the shared copy; the release source reads its own.
    needle = next(
        (
            line
            for line in (
                "source $CUR_DIR/../../common/sw/yocto/repopull_default-edf.sh\n",
                "source $CUR_DIR/repopull_default-edf.sh\n",
            )
            if line in text
        ),
        None,
    )
    if needle is None:
        return False
    hook = (
        'SANITY_CLASS="$CUR_DIR/sw/yocto/sources/poky/meta/classes-global/sanity.bbclass"\n'
        'if [ -f "$SANITY_CLASS" ]; then\n'
        "  sed -i 's/raise_sanity_error(\"Do not use Bitbake as root.\", d)/"
        f"bb.warn(\"{BITBAKE_ROOT_MARKER}\")/' "
        '"$SANITY_CLASS"\n'
        "fi\n"
    )
    # Insert after the "$?" check that follows the repopull line, so that check still
    # tests repopull and not the hook.
    start = text.index(needle)
    end = start + len(needle)
    check = re.compile(r"if \[ \$\? -ne 0 \]; then\n(?:[^\n]*\n)*?fi\n").match(text, end)
    if check:
        end = check.end()
    script.write_text(text[:end] + hook + text[end:], encoding="utf-8")
    return True


def unpack_ownership_failure(log_text: str) -> bool:
    """True when tar could not set ownership or mode inside the container."""
    return (
        "Cannot change mode" in log_text or "Cannot change ownership" in log_text
    ) and ("Operation not permitted" in log_text or "Invalid argument" in log_text)


CAMERA_INPUTS_RDEPENDS = 'RDEPENDS:${PN} += "bash"'
CAMERA_INPUTS_RECIPE = Path(
    "sw/yocto/meta-vek385/recipes-camera/camera-inputs/camera-inputs.bb"
)


def _ensure_bash_rdepends(recipe: Path) -> bool:
    """Declare bash when a packaged camera script uses /bin/bash."""
    if not recipe.is_file():
        return False
    text = recipe.read_text(encoding="utf-8")
    if CAMERA_INPUTS_RDEPENDS in text:
        return False
    needle = 'DEPENDS += "base-passwd"\n'
    if needle in text:
        recipe.write_text(
            text.replace(needle, needle + CAMERA_INPUTS_RDEPENDS + "\n", 1),
            encoding="utf-8",
        )
        return True
    recipe.write_text(text.rstrip() + "\n" + CAMERA_INPUTS_RDEPENDS + "\n", encoding="utf-8")
    return True


def install_camera_inputs_rdeps(reference: Path) -> bool:
    """Add the bash runtime dependency to the template and the synced layer."""
    changed = _ensure_bash_rdepends(reference / CAMERA_INPUTS_RECIPE)
    synced = (
        reference
        / "sw/yocto/sources/meta-vek385/recipes-camera/camera-inputs/camera-inputs.bb"
    )
    return _ensure_bash_rdepends(synced) or changed


def software_fixes_needed(log_text: str, exit_code: int | None = None) -> set[str]:
    """Return repair names for failures present in one software-stage attempt."""
    needed: set[str] = set()
    if "Repo version is less than 2.5" in log_text or (
        "Installing repo" in log_text and "curl: command not found" in log_text
    ):
        needed.add("repo_version")
    if (
        'repo: error: "git" is not available' in log_text
        or "Please make sure git is installed" in log_text
        or "chrpath: command not found" in log_text
        or "diffstat: command not found" in log_text
        or "en_US.UTF-8 locale" in log_text
        or ("setgroups" in log_text and "apt" in log_text.lower())
    ):
        needed.add("host_tools")
    if "Do not use Bitbake as root" in log_text:
        needed.add("bitbake_root")
    if exit_code == 141 and "repo has been initialized" in log_text:
        needed.add("repo_sigpipe")
    if (
        "file-rdeps" in log_text
        and "/bin/bash" in log_text
        and "RDEPENDS:camera-inputs" in log_text
    ):
        needed.add("camera_inputs_rdeps")
    return needed


def hls_header_failure(*logs: Path) -> bool:
    markers = tuple(link_name for _target, link_name in HLS_CONFIG_LINKS)
    for log in logs:
        if not log.is_file():
            continue
        text = log.read_text(encoding="utf-8", errors="replace")
        if any(marker in text and "not found" in text for marker in markers):
            return True
        if "Launch HLS failed" in text and (
            "frmbuf_accel" in text or "preprocess_accel" in text
        ):
            return True
    return False
