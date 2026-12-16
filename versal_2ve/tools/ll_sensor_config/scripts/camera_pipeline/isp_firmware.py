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

"""Build the custom RPU ELF from the ISP Firmware repository."""
from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
import subprocess
from importlib.resources import files
from pathlib import Path

from .catalog import load_catalog
from .errors import CameraPipelineError

ISP_REPO = "https://github.com/Xilinx/ISP_Firmware.git"
_RELEASE_TAG = re.compile(r"(\d+(?:\.\d+)*)_release$")
ELF_NAMES = tuple(f"isp-r52-{core}-firmware.elf" for core in (6, 7, 8, 9))
_FMC_SOURCE = Path("sensor_drivers/src/usr_sensor/source/fmc")
_FMC_INCLUDE = Path("sensor_drivers/src/usr_sensor/include/fmc")
_FMC_SWITCH = Path("sensor_drivers/src/usr_sensor/source/Multi_sensor_framework/ms_fw.c")
_FMC_OBJECT = re.compile(r"IsiFmc_t\s+(g_fmc_[A-Za-z0-9_]+)\s*=")
# Numbers already used by the firmware switch. A new object gets the next id.
_KNOWN_FMC_IDS = {
    "g_fmc_max9296": 0,
    "g_fmc_max96716": 1,
}
# visp_lilo sends only bit 0 of its fmc_id parameter to the RPU, so the init script
# can select 0 or 1 only. A custom card is selected with the MCM card id, and the
# custom firmware's SelectFMCID moves that id to the card's own firmware id.
_MCM_FMC_ID = 1
_DES_ARRAY = re.compile(r"\bdesInterface\s+([A-Za-z_][A-Za-z0-9_]*)\s*\[")
_CORE_MAP = re.compile(r"\bcore_des_mapping_t\s+([A-Za-z_][A-Za-z0-9_]*)\s*\[")
_MAP_SIZE = re.compile(
    r"\b(?:u8|uint8_t)\s+([A-Za-z_][A-Za-z0-9_]*CORE_DES_MAP_SIZE)\b"
)
_COMPILED_SENSORS = {
    "imx623.c",
    "imx728.c",
    "ox03f10.c",
    "ox05b1s.c",
    "ox08b40.c",
    "sensor_drv.c",
    "sensor_emu.c",
    "virtual_sensor.c",
}
_INVALID_FMC = (
    '\tTRACE(MS_FW_ERROR, "%s: Invalid FMC ID: %d\\r\\n", __func__, current_active_fmc);\n'
)
_BUILTIN_FMC = {"9296A", "96716A"}
_SENSOR_SOURCE = Path("sensor_drivers/src/usr_sensor/source/sensor_drv")
_SENSOR_INCLUDE = Path("sensor_drivers/src/usr_sensor/include/sensor_drv")
_SENSOR_TABLE = _SENSOR_SOURCE / "sensor_drv.c"
_SENSOR_NAME = re.compile(
    r'static\s+const\s+char\s+SensorName\s*(?:\[\s*\d*\s*\])?\s*=\s*"([A-Za-z][A-Za-z0-9_]*)"'
)
_SENSOR_CONFIG = re.compile(r"\bIsiCamDrvConfig_t\s+([A-Za-z_][A-Za-z0-9_]*)\s*=")
_SENSOR_MODE = re.compile(r"\bIsiSensorMode_t\s+([A-Za-z_][A-Za-z0-9_]*)\s*\[")
_SENSOR_ADDRESS = re.compile(r"\b(SENSOR_[A-Za-z0-9_]*ADDRESS)\b")
_SENSOR_ID_MACRO = re.compile(r"\.cameraDriverID\s*=\s*([A-Za-z_][A-Za-z0-9_]*)")
_SENSOR_CFG_ROW = re.compile(
    r'\{\s*"([^"]+)"\s*,\s*([A-Za-z_][A-Za-z0-9_]*)\s*,\s*'
    r"([A-Za-z_][A-Za-z0-9_]*)\s*,\s*([A-Za-z_][A-Za-z0-9_]*)\s*,\s*"
    r"\{([^}]*)\}\s*,\s*([A-Za-z_][A-Za-z0-9_]*)\s*\}",
    re.S,
)
_CA_BUNDLES = (
    Path("/etc/pki/tls/certs/ca-bundle.crt"),
    Path("/etc/ssl/certs/ca-certificates.crt"),
)


def ca_exports() -> str:
    """Shell exports that let repo and git verify HTTPS certificates."""
    for bundle in _CA_BUNDLES:
        if bundle.is_file():
            quoted = str(bundle)
            return (
                f"export SSL_CERT_FILE={quoted} GIT_SSL_CAINFO={quoted} "
                f"REQUESTS_CA_BUNDLE={quoted} CURL_CA_BUNDLE={quoted}; "
            )
    return ""


def strip_c_comments(text: str) -> str:
    """Drop // and /* */ comments so a commented-out driver is not a real one."""
    out: list[str] = []
    i = 0
    while i < len(text):
        if text.startswith("//", i):
            newline = text.find("\n", i)
            i = len(text) if newline < 0 else newline
        elif text.startswith("/*", i):
            end = text.find("*/", i + 2)
            i = len(text) if end < 0 else end + 2
        elif text[i] in "\"'":
            end = _literal_end(text, i)
            out.append(text[i:end])
            i = end
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def _literal_end(text: str, start: int) -> int:
    """The index after the string or character literal that starts at start."""
    quote = text[start]
    i = start + 1
    while i < len(text) and text[i] not in (quote, "\n"):
        i += 2 if text[i] == "\\" else 1
    return min(i + 1, len(text))


def isp_firmware_pin() -> tuple[str, str]:
    """The ISP Firmware tag and commit this release was built against."""
    pin = load_catalog()["release"]["environment"]["isp_firmware"]
    return str(pin["tag"]), str(pin["commit"])


def latest_release_tag(names: list[str]) -> str:
    """Return the highest numbered *_release tag."""
    found: list[tuple[tuple[int, ...], str]] = []
    for name in names:
        token = name.strip()
        if token.endswith("^{}"):
            continue
        token = token.rsplit("/", 1)[-1]
        match = _RELEASE_TAG.fullmatch(token)
        if match:
            found.append((tuple(int(part) for part in match.group(1).split(".")), token))
    if not found:
        raise CameraPipelineError(
            "ISP Firmware has no release tag.",
            "ISP_RELEASE_MISSING",
        )
    return max(found)[1]


def latest_release() -> str:
    """The latest ISP Firmware release tag on the remote repository."""
    completed = subprocess.run(
        ["git", "ls-remote", "--tags", ISP_REPO],
        text=True,
        capture_output=True,
        env=_git_env(),
    )
    if completed.returncode:
        detail = (completed.stderr or completed.stdout or "").strip()
        raise CameraPipelineError(
            f"Could not read ISP Firmware releases.\n{detail}",
            "ISP_CLONE_FAILED",
        )
    return latest_release_tag(completed.stdout.splitlines())


def needs_custom_elf(fmc_drivers: Path | None, camera_drivers: Path | None) -> bool:
    """A custom design supplies driver sources for the firmware to compile."""
    return _has_source(fmc_drivers) or _has_source(camera_drivers)


def source_stamp(fmc_drivers: Path | None, camera_drivers: Path | None) -> str:
    digest = hashlib.sha256()
    for root in (fmc_drivers, camera_drivers):
        if root is None or not root.is_dir():
            continue
        for path in sorted(root.rglob("*")):
            if path.is_file() and path.suffix in {".c", ".h"}:
                digest.update(path.relative_to(root).as_posix().encode())
                digest.update(path.read_bytes())
    return digest.hexdigest()


