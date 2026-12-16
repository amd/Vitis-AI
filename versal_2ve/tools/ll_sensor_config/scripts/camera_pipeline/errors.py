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

"""Stable errors and exit codes."""


class CameraPipelineError(Exception):
    def __init__(
        self,
        message: str,
        code: str,
        exit_code: int = 1,
        details: dict[str, object] | None = None,
    ):
        super().__init__(message)
        self.code = code
        self.exit_code = exit_code
        self.details = details or {}

    def to_dict(self) -> dict[str, object]:
        result: dict[str, object] = {
            "ok": False,
            "error": self.code,
            "message": str(self),
            "exit_code": self.exit_code,
        }
        result.update(self.details)
        return result
