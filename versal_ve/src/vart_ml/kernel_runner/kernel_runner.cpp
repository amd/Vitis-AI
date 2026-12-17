/**
 * @file kernel_runner.cpp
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
 * Implementation of kernel_runner.h. The kernel name is read from
 * <node_dir>/neon_kernel.json ("kernel" field) and looked up in the registry
 * the kernels add themselves to with REGISTER_KERNEL (kernel_plugin.h).
 * The node's tensor infos are converted into the plain-C descriptors of
 * kernel_plugin.h, and the node is then run through that kernel's entry points.
 *
 * Only NpuTensorInfo fields are read here: calling anything compiled into
 * libvart_ml_runner (NpuTensor methods, NpuTensorInfo::print, to_string, ...)
 * would make this library depend on it again.
 */

#include "kernel_runner.h"

#include <filesystem>
#include <fstream>
#include <new>

#include "utils/json_parser.h"

#include "kernel_plugin.h"
#include "utils/fpga_info.h"
#include "utils/log.h"

#define SIDECAR_NAME "neon_kernel.json"

using json = nlohmann::json;
using vart::DataType;
using vart::MemoryLayout;
using vart::NpuTensorInfo;

namespace
{

/* Every kernel built into this library, linked through kernel_entry::next.
 * A plain pointer is constant-initialized, so it is valid before any
 * REGISTER_KERNEL constructor runs, whatever the constructor order. */
struct kernel_entry* registry = nullptr;

/* Registration happens while the library loads; lookups only after, so no
 * locking is needed. */
const struct kernel_entry* find_kernel(const std::string& name)
{
	const struct kernel_entry* found = nullptr;
	for (const struct kernel_entry* k = registry; k != nullptr; k = k->next)
	{
		if (name != k->name)
			continue;
		if (found != nullptr)
		{
			/* Which one registered first depends on constructor order. */
			vart_ml_log_err_msg(vart_ml_error::CONFIG_UNSUPPORTED_FEATURE,
			                    "Kernel '%s' is registered more than once.\n",
			                    name.c_str());
			return nullptr;
		}
		found = k;
	}
	return found;
}

std::string sidecar_path(const std::string& node_dir) { return node_dir + "/" + SIDECAR_NAME; }

/* The "kernel" field of the sidecar, empty when it is unreadable or absent. */
std::string kernel_name_of(const std::string& path)
{
	std::ifstream f(path);
	if (!f)
		return {};

	json j = json::parse(f, nullptr, false);
	if (j.is_discarded() || !j.contains("kernel") || !j["kernel"].is_string())
		return {};
	return j["kernel"].get<std::string>();
}

/* One to one, without a default: a value added to DataType fails the build
 * (-Wswitch) until it is mapped here. */
int dtype_from(DataType dt)
{
	switch (dt)
	{
	case DataType::UNKNOWN:
		return KERNEL_DT_UNKNOWN;
	case DataType::BOOLEAN:
		return KERNEL_DT_BOOLEAN;
	case DataType::INT8:
		return KERNEL_DT_INT8;
	case DataType::UINT8:
		return KERNEL_DT_UINT8;
	case DataType::INT16:
		return KERNEL_DT_INT16;
	case DataType::UINT16:
		return KERNEL_DT_UINT16;
	case DataType::BF16:
		return KERNEL_DT_BF16;
	case DataType::FP16:
		return KERNEL_DT_FP16;
	case DataType::INT32:
		return KERNEL_DT_INT32;
	case DataType::UINT32:
		return KERNEL_DT_UINT32;
	case DataType::FLOAT32:
		return KERNEL_DT_FLOAT32;
	case DataType::INT64:
		return KERNEL_DT_INT64;
	case DataType::UINT64:
		return KERNEL_DT_UINT64;
	}
	return KERNEL_DT_UNKNOWN; /* not a valid enumerator */
}

/* One to one, without a default: a value added to MemoryLayout fails the build
 * (-Wswitch) until it is mapped here. */
int layout_from(MemoryLayout ml)
{
	switch (ml)
	{
	case MemoryLayout::UNKNOWN:
		return KERNEL_LAYOUT_UNKNOWN;
	case MemoryLayout::NC:
		return KERNEL_LAYOUT_NC;
	case MemoryLayout::NCH:
		return KERNEL_LAYOUT_NCH;
	case MemoryLayout::NHC:
		return KERNEL_LAYOUT_NHC;
	case MemoryLayout::NHW:
		return KERNEL_LAYOUT_NHW;
	case MemoryLayout::NWC:
		return KERNEL_LAYOUT_NWC;
	case MemoryLayout::NHWC:
		return KERNEL_LAYOUT_NHWC;
	case MemoryLayout::NCHW:
		return KERNEL_LAYOUT_NCHW;
	case MemoryLayout::NHWC4:
		return KERNEL_LAYOUT_NHWC4;
	case MemoryLayout::NHWC8:
		return KERNEL_LAYOUT_NHWC8;
	case MemoryLayout::NC4HW4:
		return KERNEL_LAYOUT_NC4HW4;
	case MemoryLayout::NC8HW8:
		return KERNEL_LAYOUT_NC8HW8;
	case MemoryLayout::NCHWC4:
		return KERNEL_LAYOUT_NCHWC4;
	case MemoryLayout::NCHWC8:
		return KERNEL_LAYOUT_NCHWC8;
	case MemoryLayout::NCC4HW:
		return KERNEL_LAYOUT_NCC4HW;
	case MemoryLayout::NCC8HW:
		return KERNEL_LAYOUT_NCC8HW;
	case MemoryLayout::HCWNC4:
		return KERNEL_LAYOUT_HCWNC4;
	case MemoryLayout::HCWNC8:
		return KERNEL_LAYOUT_HCWNC8;
	case MemoryLayout::HCWNC16:
		return KERNEL_LAYOUT_HCWNC16;
	case MemoryLayout::NHW16C4WC:
		return KERNEL_LAYOUT_NHW16C4WC;
	case MemoryLayout::NHW16WC4C:
		return KERNEL_LAYOUT_NHW16WC4C;
	case MemoryLayout::NH2HWC4C:
		return KERNEL_LAYOUT_NH2HWC4C;
	case MemoryLayout::NH2C4HWC:
		return KERNEL_LAYOUT_NH2C4HWC;
	case MemoryLayout::GENERIC:
		return KERNEL_LAYOUT_GENERIC;
	}
	return KERNEL_LAYOUT_UNKNOWN; /* not a valid enumerator */
}

/* Everything a node owns behind kernel_context_node::impl. */
struct node_impl
{
	/* Backing storage of one descriptor: the name and shapes it points to. */
	struct tensor_storage
	{
		std::string          name;
		std::vector<int64_t> shape;
		std::vector<int64_t> storage_shape;
	};