def overlay_driver_sources(repo: Path, fmc_drivers: Path | None, camera_drivers: Path | None) -> list[str]:
    """Copy the supplied FMC and sensor sources onto the firmware tree."""
    copied: list[str] = []
    copied.extend(_overlay(fmc_drivers, repo / _FMC_SOURCE, repo / _FMC_INCLUDE))
    copied.extend(_overlay(camera_drivers, repo / _SENSOR_SOURCE, repo / _SENSOR_INCLUDE))
    if not copied:
        raise CameraPipelineError(
            "The custom FMC and sensor folders have no .c or .h files to build.",
            "ISP_SOURCES_MISSING",
        )
    return copied


def fmc_symbol(drivers: Path | str | None) -> str | None:
    """The IsiFmc_t object defined by the supplied FMC driver sources."""
    root = Path(drivers).expanduser() if drivers else None
    if root is None or not root.is_dir():
        return None
    found: set[str] = set()
    for path in sorted(root.rglob("*.c")):
        if path.is_file():
            found.update(
                _FMC_OBJECT.findall(
                    strip_c_comments(path.read_text(encoding="utf-8", errors="ignore"))
                )
            )
    if len(found) > 1:
        raise CameraPipelineError(
            "The FMC drivers define more than one firmware object: "
            + ", ".join(sorted(found))
            + ".",
            "FMC_OBJECT_AMBIGUOUS",
        )
    return next(iter(found), None)


_SELECT_FMC_ID = "    if(fmc_id == 0 || fmc_id == 1){"


def _select_custom_fmc(sensor_table: Path, number: int) -> None:
    """Make SelectFMCID pick the custom card for the MCM card id.

    The stock SelectFMCID accepts only 0 and 1, and the kernel never sends more
    than 0 or 1. The custom firmware turns the MCM card id into the custom id.
    """
    if number in _KNOWN_FMC_IDS.values():
        return
    text = sensor_table.read_text(encoding="utf-8")
    remap = f"    if(fmc_id == {_MCM_FMC_ID})\n        fmc_id = {number};\n"
    if remap in text:
        return
    if text.count(_SELECT_FMC_ID) != 1:
        raise CameraPipelineError(
            "The ISP firmware SelectFMCID has no FMC id check to extend.",
            "FMC_SWITCH_MISSING",
        )
    updated = text.replace(
        _SELECT_FMC_ID,
        remap + f"    if(fmc_id == 0 || fmc_id == 1 || fmc_id == {number}){{",
        1,
    )
    sensor_table.write_text(updated, encoding="utf-8")


def fmc_number_for(symbol: str) -> int:
    """The firmware id of this object in the FMC switch."""
    return _KNOWN_FMC_IDS.get(symbol, 2)


def fmc_select_id(number: int) -> int:
    """The id the init script writes to select the firmware id number."""
    return number if number in _KNOWN_FMC_IDS.values() else _MCM_FMC_ID


def fmc_tables(drivers: Path | str | None) -> tuple[str, str, str]:
    """The supplied deserializer array, core map, and map-size object."""
    root = Path(drivers).expanduser() if drivers else None
    if root is None or not root.is_dir():
        raise CameraPipelineError(
            "The FMC driver folder was not found.",
            "FMC_TABLES_MISSING",
        )
    text = "\n".join(
        strip_c_comments(path.read_text(encoding="utf-8", errors="ignore"))
        for path in sorted(root.rglob("*.c"))
        if path.is_file()
    )
    found = {
        "desInterface array": set(_DES_ARRAY.findall(text)),
        "core_des_mapping_t array": set(_CORE_MAP.findall(text)),
        "CORE_DES_MAP_SIZE object": set(_MAP_SIZE.findall(text)),
    }
    missing = [name for name, symbols in found.items() if len(symbols) != 1]
    if missing:
        detail = ", ".join(
            f"{name}: {', '.join(sorted(symbols)) or 'none'}" for name, symbols in found.items()
        )
        raise CameraPipelineError(
            "The FMC driver must define one desInterface array, one "
            "core_des_mapping_t array, and one u8 object whose name ends in "
            f"CORE_DES_MAP_SIZE. Found {detail}.",
            "FMC_TABLES_MISSING",
        )
    return (
        next(iter(found["desInterface array"])),
        next(iter(found["core_des_mapping_t array"])),
        next(iter(found["CORE_DES_MAP_SIZE object"])),
    )


def bind_fmc_object(
    ms_fw: Path,
    symbol: str,
    number: int,
    tables: tuple[str, str, str] | None = None,
) -> int:
    """Return the switch id for symbol, adding a case when the firmware has none."""
    text = ms_fw.read_text(encoding="utf-8")
    updated, resolved = _bind_fmc_text(text, symbol, number, tables)
    if updated != text:
        ms_fw.write_text(updated, encoding="utf-8")
    return resolved


def _bind_fmc_text(
    text: str,
    symbol: str,
    number: int,
    tables: tuple[str, str, str] | None = None,
) -> tuple[str, int]:
    match = re.search(
        r"IsiFmc_t \*get_fmc_instance\(int fmc_id\)\s*\{(?P<body>.*?)\n\}",
        text,
        re.S,
    )
    if match is None:
        raise CameraPipelineError(
            "The ISP firmware has no get_fmc_instance switch.",
            "FMC_SWITCH_MISSING",
        )
    body = match.group("body")
    pairs = re.findall(
        r"case\s+(?:FMC_ID_)?(\d+)\s*:\s*\n?\s*return\s+&(g_fmc_[A-Za-z0-9_]+)\s*;",
        body,
    )
    by_symbol = {name: int(value) for value, name in pairs}
    by_id = {int(value): name for value, name in pairs}
    if symbol in by_symbol:
        return text, by_symbol[symbol]
    if number in by_id:
        number = max(by_id) + 1
    case = f"\tcase {number}:\n\t\treturn &{symbol};\n"
    if "\tdefault:" not in body:
        raise CameraPipelineError(
            "The ISP firmware switch has no default case.",
            "FMC_SWITCH_MISSING",
        )
    if tables is None:
        raise CameraPipelineError(
            "The FMC driver must define one desInterface array, one "
            "core_des_mapping_t array, and one u8 object whose name ends in "
            "CORE_DES_MAP_SIZE.",
            "FMC_TABLES_MISSING",
        )
    body = body.replace("\tdefault:", case + "\tdefault:", 1)
    text = text[: match.start("body")] + body + text[match.end("body") :]
    text = _bind_fmc_tables(text, number, tables, symbol)
    return text, number


def _function_body(text: str, signature: str) -> re.Match[str]:
    match = re.search(signature + r"\s*\{(?P<body>.*?)\n\}", text, re.S)
    if match is None or _INVALID_FMC not in match.group("body"):
        raise CameraPipelineError(
            "The ISP firmware has no place to select the custom FMC tables.",
            "FMC_SWITCH_MISSING",
        )
    return match


