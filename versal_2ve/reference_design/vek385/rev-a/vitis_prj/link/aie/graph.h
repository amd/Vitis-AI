/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 ******************************************************************************/
#ifndef _GRAPH_H
#define _GRAPH_H
#include <adf.h>
#include <vector>
#include "scan.h"
#define STACK_DEPTH 2
void loop(input_stream_uint32 * in, output_stream_uint32 * out);
class Shimlock : public adf::graph
{
public:
  adf::kernel gmioKernSet[NMU_COL_COUNT * STACK_DEPTH];
  adf::input_gmio gmioIn[NMU_COL_COUNT * STACK_DEPTH];
  adf::output_gmio gmioOut[NMU_COL_COUNT * STACK_DEPTH];
  Shimlock()
  {
    for(int c = 0; c < NMU_COL_COUNT; c++) {
      for(int i = 0; i < STACK_DEPTH; i++) {
        gmioIn[STACK_DEPTH * c + i] = adf::input_gmio::create("c" + std::to_string(nmuCols.at(c)) + "r" + std::to_string(i), 256, 500);
        gmioOut[STACK_DEPTH * c + i] = adf::output_gmio::create("c" + std::to_string(nmuCols.at(c)) + "w" + std::to_string(i), 256, 500);
        gmioKernSet[STACK_DEPTH * c + i] = adf::kernel::create(loop);
        adf::location<adf::kernel>(gmioKernSet[STACK_DEPTH * c + i]) = adf::tile(nmuCols.at(c), i);
        adf::location<adf::GMIO>(gmioIn[STACK_DEPTH * c + i]) = adf::shim(nmuCols.at(c));
        adf::location<adf::GMIO>(gmioOut[STACK_DEPTH * c + i]) = adf::shim(nmuCols.at(c));
        adf::source(gmioKernSet[STACK_DEPTH * c + i]) = "./loop.cpp";
        adf::connect(gmioIn[STACK_DEPTH * c + i].out[0], gmioKernSet[STACK_DEPTH * c + i].in[0]);
        adf::connect(gmioKernSet[STACK_DEPTH * c + i].out[0], gmioOut[STACK_DEPTH * c + i].in[0]);
        adf::runtime<adf::ratio>(gmioKernSet[STACK_DEPTH * c + i]) = 1.0;
      }
    }
  }
};
#endif
