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

CFLAGS+= -Wall -Wextra -Wpedantic -Wunused -Wformat -Wdeprecated -Wdisabled-optimization -Wuninitialized -std=c++20
CFLAGS+= -I.
CFLAGS+= -I$(CONTEXT_DIR)
CFLAGS+= -I../common/include
CFLAGS+= -I$(TOKENIZER_DIR)/include
CFLAGS+= -I$(SAMPLER_DIR)/include
CFLAGS+= `pkg-config --cflags vart-ml`

LDFLAGS+= -L$(TOKENIZER_DIR)/lib -lllm_tokenizer
LDFLAGS+= -L$(SAMPLER_DIR)/lib -lllm_sampler
LDFLAGS+= `pkg-config --libs vart-ml`
LDFLAGS+= -lboost_program_options

SRCS:= main.cpp \
	$(CONTEXT_DIR)/vart_llm_context.cpp \
	$(CONTEXT_DIR)/generation.cpp \
	$(CONTEXT_DIR)/stop_session.cpp \
	$(CONTEXT_DIR)/logits_util.cpp \
	$(CONTEXT_DIR)/npu_tensor_util.cpp

vpath %.cpp $(CONTEXT_DIR)

OBJDIR = build

TARGET = vart_llm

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

$(OBJDIR)/vart_llm_context.o: $(CONTEXT_DIR)/logits_util.hpp
$(OBJDIR)/logits_util.o: $(CONTEXT_DIR)/logits_util.hpp $(CONTEXT_DIR)/npu_tensor_util.hpp

clean:
	rm -rf $(OBJDIR) $(TARGET)

distclean:
	rm -f $(SDKTARGETSYSROOT)/usr/bin/vart_llm
	rm -f $(SDKTARGETSYSROOT)/usr/bin/.debug/vart_llm

.PHONY: all clean install distclean check_dependencies