	std::string                kernel_name;
	const struct kernel_entry* ops    = nullptr; /* the kernel's registered entry points */
	void*                      kernel = nullptr; /* context returned by the kernel's init */

	/* Reserved up front and never resized afterwards: descriptors point into it. */
	std::vector<tensor_storage>            storage;
	std::vector<struct kernel_tensor_info> inputs;
	std::vector<struct kernel_tensor_info> outputs;

	/* A tensor as the CPU subgraph sees it (cpu) and as the adjacent NPU node
	 * stores it (hw). */
	struct kernel_tensor_info describe(const NpuTensorInfo& cpu, const NpuTensorInfo& hw)
	{
		tensor_storage& s = storage.emplace_back();
		s.name            = cpu.name;
		s.shape.assign(cpu.shape.begin(), cpu.shape.end());
		s.storage_shape.assign(hw.shape.begin(), hw.shape.end());

		struct kernel_tensor_info t = {};
		t.name                      = s.name.c_str();
		t.data                      = nullptr; /* set at each run */
		t.dtype                     = dtype_from(cpu.data_type);
		t.ndim                      = (int)s.shape.size();
		t.shape                     = s.shape.data();
		t.size_in_bytes             = cpu.size_in_bytes;
		t.storage_layout            = layout_from(hw.memory_layout);
		t.storage_ndim              = (int)s.storage_shape.size();
		t.storage_shape             = s.storage_shape.data();
		t.storage_size_in_bytes     = hw.size_in_bytes;
		t.xrt_bo                    = 0; /* updated at run time */
		return t;
	}
};

} // anonymous namespace

