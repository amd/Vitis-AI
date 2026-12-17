#!/usr/bin/env python3

# Copyright (C) 2026 Advanced Micro Devices, Inc.

# Generate a PL stream configuration file from a snapshot directory
# and write it next to snapshot.dump.downloadInfos
# (<snapshot>/embedded_export/<network>_embd_export_vaisw_subgraph_call/pl.json).

import json
import os
import sys


def die(message):
    print(message, file=sys.stderr)
    sys.exit(1)


def usage():
    print(
        "Usage:\n"
        "\n"
        f"{sys.argv[0]} <snapshot_path>\n"
        "\n"
        "Generate pl config file from snapshot directory.\n",
        file=sys.stderr,
    )


def timestamp_from_tail():
    tail = os.environ.get("NPU_TAIL", "")
    if not tail:
        die("ERROR: please source the NPU TAIL")
    sv = os.path.join(
        os.environ.get("VAISW_HOME", ""),
        "npu_ip",
        tail,
        "xcve2802_PP_TOP_EMBEDDED_PL/src/pp_cfg.sv",
    )
    try:
        with open(sv) as f:
            for line in f:
                if "TIMESTAMP" in line:
                    stamp = line.split("h", 1)[-1].split(";", 1)[0]
                    break
            else:
                die(f"ERROR: TIMESTAMP not found in {sv}")
    except OSError:
        die(f"ERROR: unable to read {sv}")
    print(
        f"INFO: generating PL stream config for tail {tail} (having timestamp 0x{stamp}).",
        file=sys.stderr,
    )
    return int(stamp, 16)


def find_download_infos(snap):
    found = []
    for root, _dirs, files in os.walk(snap):
        if "snapshot.dump.downloadInfos" in files:
            found.append(os.path.join(root, "snapshot.dump.downloadInfos"))
    if len(found) != 1:
        die(f"ERROR unable to find snapshot file in {snap}")
    return found[0]


def load_json(path):
    try:
        with open(path) as f:
            return json.load(f)
    except OSError:
        die(f"ERROR: unable to read {path}")
    except json.JSONDecodeError as e:
        die(f"ERROR: invalid JSON in {path}: {e}")


def cpu_output(main):
    for name, layer in main.items():
        if not isinstance(layer, dict):
            continue
        if name.endswith("_CPU") or name.endswith("_cpu_subgraph_call"):
            outputs = layer.get("outputs") or []
            if outputs:
                return outputs[0]
    return None


def shape_and_strides(dims):
    shape = []
    strides = []
    stride = 4
    for dim in reversed(dims):
        dim = int(dim)
        shape.insert(0, dim)
        strides.insert(0, stride)
        if dim == 85:
            dim = 96
        stride *= dim
    return shape, strides


def inputs(download_infos):
    entries = []
    for name, info in download_infos.items():
        block = (info.get("coreBlocks") or [None])[0]
        if not isinstance(block, dict):
            continue
        entries.append((int(block["nbuf_idx"]), name, int(block["size"], 16)))
    entries.sort(key=lambda e: e[0])

    addr = 0x20100000000
    lines = []
    for _idx, name, size in entries:
        lines.append(f'    "{name}": ["0x{addr:011x}"]')
        addr += size
    return lines


def main():
    usage()
    args = sys.argv[1:]
    if args and args[0] == "--v70":
        timestamp = 0
        baseaddr = "0x00010004"
        args = args[1:]
    else:
        timestamp = timestamp_from_tail()
        baseaddr = "0x04"

    if not args or not os.path.isdir(args[0]):
        die(f"ERROR: snapshot directory {args[0] if args else ''} not found")
    snap = args[0]

    infos_path = find_download_infos(snap)
    main_path = os.path.join(os.path.dirname(infos_path), "..", "main.json")
    graph = load_json(main_path)

    output = cpu_output(graph)
    if output is None:
        die(f"ERROR: unable to find CPU subgraph output in {main_path}")
    try:
        dims = graph[output]["params"]["shape"]
    except (KeyError, TypeError):
        die(f"ERROR: no params.shape for output {output} in {main_path}")
    shape, strides = shape_and_strides(dims)

    lines = inputs(load_json(infos_path))
    body = ",\n".join(lines)
    text = (
        "{\n"
        f'  "timestamp" : {timestamp},\n'
        '  "inputs": {\n'
        f"{body}\n"
        "  },\n"
        '  "outputs": {\n'
        f'    "{output}": {{\n'
        f'      "shape" : [{", ".join(map(str, shape))}],\n'
        f'      "strides" : [{", ".join(map(str, strides))}],\n'
        '      "type" : "FLOAT32",\n'
        f'      "baseaddr" : "{baseaddr}",\n'
        '      "offset" : ["0x04"]\n'
        "    }\n"
        "  }\n"
        "}\n"
    )
    # Same directory the embedded stack opens: the NPU subgraph dir that
    # holds snapshot.dump.*, whose name follows the network.
    out_path = os.path.join(os.path.dirname(infos_path), "pl.json")
    with open(out_path, "w") as f:
        f.write(text)


if __name__ == "__main__":
    main()