def _bind_fmc_tables(
    text: str,
    number: int,
    tables: tuple[str, str, str],
    symbol: str,
) -> str:
    """Select the supplied deserializer array and I2C map for a new FMC id."""
    des_array, core_map, map_size = tables
    replacements = (
        (
            r"desInterface \*get_active_des_array\(void\)",
            f"\tif (current_active_fmc == {number})\n\t\treturn {des_array};\n\n",
        ),
        (
            r"core_des_mapping_t \*get_active_core_des_map\(void\)",
            f"\tif (current_active_fmc == {number})\n\t\treturn {core_map};\n\n",
        ),
        (
            r"u8 GetI2cBusIdForDes\(u8 desId\)",
            (
                f"\telse if (current_active_fmc == {number}) {{\n"
                "\t\tu8 core_idx, des_idx, busId;\n"
                "\t\tcore_des_mapping_t *active_core_des_map = get_active_core_des_map();\n"
                "\t\tif (!active_core_des_map) {\n"
                '\t\t\tTRACE(MS_FW_ERROR, "%s: No Core Des Map selected for des_index %d\\r\\n",\n'
                "\t\t\t__func__, desId);\n"
                "\t\t\treturn INVALID_I2C_BUS_ID;\n"
                "\t\t}\n"
                f"\t\tfor (core_idx = 0; core_idx < {map_size}; core_idx++) {{\n"
                "\t\t\tfor (des_idx = 0; des_idx < active_core_des_map[core_idx].num_deserializers; des_idx++) {\n"
                "\t\t\t\tif (active_core_des_map[core_idx].des_indices[des_idx] == desId) {\n"
                "\t\t\t\t\tbusId = active_core_des_map[core_idx].i2cBusIds[des_idx];\n"
                "\t\t\t\t\treturn busId;\n"
                "\t\t\t\t}\n"
                "\t\t\t}\n"
                "\t\t}\n"
                "\t\treturn INVALID_I2C_BUS_ID;\n"
                "\t}\n"
            ),
        ),
    )
    for signature, block in replacements:
        match = _function_body(text, signature)
        body = match.group("body").replace(_INVALID_FMC, block + _INVALID_FMC, 1)
        text = text[: match.start("body")] + body + text[match.end("body") :]
    if "MAPPING_INPIPE_TO_DES_ID_QUAD" in text:
        match = re.search(
            r"u8 GetDesIdForPipe\(u8 pipeId\)\s*\{(?P<body>.*?)\n\}",
            text,
            re.S,
        )
        needle = "\treturn (u8)MAPPING_INPIPE_TO_DES_ID(pipeId);\n"
        if match is not None and needle in match.group("body"):
            block = (
                f"\tif (current_active_fmc == {number})\n"
                "\t\treturn (u8)MAPPING_INPIPE_TO_DES_ID_QUAD(pipeId);\n"
            )
            body = match.group("body").replace(needle, block + needle, 1)
            text = text[: match.start("body")] + body + text[match.end("body") :]
    externs = (
        f"extern IsiFmc_t {symbol};",
        f"extern desInterface {des_array}[];",
        f"extern const core_des_mapping_t {core_map}[];",
        f"extern u8 {map_size};",
    )
    missing = [item for item in externs if item not in text]
    if missing:
        # get_active_des_array and others use these before get_fmc_instance.
        includes = list(re.finditer(r"^#include[^\n]*\n", text, re.M))
        if includes:
            end = includes[-1].end()
            text = text[:end] + "\n" + "\n".join(missing) + "\n" + text[end:]
        else:
            text = text.replace(
                "IsiFmc_t *get_fmc_instance(int fmc_id)",
                "\n".join(missing) + "\n\nIsiFmc_t *get_fmc_instance(int fmc_id)",
                1,
            )
    return text


def extra_fmc_sources(checkout: Path) -> list[str]:
    """Supplied FMC sources whose file name is not already in the firmware compile list."""
    compiled = {
        "usr_sensor/source/fmc/max9295.c",
        "usr_sensor/source/fmc/max9296.c",
        "usr_sensor/source/fmc/max96716.c",
    }
    root = checkout / _FMC_SOURCE
    if not root.is_dir():
        return []
    extra: list[str] = []
    for path in sorted(root.glob("*.c")):
        relative = f"usr_sensor/source/fmc/{path.name}"
        if relative not in compiled:
            extra.append(relative)
    return extra


def extra_sensor_sources(checkout: Path) -> list[str]:
    """Supplied sensor sources whose file name is not already compiled."""
    root = checkout / _SENSOR_SOURCE
    if not root.is_dir():
        return []
    extra: list[str] = []
    for path in sorted(root.glob("*.c")):
        if path.name in _COMPILED_SENSORS:
            continue
        extra.append(f"usr_sensor/source/sensor_drv/{path.name}")
    return extra


def _restore_firmware_switch(checkout: Path, ms_fw: Path) -> None:
    """Drop an earlier switch edit so a changed driver is bound once."""
    completed = subprocess.run(
        ["git", "checkout", "--", str(ms_fw.relative_to(checkout))],
        cwd=checkout,
        env=_git_env(),
        text=True,
        capture_output=True,
    )
    if completed.returncode:
        detail = (completed.stderr or completed.stdout or "").strip()
        raise CameraPipelineError(
            f"Could not restore {ms_fw.name}.\n{detail}",
            "FMC_SWITCH_MISSING",
        )


def prepare_firmware_tree(
    checkout: Path,
    fmc_drivers: Path | None,
    camera_drivers: Path | None,
    card: str = "",
) -> int | None:
    """Clone ISP Firmware and replace the FMC and sensor sources.

    Returns the firmware id bound for a custom FMC, or None for a built-in card.
    """
    if not (checkout / "main_app" / "src" / "CMakeLists.txt").is_file():
        checkout.parent.mkdir(parents=True, exist_ok=True)
        if checkout.exists():
            shutil.rmtree(checkout)
        tag, commit = isp_firmware_pin()
        _run(
            [
                "git",
                "clone",
                "--depth",
                "1",
                "--branch",
                tag,
                ISP_REPO,
                str(checkout),
            ]
        )
        (checkout.parent / "release.txt").write_text(
            f"{tag} {commit}\n", encoding="utf-8"
        )
    tag, commit = isp_firmware_pin()
    head = subprocess.run(
        ["git", "-C", str(checkout), "rev-parse", "HEAD"],
        env=_git_env(),
        text=True,
        capture_output=True,
    )
    if head.returncode or head.stdout.strip() != commit:
        raise CameraPipelineError(
            f"ISP Firmware must be {tag} ({commit}). "
            f"This checkout is {head.stdout.strip() or 'unreadable'}. "
            "Start a new build so the firmware is cloned again.",
            "ISP_RELEASE_MISMATCH",
        )
    overlay_driver_sources(checkout, fmc_drivers, camera_drivers)
    if camera_drivers:
        sensor_table = checkout / _SENSOR_TABLE
        if not sensor_table.is_file():
            raise CameraPipelineError(
                f"The ISP firmware is missing {sensor_table.name}.",
                "SENSOR_TABLE_MISSING",
            )
        _restore_firmware_switch(checkout, sensor_table)
        bind_sensors(sensor_table, camera_drivers)
    extra = extra_fmc_sources(checkout) + extra_sensor_sources(checkout)
    (checkout / "extra_fmc_sources.txt").write_text(
        "".join(f"{item}\n" for item in extra), encoding="utf-8"
    )
    bound: int | None = None
    if card and card not in _BUILTIN_FMC and fmc_drivers:
        symbol = fmc_symbol(fmc_drivers)
        if symbol is None:
            raise CameraPipelineError(
                "The FMC driver must define the firmware object, "
                'for example IsiFmc_t g_fmc_12345a.',
                "FMC_OBJECT_MISSING",
            )
        ms_fw = checkout / _FMC_SWITCH
        if not ms_fw.is_file():
            raise CameraPipelineError(
                f"The ISP firmware is missing {ms_fw.name}.",
                "FMC_SWITCH_MISSING",
            )
        _restore_firmware_switch(checkout, ms_fw)
        tables = None if symbol in _KNOWN_FMC_IDS else fmc_tables(fmc_drivers)
        bound = bind_fmc_object(ms_fw, symbol, fmc_number_for(symbol), tables)
        if not camera_drivers:
            _restore_firmware_switch(checkout, checkout / _SENSOR_TABLE)
        _select_custom_fmc(checkout / _SENSOR_TABLE, bound)
    cmake = checkout / "main_app" / "src" / "CMakeLists.txt"
    text = cmake.read_text(encoding="utf-8")
    lib_root = (checkout / "prebuilt_lib").resolve()
    needle = "set(LIB_ROOT ../../prebuilt_lib/)"
    replacement = f'set(LIB_ROOT "{lib_root}")'
    if needle in text:
        cmake.write_text(text.replace(needle, replacement, 1), encoding="utf-8")
    elif replacement not in text:
        raise CameraPipelineError(
            f"{cmake} has no LIB_ROOT entry for prebuilt_lib.",
            "ISP_CMAKE_UNEXPECTED",
        )
    return bound


