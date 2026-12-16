<!--
Copyright (C) 2026 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
http://www.apache.org/licenses/LICENSE-2.0.

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
-->

# Versal AI Edge Series Gen2 Reference Designs

This directory contains **X+ML** reference designs for AMD Versal AI Edge Series Gen 2 boards. A design includes the hardware platform, Linux software stack, and PL/AI Engine overlay for AI inference.

Select your board and revision below, then follow its build instructions. The design tables show which variants are available and link to their documentation.

## Supported Boards

| Board | Source directory | Board guide |
| --- | --- | --- |
| VEK385 Rev-A | [`vek385/rev-a`](vek385/rev-a/) | [Rev-A build instructions](vek385/rev-a/README.md) |
| VEK385 Rev-B | [`vek385/rev-b`](vek385/rev-b/) | [Rev-B build instructions](vek385/rev-b/README.md) |

## Reference Designs

Each board revision provides an **AI Reference Design**. Rev-B also provides a **MIPI Streaming AI Reference Design**. The MIPI Streaming AI Reference Design does not have a separate source tree. To build it, set `MIPI=1` in the board's `build.cfg`, which the build scripts read. You do not need to use a different directory for it.

### VEK385

<table>
  <tr><th align="left">Board</th><th align="left">Reference&nbsp;design</th><th>MIPI</th><th>Documentation</th></tr>
  <tr><td align="left" valign="middle">Rev-A</td><td align="left">AI&nbsp;Reference&nbsp;Design</td><td>NA</td><td><a href="vek385/docs/VEK385_AI_Reference_Design.md">VEK385 AI Reference Design</a></td></tr>
  <tr><td rowspan="3" align="left" valign="middle">Rev-B</td><td align="left">AI&nbsp;Reference&nbsp;Design</td><td>0</td><td><a href="vek385/docs/VEK385_AI_Reference_Design.md">VEK385 AI Reference Design</a></td></tr>
  <tr><td align="left">MIPI&nbsp;Streaming&nbsp;AI&nbsp;Reference&nbsp;Design</td><td>1</td><td><a href="vek385/docs/VEK385_MIPI_Streaming_AI_Reference_Design.md">VEK385 MIPI Streaming AI Reference Design</a></td></tr>
</table>

## Use Cases

All the use cases below are exercised with the [MIPI Streaming AI Reference Design](vek385/docs/VEK385_MIPI_Streaming_AI_Reference_Design.md).

| Document | Covers |
| --- | --- |
| [VEK385_MIPI_Streaming_Use_Case.md](vek385/docs/VEK385_MIPI_Streaming_Use_Case.md) | VEK385 MIPI streaming use case: camera initialization, inference pipelines, expected results |
| [VEK385_VCU_Encoder_Use_Case.md](vek385/docs/VEK385_VCU_Encoder_Use_Case.md) | VEK385 VCU encoder use case: encode MIPI camera frames with YOLOx-M detections to H.265/H.264 with the VCU2 encoder |
| [VEK385_VCU_Decoder_Use_Case.md](vek385/docs/VEK385_VCU_Decoder_Use_Case.md) | VEK385 VCU decoder use case: codec pass-through test, decode, AI inference and re-encode to file, camera round trip |

