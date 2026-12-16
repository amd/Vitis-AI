## Common Yocto sources for vek385 (rev-a, rev-b)

Copyright (C) 2026 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
[http://www.apache.org/licenses/LICENSE-2.0](http://www.apache.org/licenses/LICENSE-2.0).

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.

This is the single copy of the Yocto recipes and build script used by all three platforms.
Edit it here; every platform picks the change up.

### Layout

Only what is identical on all platforms lives here. Everything platform-specific stays
with its platform, so it is clear that the models and the board layer belong to that platform.

```
reference_design/
├── common/sw/yocto/
│   ├── create_yocto.sh          # common build script (all platforms)
│   └── meta-vitis-ai/           # recipes shared by all platforms: kernel, XRT/xdna, cert-ve2, ...
│                                #   (incl. the *-npufw variants used by vek385 rev-b with NPU_FW=1)
└── vek385/
    ├── rev-a/sw/yocto/
    │   ├── create_yocto.sh      -> ../../../../common/sw/yocto/create_yocto.sh
    │   ├── meta-vek385/         # rev-a board layer (models: uses rev-b's)
    └── rev-b/sw/yocto/
        ├── create_yocto.sh      -> ../../../../common/sw/yocto/create_yocto.sh
        ├── meta-vek385/         # rev-b board layer
        └── recipes-vaiml-models/
```

Each platform's `sw/yocto` is a real directory, so `sources/` and `build/` stay separate per
platform. `create_yocto.sh` detects the platform from the directory it is run in. The
`create_yocto.sh` symlink is tracked in git; editing it through a platform path edits the
shared file.

### How the layers are assembled

`create_yocto.sh` creates `sources/meta-vitis-ai` from the common `meta-vitis-ai/` and adds the
platform's own `recipes-vaiml-models/` to it. It also creates the board layer (`meta-vek385`) from the platform directory.

### Where to make a change

| Change | Edit |
|---|---|
| Recipe needed by every platform (kernel, XRT, packagegroups, ...) | `common/sw/yocto/meta-vitis-ai/` |
| VAIML models, inputs and outputs of one platform | `<platform>/sw/yocto/recipes-vaiml-models/` (rev-a has no copy; `create_yocto.sh` uses rev-b's) |
| Board device tree / board setup / machine config | `<platform>/sw/yocto/meta-vek385/` |
| Platform settings (boot machine, board setup package, local.conf additions) | the `case` blocks in `create_yocto.sh` |
| Build flow | `common/sw/yocto/create_yocto.sh` |

### Usage

Run from a platform's `sw/yocto` directory (normally driven by `../../create_pfm_sw.sh`):

```bash
export YOCTO_TMP_DIR=<Set this variable only if using an NFS mount path to run Yocto>
source create_yocto.sh        # -i image, -s SDK, -c clean, -h help
```