def install_elfs(elfs: list[Path], *destinations: Path) -> None:
    """Copy the four RPU ELF files into each destination directory."""
    for destination in destinations:
        destination.mkdir(parents=True, exist_ok=True)
        for elf in elfs:
            shutil.copy2(elf, destination / elf.name)


def find_elfs(search: Path) -> list[Path] | None:
    if not search.is_dir():
        return None
    found = {
        path.name: path
        for path in search.rglob("isp-r52-*-firmware.elf")
        if path.is_file()
    }
    if any(name not in found for name in ELF_NAMES):
        return None
    return [found[name] for name in ELF_NAMES]


def collect_elfs(search: Path) -> list[Path]:
    found = find_elfs(search)
    if found is None:
        raise CameraPipelineError(
            "The ISP firmware build did not produce " + ", ".join(ELF_NAMES) + ".",
            "ISP_ELF_MISSING",
        )
    return found


def vitis_script() -> str:
    """The vitis -s script. Paths come from the environment."""
    return r'''
import os
import shutil
import subprocess
import sys
from pathlib import Path

import vitis

def _run(command):
    completed = subprocess.run(command, text=True, capture_output=True)
    if completed.returncode:
        sys.stderr.write(completed.stdout)
        sys.stderr.write(completed.stderr)
        sys.exit(completed.returncode)

workspace = os.environ["ISP_WORKSPACE"]
xsa = os.environ["ISP_XSA"]
repo = Path(os.environ["ISP_REPO"])
sensor_src = repo / "sensor_drivers" / "src"
main_src = repo / "main_app" / "src"
prebuilt = repo / "prebuilt_lib"
includes = [
    str(sensor_src / "hal" / "include" / "common"),
    str(sensor_src / "hal" / "include" / "ebase"),
    str(sensor_src / "hal" / "include" / "mbox"),
    str(sensor_src / "hal" / "include" / "oslayer"),
    str(sensor_src / "hal" / "include"),
    str(sensor_src / "hal" / "include" / "hal"),
    str(sensor_src / "usr_sensor" / "include"),
    str(sensor_src / "usr_sensor" / "include" / "fmc"),
    str(sensor_src / "usr_sensor" / "include" / "isi"),
    str(sensor_src / "usr_sensor" / "include" / "sensor_drv"),
]
sources = [
    "usr_sensor/source/Multi_sensor_framework/ms_fw.c",
    "usr_sensor/source/fmc/max9295.c",
    "usr_sensor/source/fmc/max9296.c",
    "usr_sensor/source/fmc/max96716.c",
    "usr_sensor/source/sensor_drv/imx623.c",
    "usr_sensor/source/sensor_drv/imx728.c",
    "usr_sensor/source/sensor_drv/ox03f10.c",
    "usr_sensor/source/sensor_drv/ox05b1s.c",
    "usr_sensor/source/sensor_drv/ox08b40.c",
    "usr_sensor/source/sensor_drv/sensor_drv.c",
    "usr_sensor/source/sensor_drv/sensor_emu.c",
    "usr_sensor/source/sensor_drv/virtual_sensor.c",
]
extra_list = repo / "extra_fmc_sources.txt"
if extra_list.is_file():
    for item in extra_list.read_text(encoding="utf-8").splitlines():
        item = item.strip()
        if item and item not in sources:
            sources.append(item)

bsp = next(Path(workspace).rglob("xparameters.h"), None)
if bsp is None:
    client = vitis.create_client()
    try:
        client.set_workspace(workspace)
        platform = client.create_platform_component(
            name="isp_platform",
            hw_design=xsa,
            os="standalone",
            cpu="cortexr52_6",
            domain_name="standalone_cortexr52_6",
        )
        platform.build()
    finally:
        vitis.dispose()
    bsp = next(Path(workspace).rglob("xparameters.h"), None)

if bsp is None:
    sys.exit("standalone platform did not produce xparameters.h")
includes.append(str(bsp.parent))
vitis_root = Path(os.environ["XILINX_VITIS"])
gcc = vitis_root / "gnu/aarch32/lin/gcc-arm-none-eabi/bin/arm-none-eabi-gcc"
ar = gcc.with_name("arm-none-eabi-ar")
freertos_trees = sorted((vitis_root / "data/embeddedsw/ThirdParty/bsp").glob("freertos10_xilinx_*/src"))
if not freertos_trees:
    sys.exit("Vitis has no freertos10_xilinx sources")
freertos_src = freertos_trees[-1]
config_dir = Path(workspace) / "freertos-config"
config_dir.mkdir(parents=True, exist_ok=True)
(config_dir / "FreeRTOSConfig.h").write_text("""#ifndef FREERTOS_CONFIG_H
#define FREERTOS_CONFIG_H
#include "xparameters.h"
#define configUSE_PREEMPTION 1
#define configUSE_IDLE_HOOK 0
#define configUSE_TICK_HOOK 0
#define configUNIQUE_INTERRUPT_PRIORITIES 32
#define configUSE_PORT_OPTIMISED_TASK_SELECTION 1
#define configUSE_TICKLESS_IDLE 0
#define configCPU_CLOCK_HZ 100000000
#define configTICK_RATE_HZ 1000
#define configMAX_PRIORITIES 8
#define configMINIMAL_STACK_SIZE 200
#define configMAX_TASK_NAME_LEN 16
#define configUSE_16_BIT_TICKS 0
#define configIDLE_SHOULD_YIELD 1
#define configUSE_MUTEXES 1
#define configUSE_RECURSIVE_MUTEXES 1
#define configUSE_COUNTING_SEMAPHORES 1
#define configUSE_TIMERS 1
#define configTIMER_TASK_PRIORITY (configMAX_PRIORITIES - 1)
#define configTIMER_QUEUE_LENGTH 10
#define configTIMER_TASK_STACK_DEPTH configMINIMAL_STACK_SIZE
#define configUSE_TRACE_FACILITY 1
#define configSUPPORT_STATIC_ALLOCATION 1
#define configSUPPORT_DYNAMIC_ALLOCATION 1
#define INCLUDE_vTaskDelay 1
#define INCLUDE_vTaskDelete 1
#define INCLUDE_vTaskSuspend 1
#define INCLUDE_xTaskGetSchedulerState 1
#define configASSERT(x)
#endif
""", encoding="utf-8")
includes.extend([
    str(freertos_src / "Source/include"),
    str(freertos_src / "Source/portable/GCC/ARM_CR5"),
    str(config_dir),
])
flags = [
    str(gcc), "-mcpu=cortex-r52", "-mfpu=vfpv3-d16", "-mfloat-abi=hard",
    "-O0", "-g", "-Wall", "-fno-short-enums",
    "-DFREERTOS=1", "-DARMR5=1", "-DSDT", "-DISP_PRESI=1", "-DI2C_FAST_MODE=1", "-DENABLE_I2C_GROUPING=1",
]
for directory in includes:
    flags.extend(["-I", directory])
objects = Path(workspace) / "objects"
objects.mkdir(parents=True, exist_ok=True)
built_objects = []
for relative in sources:
    source = sensor_src / relative
    obj = objects / (source.name + ".obj")
    _run(flags + ["-c", str(source), "-o", str(obj)])
    built_objects.append(obj)
library = Path(workspace) / "libsensor_lib.a"
shutil.copy2(prebuilt / "libsensor_lib.a", library)
_run([str(ar), "r", str(library), *[str(obj) for obj in built_objects]])
main = main_src / "main.c"
config_c = main_src / "isp_fw_config.c"
script_ld = main_src / "lscript.ld"
elf_dir = Path(workspace) / "elf"
elf_dir.mkdir(parents=True, exist_ok=True)
cores = {
    6: ("0xC000000", "RPU6_FW=1"),
    7: ("0x1082A000", "RPU7_FW=1"),
    8: ("0x15054000", "RPU8_FW=1"),
    9: ("0x1987E000", "RPU9_FW=1"),
}
libs = [
    library,
    prebuilt / "libisp_fw_lib.a",
    prebuilt / "libxilstandalone.a",
    prebuilt / "libxiltimer.a",
    prebuilt / "libxilffs.a",
    prebuilt / "libfreertos.a",
    prebuilt / "libxil.a",
]
for core, (start, define) in cores.items():
    main_obj = objects / f"main-r{core}.o"
    config_obj = objects / f"config-r{core}.o"
    _run(flags + [f"-D{define}", "-I", str(main_src), "-c", str(main), "-o", str(main_obj)])
    _run(flags + [f"-D{define}", "-I", str(main_src), "-c", str(config_c), "-o", str(config_obj)])
    elf = elf_dir / f"isp-r52-{core}-firmware.elf"
    _run([
        str(gcc), "-mcpu=cortex-r52", "-mfpu=vfpv3-d16", "-mfloat-abi=hard",
        "-specs=nosys.specs", "-Wl,--defsym=end=_heap_end",
        "-Wl,-Map=" + str(elf.with_suffix(".map")),
        "-Wl,--build-id=none", "-Wl,--gc-sections",
        f"-Wl,--defsym=_FW_START_ADDR={start}",
        "-Wl,--defsym=_FW_START_SIZE=0x3800000",
        "-o", str(elf),
        "-T", str(script_ld),
        str(main_obj), str(config_obj),
        "-Wl,--start-group",
        *[str(item) for item in libs],
        "-lm", "-Wl,--end-group",
    ])
    print("built", elf)
'''


