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


# Fetch github demos, apply our patch on top and download their weights.
#
# Flow for each <demo> (intermediate stamp files are hidden: .<demo>.<step>):
#   .<demo>.clone    -> git clone + checkout of the pinned commit
#   .<demo>.weights  -> download of the pretrained weights
#   .<demo>.patched  -> patch/<demo>.patch applied
#   <demo>           -> the ready-to-use directory
#
# Every directory created here is recorded in .dummy so that 'make clean'
# only removes what this Makefile added.

SHELL := /bin/bash
.SHELLFLAGS := -eu -o pipefail -c

DEMOS := yolov8
DUMMY := .dummy

# per-demo settings
yolov8_URL     := https://github.com/ultralytics/ultralytics
yolov8_COMMIT  := 40e3923cfc2e709294868e75f18ebe1e272b54c3

# shell snippet run from inside the demo directory to get the weights/data;
# can be any number of commands (must be exported to reach the recipe intact)
define yolov8_DOWNLOAD
wget -q --show-progress -O yolov8n.pt.tmp https://github.com/ultralytics/assets/releases/download/v0.0.0/yolov8n.pt
mv yolov8n.pt.tmp yolov8n.pt
endef
export yolov8_DOWNLOAD

.PHONY: help all clean $(DEMOS)
.DELETE_ON_ERROR:
# keep the stamp files, make would otherwise delete them as intermediates
.SECONDARY:

help:
	@echo "Makefile to download and prepare github demos"
	@echo "usage: make <target>"
	@echo "  yolov8   # YoloV8 Nano: clone ultralytics, fetch YoloV8n weights"
	@echo "  all      # build every demo"
	@echo "  clean    # remove the demo directories created by this Makefile and the stamps"
	@echo "Re-running a target is a no-op unless the patch changed (then it is re-applied)."

all: $(DEMOS)

# the directory target: ready once weights are there and the patch is applied
$(DEMOS): %: .%.weights .%.patched

# 1. clone at the pinned commit (recorded in $(DUMMY) first so clean can remove a partial clone)
.%.clone:
	@grep -qx '$*' $(DUMMY) 2>/dev/null || echo '$*' >> $(DUMMY)
	[ -d $*/.git ] || git clone $($*_URL) $*
	cd $* && git checkout -q -B demo $($*_COMMIT)
	@touch $@

# 2. weights: run <demo>_DOWNLOAD in the demo directory
#    (use a temp name + mv in it so an interrupted download is not kept)
.%.weights: .%.clone
	cd $* && eval "$${$*_DOWNLOAD}"
	@touch $@

# 3. patch; if the patch changed, first restore the tree (keeping the weights)
.%.patched: .%.clone patch/%.patch
	cd $* && git checkout -q -- . && git clean -fdq -e '*.pt'
	cd $* && patch -p1 < $(CURDIR)/patch/$*.patch
	@touch $@

clean:
	@if [ -f $(DUMMY) ]; then \
	  while read -r d; do \
	    [ -n "$$d" ] && [ "$$d" != "." ] && [ "$$d" != ".." ] || continue; \
	    echo "rm -rf $$d"; rm -rf -- "$$d"; \
	  done < $(DUMMY); \
	fi
	rm -f $(DUMMY) $(foreach d,$(DEMOS),.$(d).clone .$(d).weights .$(d).patched)