void kernel_register(struct kernel_entry* entry)
{
	entry->next = registry;
	registry    = entry;
}

bool kernel_node_activated(const std::string& node_dir)
{
	std::error_code ec;
	if (!std::filesystem::is_regular_file(sidecar_path(node_dir), ec))
		return false;

	if (check_user_config("ignore.onnx_to_cpu"))
	{
		vart_ml_log(
		    LOG_INFO,
		    "[kernel_runner] ignore.onnx_to_cpu (VAISW_IGNORE_ONNX_TO_CPU) set: ignoring %s, keeping ORT\n",
		    sidecar_path(node_dir).c_str());
		return false;
	}

	return true;
}

int kernel_init(struct kernel_context_global* kernel_context_global)
{
	kernel_context_global->reserved = nullptr;
	return vart_ml_error::SUCCESS;
}

void kernel_destroy(struct kernel_context_global) {}

int kernel_init_node(const std::string&                node_dir,
                     size_t                            batch_size,
                     const std::vector<NpuTensorInfo>& input_cpu_infos,
                     const std::vector<NpuTensorInfo>& input_hw_infos,
                     const std::vector<NpuTensorInfo>& output_cpu_infos,
                     const std::vector<NpuTensorInfo>& output_hw_infos,
                     struct kernel_context_global,
                     struct kernel_context_node* kernel_context_node)
{
	*kernel_context_node = {};

	const std::string path = sidecar_path(node_dir);
	const std::string name = kernel_name_of(path);
	if (name.empty())
		return vart_ml_log_err_msg(vart_ml_error::CONFIG_SNAPSHOT_MALFORMED,
		                           "%s: unreadable, or 'kernel' field absent or not a string.\n",
		                           path.c_str());

	const struct kernel_entry* ops = find_kernel(name);
	if (ops == nullptr)
		return vart_ml_log_err_msg(vart_ml_error::CONFIG_UNSUPPORTED_FEATURE,
		                           "Kernel '%s' requested by %s is not built into this runtime.\n",
		                           name.c_str(),
		                           path.c_str());

	if (input_hw_infos.size() != input_cpu_infos.size())
		return vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_INVALID_ARG,
		                           "Kernel '%s': %zu cpu input infos but %zu hw ones.\n",
		                           name.c_str(),
		                           input_cpu_infos.size(),
		                           input_hw_infos.size());
	if (output_hw_infos.size() != output_cpu_infos.size())
		return vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_INVALID_ARG,
		                           "Kernel '%s': %zu cpu output infos but %zu hw ones.\n",
		                           name.c_str(),
		                           output_cpu_infos.size(),
		                           output_hw_infos.size());

	vart_ml_log(LOG_DBG, "[kernel_runner] initializing kernel '%s' for %s\n", name.c_str(), node_dir.c_str());

	auto* impl = new (std::nothrow) node_impl();
	if (impl == nullptr)
		return vart_ml_error::SYSTEM_ERROR_MEM_ALLOC_FAILURE;

	impl->kernel_name = name;
	impl->ops         = ops;
	impl->storage.reserve(input_cpu_infos.size() + output_cpu_infos.size());
	for (size_t i = 0; i < input_cpu_infos.size(); i++)
		impl->inputs.push_back(impl->describe(input_cpu_infos[i], input_hw_infos[i]));
	for (size_t o = 0; o < output_cpu_infos.size(); o++)
		impl->outputs.push_back(impl->describe(output_cpu_infos[o], output_hw_infos[o]));

	int err = ops->init(node_dir.c_str(),
	                    batch_size,
	                    impl->inputs.data(),
	                    impl->inputs.size(),
	                    impl->outputs.data(),
	                    impl->outputs.size(),
	                    &impl->kernel);
	if (err != 0)
	{
		delete impl;
		return vart_ml_log_err_msg(vart_ml_error::CONFIG_UNSUPPORTED_FEATURE,
		                           "Kernel '%s' declined the node at %s (err=%d).\n",
		                           name.c_str(),
		                           node_dir.c_str(),
		                           err);
	}

	kernel_context_node->kernel_name      = impl->kernel_name.c_str();
	kernel_context_node->stage_xrt_inputs = !(ops->flags & KERNEL_FLAG_XRT_INPUTS_IN_PLACE);
	kernel_context_node->stage_outputs    = !(ops->flags & KERNEL_FLAG_OUTPUTS_IN_PLACE);
	kernel_context_node->images_apart     = (ops->flags & KERNEL_FLAG_IMAGES_APART) != 0;
	kernel_context_node->impl             = impl;
	return vart_ml_error::SUCCESS;
}

