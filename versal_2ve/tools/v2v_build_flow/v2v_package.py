#!/usr/bin/env python3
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

"""python3 v2v_package.py [-h] [-y] <XSA path>"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
import threading
import time
from collections import deque
from pathlib import Path

# File in hw_vma that holds the XSA directory this run used. Same name in both scripts.
XSA_DIR_RECORD = "v2v_xsa_dir.txt"

_ANSI = {"bold": "1", "dim": "2", "red": "31", "green": "32", "yellow": "33", "cyan": "36"}


def style(text: str, *names: str, stream=None) -> str:
    """Wrap text in ANSI styles when the stream is a terminal.

    Colour is off for pipes and files, when NO_COLOR is set, and for TERM=dumb.
    """
    stream = sys.stdout if stream is None else stream
    if (
        not names
        or not stream.isatty()
        or os.environ.get("NO_COLOR")
        or os.environ.get("TERM") == "dumb"
    ):
        return text
    return f"\033[{';'.join(_ANSI[name] for name in names)}m{text}\033[0m"


def print_error(message: str) -> None:
    print(style("ERROR:", "bold", "red", stream=sys.stderr), message, file=sys.stderr)


def format_duration(seconds: float) -> str:
    total = int(round(seconds))
    hours, rest = divmod(total, 3600)
    minutes, secs = divmod(rest, 60)
    if hours:
        return f"{hours}h {minutes:02d}m"
    if minutes:
        return f"{minutes}m {secs:02d}s"
    return f"{secs}s"


# Written to vitis_prj/vma.mk when the script runs.
VMA_MK_TEXT = '#******************************************************************************\n# Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved.\n# SPDX-License-Identifier: Apache-2.0\n#******************************************************************************\n#\n# VMA targets for vek385. Read after vitis_prj/Makefile:\n#\n#   make -C vitis_prj -f Makefile -f vma.mk vma\n#\n# The tool copies this file to vitis_prj/vma.mk. The upstream Makefile is not\n# modified. This file adds targets. It does not replace an existing recipe,\n# and it does not change `all` or `clean`.\n\n# link/_vma is this link\'s work directory. The upstream link already uses\n# vitis_prj/_x, and a second v++ -l there replaces intermediates such as\n# _x/link/int/vpl_gen_fixed_pld.pdi.\nVMA_TEMP_DIR := $(LINK_DIR)/_vma\nVMA_EXPORT_OPTS := --export_archive --temp_dir $(VMA_TEMP_DIR) \\\n\t--advanced.param compiler.exportArchiveHierName=vmaHier\n\nVMA_OUTPUT   := $(LINK_DIR)/example_design_link.vma\nVMA_LINK_CFG := $(SYSCFG)\nVMA_CFG_BASE := $(ABS_PATH)\n\n.PHONY: vma vma_info\n\nvma_info:\n\t@echo "VMA=$(VMA_OUTPUT)"\n\t@echo "VMA_LINK_CFG=$(VMA_LINK_CFG)"\n\t@echo "VMA_CFG_BASE=$(VMA_CFG_BASE)"\n\n# Export the link inputs. The GMIO config rule in the upstream Makefile runs\n# because this target depends on $(SYSCFG).\nvma: $(VMA_OUTPUT)\n$(VMA_OUTPUT): $(LINK_INPUTS) $(SYSCFG)\n\t@mkdir -p $(LINK_DIR)\n\t$(VPP) $(XCXX_COMMON_OPTS) --platform $(PFM) --config $(SYSCFG) \\\n\t       -l $(LINK_INPUTS) $(VMA_EXPORT_OPTS) -o $@\n'
# Written to vitis_prj/create_overlay_prj.tcl. Tcl args: checkout, hw directory, vitis_prj.
OVERLAY_TCL_TEXT = '#******************************************************************************\n# Copyright (C) 2026, Advanced Micro Devices, Inc. All rights reserved.\n# SPDX-License-Identifier: Apache-2.0\n#\n# Creates <checkout>/hw_vma/hw_vma.xpr from the current base build.\n# synth_1 and impl_1 are not launched. generate_target does run the NoC\n# compiler while writing IP output products. impl_1 runs it again later,\n# when implementation reads the base NoC solution.\n#\n#   vivado -mode batch -nojournal -log hw_vma.vivado.log \\\n#       -source create_overlay_prj.tcl \\\n#       -tclargs /path/to/checkout /path/to/hw /path/to/vitis_prj\n#\n# An existing hw_vma/ is replaced. It is valid only for this hw/ build.\n#******************************************************************************\n\nif {$argc != 3} {\n\terror "usage: vivado -mode batch -source create_overlay_prj.tcl -tclargs /path/to/checkout /path/to/hw /path/to/vitis_prj"\n}\nset checkout_dir [file normalize [lindex $argv 0]]\nset hw_dir [file normalize [lindex $argv 1]]\nset vitis_prj [file normalize [lindex $argv 2]]\nset prj_name  hw_vma\nset prj_dir   $checkout_dir/$prj_name\nset base_xpr  $hw_dir/example_design.xpr\nset fixed_xsa $hw_dir/example_design_pfm_fixed.xsa\nset ext_xsa   $hw_dir/example_design_pfm_extensible.xsa\nset ncr_name  example_design_pfm_fixed.ncr\nset ncr_file  $prj_dir/link_file/$ncr_name\n\n# save_project_as has no switch for the Save As checkbox "Import all files to\n# the new project". Copy every project file that still resolves outside the\n# new project. A block design is left where save_project_as put it: import_files\n# would drop it into imports/ and break the design.\nproc import_outside_files {prj_dir} {\n\tset root [file normalize $prj_dir]\n\tforeach fs [get_filesets] {\n\t\tset outside {}\n\t\tforeach f [get_files -quiet -of_objects [get_filesets $fs]] {\n\t\t\tset path [file normalize $f]\n\t\t\tif {[string match ${root}/* $path]} {\n\t\t\t\tcontinue\n\t\t\t}\n\t\t\tif {[string equal -nocase [file extension $path] .bd]} {\n\t\t\t\terror "block design $path is outside $prj_dir; save_project_as did not copy it"\n\t\t\t}\n\t\t\tlappend outside $path\n\t\t}\n\t\tif {[llength $outside]} {\n\t\t\tputs "INFO: \\[OVERLAY\\] importing into ${fs}: $outside"\n\t\t\timport_files -fileset $fs -force $outside\n\t\t}\n\t}\n}\n\n# Returns the absolute path of file f named in link config cfg, whose relative\n# paths resolve from base.\nproc cfg_file {cfg base f} {\n\tset p [file normalize [file join $base $f]]\n\tif {![file exists $p]} {\n\t\terror "$cfg: $f not found (relative to $base)"\n\t}\n\treturn $p\n}\n\n# Returns {hooks props} from the v++ link config cfg: the block design scripts\n# v++ runs after the system link (userPostSysLinkOverlayTcl), and the Vivado\n# run properties as a flat list of run, property, value. The VMA carries the\n# connectivity and clocks but not these. Any other [advanced] or [vivado]\n# setting is an error, so none is dropped silently.\nproc read_link_cfg {cfg base} {\n\tset hooks {}\n\tset props {}\n\tset section ""\n\tset fh [open $cfg]\n\tset lines [split [read $fh] \\n]\n\tclose $fh\n\tforeach line $lines {\n\t\tset line [string trim $line]\n\t\tif {$line eq "" || [string index $line 0] eq "#"} {\n\t\t\tcontinue\n\t\t}\n\t\tif {[regexp {^\\[(.+)\\]$} $line -> section]} {\n\t\t\tset section [string tolower $section]\n\t\t\tcontinue\n\t\t}\n\t\tif {$section eq "advanced"} {\n\t\t\tif {![regexp {^param=compiler\\.userPostSysLinkOverlayTcl=(.+)$} $line -> f]} {\n\t\t\t\terror "$cfg: \\[advanced\\] $line is not supported by the overlay project"\n\t\t\t}\n\t\t\tlappend hooks [cfg_file $cfg $base $f]\n\t\t} elseif {$section eq "vivado"} {\n\t\t\tif {![regexp {^prop=run\\.([^.]+)\\.(.+)=(.*)$} $line -> run prop value]} {\n\t\t\t\terror "$cfg: \\[vivado\\] $line is not supported by the overlay project"\n\t\t\t}\n\t\t\tif {[regexp {\\.TCL\\.(PRE|POST)$} $prop]} {\n\t\t\t\tset value [cfg_file $cfg $base $value]\n\t\t\t}\n\t\t\tlappend props $run $prop $value\n\t\t}\n\t}\n\treturn [list $hooks $props]\n}\n\n# 1. Locate the VMA and its link config, read the hooks and run properties,\n#    and reject a VMA that is missing or older than the extensible XSA.\nset vma_mk [file join $vitis_prj vma.mk]\nforeach line [split [exec make -s --no-print-directory -C $vitis_prj -f Makefile -f $vma_mk vma_info] \\n] {\n\tif {[regexp {^(VMA|VMA_LINK_CFG|VMA_CFG_BASE)=(.+)$} $line -> k v]} {\n\t\tset vma_info($k) $v\n\t}\n}\nforeach k {VMA VMA_LINK_CFG VMA_CFG_BASE} {\n\tif {![info exists vma_info($k)]} {\n\t\terror "make -f Makefile -f vma.mk vma_info did not print $k"\n\t}\n}\nset vma $vma_info(VMA)\nlassign [read_link_cfg $vma_info(VMA_LINK_CFG) $vma_info(VMA_CFG_BASE)] link_hooks link_props\n\nforeach f [list $base_xpr $fixed_xsa $ext_xsa] {\n\tif {![file exists $f]} {\n\t\terror "$f not found; build the base design first (make -C hw all)"\n\t}\n}\nif {![file exists $vma]} {\n\terror "VMA not found: $vma (export it with: make -C $vitis_prj -f Makefile -f $vma_mk vma)"\n}\n# The VMA is linked against the extensible XSA, so an older one belongs to an\n# earlier hw build.\nif {[file mtime $vma] < [file mtime $ext_xsa]} {\n\terror "$vma is older than $ext_xsa; rebuild it with: make -C $vitis_prj -f Makefile -f $vma_mk vma"\n}\n\n# 2. Replace hw_vma/, including hw_vma_vma/ from a previous import.\n#    Take the fixed-XSA .ncr, then copy the base project without run results.\nfile delete -force $prj_dir ${prj_dir}_vma\nfile mkdir [file dirname $ncr_file]\nexec unzip -q -o -j -d [file dirname $ncr_file] $fixed_xsa $ncr_name\nif {![file exists $ncr_file]} {\n\terror "$ncr_name not found in $fixed_xsa"\n}\n\nopen_project $base_xpr\n# impl_1 loads the base solution only when this still matches the base project.\nset noc_phases [get_property NOC_PHASES [current_project]]\nsave_project_as -exclude_run_results $prj_name $prj_dir\nimport_outside_files $prj_dir\nif {[get_property NOC_PHASES [current_project]] ne $noc_phases} {\n\terror "NOC_PHASES of $prj_name differs from the base project ($noc_phases)"\n}\n\n# 3. Import the VMA and replace the copied base bd with that design, named bd.\n#    Record out-of-context runs before the import, so only base runs are\n#    removed, synthesis parents before their implementation children. Remove\n#    the base bd after the import and before the copy: Vivado refuses a second\n#    design named bd. save_bd_design_as writes bd.bd but does not add it.\nset base_bd [get_files -quiet bd.bd]\nif {[llength $base_bd] != 1} {\n\terror "expected one bd.bd in $prj_name, found: $base_bd"\n}\nset base_bd_dir [file dirname $base_bd]\nset base_runs {}\nforeach r [get_runs -quiet -filter {NAME != synth_1 && NAME != impl_1 && IS_SYNTHESIS}] {\n\tlappend base_runs [get_property NAME $r]\n}\nforeach r [get_runs -quiet -filter {NAME != synth_1 && NAME != impl_1 && !IS_SYNTHESIS}] {\n\tlappend base_runs [get_property NAME $r]\n}\n\nvitis::import_archive $vma\nset imported $prj_dir/$prj_name.srcs/sources_1/bd/bd_vma/bd_vma.bd\nif {![file exists $imported]} {\n\terror "vitis::import_archive did not create $imported"\n}\nopen_bd_design $imported\n\nset base_wrapper [get_files -quiet bd_wrapper.v]\nif {[llength $base_wrapper]} {\n\tremove_files $base_wrapper\n}\nremove_files [get_files $base_bd]\nforeach r $base_runs {\n\tif {[llength [get_runs -quiet $r]]} {\n\t\tdelete_runs [get_runs $r]\n\t}\n\tif {[llength [get_runs -quiet $r]]} {\n\t\terror "run $r of the base block design is still in $prj_name"\n\t}\n}\nfile delete -force $base_bd_dir $prj_dir/$prj_name.gen/sources_1/bd/bd \\\n\t$prj_dir/$prj_name.ip_user_files/bd/bd\n\nsave_bd_design_as bd\nclose_bd_design [current_bd_design]\nremove_files [get_files $imported]\nfile delete -force [file dirname $imported]\n# save_bd_design_as writes the copy to disk but does not add it to sources_1.\nset bd_file $prj_dir/$prj_name.srcs/sources_1/bd/bd/bd.bd\nif {![file exists $bd_file]} {\n\terror "save_bd_design_as did not create $bd_file"\n}\nread_bd $bd_file\nset bd_file [get_files -quiet $bd_file]\nif {[llength $bd_file] != 1} {\n\terror "read_bd did not add the copied block design to $prj_name"\n}\nopen_bd_design $bd_file\n\n# 4. Source the link hooks, create the bd_wrapper top, and generate IP output\n#    products. The NoC compiler runs while those products are written.\n#    impl_1 applies the base solution later, from NOC_SOLUTION_FILE.\nforeach f $link_hooks {\n\tputs "INFO: \\[OVERLAY\\] applying $f to bd"\n\tsource $f\n}\nif {[llength $link_hooks]} {\n\tvalidate_bd_design\n\tsave_bd_design\n}\nadd_files -norecurse [make_wrapper -files [get_files $bd_file] -top -force]\nset_property top bd_wrapper [current_fileset]\ngenerate_target all [get_files $bd_file]\nupdate_compile_order -fileset sources_1\n\n# 5. Point impl_1 at the fixed .ncr and apply the link run properties.\n#    Reading the solution happens when impl_1 is launched, not here.\n#    Then move each run directory under hw_vma.runs/.\nset_property NOC_SOLUTION_FILE $ncr_file [get_runs impl_1]\nforeach {run prop value} $link_props {\n\tif {![llength [get_runs -quiet $run]]} {\n\t\terror "$vma_info(VMA_LINK_CFG) sets $prop on run $run, which $prj_name does not have"\n\t}\n\tputs "INFO: \\[OVERLAY\\] $run: $prop = $value"\n\tset_property $prop $value [get_runs $run]\n}\nclose_project\n\n# save_project_as launches runs from the project folder (an absolute path).\n# The base project launches them from <project>.runs/.\nset xpr $prj_dir/$prj_name.xpr\nset fh [open $xpr]\nset x [read $fh]\nclose $fh\nif {[regsub {<DefaultLaunch Dir="[^"]*"/>} $x {<DefaultLaunch Dir="$PRUNDIR"/>} x] != 1} {\n\terror "no DefaultLaunch entry in $xpr"\n}\nregsub -all {Dir="\\$PPRDIR/([A-Za-z0-9_]+_[0-9]+)"} $x {Dir="$PRUNDIR/\\1"} x\nset fh [open $xpr w]\nputs -nonewline $fh $x\nclose $fh\n\nopen_project $xpr\nforeach r [get_runs] {\n\tset d [file normalize [get_property DIRECTORY $r]]\n\tif {![string match $prj_dir/$prj_name.runs/* $d]} {\n\t\terror "run $r is in $d, expected under $prj_dir/$prj_name.runs/"\n\t}\n}\nclose_project\n\nputs "INFO: \\[OVERLAY\\] project ready: $prj_dir/$prj_name.xpr"\n'

HW_NOTE = (
    "Check that <XSA path> is the hw build directory. It must contain "
    "example_design.xpr, the XSAs, and example_design.runs/impl_1. "
    "If it is the hw directory, make -C hw all kept an existing XSA: "
    "run 'make -C hw clean' and then 'make -C hw all'."
)


class FlowError(Exception):
    """A stage failed. The message is already printed when this is empty."""


class Layout:
    """Checkout paths. Each one set in the environment wins; the others sit under
    the checkout. Boot images stay under artifacts/."""

    def __init__(self, checkout: Path, xsa_dir: Path, vitis_prj: Path, sw_dir: Path) -> None:
        self.checkout = checkout
        self.xsa_dir = xsa_dir
        self.vitis_prj = vitis_prj
        self.sw_dir = sw_dir

    @property
    def fixed(self) -> Path:
        return self.xsa_dir / "example_design_pfm_fixed.xsa"

    @property
    def ext(self) -> Path:
        return self.xsa_dir / "example_design_pfm_extensible.xsa"

    @property
    def dcp(self) -> Path:
        return self.xsa_dir / "example_design.runs/impl_1/bd_wrapper_routed.dcp"

def rel(checkout: Path, path: Path) -> str:
    try:
        return path.relative_to(checkout).as_posix()
    except ValueError:
        return str(path)


def env_path(name: str) -> Path | None:
    raw = os.environ.get(name, "").strip()
    if not raw:
        return None
    return Path(raw).expanduser().resolve()


def build_layout(checkout: Path, xsa_dir: Path) -> Layout:
    """VITIS_PRJ_PATH and SW_DIR_PATH, when set, win. Otherwise each sits under the checkout."""

    def pick(name: str, default: Path) -> Path:
        value = env_path(name)
        return value if value is not None else default

    return Layout(
        checkout,
        xsa_dir,
        pick("VITIS_PRJ_PATH", checkout / "vitis_prj"),
        pick("SW_DIR_PATH", checkout / "sw"),
    )


def write_project_files(layout: Layout) -> Path:
    """Write the makefile and Tcl into vitis_prj, where the tools read them."""
    if VMA_MK_TEXT == "__VMA_MK_TEXT__" or OVERLAY_TCL_TEXT == "__OVERLAY_TCL_TEXT__":
        raise FlowError("embedded vma.mk or Tcl is missing")
    if not (layout.vitis_prj / "Makefile").is_file():
        raise FlowError(f"vitis project not found: {rel(layout.checkout, layout.vitis_prj)}")
    (layout.vitis_prj / "vma.mk").write_text(VMA_MK_TEXT, encoding="utf-8")
    tcl = layout.vitis_prj / "create_overlay_prj.tcl"
    tcl.write_text(OVERLAY_TCL_TEXT, encoding="utf-8")
    return tcl


def make_argv(layout: Layout, target: str) -> list[str]:
    # PFM defaults to ../hw/<xsa> in the checkout Makefile. Pass this run's
    # extensible XSA so a VITIS_PRJ_PATH outside that layout still links it.
    argv = [
        "make",
        "-C",
        str(layout.vitis_prj),
        "-f",
        "Makefile",
        "-f",
        str(layout.vitis_prj / "vma.mk"),
        f"PFM={layout.ext}",
        target,
    ]
    if target == "vma_info":
        argv[1:1] = ["-s", "--no-print-directory"]
    return argv


def vma_info(layout: Layout) -> dict[str, str]:
    write_project_files(layout)
    result = subprocess.run(
        make_argv(layout, "vma_info"),
        check=False,
        capture_output=True,
        text=True,
    )
    if result.returncode != 0:
        sys.stderr.write(result.stderr)
        raise FlowError("make vma_info failed")
    info = {}
    for line in result.stdout.splitlines():
        key, sep, value = line.partition("=")
        if sep and key in {"VMA", "VMA_LINK_CFG", "VMA_CFG_BASE"}:
            info[key] = value
    missing = [key for key in ("VMA", "VMA_LINK_CFG", "VMA_CFG_BASE") if not info.get(key)]
    if missing:
        raise FlowError("make vma_info did not print " + ", ".join(missing))
    if not Path(info["VMA_CFG_BASE"]).is_dir():
        raise FlowError(f"link config directory not found: {info['VMA_CFG_BASE']}")
    return info


def is_failure_line(line: str) -> bool:
    if line.startswith("make:"):
        return True
    marks = ("ERROR:", "build failed", "command not found", "No such file", "not set", "failed to ")
    return any(mark in line for mark in marks)


def overlay_log_paths(checkout: Path) -> tuple[Path, Path]:
    # The overlay Tcl deletes hw_vma/ while Vivado still has the log open,
    # so the live file stays beside that directory.
    return checkout / "hw_vma.vivado.log", checkout / "hw_vma" / "vivado.log"


def settle_overlay_log(checkout: Path) -> Path | None:
    live, final = overlay_log_paths(checkout)
    project = checkout / "hw_vma"
    if live.is_file() and live.stat().st_size > 0 and project.is_dir():
        live.replace(final)
        return final
    if live.is_file() and live.stat().st_size > 0:
        return live
    return None


def log_candidates(kind: str, layout: Layout) -> list[Path]:
    if kind == "overlay":
        live, final = overlay_log_paths(layout.checkout)
        return [live, final]
    if kind == "vma":
        return [
            path
            for pattern in (
                "*.log",
                "link/*.log",
                "link/_x/logs/*.log",
                "link/_x/logs/*/*.log",
            )
            for path in layout.vitis_prj.glob(pattern)
        ]
    return []


def error_lines_from(path: Path, start: int) -> list[str]:
    size = path.stat().st_size
    if size < start:
        start = 0
    lines = []
    with path.open("rb") as stream:
        stream.seek(start)
        for raw in stream:
            line = raw.decode("utf-8", errors="replace").rstrip()
            if is_failure_line(line):
                lines.append(line)
    return lines


def keep_errors(lines: list[str]) -> list[str]:
    seen: set[str] = set()
    kept = []
    for line in lines:
        if not line or line in seen or not is_failure_line(line):
            continue
        seen.add(line)
        kept.append(line)
    if len(kept) > 40:
        return kept[-40:]
    return kept


def report_failure(title: str, errors: list[str], log: Path | None, checkout: Path) -> None:
    print()
    print(style(title, "bold", "red"))
    if errors:
        print()
        for line in errors:
            print(line)
    print()
    if log is not None:
        print(f"Refer to {rel(checkout, log)} for more details.")
    elif not errors:
        print("No log was written.")


# Later entries win. Vivado echoes sourced Tcl with a leading "#"; those lines
# are removed before matching, so a comment is not progress.
_STAGE_MARKERS: dict[str, tuple[tuple[re.Pattern[str], int, str], ...]] = {
    "VMA export": (
        (re.compile(r"Step system_link: Started"), 15, "linking the system"),
        (re.compile(r"Step vpl: Started"), 30, "integrating the design"),
        (re.compile(r"Step create_bd: Started"), 45, "creating the block design"),
        (re.compile(r"Step export_archive: Started"), 75, "exporting the VMA"),
        (re.compile(r"Step vpl: Completed"), 90, "integration finished"),
        (re.compile(r"Step rtdgen: Completed"), 97, "finishing the VMA"),
    ),
    "Vivado project": (
        (re.compile(r"create_project|Scanning sources"), 10, "creating the project"),
        (re.compile(r"validate_bd_design"), 30, "validating the block design"),
        (re.compile(r"generate_target|Generating [Oo]utput [Pp]roducts"), 60, "writing IP output products"),
        (re.compile(r"save_bd_design"), 85, "saving the block design"),
    ),
}

BAR_WIDTH = 20


class StagePlan:
    """Stages of one script run, each with a bar weight in minutes.

    A stage percent comes from the log when the log has a count or a known
    step; otherwise it is elapsed time over the weight, capped at 95 so a slow
    run does not show 100 before it finishes. Skipped work is left out.
    """

    def __init__(self, weights: dict[str, int]) -> None:
        self.weights = dict(weights)
        self.completed: list[str] = []

    def add(self, name: str, minutes: int) -> None:
        self.weights[name] = minutes

    def finish(self, name: str) -> None:
        if name not in self.completed:
            self.completed.append(name)

    def overall(self, current: str, stage_percent: int) -> int:
        total = sum(self.weights.values()) or 1
        done = sum(
            minutes for name, minutes in self.weights.items() if name in self.completed
        )
        if current in self.weights and current not in self.completed:
            done += self.weights[current] * stage_percent / 100
        return max(0, min(99, int(100 * done / total)))


STAGE_LINE_WIDTH = 32


def stage_label(plan: StagePlan | None, stage: str) -> str:
    """Return "[n/total] stage" for a planned stage, otherwise the stage name."""
    if plan is None or stage not in plan.weights:
        return stage
    names = list(plan.weights)
    return f"[{names.index(stage) + 1}/{len(names)}] {stage}"


def progress_bar(percent: int, width: int = BAR_WIDTH) -> str:
    percent = max(0, min(100, int(percent)))
    filled = round(width * percent / 100)
    return "[" + "#" * filled + "-" * (width - filled) + "]"


def _visible_log(text: str) -> str:
    return "\n".join(line for line in text.splitlines() if not line.lstrip().startswith("#"))


def _read_since(path: Path, start: int, limit: int = 1_000_000) -> str:
    """Bytes written after start. A shrunk file was truncated, so read it from the start."""
    try:
        size = path.stat().st_size
    except OSError:
        return ""
    if size < start:
        start = 0
    if size <= start:
        return ""
    try:
        with path.open("rb") as handle:
            handle.seek(max(start, size - limit))
            return handle.read().decode("utf-8", errors="replace")
    except OSError:
        return ""


def stage_progress(
    stage: str, text: str, elapsed_min: float, allowance_min: int
) -> tuple[int, str]:
    """Percent and detail for one stage. The percent stays below 100 until the stage exits."""
    visible = _visible_log(text)
    found: tuple[int, str] | None = None
    for pattern, percent, detail in _STAGE_MARKERS.get(stage, ()):
        if pattern.search(visible):
            found = (percent, detail)
    if found is not None:
        return min(found[0], 99), found[1]
    if elapsed_min <= 0:
        return 0, ""
    return min(95, round(100 * elapsed_min / allowance_min)), ""


def show_status(percent: int, stage: str, detail: str, width: list[int]) -> None:
    label = f"{stage}, {detail}" if detail else stage
    line = f"{progress_bar(percent)} {percent:3d}%   {label}"
    pad = max(width[0] - len(line), 0)
    width[0] = max(width[0], len(line))
    sys.stdout.write("\r" + line + " " * pad)
    sys.stdout.flush()


def clear_status(width: list[int]) -> None:
    sys.stdout.write("\r" + " " * width[0] + "\r")
    sys.stdout.flush()


def watch(
    kind: str,
    argv: list[str],
    layout: Layout,
    stage: str,
    log_path: Path | None = None,
    extra_logs: tuple[Path, ...] = (),
    plan: StagePlan | None = None,
) -> tuple[int, list[str], Path | None]:
    """Run argv. Tool stdout stays in the log. In a terminal the stage shows one
    progress line, then a result line with the elapsed time. Without a terminal
    it prints a started line, so a long stage is not silent."""
    label = stage_label(plan, stage)
    if not sys.stdout.isatty():
        print(f"{label} started")
    candidates = list(log_candidates(kind, layout))
    for path in extra_logs:
        if path not in candidates:
            candidates.append(path)
    offsets = {path: path.stat().st_size if path.is_file() else 0 for path in candidates}
    make_log = log_path if log_path is not None else (
        layout.vitis_prj / "vma.make.log" if kind == "vma" else None
    )
    if make_log is not None and make_log not in candidates:
        candidates.append(make_log)
    process = subprocess.Popen(
        argv,
        cwd=layout.checkout,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        bufsize=1,
    )
    started = time.monotonic()
    stop = threading.Event()
    interactive = sys.stdout.isatty()
    # Without a plan there is no weight for this stage, so the elapsed-time
    # fallback reads as 10 minutes.
    allowance = plan.weights.get(stage, 10) if plan is not None else 10
    captured: deque[str] = deque(maxlen=8000)
    lock = threading.Lock()
    width = [1]

    def tick() -> None:
        while True:
            with lock:
                text = "\n".join(captured)
            for path in candidates:
                text += "\n" + _read_since(path, offsets.get(path, 0))
            percent, detail = stage_progress(
                stage, text, (time.monotonic() - started) / 60, allowance
            )
            shown = plan.overall(stage, percent) if plan is not None else percent
            show_status(shown, stage, detail, width)
            if stop.wait(1):
                return

    thread = threading.Thread(target=tick, daemon=True)
    matched: list[str] = []
    tail: deque[str] = deque(maxlen=5)
    log_file = None
    code = 1
    assert process.stdout is not None
    try:
        if make_log is not None:
            log_file = make_log.open("w", encoding="utf-8", buffering=1)
            offsets[make_log] = 0
        if interactive:
            thread.start()
        for line in process.stdout:
            if log_file is not None:
                log_file.write(line)
            line = line.rstrip("\n")
            if line.strip():
                tail.append(line)
                with lock:
                    captured.append(line)
            if is_failure_line(line):
                matched.append(line)
        code = process.wait()
    finally:
        stop.set()
        if thread.is_alive():
            thread.join()
        if interactive:
            clear_status(width)
        if log_file is not None:
            log_file.close()
        if process.poll() is None:
            process.kill()
            process.wait()
    # This run truncates vma.make.log, so read that file from the start.
    if make_log is not None:
        offsets[make_log] = 0
    grown = []
    for path in candidates:
        if not path.is_file() or path.stat().st_size == 0:
            continue
        start = offsets.get(path, 0)
        if path.stat().st_size != start:
            grown.append(path)
            matched.extend(error_lines_from(path, start))
    errors = keep_errors(matched)
    if not errors:
        errors = [line for line in tail if line.strip()]
    if kind == "overlay":
        log = settle_overlay_log(layout.checkout)
    elif grown:
        log = max(grown, key=lambda path: path.stat().st_mtime)
    else:
        log = make_log if make_log is not None and make_log.is_file() else None
    elapsed = style(f"({format_duration(time.monotonic() - started)})", "dim")
    dots = f"{label} ".ljust(STAGE_LINE_WIDTH, ".")
    if code == 0:
        if plan is not None:
            plan.finish(stage)
        print(f"{dots} {style('done', 'green')} {elapsed}")
    else:
        print(f"{dots} {style('failed', 'bold', 'red')} {elapsed}")
    return code, errors, log


def missing_environment() -> list[tuple[str, str]]:
    missing = []
    if not (shutil.which("vivado") and shutil.which("v++")):
        missing.append((
            "source /path/to/Vitis/settings64.sh",
            "vivado and v++ are not on PATH.",
        ))
    # XILINX_PATH is optional. A folder it lists must exist.
    bad = [
        part
        for part in os.environ.get("XILINX_PATH", "").split(":")
        if part and not Path(part).expanduser().is_dir()
    ]
    if bad:
        missing.append((
            "export XILINX_PATH=/path/to/patch1:/path/to/patch2",
            "Patch folder not found: " + " ".join(bad),
        ))
    return missing


def ensure_environment() -> None:
    missing = missing_environment()
    if not missing:
        return
    print("Set the required environment, then start v2v_package.py again.")
    print()
    for command, reason in missing:
        print(f"  {command}")
        print(f"    {reason}")
        print()
    raise FlowError("")


def require_platform(layout: Layout) -> None:
    missing = [path for path in (layout.fixed, layout.ext, layout.dcp) if not path.is_file()]
    if not missing:
        return
    note = ""
    if layout.fixed.is_file() and layout.ext.is_file() and not layout.dcp.is_file():
        note = " " + HW_NOTE
    names = " ".join(rel(layout.checkout, path) for path in missing)
    print_error(f"missing {names}.{note}")
    raise FlowError("")


def run_overlay(layout: Layout, plan: StagePlan | None = None) -> None:
    tcl = write_project_files(layout)
    code, errors, log = watch(
        "overlay",
        [
            "vivado",
            "-mode",
            "batch",
            "-nojournal",
            "-log",
            str(overlay_log_paths(layout.checkout)[0]),
            "-source",
            str(tcl),
            "-tclargs",
            str(layout.checkout),
            str(layout.xsa_dir),
            str(layout.vitis_prj),
        ],
        layout,
        "Vivado project",
        plan=plan,
    )
    if code != 0:
        report_failure("Vivado project with VMA import failed.", errors, log, layout.checkout)
        raise FlowError("")
    overlay = layout.checkout / "hw_vma"
    # v2v_build_artifacts.py reads the base XSA, checkpoint and Makefile from this directory.
    (overlay / XSA_DIR_RECORD).write_text(f"{layout.xsa_dir}\n", encoding="utf-8")
    artifacts = Path(__file__).resolve().parent / "v2v_build_artifacts.py"
    print()
    print(style("Vivado project ready", "bold", "green"))
    print(f"  {overlay}/hw_vma.xpr")
    print()
    print(style("Next steps", "bold"))
    print("  1. Open the project from the same environment, update the base or extensible")
    print("     design as required, then synthesize, implement and generate the device image.")
    print("  2. Generate the boot artifacts:")
    print("       " + style(f"python3 {artifacts} {overlay}", "cyan"))


def overlay_dirs(checkout: Path) -> list[Path]:
    # Only the folders this flow creates. Other hw_vma* folders belong to the user.
    return [checkout / name for name in ("hw_vma", "hw_vma_vma") if (checkout / name).exists()]


def remove_path(path: Path, root: Path) -> None:
    if path.is_symlink():
        path.unlink()
        return
    resolved = path.resolve()
    if root.resolve() not in resolved.parents and resolved != root.resolve():
        raise FlowError(f"{path} is outside {root}")
    if path.is_dir():
        shutil.rmtree(path)
        return
    path.unlink()


def remove_overlays(checkout: Path) -> None:
    live, _final = overlay_log_paths(checkout)
    if live.is_file():
        live.unlink()
    overlays = overlay_dirs(checkout)
    if not overlays:
        return
    for path in overlays:
        remove_path(path, checkout)


def confirm_regenerate(question: str, assume_yes: bool = False) -> bool:
    """Ask a yes or no question. -y answers yes. Without a terminal the answer is no."""
    if assume_yes:
        print(f"{question} [Y/N] Y (-y)")
        return True
    if not sys.stdin.isatty():
        print(f"{question} [Y/N] Not a terminal, answering N.")
        return False
    while True:
        answer = input(f"{question} [Y/N] ").strip().lower()
        if answer in {"y", "yes"}:
            return True
        if answer in {"n", "no"}:
            return False


def export_vma(layout: Layout, plan: StagePlan | None = None) -> None:
    argv = make_argv(layout, "vma")
    code, errors, log = watch("vma", argv, layout, "VMA export", plan=plan)
    if code != 0:
        report_failure("VMA creation failed.", errors, log, layout.checkout)
        raise FlowError("")
    info = vma_info(layout)
    vma = Path(info["VMA"])
    if not vma.is_file():
        raise FlowError(f"{rel(layout.checkout, vma)} was not created")
    link_cfg = Path(info["VMA_LINK_CFG"])
    if not link_cfg.is_file():
        raise FlowError(f"link config is missing: {link_cfg}")


def print_inputs(layout: Layout) -> None:
    """Show the XSA and the environment variables this run uses."""
    source = "from the environment" if env_path("VITIS_PRJ_PATH") is not None else "default"
    xilinx_path = os.environ.get("XILINX_PATH", "") or "(not set, no patches)"
    print(style("Environment", "bold"))
    print(f"  {style('XSA            ', 'dim')} {layout.ext}")
    print(f"  {style('VITIS_PRJ_PATH ', 'dim')} {layout.vitis_prj} {style(f'({source})', 'dim')}")
    print(f"  {style('XILINX_PATH    ', 'dim')} {xilinx_path}")
    print()


def run(layout: Layout, assume_yes: bool = False) -> None:
    # Check everything the build needs before asking to regenerate, so a missing
    # tool or input never costs the user the existing project.
    ensure_environment()
    require_platform(layout)
    print_inputs(layout)
    info = vma_info(layout)
    vma = Path(info["VMA"])
    link_cfg = Path(info["VMA_LINK_CFG"])
    if not link_cfg.is_file():
        raise FlowError(f"link config is missing: {link_cfg}")
    # Ask once, before deleting anything, so a No leaves everything in place.
    vma_exists = vma.is_file()
    project_exists = (layout.checkout / "hw_vma").exists()
    if vma_exists and project_exists:
        question = "VMA and Vivado project already exist, regenerate?"
    elif project_exists:
        question = "Vivado project already exists, regenerate?"
    elif vma_exists:
        question = "VMA already exists, regenerate?"
    else:
        question = None
    if project_exists and not assume_yes and not sys.stdin.isatty():
        # A scripted run would answer No and exit 0 without building anything.
        raise FlowError(f"{question} Not a terminal. Run with -y to regenerate.")
    confirmed = question is not None and confirm_regenerate(question, assume_yes)
    if project_exists:
        if not confirmed:
            print("Leaving the existing project in place.")
            return
        # Delete before the VMA export so a Yes does not leave the old project
        # in place for the rest of the run. A later failure does not restore it.
        remove_overlays(layout.checkout)
    regenerate_vma = confirmed and vma_exists
    if regenerate_vma:
        # make skips the export while the VMA is up to date, so remove it to force one.
        vma.unlink()
    export = not vma.is_file()
    # Bar weights are minutes measured on one machine: the v++ link took
    # 9m 44s with kernels already built (2026-11-05) and the Vivado batch
    # session 29m 47s (2026-11-09). The printed ranges add room for a slower
    # machine or a fresh checkout; their high ends are not measured. A VMA
    # export that also builds image_processing.xo adds 8m 19s, measured.
    if export:
        plan = StagePlan({"VMA export": 10, "Vivado project": 30})
        print(style("Estimated time: 40-60 minutes", "dim") + "\n")
    else:
        plan = StagePlan({"Vivado project": 30})
        print(style("Estimated time: 30-40 minutes", "dim") + "\n")
    if export:
        if regenerate_vma:
            print("Regenerating the VMA.")
        export_vma(layout, plan)
    else:
        print(f"Keeping {rel(layout.checkout, vma)}.")
    run_overlay(layout, plan)


def help_text() -> str:
    return """\