def _has_source(root: Path | None) -> bool:
    return root is not None and root.is_dir() and any(
        path.suffix in {".c", ".h"} for path in root.rglob("*") if path.is_file()
    )


# Each CREATE_TRACER(NAME, ...) defines these globals (see ebase/trace.h).
_TRACER = re.compile(r"\bCREATE_TRACER\s*\(\s*([A-Za-z_]\w*)")
_TRACER_GLOBALS = ("{0}", "instance__{0}", "tracerName{0}", "tracerPrefix{0}")
_STORAGE_SKIP = re.compile(r"^\s*(?:static|typedef|extern)\b")
_IDENTIFIER = re.compile(r"[A-Za-z_]\w*")
_FUNCTION_POINTER = re.compile(r"\(\s*\*+\s*(?:(?:const|volatile)\s+)*([A-Za-z_]\w*)\s*(?:\[[^\]]*\]\s*)*\)")
_ATTRIBUTE = re.compile(r"__attribute(?:__)?\s*\(")
_TAGGED_TYPE = re.compile(r"^\s*(?:(?:const|volatile)\s+)*(?:struct|union|enum)\s+[A-Za-z_]\w*")
_C_INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.M)
_STOCK_SYMBOLS = "data/isp_firmware_symbols.json"
_STOCK_SOURCES = (
    ("fmc", _FMC_SOURCE, _FMC_INCLUDE),
    ("sensor", _SENSOR_SOURCE, _SENSOR_INCLUDE),
)


def _strip_attributes(text: str) -> str:
    """Remove __attribute__((...)) so it cannot hide the name or the type next to it."""
    out: list[str] = []
    i = 0
    while True:
        match = _ATTRIBUTE.search(text, i)
        if match is None:
            out.append(text[i:])
            return "".join(out)
        out.append(text[i:match.start()])
        i = match.end()
        depth = 1
        while i < len(text) and depth:
            if text[i] in "\"'":
                i = _literal_end(text, i)
                continue
            depth += {"(": 1, ")": -1}.get(text[i], 0)
            i += 1
        out.append(" ")


def _top_level(text: str) -> tuple[list[str], list[str]]:
    """The names a C file defines at file scope: (objects, functions).

    Reads the file one top-level statement at a time, so locals, struct
    members and function bodies are never taken for globals. static and
    extern names, typedefs and prototypes are skipped because they cannot
    clash across files.
    """
    text = strip_c_comments(text)
    text = re.sub(r"^[ \t]*#(?:[^\n]*\\\n)*[^\n]*", "", text, flags=re.M)
    text = _strip_attributes(text)
    objects: list[str] = []
    functions: list[str] = []
    buffer: list[str] = []
    i = 0
    while i < len(text):
        char = text[i]
        if char in "\"'":
            end = _literal_end(text, i)
            buffer.append(text[i:end])
            i = end
            continue
        if char == "{":
            head = "".join(buffer).rstrip()
            if re.fullmatch(r'(?:extern\s*"C")?', head):
                buffer.clear()
                i += 1
                continue
            end = _block_end(text, i)
            if head.endswith(")"):
                name = _function_name(head)
                if name and not _STORAGE_SKIP.match(head) and not re.search(r"\bstatic\b", head):
                    functions.append(name)
                buffer.clear()
            else:
                buffer.append(" 0 " if head.endswith("=") else " @BODY@ ")
            i = end
            continue
        if char == "}":
            buffer.clear()
            i += 1
            continue
        if char == ";":
            objects.extend(_declared_names("".join(buffer)))
            buffer.clear()
            i += 1
            continue
        buffer.append(char)
        i += 1
    return objects, functions


def _block_end(text: str, start: int) -> int:
    """The index after the {...} block that starts at start."""
    depth = 0
    i = start
    while i < len(text):
        if text[i] in "\"'":
            i = _literal_end(text, i)
            continue
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    return len(text)


def _function_name(head: str) -> str | None:
    """The name of the function whose definition header is head."""
    if not head.endswith(")"):
        return None
    depth = 0
    for i in range(len(head) - 1, -1, -1):
        if head[i] == ")":
            depth += 1
        elif head[i] == "(":
            depth -= 1
            if depth == 0:
                found = _IDENTIFIER.findall(head[:i])
                return found[-1] if found else None
    return None


def _declared_names(statement: str) -> list[str]:
    """The variables that one file-scope statement defines."""
    statement = statement.strip()
    if not statement or _STORAGE_SKIP.match(statement):
        return []
    if "@BODY@" in statement:
        statement = statement.rsplit("@BODY@", 1)[1]
        typed = False
    else:
        typed = True
    parts: list[str] = []
    depth = 0
    start = 0
    for i, char in enumerate(statement):
        if char in "([":
            depth += 1
        elif char in ")]":
            depth -= 1
        elif char == "," and depth == 0:
            parts.append(statement[start:i])
            start = i + 1
    parts.append(statement[start:])
    names: list[str] = []
    for index, part in enumerate(parts):
        part = part.split("=", 1)[0].strip()
        if typed and index == 0:
            part = _TAGGED_TYPE.sub(" T ", part)
        pointer = _FUNCTION_POINTER.search(part)
        if pointer:
            names.append(pointer.group(1))
            continue
        if "(" in part:
            continue
        found = _IDENTIFIER.findall(re.sub(r"\[[^\]]*\]", "", part))
        if found and (len(found) > 1 or not (typed and index == 0)):
            names.append(found[-1])
    return names


HeaderNames = dict[str, tuple[set[str], set[str]]]


def header_symbols(texts: dict[str, str], base: HeaderNames | None = None) -> HeaderNames:
    """The names each header defines, including through the headers it includes.

    texts maps a header file name to its text. base holds headers that are not
    in texts, and a header in texts replaces a base header of the same name.
    """
    own: dict[str, tuple[set[str], set[str]]] = {}
    includes: dict[str, set[str]] = {}
    for name, text in texts.items():
        text = strip_c_comments(text)
        objects, functions = _top_level(text)
        own[name] = (set(objects), set(functions))
        includes[name] = {Path(item).name for item in _C_INCLUDE.findall(text)}
    base = base or {}

    def collect(name: str, seen: set[str]) -> tuple[set[str], set[str]]:
        if name in seen:
            return set(), set()
        seen.add(name)
        if name in own:
            objects, functions = set(own[name][0]), set(own[name][1])
            for included in includes[name]:
                more_objects, more_functions = collect(included, seen)
                objects |= more_objects
                functions |= more_functions
            return objects, functions
        found = base.get(name)
        return (set(found[0]), set(found[1])) if found else (set(), set())

    merged = dict(base)
    for name in texts:
        merged[name] = collect(name, set())
    return merged