int kernel_destroy_node(struct kernel_context_node kernel_context_node)
{
	auto* impl = static_cast<node_impl*>(kernel_context_node.impl);
	if (impl == nullptr)
		return vart_ml_error::SUCCESS;

	if (impl->kernel != nullptr)
		impl->ops->release(impl->kernel);
	delete impl;
	return vart_ml_error::SUCCESS;
}

int kernel_run_inference(struct kernel_context_node kernel_context_node,
                         size_t                     batch_size,
                         void**                     inbufs,
                         void**                     outbufs,
                         bool                       inputs_xrt_bo)
{
	const auto* impl = static_cast<const node_impl*>(kernel_context_node.impl);
	if (impl == nullptr)
		return vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_INVALID_ARG,
		                           "Kernel node is not initialized.\n");

	/* Per-call copies: the node's descriptors are shared by every thread
	 * running it, so the data pointers are set on a private copy. */
	std::vector<struct kernel_tensor_info> in(impl->inputs);
	std::vector<struct kernel_tensor_info> out(impl->outputs);
	for (size_t i = 0; i < in.size(); i++)
	{
		in[i].data   = inbufs[i];
		in[i].xrt_bo = inputs_xrt_bo ? 1 : 0;
	}
	for (size_t i = 0; i < out.size(); i++)
		out[i].data = outbufs[i];

	int err = impl->ops->run(impl->kernel, batch_size, in.data(), in.size(), out.data(), out.size());
	if (err != 0)
		return vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_OPERATION_FAILURE,
		                           "Kernel '%s' failed to run (err=%d).\n",
		                           impl->kernel_name.c_str(),
		                           err);

	return vart_ml_error::SUCCESS;
}

int kernel_run_inference_images(struct kernel_context_node kernel_context_node,
                                size_t                     batch_size,
                                void* const* const*        in_images,
                                void* const* const*        out_images,
                                bool                       inputs_xrt_bo)
{
	const auto* impl = static_cast<const node_impl*>(kernel_context_node.impl);
	if (impl == nullptr)
		return vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_INVALID_ARG,
		                           "Kernel node is not initialized.\n");
	if (!(impl->ops->flags & KERNEL_FLAG_IMAGES_APART))
		return vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_INVALID_ARG,
		                           "Kernel '%s' does not take separate image buffers.\n",
		                           impl->kernel_name.c_str());

	std::vector<struct kernel_tensor_info> in(impl->inputs);
	std::vector<struct kernel_tensor_info> out(impl->outputs);
	for (size_t i = 0; i < in.size(); i++)
	{
		in[i].data   = in_images[i][0];
		in[i].images = in_images[i];
		in[i].xrt_bo = inputs_xrt_bo ? 1 : 0;
	}
	for (size_t i = 0; i < out.size(); i++)
	{
		out[i].data   = out_images[i][0];
		out[i].images = out_images[i];
	}

	int err = impl->ops->run(impl->kernel, batch_size, in.data(), in.size(), out.data(), out.size());
	if (err != 0)
		return vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_OPERATION_FAILURE,
		                           "Kernel '%s' failed to run (err=%d).\n",
		                           impl->kernel_name.c_str(),
		                           err);

	return vart_ml_error::SUCCESS;
}
