#! /bin/bash

# ===========================================================
# Copyright 2026 Advanced Micro Devices Inc.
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
#
# ===========================================================

build_date=$( date -u '+%Y_%m_%d-%H:%M %Z' )
tag=$( git -C $(dirname ${BASH_SOURCE[0]} ) log --pretty='%h' -n 1 )

sed -i -e "s/YYYY_MM_DD-HH:MM TZ @ HASH/$build_date @ $tag/" "$@"

