##########################################################################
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
###########################################################################

.DEFAULT_GOAL:=all

SAMPLER_DIR := ../common/llm/sampler
TOKENIZER_DIR := ../common/llm/tokenizer
CONTEXT_DIR := ../common/llm/llm_context
SAMPLER_LIB := $(SAMPLER_DIR)/lib/libllm_sampler.so
TOKENIZER_LIB := $(TOKENIZER_DIR)/lib/libllm_tokenizer.so

check_dependencies:
	@pkg-config --atleast-version=0.5 vart-ml || (echo "Error: vart-ml version 0.5 or later is required."; exit 1)
	@pkg-config --atleast-version=4.2.0 opencv4 || (echo "Error: opencv4 version 4.2.0 or later is required."; exit 1)

CFLAGS+= -Wall -Wextra -Wpedantic -Wunused -Wformat -Wdeprecated -Wdisabled-optimization -Wuninitialized -std=c++20
CFLAGS+= -Iinclude
CFLAGS+= -Isrc
CFLAGS+= -Isrc/config
CFLAGS+= -Isrc/model
CFLAGS+= -Isrc/model/qwen
CFLAGS+= -Isrc/model/gemma
CFLAGS+= -Isrc/model/phi
CFLAGS+= -Isrc/graph
CFLAGS+= -Isrc/prompt_builder
CFLAGS+= -I$(CONTEXT_DIR)
CFLAGS+= -I../common/include
CFLAGS+= -I../common
CFLAGS+= -I$(TOKENIZER_DIR)/include
CFLAGS+= -I$(SAMPLER_DIR)/include
CFLAGS+= `pkg-config --cflags vart-ml`
CFLAGS+= `pkg-config --cflags opencv4`

LDFLAGS+= -L$(TOKENIZER_DIR)/lib -lllm_tokenizer
LDFLAGS+= -L$(SAMPLER_DIR)/lib -lllm_sampler
LDFLAGS+= `pkg-config --libs vart-ml`
LDFLAGS+= `pkg-config --libs opencv4`

SRCS:= main.cpp vlm_config.cpp vlm_engine.cpp vlm_model.cpp graph_runner.cpp prompt_builder.cpp qwen_vl.cpp gemma3.cpp phi3_vision.cpp \
	$(CONTEXT_DIR)/vart_llm_context.cpp $(CONTEXT_DIR)/generation.cpp $(CONTEXT_DIR)/stop_session.cpp \
	$(CONTEXT_DIR)/npu_tensor_util.cpp $(CONTEXT_DIR)/logits_util.cpp

vpath %.cpp src src/config src/model src/model/qwen src/model/gemma src/model/phi src/graph src/prompt_builder $(CONTEXT_DIR)

OBJDIR = build

TARGET = vart_vlm

include ../common/install-app.mk

OBJS = $(addprefix $(OBJDIR)/, $(notdir $(SRCS:.cpp=.o)))

$(SAMPLER_LIB):
	$(MAKE) -C $(SAMPLER_DIR) LDFLAGS=

$(TOKENIZER_LIB):
	$(MAKE) -C $(TOKENIZER_DIR) LDFLAGS=

$(TARGET): check_dependencies $(SAMPLER_LIB) $(TOKENIZER_LIB) $(OBJS)
	$(CXX) $(CFLAGS) -o $(TARGET) $(OBJS) $(LDFLAGS)

all: $(TARGET)

$(OBJDIR):
	mkdir -p $(OBJDIR)

$(OBJDIR)/%.o: %.cpp | $(OBJDIR)
	$(CXX) $(CFLAGS) -c $< -o $@

clean:
	rm -rf $(OBJDIR) $(TARGET)

distclean:
	rm -f $(SDKTARGETSYSROOT)/usr/bin/vart_vlm
	rm -f $(SDKTARGETSYSROOT)/usr/bin/.debug/vart_vlm

.PHONY: all clean install distclean check_dependencies