usage: python3 v2v_package.py [-h] [-y] <XSA path>
Create a VMA and the overlay Vivado project with the VMA imported.

options:
  <XSA path>
        Required. Directory that contains fixed and extensible xsa.
  -y
        Regenerate existing output without asking. Needed to regenerate outside a terminal.
  -h, --help
        Show this help and exit.

"""


def main(argv: list[str] | None = None) -> int:
    args = list(sys.argv[1:] if argv is None else argv)
    if "-h" in args or "--help" in args:
        print(help_text(), end="")
        return 0
    positional: list[str] = []
    assume_yes = False
    for arg in args:
        if arg == "-y":
            assume_yes = True
            continue
        if arg.startswith("-"):
            print(help_text(), end="", file=sys.stderr)
            return 1
        positional.append(arg)
    if len(positional) > 1:
        print(help_text(), end="", file=sys.stderr)
        return 1
    if not positional:
        print(help_text(), end="", file=sys.stderr)
        return 1
    xsa_dir = Path(positional[0]).expanduser().resolve()
    if not (xsa_dir / "example_design_pfm_extensible.xsa").is_file():
        print_error(f"{xsa_dir} is not an extensible XSA path")
        return 1
    try:
        run(build_layout(xsa_dir.parent, xsa_dir), assume_yes)
    except KeyboardInterrupt:
        print()
        return 130
    except FlowError as exc:
        if str(exc):
            print_error(str(exc))
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