def c_symbols(text: str, headers: HeaderNames | None = None) -> tuple[set[str], set[str]]:
    """Objects and functions that a C file defines for the whole firmware.

    This counts the globals that CREATE_TRACER defines and the ones defined in
    the headers the file includes (headers maps a header name to its names).
    """
    text = strip_c_comments(text)
    found_objects, found_functions = _top_level(text)
    objects: set[str] = set(found_objects)
    functions: set[str] = set(found_functions)
    for pattern in (_FMC_OBJECT, _DES_ARRAY, _CORE_MAP, _MAP_SIZE, _SENSOR_CONFIG, _SENSOR_MODE):
        objects.update(pattern.findall(text))
    for name in _TRACER.findall(text):
        objects.update(template.format(name) for template in _TRACER_GLOBALS)
    for item in _C_INCLUDE.findall(text):
        found = (headers or {}).get(Path(item).name)
        if found:
            objects |= found[0]
            functions |= found[1]
    return objects, functions


def archive_symbols(archive: Path) -> dict[str, set[str]]:
    """The names each member of a static library defines, read with nm. Weak names are left out."""
    result = subprocess.run(
        ["nm", "-g", "--defined-only", str(archive)], text=True, capture_output=True
    )
    if result.returncode != 0:
        raise CameraPipelineError(
            f"nm could not read {archive}: {result.stderr.strip()}", "ISP_SYMBOLS_FAILED", 3
        )
    members: dict[str, set[str]] = {}
    current = ""
    for line in result.stdout.splitlines():
        line = line.strip()
        if line.endswith(":"):
            current = line[:-1]
            members[current] = set()
            continue
        fields = line.split()
        if current and len(fields) == 3 and fields[1] in {"T", "D", "B", "R", "G", "S"}:
            members[current].add(fields[2])
    return members


def _stock_sensors(checkout: Path) -> dict[str, str]:
    """Each sensor name the stock firmware lists, with its sensor id macro.

    A name that is listed only in the other two sensor tables has an empty macro.
    """
    table = checkout / _SENSOR_TABLE
    if not table.is_file():
        return {}
    text = table.read_text(encoding="utf-8")
    start, end = _sensor_array(text, "SensorDrvConfigList_t sensorCfgList[] = {")
    sensors = {
        name.lower(): sensor_id
        for name, _address, _reg_width, _data_width, _regs, sensor_id in _SENSOR_CFG_ROW.findall(
            text[start:end]
        )
    }
    for name in _listed_sensor_names(text):
        sensors.setdefault(name, "")
    return dict(sorted(sensors.items()))


def read_stock_symbols(checkout: Path) -> dict[str, object]:
    """Read the stock FMC and sensor symbols from an ISP Firmware checkout.

    Rebuild data/isp_firmware_symbols.json with write_stock_symbols() when the
    pinned release changes. It needs nm. For each stock driver file:
    - "objects" and "functions" are the names it defines for the whole firmware,
      read from the source and from its member in prebuilt_lib/libsensor_lib.a.
    - "required" lists the names that other firmware sources use, so a driver
      that replaces the file must still define them.
    - "headers" lists the driver headers it includes, which stay paired with it.
    "headers" at the top level lists the names that headers define. "firmware"
    lists the names defined by every other firmware source and by the other
    members of libsensor_lib, which stay in the firmware whatever driver files
    are supplied. "libraries" lists the names in the other prebuilt libraries.
    """
    sources = [
        path
        for folder in ("sensor_drivers", "main_app")
        for path in sorted((checkout / folder).rglob("*.c"))
    ]
    header_texts: dict[str, str] = {}
    for folder in ("sensor_drivers", "main_app"):
        for path in sorted((checkout / folder).rglob("*.h")):
            header_texts[path.name] = (
                header_texts.get(path.name, "") + "\n" + path.read_text(encoding="utf-8", errors="ignore")
            )
    headers = header_symbols(header_texts)
    texts = {path: strip_c_comments(path.read_text(encoding="utf-8", errors="ignore")) for path in sources}
    found: dict[str, dict[str, dict[str, list[str]]]] = {}
    driver_files: set[Path] = set()
    for kind, source_dir, include_dir in _STOCK_SOURCES:
        found[kind] = {}
        driver_headers = {path.name for path in (checkout / include_dir).glob("*.h")} - {"sensor_drv.h"}
        for path in sorted((checkout / source_dir).glob("*.c")):
            if path.name == "sensor_drv.c":
                continue
            driver_files.add(path.resolve())
            text = path.read_text(encoding="utf-8", errors="ignore")
            objects, functions = c_symbols(text, headers)
            others = "\n".join(text for other, text in texts.items() if other.resolve() != path.resolve())
            used = {
                name
                for name in objects | functions
                if re.search(rf"\b{re.escape(name)}\b", others)
            }
            included = {
                Path(name).name for name in _C_INCLUDE.findall(strip_c_comments(text))
            } & driver_headers
            found[kind][path.name] = {
                "objects": sorted(objects),
                "functions": sorted(functions),
                "required": sorted(used),
                "headers": sorted(included),
            }
    firmware: set[str] = set()
    for path in sources:
        if path.resolve() in driver_files:
            continue
        objects, functions = c_symbols(path.read_text(encoding="utf-8", errors="ignore"), headers)
        firmware |= objects | functions
    libraries: set[str] = set()
    for archive in sorted((checkout / "prebuilt_lib").glob("*.a")):
        members = archive_symbols(archive)
        if archive.name != "libsensor_lib.a":
            for names in members.values():
                libraries |= names
            continue
        for member, names in members.items():
            stem = member.removesuffix(".obj")
            row = next((rows[stem] for rows in found.values() if stem in rows), None)
            if row is None:
                firmware |= names
            else:
                row["objects"] = sorted(set(row["objects"]) | (names - set(row["functions"])))
    head = subprocess.run(
        ["git", "-C", str(checkout), "rev-parse", "HEAD"],
        env=_git_env(),
        text=True,
        capture_output=True,
    )
    return {
        "commit": head.stdout.strip(),
        "files": found,
        "headers": {
            name: {"objects": sorted(objects), "functions": sorted(functions)}
            for name, (objects, functions) in sorted(headers.items())
            if objects or functions
        },
        "firmware": sorted(firmware),
        "libraries": sorted(libraries - firmware),
        "sensors": _stock_sensors(checkout),
    }


def write_stock_symbols(checkout: Path, destination: Path) -> None:
    """Write data/isp_firmware_symbols.json from an ISP Firmware checkout at the pinned commit."""
    data = read_stock_symbols(checkout)
    destination.write_text(_compact_json(data) + "\n", encoding="utf-8")


def _compact_json(value: object, indent: int = 0) -> str:
    """JSON with objects spread over lines and name lists wrapped, so the file stays small."""
    pad = "  " * (indent + 1)
    if isinstance(value, dict):
        rows = [f'{pad}{json.dumps(key)}: {_compact_json(item, indent + 1)}' for key, item in value.items()]
        return "{\n" + ",\n".join(rows) + "\n" + "  " * indent + "}" if rows else "{}"
    if isinstance(value, list):
        if not value:
            return "[]"
        lines: list[str] = []
        line = ""
        for item in value:
            piece = json.dumps(item) + ","
            if line and len(pad) + len(line) + len(piece) + 1 > 100:
                lines.append(pad + line)
                line = ""
            line += ("" if not line else " ") + piece
        lines.append(pad + line)
        lines[-1] = lines[-1].rstrip(",")
        return "[\n" + "\n".join(lines) + "\n" + "  " * indent + "]"
    return json.dumps(value)


