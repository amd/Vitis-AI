/**
 * @file kernel_runner.h
 *
 * @copyright Copyright 2026 Advanced Micro Devices Inc.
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
 */

/*
 * Interface of libkernel_runner, used by vart_ml_runner: compiled CPU (NEON)
 * kernels that replace ONNX Runtime for nodes whose snapshot carries a
 * neon_kernel.json sidecar. Mirrors onnx_runner.h: a global context, a
 * per-node context, and init / run / destroy entry points returning
 * vart_ml_error codes.
 *
 * A node without a sidecar keeps running through ONNX Runtime, as does every
 * node when ignore.onnx_to_cpu (VAISW_IGNORE_ONNX_TO_CPU) is set. A node whose
 * sidecar names a kernel this runtime does not have, or that the kernel
 * declines at init, is a hard error: falling back to ORT could silently
 * produce results the snapshot did not ask for.
 *
 * Only NpuTensorInfo fields are read from vart_ml_runner's types; nothing
 * compiled into libvart_ml_runner is called, so libkernel_runner does not
 * link against it.
 */

#pragma once

#include <stddef.h>
#include <string>
#include <vector>

#include "vart_ml_runner/vart_npu_tensor.hpp"

struct kernel_context_global
{
	void* reserved; /* no global state yet; kept for symmetry with onnx_runner */
};

struct kernel_context_node
{
	const char* kernel_name;      /* "kernel" field of the sidecar, for logs */
	bool        stage_xrt_inputs; /* copy XRT_BO inputs to cached staging memory before a run */
	bool        stage_outputs;    /* run into staging memory, then copy outputs back */
	bool        images_apart;     /* takes a batch of separate image buffers in one run */
	void*       impl;             /* internal: kernel context and its tensor descriptors */
};

/**
 * @brief Tell whether a node is to run through a CPU kernel.
 *
 * @details True when <node_dir>/neon_kernel.json exists and the user did not
 * set ignore.onnx_to_cpu (VAISW_IGNORE_ONNX_TO_CPU), which keeps every node on
 * ONNX Runtime, e.g. to compare both paths. A node for which this is true
 * must be initialized with kernel_init_node, and a failure there is a hard
 * error.
 *
 * @param[in] node_dir Directory holding the node's artifacts.
 * @return bool Whether the node is to run through a CPU kernel.
 */
bool kernel_node_activated(const std::string& node_dir);

/**
 * @brief Initialize global values for kernel inference.
 *
 * @details This function needs to be called once at the beginning of the program.
 *
 * @param[out] kernel_context_global Struct with all objects shared by every kernel node.
 * @return int The Vart ML error (vart_ml_error_id) code of the operation.
 */
int kernel_init(struct kernel_context_global* kernel_context_global);

/**
 * @brief Initialize the kernel named by a node's sidecar.
 *
 * @details This function needs to be called once for each node with a sidecar.
 *
 * @param[in] node_dir Directory holding the node's artifacts, including neon_kernel.json.
 * @param[in] batch_size Batch size the runtime will run the node with.
 * @param[in] input_cpu_infos Inputs as the CPU subgraph sees them, in model order.
 * @param[in] input_hw_infos Inputs as the adjacent NPU node stores them, same order.
 * @param[in] output_cpu_infos Outputs as the CPU subgraph sees them, in model order.
 * @param[in] output_hw_infos Outputs as they are stored, same order.
 * @param[in] kernel_context_global Initialized global context struct.
 * @param[out] kernel_context_node Struct with all objects allocated to run an inference.
 * @return int The Vart ML error (vart_ml_error_id) code of the operation.
 */
int kernel_init_node(const std::string&                      node_dir,
                     size_t                                  batch_size,
                     const std::vector<vart::NpuTensorInfo>& input_cpu_infos,
                     const std::vector<vart::NpuTensorInfo>& input_hw_infos,
                     const std::vector<vart::NpuTensorInfo>& output_cpu_infos,
                     const std::vector<vart::NpuTensorInfo>& output_hw_infos,
                     struct kernel_context_global            kernel_context_global,
                     struct kernel_context_node*             kernel_context_node);

/**
 * @brief Free memory allocated within a kernel_context_global with kernel_init.
 *
 * @param[in] kernel_context_global Struct with all objects shared by every kernel node.
 */
void kernel_destroy(struct kernel_context_global kernel_context_global);

/**
 * @brief Free memory allocated within a kernel_context_node with kernel_init_node.
 *
 * @param[in] kernel_context_node Struct with all objects allocated for the node.
 * @return int The Vart ML error (vart_ml_error_id) code of the operation.
 */
int kernel_destroy_node(struct kernel_context_node kernel_context_node);

/**
 * @brief Run the node's kernel.
 *
 * @details Buffers are given in model order and hold the whole batch, each
 * batch element following the previous one. Safe to call from several
 * threads at once on the same node.
 *
 * @param[in] kernel_context_node Struct with the kernel context and transputs info.
 * @param[in] batch_size Number of images in the buffers, at most the batch size given to
 *            kernel_init_node (a run can carry fewer images than the batch size).
 * @param[in] inbufs Array of input buffers (allocated by user).
 * @param[in] outbufs Array of output buffers (allocated by user).
 * @param[in] inputs_xrt_bo Whether inbufs point directly to uncached XRT_BO memory.
 * @return int The Vart ML error (vart_ml_error_id) code of the operation.
 */
int kernel_run_inference(struct kernel_context_node kernel_context_node,
                         size_t                     batch_size,
                         void**                     inbufs,
                         void**                     outbufs,
                         bool                       inputs_xrt_bo);

/**
 * @brief Run the node's kernel on a batch whose images are separate buffers.
 *
 * @details For a kernel registered with KERNEL_FLAG_IMAGES_APART only: one
 * call for the whole batch instead of one per image, so the kernel can share
 * the images out between its threads. Safe to call from several threads at
 * once on the same node.
 *
 * @param[in] kernel_context_node Struct with the kernel context and transputs info.
 * @param[in] batch_size Number of images, at most the batch size given to kernel_init_node.
 * @param[in] in_images Per input, an array of batch_size image buffers.
 * @param[in] out_images Per output, an array of batch_size image buffers.
 * @param[in] inputs_xrt_bo Whether the input buffers are uncached XRT_BO memory.
 * @return int The Vart ML error (vart_ml_error_id) code of the operation.
 */
int kernel_run_inference_images(struct kernel_context_node kernel_context_node,
                                size_t                     batch_size,
                                void* const* const*        in_images,
                                void* const* const*        out_images,
                                bool                       inputs_xrt_bo);