def stock_symbols() -> dict[str, object] | None:
    """The stock driver symbols for the pinned release, or None when they are for another release."""
    resource = files("camera_pipeline").joinpath(_STOCK_SYMBOLS)
    try:
        data = json.loads(resource.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    if data.get("commit") != isp_firmware_pin()[1] or "files" not in data:
        return None
    return {
        "files": data["files"],
        "headers": {
            name: (set(row["objects"]), set(row["functions"]))
            for name, row in data.get("headers", {}).items()
        },
        "firmware": data.get("firmware", []),
        "libraries": data.get("libraries", []),
        "sensors": data.get("sensors", {}),
    }


def _listed(names: list[str], limit: int = 12) -> str:
    """Names for an error line: tracer helper names are folded into their tracer, long lists are cut."""
    names = sorted(names)
    shown = [
        name
        for name in names
        if not any(
            name.startswith(prefix) and name[len(prefix):] in names
            for prefix in ("instance__", "tracerName", "tracerPrefix")
        )
    ]
    text = ", ".join(shown[:limit])
    return text + f" and {len(shown) - limit} more" if len(shown) > limit else text


def check_driver_symbols(
    stock: dict[str, object],
    fmc_drivers: Path | str | None,
    camera_drivers: Path | str | None,
) -> None:
    """Stop before the build when a custom driver breaks the firmware link.

    The build copies each supplied file over the stock file of the same name.
    That fails in these ways, and all of them show up only when the firmware is
    built, after the hardware stage:
    - A file replaces a stock driver but no longer defines a symbol the
      firmware still uses (undefined reference).
    - A file with a new name defines a symbol that a stock driver, which stays
      in the firmware, another firmware source, a prebuilt library or another
      supplied file also defines (multiple definition).
    - A header replaces the header of a stock driver that stays in the firmware.
    A symbol counts as defined by a file when the file, a header it includes or
    a CREATE_TRACER line in it defines it.
    """
    problems: list[str] = []
    stock_files = stock["files"]
    firmware = set(stock.get("firmware") or [])
    libraries = set(stock.get("libraries") or [])
    roots = {
        kind: Path(folder).expanduser()
        for kind, folder in (("fmc", fmc_drivers), ("sensor", camera_drivers))
        if folder and Path(folder).expanduser().is_dir()
    }
    header_texts: dict[str, str] = {}
    for root in roots.values():
        for path in sorted(root.rglob("*.h")):
            if path.is_file():
                header_texts[path.name] = path.read_text(encoding="utf-8", errors="ignore")
    headers = header_symbols(header_texts, stock.get("headers") or {})
    supplied: dict[str, dict[str, tuple[set[str], set[str]]]] = {}
    supplied_headers: dict[str, set[str]] = {}
    for kind, root in roots.items():
        supplied[kind] = {
            path.name: c_symbols(path.read_text(encoding="utf-8", errors="ignore"), headers)
            for path in sorted(root.rglob("*.c"))
            if path.is_file()
        }
        supplied_headers[kind] = {path.name for path in root.rglob("*.h") if path.is_file()}
    labels = {"fmc": ("FMC", "fmc_<card>.c and fmc_<card>.h"), "sensor": ("camera", "<sensor>.c")}
    defined: set[str] = set()
    owners: dict[str, list[str]] = {}
    for kind, kind_files in supplied.items():
        for name, (objects, functions) in kind_files.items():
            defined |= objects | functions
            for symbol in objects | functions:
                owners.setdefault(symbol, []).append(f"{name} ({labels[kind][0]} drivers)")
    kept: dict[str, list[tuple[str, set[str]]]] = {}
    for kind in ("fmc", "sensor"):
        label, example = labels[kind]
        for stock_name, row in stock_files.get(kind, {}).items():
            if stock_name in supplied.get(kind, {}):
                missing = [name for name in row["required"] if name not in defined]
                if missing:
                    problems.append(
                        f"{stock_name} replaces the stock {label} driver, but the firmware still uses "
                        f"{_listed(missing)} from it. Keep those names in {stock_name}, "
                        f"or give your {label} files new names, for example {example}, "
                        "and give their globals and functions new names too."
                    )
                continue
            for header in sorted(set(row.get("headers", [])) & supplied_headers.get(kind, set())):
                problems.append(
                    f"{header} replaces the header of the stock {label} driver {stock_name}, "
                    f"which stays in the firmware and is built with it. Name your header for your "
                    f"driver, or supply {stock_name} as well."
                )
            kept.setdefault(kind, []).append((stock_name, set(row["objects"]) | set(row["functions"])))
    for kind_files in supplied.values():
        for name, (objects, functions) in kind_files.items():
            mine = objects | functions
            for stock_name, stock_defined in (row for rows in kept.values() for row in rows):
                clash = sorted(mine & stock_defined)
                if clash:
                    problems.append(
                        f"{name} defines {_listed(clash)}, which the stock {stock_name} also "
                        f"defines and keeps. Give each of them a new name, or name the file "
                        f"{stock_name} to replace the stock driver. A name can also come "
                        "from a CREATE_TRACER line or from a header the file includes."
                    )
            for pool, what in (
                (firmware, "other firmware sources also define"),
                (libraries, "the prebuilt firmware libraries also define"),
            ):
                clash = sorted(mine & pool)
                if clash:
                    problems.append(
                        f"{name} defines {_listed(clash)}, which {what}. Give each of them a new name."
                    )
    repeated: dict[tuple[str, ...], list[str]] = {}
    for symbol, names in sorted(owners.items()):
        if len(names) > 1:
            repeated.setdefault(tuple(sorted(names)), []).append(symbol)
    for names, symbols in repeated.items():
        problems.append(
            f"{' and '.join(names)} both define {_listed(symbols)}. "
            "Give each name to one file only."
        )
    if problems:
        raise CameraPipelineError(
            "A custom driver uses names that the stock firmware already uses, "
            "so the ISP firmware would fail to build or link.\n"
            + "\n".join(problems)
            + "\nRename the symbols, then run the build again.",
            "DRIVER_NAME_CONFLICT",
            3,
        )


def _overlay(source: Path | None, c_dir: Path, h_dir: Path) -> list[str]:
    """Copy supplied sources over the firmware tree. A supplied file replaces a stock file of the same name."""
    if source is None or not source.is_dir():
        return []
    copied: list[str] = []
    seen: set[str] = set()
    for path in sorted(source.rglob("*")):
        if not path.is_file() or path.suffix not in {".c", ".h"}:
            continue
        if path.name in {"sensor_drv.c", "sensor_drv.h"}:
            raise CameraPipelineError(
                f"{path.name} is the firmware sensor list, not a driver. "
                "Leave that file out of the camera driver folder.",
                "SENSOR_TABLE_RESERVED",
            )
        if path.name in seen:
            raise CameraPipelineError(
                f"{path.name} appears more than once in the driver folder. "
                "Keep one file of that name.",
                "ISP_SOURCE_CONFLICT",
            )
        seen.add(path.name)
        destination_root = c_dir if path.suffix == ".c" else h_dir
        destination_root.mkdir(parents=True, exist_ok=True)
        shutil.copy2(path, destination_root / path.name)
        copied.append(path.name)
    return copied


def sensor_descriptors(drivers: Path | str) -> list[dict[str, str]]:
    """The registration data each supplied sensor source already carries."""
    root = Path(drivers)
    found: list[dict[str, str]] = []
    for path in sorted(root.rglob("*.c")):
        if not path.is_file():
            continue
        text = strip_c_comments(path.read_text(encoding="utf-8", errors="ignore"))
        names = _SENSOR_NAME.findall(text)
        if not names:
            continue
        configs = _SENSOR_CONFIG.findall(text)
        modes = _SENSOR_MODE.findall(text)
        addresses = _SENSOR_ADDRESS.findall(text)
        sensor_ids = _SENSOR_ID_MACRO.findall(text)
        if (
            len(names) != 1
            or len(configs) != 1
            or len(modes) != 1
            or len(set(addresses)) != 1
            or len(set(sensor_ids)) != 1
        ):
            raise CameraPipelineError(
                f"{path.name} must define one SensorName, one IsiCamDrvConfig_t "
                "object, one IsiSensorMode_t table, one SENSOR_*_ADDRESS, and "
                "cameraDriverID set to a sensor id macro.",
                "SENSOR_REGISTRATION_MISSING",
            )
        found.append(
            {
                "name": names[0].lower(),
                "config": configs[0],
                "mode": modes[0],
                "address": addresses[0],
                "sensor_id": sensor_ids[0],
                "file": path.name,
            }
        )
    return found


def _sensor_array(text: str, opening: str) -> tuple[int, int]:
    start = text.find(opening)
    if start < 0:
        raise CameraPipelineError(
            f"The ISP firmware sensor list has no {opening.split('[')[0].strip()}.",
            "SENSOR_TABLE_MISSING",
        )
    close = re.search(r"\n[ \t]*\};", text[start:])
    end = -1 if close is None else start + close.start()
    if end < 0:
        raise CameraPipelineError(
            "The ISP firmware sensor list does not close.",
            "SENSOR_TABLE_MISSING",
        )
    return start, end


def _symbol_definitions(folder: Path, pattern: re.Pattern[str]) -> dict[str, list[str]]:
    found: dict[str, list[str]] = {}
    if not folder.is_dir():
        return found
    for path in sorted(folder.glob("*.c")):
        if path.name == "sensor_drv.c":
            continue
        text = strip_c_comments(path.read_text(encoding="utf-8", errors="ignore"))
        for name in pattern.findall(text):
            found.setdefault(name, []).append(path.name)
    return found


def _sensor_id_unknown(item: dict[str, str]) -> CameraPipelineError:
    return CameraPipelineError(
        f"{item['file']} sets cameraDriverID to {item['sensor_id']}, "
        "which is not in the firmware sensor list. Use the id macro of "
        "the sensor this driver was copied from, for example "
        "OX03F10_SENSOR_ID.",
        "SENSOR_ID_UNKNOWN",
        3,
    )


def check_sensor_ids(stock_sensors: dict[str, str], camera_drivers: Path | str | None) -> None:
    """Stop before the build when a new sensor driver sets an id macro the firmware does not list.

    bind_sensors makes the same check in the Software stage, after Hardware. This one runs
    from the stock sensor list in data/isp_firmware_symbols.json, so it needs no firmware
    checkout. A sensor name the firmware already lists keeps its row and is not checked.
    """
    if not camera_drivers or not stock_sensors:
        return
    known = {sensor_id for sensor_id in stock_sensors.values() if sensor_id}
    for item in sensor_descriptors(Path(camera_drivers).expanduser()):
        if item["name"] in stock_sensors or item["sensor_id"] in known:
            continue
        raise _sensor_id_unknown(item)


def bind_sensors(sensor_drv: Path, drivers: Path | str) -> list[str]:
    """Add each new sensor name to the three firmware sensor tables.

    The chip-id registers and register widths come from the firmware row that
    uses the same sensor id macro. A name the firmware already lists is left
    as it is, so a replaced stock driver keeps its row.
    """
    descriptors = sensor_descriptors(drivers)
    if not descriptors:
        raise CameraPipelineError(
            "The camera driver has no SensorName.",
            "CAMERA_ID_UNREADABLE",
        )
    configs = _symbol_definitions(sensor_drv.parent, _SENSOR_CONFIG)
    modes = _symbol_definitions(sensor_drv.parent, _SENSOR_MODE)
    for item in descriptors:
        for label, table, symbol in (
            ("IsiCamDrvConfig_t", configs, item["config"]),
            ("mode table", modes, item["mode"]),
        ):
            files = table.get(symbol, [])
            if len(files) > 1:
                raise CameraPipelineError(
                    f"{symbol} is defined in {', '.join(files)}. "
                    f"Give the new sensor its own {label}, or replace the original "
                    "file instead of adding a second one.",
                    "SENSOR_OBJECT_AMBIGUOUS",
                )
    text = sensor_drv.read_text(encoding="utf-8")
    listed = _listed_sensor_names(text)
    _sensor_array(text, "SensorDrvConfigList_t sensorCfgList[] = {")
    rows = {
        sensor_id: (address, reg_width, data_width, regs)
        for _name, address, reg_width, data_width, regs, sensor_id in _SENSOR_CFG_ROW.findall(
            text[slice(*_sensor_array(text, "SensorDrvConfigList_t sensorCfgList[] = {"))]
        )
    }
    added: list[str] = []
    externs: list[str] = []
    for item in descriptors:
        key = item["name"]
        if key in listed:
            continue
        known = rows.get(item["sensor_id"])
        if known is None:
            raise _sensor_id_unknown(item)
        address, reg_width, data_width, regs = known
        address = item["address"] or address
        if not re.search(rf"\b{re.escape(item['config'])}\b", text):
            externs.append(f"extern IsiCamDrvConfig_t {item['config']};")
        if not re.search(rf"\b{re.escape(item['mode'])}\b", text):
            externs.append(f"extern IsiSensorMode_t {item['mode']}[];")
        cfg = (
            f'\t{{"{key}", {address}, {reg_width}, {data_width},\n'
            f"\t\t{{{regs.strip()}}}, {item['sensor_id']}}},"
        )
        text = _insert_sensor_entry(text, "SensorDrvConfigList_t sensorCfgList[] = {", cfg)
        text = _insert_sensor_entry(
            text,
            "SensorDrvConfig_t sensorConfig[] = {",
            f'\t\t{{"{key}", &{item["config"]}}},',
        )
        text = _insert_sensor_entry(
            text,
            "SensorDrvList_t sensorConfig[] = {",
            f'\t\t{{"{key}", {item["mode"]}}},',
        )
        added.append(key)
        listed.add(key)
    if externs:
        include = "#include <isi/isi_fmc.h>\n"
        block = include + "\n" + "\n".join(externs) + "\n"
        if include not in text:
            raise CameraPipelineError(
                "The ISP firmware sensor list has no isi_fmc.h include.",
                "SENSOR_TABLE_MISSING",
            )
        text = text.replace(include, block, 1)
    if added or externs:
        sensor_drv.write_text(text, encoding="utf-8")
    return added


def _listed_sensor_names(text: str) -> set[str]:
    """Sensor names already present in the three firmware tables, compared in lowercase."""
    names: set[str] = set()
    for opening in (
        "SensorDrvConfigList_t sensorCfgList[] = {",
        "SensorDrvConfig_t sensorConfig[] = {",
        "SensorDrvList_t sensorConfig[] = {",
    ):
        start, end = _sensor_array(text, opening)
        names.update(item.lower() for item in re.findall(r'"([^"]+)"', text[start:end]))
    return names


def _insert_sensor_entry(text: str, opening: str, entry: str) -> str:
    _start, end = _sensor_array(text, opening)
    head = text[:end].rstrip()
    if not head.endswith(","):
        head += ","
    return head + "\n" + entry + text[end:]


def _git_env() -> dict[str, str]:
    env = os.environ.copy()
    for bundle in _CA_BUNDLES:
        if bundle.is_file():
            env["SSL_CERT_FILE"] = str(bundle)
            env["GIT_SSL_CAINFO"] = str(bundle)
            env["REQUESTS_CA_BUNDLE"] = str(bundle)
            env["CURL_CA_BUNDLE"] = str(bundle)
            break
    return env


def _run(command: list[str]) -> None:
    completed = subprocess.run(command, env=_git_env(), text=True, capture_output=True)
    if completed.returncode:
        detail = (completed.stderr or completed.stdout or "").strip()
        raise CameraPipelineError(
            f"Command failed ({completed.returncode}): {' '.join(command)}\n{detail}",
            "ISP_CLONE_FAILED",
        )
