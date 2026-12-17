/**
 * @file execute.cpp
 *
 * @copyright Copyright 2025 Advanced Micro Devices Inc.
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

#include <algorithm>
#include <iterator>
#include <limits>
#include <optional>

#include "io/io.h"
#include "kernel_runner/kernel_runner.h"
#include "npu_runner/npu_runner.h"
#include "onnx_runner/onnx_runner.h"
#include "utils/stats.h"
#include "utils/vcd_stats.h"
#include "vart_ml_runner.hpp"
#include "vart_npu_tensor.hpp"
#include "vart_npu_tensor_impl.hpp" // For controlled NpuTensor implementation access via NpuTensorPrivAccess

namespace
{
struct inference_mutex_guard
{
	const uint32_t npu_ip_idx;
	const uint32_t pl_ip_idx;

	explicit inference_mutex_guard(uint32_t npu_ip_idx) : inference_mutex_guard(npu_ip_idx, npu_ip_idx) {}

	inference_mutex_guard(uint32_t npu_ip_idx, uint32_t pl_ip_idx)
	    : npu_ip_idx(npu_ip_idx), pl_ip_idx(pl_ip_idx)
	{
		// Always acquire PL before NPU when both IPs are needed.
		npu_get_inference_mutex(pl_ip_idx);
		if (npu_ip_idx != pl_ip_idx)
			npu_get_inference_mutex(npu_ip_idx);
	}

	~inference_mutex_guard()
	{
		if (npu_ip_idx != pl_ip_idx)
			npu_release_inference_mutex(npu_ip_idx);
		npu_release_inference_mutex(pl_ip_idx);
	}

	inference_mutex_guard(const inference_mutex_guard&)            = delete;
	inference_mutex_guard& operator=(const inference_mutex_guard&) = delete;
};
} // namespace

namespace vart
{
void VartMLRunner::sync_imported_buffers(const struct node_desc&                    node,
                                         const std::vector<std::vector<NpuTensor>>& tensors,
                                         TensorDirection                            direction)
{
	const bool input = direction == TensorDirection::INPUT;
	for (const auto& batch : tensors)
		for (const auto& tensor : batch)
		{
			if (tensor.get_memory_type() != MemoryType::DMA_FD)
				continue;
			const auto* impl = NpuTensorPrivAccess::get_impl(tensor);
			if (!impl->imported_buffer_)
				continue;

			if (node.execution_mode == NodeExecutionMode::NPU)
			{
				// PL outputs and direct NPU buffers do not use CPU conversion.
				if (!input && node.pl_node)
					continue;
				if (!is_arm_ops_needed(tensor))
					continue;
			}

			// Refresh mappings before CPU reads; publish outputs after CPU writes.
			if (input)
				npu_sync_buffer_from_device(impl->imported_buffer_.get());
			else
				npu_sync_buffer_to_device(impl->imported_buffer_.get());
		}
}

StatusCode VartMLRunner::execute_job(const std::vector<std::vector<NpuTensor>>& inputs,
                                     std::vector<std::vector<NpuTensor>>&       outputs,
                                     size_t                                     tid,
                                     JobHandle                                  job_handle)
{
	const size_t runner_batch_size = get_batch_size(TensorDirection::INPUT);

	// Different input/output batch counts are supported within one execution.
	// Oversized calls split both vectors using the same indices, so reject
	// unequal counts rather than silently omitting output entries.
	if ((inputs.size() > runner_batch_size || outputs.size() > runner_batch_size)
	    && inputs.size() != outputs.size())
		return StatusCode::INVALID_OUTPUT;

	if (inputs.size() > runner_batch_size)
	{
		const size_t total = inputs.size();

		for (size_t offset = 0; offset < total; offset += runner_batch_size)
		{
			size_t chunk = std::min(runner_batch_size, total - offset);

			std::vector<std::vector<NpuTensor>> chunk_inputs(inputs.begin() + offset,
			                                                 inputs.begin() + offset + chunk);
			std::vector<std::vector<NpuTensor>> chunk_outputs(outputs.begin() + offset,
			                                                  outputs.begin() + offset + chunk);

			JobHandle sub_handle;
			sub_handle.job_id = 0;
			sub_handle.status = StatusCode::SUCCESS;

			job_handle.status = execute_job(chunk_inputs, chunk_outputs, tid, sub_handle);

			for (size_t b = 0; b < chunk; b++)
				outputs[offset + b] = std::move(chunk_outputs[b]);

			if (job_handle.status != StatusCode::SUCCESS)
				break;
		}

		return job_handle.status;
	}

	struct vcd_context vcd_context = { vcd_id_, tid };

	FpgaArchitecture arch;
	npu_get_architecture(&arch);

	// Set the current run batch size
	stats_->setBatchSize(inputs.size());

	// Set the inputs/outputs shape and data type for the graph
	if (stats_->isFirstRun())
	{
		std::vector<std::vector<uint>> in_shape;
		std::vector<std::string>       in_data_type;
		for (auto& input : inputs.front())
		{
			in_shape.push_back(input.get_info().shape);
			in_data_type.push_back(std::string(to_string(input.get_info().data_type)));
		}

		std::vector<std::vector<uint>> out_shape;
		std::vector<std::string>       out_data_type;
		for (auto& output : outputs.front())
		{
			out_shape.push_back(output.get_info().shape);
			out_data_type.push_back(std::string(to_string(output.get_info().data_type)));
		}

		// Set global stats' shapes.
		stats_->setInputDims(stats_->get_hash(), in_shape);
		stats_->setOutputDims(stats_->get_hash(), out_shape);
		// Set global stats' data types.
		stats_->setInputDataType(stats_->get_hash(), in_data_type);
		stats_->setOutputDataType(stats_->get_hash(), out_data_type);
	}

	stats_->start_step(stats_->get_hash(), EmbeddedStats::WHOLEGRAPH);
	vcd_event(vcd_context, EXECUTE, 1);

	assert(tid < internal_buffers_.size());
	std::map<std::string, std::vector<void*>>& internal_buffers = internal_buffers_[tid];

	// Iterate through nodes and execute them.
	for (const auto& [execution_order, node] : nodes_)
	{
		// DIRECT links preserve the caller's tensor order. Single-frame models still
		// need private metadata for the execution-only packed override.
		const bool use_inputs_directly  = batchSize_ != 1 && node.link_mode_in == NodeExtLinkMode::DIRECT;
		const bool use_outputs_directly = batchSize_ != 1 && node.link_mode_out == NodeExtLinkMode::DIRECT;

		std::vector<std::vector<NpuTensor>> node_inputs;
		if (!use_inputs_directly)
			node_inputs.resize(
			    ((execution_order == 0) || (get_batch_size(TensorDirection::INPUT) > inputs.size()))
			        ? inputs.size()
			        : get_batch_size(TensorDirection::INPUT));

		std::vector<std::vector<NpuTensor>> node_outputs;
		if (!use_outputs_directly)
			node_outputs.resize(((execution_order == nodes_.size() - 1)
			                     || (get_batch_size(TensorDirection::INPUT) > outputs.size()))
			                        ? outputs.size()
			                        : get_batch_size(TensorDirection::INPUT));

		if (node.link_mode_in == NodeExtLinkMode::DIRECT)
		{
			for (size_t b = 0; b < node_inputs.size(); b++)
				for (size_t in_idx = 0; in_idx < node.input_count; in_idx++)
				{
					node_inputs[b].push_back(
					    NpuTensorPrivAccess::copy_for_execution(inputs[b][in_idx], batchSize_ == 1));
				}
		}
		else if (node.link_mode_in == NodeExtLinkMode::COPY_PTRS)
		{
			for (size_t in_idx = 0; in_idx < node.input_count; in_idx++)
			{
				TensorDirectionPriv input_tensor_dir = tensors_.at(node.input_tensors_name[in_idx]).first;
				size_t              input_tensor_idx = tensors_.at(node.input_tensors_name[in_idx]).second;

				const NpuTensorInfo* input_tensor;
				if (input_tensor_dir == TensorDirectionPriv::INPUT)
				{
					input_tensor = &cpu_input_tensors_[input_tensor_idx];

					for (size_t b = 0; b < node_inputs.size(); b++)
						for (size_t i = 0; i < inputs[b].size(); i++)
							if (input_tensor->name == inputs[b][i].get_info().name)
							{
								node_inputs[b].push_back(
								    NpuTensorPrivAccess::copy_for_execution(inputs[b][i], batchSize_ == 1));
							}
				}
				else if (input_tensor_dir == TensorDirectionPriv::OUTPUT)
				{
					input_tensor = &cpu_output_tensors_[input_tensor_idx];

					for (size_t b = 0; b < node_inputs.size(); b++)
						for (size_t i = 0; i < outputs[b].size(); i++)
							if (input_tensor->name == outputs[b][i].get_info().name)
							{
								node_inputs[b].push_back(
								    NpuTensorPrivAccess::copy_for_execution(outputs[b][i], batchSize_ == 1));
							}
				}
				else
				{
					input_tensor = &hw_internal_tensors_[input_tensor_idx];

					for (size_t b = 0; b < node_inputs.size(); b++)
					{
						node_inputs[b].push_back(vart::NpuTensor(*input_tensor,
						                                         internal_buffers[input_tensor->name][b],
						                                         vart::MemoryType::XRT_BO));

						if (input_tensor->allocation_size_in_bytes
						        == cpu_internal_tensors_[input_tensor_idx].allocation_size_in_bytes
						    && npu_is_xrt_en()
						    && (arch == FpgaArchitecture::AIEML_V1C || arch == FpgaArchitecture::AIEML_V2A)
						    && node_inputs.size() == batchSize_)
							NpuTensorPrivAccess::get_impl(node_inputs[b][in_idx])->is_packed_ = true;
					}
				}
			}
		}

		if ((node.link_mode_out == NodeExtLinkMode::DIRECT) || node.pl_node)
		{
			for (size_t b = 0; b < node_outputs.size(); b++)
				for (size_t out_idx = 0; out_idx < node.output_count; out_idx++)
				{
					node_outputs[b].push_back(
					    NpuTensorPrivAccess::copy_for_execution(outputs[b][out_idx], batchSize_ == 1));
				}
		}
		else
		{
			// If node outputs are internal or node is in COPY_BUFS link mode, set IOs to tensor's buffers.
			for (size_t out_idx = 0; out_idx < node.output_count; out_idx++)
			{
				TensorDirectionPriv output_tensor_dir = tensors_.at(node.output_tensors_name[out_idx]).first;
				size_t              output_tensor_idx = tensors_.at(node.output_tensors_name[out_idx]).second;

				const NpuTensorInfo* output_tensor;
				if (output_tensor_dir == TensorDirectionPriv::OUTPUT)
				{
					output_tensor = &cpu_output_tensors_[output_tensor_idx];

					for (size_t b = 0; b < node_outputs.size(); b++)
						for (size_t i = 0; i < outputs[b].size(); i++)
							if (output_tensor->name == outputs[b][i].get_info().name)
							{
								node_outputs[b].push_back(
								    NpuTensorPrivAccess::copy_for_execution(outputs[b][i], batchSize_ == 1));
							}
				}
				else if (output_tensor_dir == TensorDirectionPriv::INTERNAL)
				{
					output_tensor = &hw_internal_tensors_[output_tensor_idx];

					for (size_t b = 0; b < node_outputs.size(); b++)
					{
						node_outputs[b].push_back(vart::NpuTensor(*output_tensor,
						                                          internal_buffers[output_tensor->name][b],
						                                          vart::MemoryType::XRT_BO));

						if (output_tensor->allocation_size_in_bytes
						        == cpu_internal_tensors_[output_tensor_idx].allocation_size_in_bytes
						    && npu_is_xrt_en()
						    && (arch == FpgaArchitecture::AIEML_V1C || arch == FpgaArchitecture::AIEML_V2A)
						    && node_outputs.size() == batchSize_)
							NpuTensorPrivAccess::get_impl(node_outputs[b][out_idx])->is_packed_ = true;
					}
				}
			}
		}

		const auto& execution_inputs  = use_inputs_directly ? inputs : node_inputs;
		auto&       execution_outputs = use_outputs_directly ? outputs : node_outputs;

		sync_imported_buffers(node, execution_inputs, TensorDirection::INPUT);

		switch (node.execution_mode)
		{
		case NodeExecutionMode::NPU:
			job_handle.status = to_status_code(execute_npu(node, execution_inputs, execution_outputs, tid));
			break;

		case NodeExecutionMode::ONNX:
			job_handle.status = to_status_code(execute_onnx(node, execution_inputs, execution_outputs, tid));
			break;

		case NodeExecutionMode::CPU:
			job_handle.status = to_status_code(execute_cpu(node, execution_inputs, execution_outputs, tid));
			break;
		}

		if (job_handle.status != StatusCode::SUCCESS)
			break;
		sync_imported_buffers(node, execution_outputs, TensorDirection::OUTPUT);
	}

	// If the execution failed, don't notify the stats so that this run's stats won't be considered.
	if (job_handle.status == StatusCode::SUCCESS)
	{
		vcd_event(vcd_context, EXECUTE, 0);
		stats_->stop_step(stats_->get_hash(), EmbeddedStats::WHOLEGRAPH);
	}

	return job_handle.status;
}

StatusCode
VartMLRunner::validate_user_tensors(const std::vector<std::vector<NpuTensor>>& inputs,
                                    const std::vector<std::vector<NpuTensor>>& outputs) const noexcept
{
	if (inputs.empty())
		return StatusCode::INVALID_INPUT;
	if (outputs.empty())
		return StatusCode::INVALID_OUTPUT;

	auto valid_batch = [this](const std::vector<NpuTensor>& batch, TensorDirection direction) {
		const auto& cpu = get_tensors_info(direction, TensorType::CPU);
		const auto& hw  = get_tensors_info(direction, TensorType::HW);
		// CPU and HW metadata describe the same logical tensors, with different representations.
		// Each batch must contain one tensor per model input or output.
		if (batch.size() != cpu.size())
			return false;

		for (size_t i = 0; i < batch.size(); i++)
		{
			// Reject empty or moved-from tensors and tensors without a buffer.
			const auto* impl = NpuTensorPrivAccess::get_impl(batch[i]);
			if (impl == nullptr || !impl->buffer_)
				return false;
			// Inputs may be read-only, but inference must be able to write outputs.
			if (direction == TensorDirection::OUTPUT && impl->is_const_buffer_)
				return false;

			const auto& info = impl->info_;
			if (info.tensor_type != TensorType::CPU && info.tensor_type != TensorType::HW)
				return false;
			// Match each tensor against its CPU or HW metadata in the documented order.
			const auto& expected = info.tensor_type == TensorType::CPU ? cpu : hw;
			if (i >= expected.size() || info.name != expected[i].name || info.direction != direction)
				return false;
			// HW tensors are used directly, without ARM conversion or padding.
			if (info.tensor_type == TensorType::HW
			    && info.allocation_size_in_bytes < expected[i].allocation_size_in_bytes)
				return false;
		}
		return true;
	};

	for (const auto& batch : inputs)
		if (!valid_batch(batch, TensorDirection::INPUT))
			return StatusCode::INVALID_INPUT;
	for (const auto& batch : outputs)
		if (!valid_batch(batch, TensorDirection::OUTPUT))
			return StatusCode::INVALID_OUTPUT;
	return StatusCode::SUCCESS;
}

size_t VartMLRunner::acquire_execution_context(ssize_t requested)
{
	// Protect selection and reservation so two callers cannot claim the same context.
	std::unique_lock<std::mutex> lock(execution_context_mutex_);
	// Synchronous calls pass -1 to request any free context.
	// Async workers pass their assigned context ID.
	const bool any_context = requested == -1;
	if (execution_context_in_use_.empty() || requested < -1
	    || (!any_context && static_cast<size_t>(requested) >= execution_context_in_use_.size()))
		throw std::runtime_error("Invalid execution context");

	size_t tid = any_context ? 0 : static_cast<size_t>(requested);

	// wait() releases the mutex while sleeping, then reacquires it and rechecks
	// the predicate after each wake-up. It returns with the mutex still locked.
	execution_context_cv_.wait(lock, [&] {
		if (!any_context)
			return execution_context_in_use_[tid] == 0;
		return std::find(execution_context_in_use_.begin(), execution_context_in_use_.end(), uint8_t{ 0 })
		       != execution_context_in_use_.end();
	});

	if (any_context)
	{
		// A free entry exists because the predicate succeeded under this same lock.
		const auto available =
		    std::find(execution_context_in_use_.begin(), execution_context_in_use_.end(), uint8_t{ 0 });
		// Convert the iterator to a context index; distance returns a signed type.
		tid = static_cast<size_t>(std::distance(execution_context_in_use_.begin(), available));
	}

	// Reserve before unlocking. The mutex is released on return, allowing
	// other callers to acquire different contexts while this one executes.
	execution_context_in_use_[tid] = 1;
	return tid;
}

void VartMLRunner::release_execution_context(size_t tid)
{
	{
		std::lock_guard<std::mutex> lock(execution_context_mutex_);
		execution_context_in_use_[tid] = 0;
	}
	// Wake all callers: workers may be waiting for different context IDs,
	// so notifying only one could wake a worker whose context is still occupied.
	execution_context_cv_.notify_all();
}

StatusCode VartMLRunner::execute_job_safe(const std::vector<std::vector<NpuTensor>>& inputs,
                                          std::vector<std::vector<NpuTensor>>&       outputs,
                                          ssize_t                                    requested,
                                          JobHandle                                  job_handle) noexcept
{
	try
	{
		// Workers claim their assigned context; synchronous callers request any free context.
		// The guard releases the context when this block ends or execution throws,
		// before notify_completion() can invoke a callback that submits more work.
		execution_context_guard context(*this, requested);
		job_handle.status = execute_job(inputs, outputs, context.tid, job_handle);
	}
	catch (const std::bad_alloc&)
	{
		job_handle.status = StatusCode::OUT_OF_MEMORY;
	}
	catch (const std::exception& e)
	{
		vart_ml_log_err_msg(vart_ml_error::DEVICE_JOB_EXCEPTION,
		                    "Execution exception for job_id = %u: %s.\n",
		                    job_handle.job_id,
		                    e.what());
		job_handle.status = StatusCode::RUNTIME_ERROR;
	}
	catch (...)
	{
		vart_ml_log_err_msg(vart_ml_error::DEVICE_JOB_EXCEPTION,
		                    "Unknown execution exception for job_id = %u.\n",
		                    job_handle.job_id);
		job_handle.status = StatusCode::RUNTIME_ERROR;
	}

	// Publish completion once, including failures and jobs split into smaller batches.
	// A callback may destroy this runner; do not access members after notification.
	if (job_handle.job_id != 0)
		notify_completion(job_handle);
	return job_handle.status;
}

StatusCode VartMLRunner::execute(const std::vector<std::vector<NpuTensor>>& inputs,
                                 std::vector<std::vector<NpuTensor>>&       outputs) noexcept
{
	const auto validation = validate_user_tensors(inputs, outputs);
	if (validation != StatusCode::SUCCESS)
		return validation;

	JobHandle job_handle;
	job_handle.job_id = 0;
	job_handle.status = StatusCode::SUCCESS;

	return execute_job_safe(inputs, outputs, -1, job_handle);
}

JobHandle VartMLRunner::execute_async(const std::vector<std::vector<NpuTensor>>& inputs,
                                      std::vector<std::vector<NpuTensor>>&       outputs) noexcept
{
	return submit_async(inputs, outputs, nullptr);
}

JobHandle VartMLRunner::submit_async(const std::vector<std::vector<NpuTensor>>& inputs,
                                     std::vector<std::vector<NpuTensor>>&       outputs,
                                     const ExecuteAsyncCallback&                cb) noexcept
{
	uint32_t job_id  = 0;
	auto     failure = StatusCode::RUNTIME_ERROR;
	try
	{
		const auto validation = validate_user_tensors(inputs, outputs);
		if (validation != StatusCode::SUCCESS)
			return { validation, 0 };

		job_id = allocate_job_id(cb);
		if (job_id == 0)
			return { StatusCode::RESOURCE_UNAVAILABLE, 0 };

		JobHandle handle{ StatusCode::SUCCESS, job_id };
		auto      work = std::make_unique<tpool_work_t>(tpool_work_t{ inputs, outputs, handle, nullptr });

		std::call_once(tpool_fill_once_, [this] { tpool_fill(); });

		auto& tpool = thread_pool_;
		{
			std::lock_guard<std::mutex> lock(tpool->queue_lock);
			if (tpool->shutdown)
			{
				delete_job_slot(job_id);
				return { StatusCode::RESOURCE_UNAVAILABLE, 0 };
			}
			if (tpool->current_queue_size == 0)
				tpool->queue_head = tpool->queue_tail = work.get();
			else
			{
				tpool->queue_tail->next = work.get();
				tpool->queue_tail       = work.get();
			}
			tpool->current_queue_size++;
			work.release(); // Ownership transfers to the queue after linking succeeds.
		}
		tpool->cond_var.notify_one();
		return handle;
	}
	catch (const std::bad_alloc&)
	{
		failure = StatusCode::OUT_OF_MEMORY;
	}
	catch (const std::exception& e)
	{
		vart_ml_log_err_msg(vart_ml_error::DEVICE_JOB_EXCEPTION, "Async submission failed: %s.\n", e.what());
	}
	catch (...)
	{
		vart_ml_log_err_msg(vart_ml_error::DEVICE_JOB_EXCEPTION,
		                    "Unknown exception during async submission.\n");
	}

	if (job_id != 0)
		delete_job_slot(job_id);
	return { failure, 0 };
}

StatusCode VartMLRunner::wait(const JobHandle& job_handle, std::chrono::milliseconds timeout) noexcept
{
	auto ret = StatusCode::INVALID_JOB_ID;
	auto job = claim_job_slot(job_handle.job_id, ret);
	if (job == nullptr)
		return ret;
	try
	{
		if (job->future.wait_for(timeout) == std::future_status::timeout)
		{
			release_job_waiter(job_handle.job_id);
			return StatusCode::JOB_PENDING;
		}

		ret = job->future.get();
	}
	catch (std::exception& e)
	{
		delete_job_slot(job_handle.job_id);

		return to_status_code(vart_ml_log_err_msg(vart_ml_error::DEVICE_JOB_EXCEPTION,
		                                          "Exceptions job_id = %u, what = %s.\n",
		                                          job_handle.job_id,
		                                          e.what()));
	}

	delete_job_slot(job_handle.job_id);

	return ret;
}

JobHandle VartMLRunner::execute_async(const std::vector<std::vector<NpuTensor>>& inputs,
                                      std::vector<std::vector<NpuTensor>>&       outputs,
                                      ExecuteAsyncCallback                       cb) noexcept
{
	return submit_async(inputs, outputs, cb);
}

int VartMLRunner::execute_npu(const struct node_desc&                    node,
                              const std::vector<std::vector<NpuTensor>>& inputs,
                              std::vector<std::vector<NpuTensor>>&       outputs,
                              size_t                                     tid)
{
	int                err;
	npu_snapshot_t*    snapshot    = (npu_snapshot_t*)node.context_ptr;
	FpgaArchitecture   arch        = snapshot->arch;
	struct vcd_context vcd_context = { vcd_id_, tid };

	err = stats_->start_step(node.hash, EmbeddedStats::VART_FULL);
	if (err)
		return err;
	vcd_event(vcd_context, NPU_EXECUTE, 1);

	// [nb_sys][nb_input/nb_output (V1 and V2) or nbuf_size (AIEML_V1C)]
	std::vector<std::vector<uint64_t>> nbuf = node.nbuf[tid];

	err = stats_->start_step(node.hash, EmbeddedStats::UPLOAD);
	if (err)
		return err;
	vcd_event(vcd_context, NPU_UPLOAD, 1);

	bool skip_upload = true;
	for (size_t b = 0; b < batchSize_; b++)
	{
		for (size_t i = 0; i < npu_get_nbinputs(snapshot); i++)
		{
			size_t sys_idx  = b / (snapshot->inputs[i].batch_size_per_core * nb_cores_per_system_);
			size_t core_idx = (b / snapshot->inputs[i].batch_size_per_core) % nb_cores_per_system_;
			if (b < inputs.size())
			{
				uint64_t phy_addr;
				if (!is_arm_ops_needed(inputs[b][i], phy_addr))
				{
					if (arch == FpgaArchitecture::AIEML_V1C || arch == FpgaArchitecture::AIEML_V2A)
						nbuf[0][snapshot->inputs[i].nbuf_idx[0][b]] =
						    npu_get_nbuff_conf_val_from_phy(phy_addr);
					// Else, if this sample sits at the beginning of the batch of a new core then configure
					// nbuf reg
					else if (b % snapshot->inputs[i].batch_size_per_core == 0)
					{
						nbuf[sys_idx][snapshot->inputs[i].nbuf_idx[sys_idx][core_idx]] =
						    npu_get_nbuff_conf_val_from_phy(phy_addr);
					}
				}
				else if (inputs[b][i].get_virtual_address())
				{
					skip_upload = false;

					struct addr ddr_addr;
					if (arch == FpgaArchitecture::AIEML_V1C || arch == FpgaArchitecture::AIEML_V2A)
						ddr_addr = node.input_ddr_addrs[tid][0][0][i][b];
					else
						ddr_addr = node.input_ddr_addrs[tid][sys_idx][core_idx][i]
						                               [b % snapshot->inputs[i].batch_size_per_core];

					err = execute_arm_ops_in(
					    node, arm_ops_.at(inputs[b][i].get_info().name), inputs[b][i], i, tid, ddr_addr);
					if (err)
						return err;
				}
				else
				{
					return vart_ml_log_err_msg(vart_ml_error::CONFIG_BAD_ARGUMENT,
					                           "Input tensor '%s' in batch %zu has no virtual address for "
					                           "CPU upload or conversion.\n",
					                           inputs[b][i].get_info().name.c_str(),
					                           b);
				}
			}
		}
	}
	vcd_event(vcd_context, NPU_UPLOAD, 0);

	if (!skip_upload)
	{
		err = stats_->stop_step(node.hash, EmbeddedStats::UPLOAD);
		if (err)
			return err;
	}

	bool                                 skip_download = true;
	const bool                           has_pl        = npu_has_pl(snapshot);
	std::optional<inference_mutex_guard> inference_lock;
	if (has_pl)
	{
		uint32_t pl_ip_idx;
		err = npu_get_ip_from_timestamp(snapshot->pl_timestamp, &pl_ip_idx);
		if (err)
			return err;

		vcd_event(vcd_context, NPU_INFERENCE_WAIT_MUTEX, 1);
		inference_lock.emplace(snapshot->ip_idx, pl_ip_idx);
		vcd_event(vcd_context, NPU_INFERENCE_WAIT_MUTEX, 0);

		for (const auto& pl : snapshot->pl)
			for (const auto& [idx, addr] : pl.second.pl_nbuf_addr)
				nbuf[0][idx] = addr;

		for (size_t i = 0; i < node.output_count; i++)
		{
			const std::string& out_name = outputs[0][i].get_info().name;
			err                         = npu_set_pl_info(snapshot, out_name);
			if (err)
				return err;

			for (size_t b = 0; b < batchSize_; b++)
			{
				void* pl_output = nullptr;
				if (b < outputs.size() && NpuTensorPrivAccess::has_ddr_backing(outputs[b][i]))
					pl_output = outputs[b][i].get_virtual_address();

				// CPU outputs and missing frames use the snapshot's fallback buffers.
				err = npu_set_pl_addr(snapshot, out_name, b, pl_output);
				if (err)
					return err;
			}
		}
	}
	else
	{
		/* Output initialization */
		for (size_t b = 0; b < batchSize_; b++)
		{
			for (size_t i = 0; i < npu_get_nboutputs(snapshot); i++)
			{
				size_t sys_idx  = b / (snapshot->outputs[i].batch_size_per_core * nb_cores_per_system_);
				size_t core_idx = (b / snapshot->outputs[i].batch_size_per_core) % nb_cores_per_system_;
				if (b < outputs.size())
				{
					uint64_t phy_addr;
					if (!is_arm_ops_needed(outputs[b][i], phy_addr))
					{
						if (arch == FpgaArchitecture::AIEML_V1C || arch == FpgaArchitecture::AIEML_V2A)
							nbuf[0][snapshot->outputs[i].nbuf_idx[0][b]] =
							    npu_get_nbuff_conf_val_from_phy(phy_addr);
						else if (b % snapshot->outputs[i].batch_size_per_core == 0)
						{
							nbuf[sys_idx][snapshot->outputs[i].nbuf_idx[sys_idx][core_idx]] =
							    npu_get_nbuff_conf_val_from_phy(phy_addr);
						}
					}
					else if (outputs[b][i].get_virtual_address())
						skip_download = false;
					else
					{
						return vart_ml_log_err_msg(vart_ml_error::CONFIG_BAD_ARGUMENT,
						                           "Output tensor '%s' in batch %zu has no virtual address "
						                           "for CPU download or conversion.\n",
						                           outputs[b][i].get_info().name.c_str(),
						                           b);
					}
				}
			}
		}
	}

	if (!has_pl)
	{
		vcd_event(vcd_context, NPU_INFERENCE_WAIT_MUTEX, 1);
		inference_lock.emplace(snapshot->ip_idx);
		vcd_event(vcd_context, NPU_INFERENCE_WAIT_MUTEX, 0);
	}

	vcd_event(vcd_context, NPU_SET_NBUFF_ADDR, 1);
	err = npu_set_nbuff_addr(snapshot, nbuf);
	vcd_event(vcd_context, NPU_SET_NBUFF_ADDR, 0);
	if (err)
		return err;

	err = stats_->start_step(node.hash, EmbeddedStats::INFERENCE);
	if (err)
		return err;

	vcd_event(vcd_context, NPU_INFERENCE_START, 1);
	err = npu_start_inference(snapshot, vcd_context);
	vcd_event(vcd_context, NPU_INFERENCE_START, 0);
	if (err)
		return err;

	vcd_event(vcd_context, NPU_INFERENCE_WAIT, 1);
	err = npu_wait_for_inference(snapshot);
	vcd_event(vcd_context, NPU_INFERENCE_WAIT, 0);
	if (err)
		return err;

	struct timespec precise_time;
	err = npu_read_preciseTimer(snapshot->ip_idx, &precise_time);
	if (err)
		return err;

	err = stats_->set_step(node.hash, EmbeddedStats::INFERENCE, precise_time);
	if (err)
		return err;

	// PL must retain both IP locks until fallback output readback completes.
	if (!has_pl)
		inference_lock.reset();

	err = stats_->start_step(node.hash, EmbeddedStats::DOWNLOAD);
	if (err)
		return err;

	if (has_pl)
	{
		for (size_t b = 0; b < outputs.size(); b++)
			for (size_t i = 0; i < outputs[b].size(); i++)
			{
				if (!NpuTensorPrivAccess::has_ddr_backing(outputs[b][i])
				    || outputs[b][i].get_physical_address() == 0)
				{
					const auto& pl_info = snapshot->pl.at(outputs[b][i].get_info().name);
					int         err     = npu_read_ddr(pl_info.pl_ddr_addrs[b],
                                           (uint8_t*)outputs[b][i].get_virtual_address(),
                                           pl_info.pl_buff_nbytes);
					if (err)
						return err;

					skip_download = false;
				}
			}
		inference_lock.reset();
	}
	else
	{
		if (!skip_download)
		{
			err = stats_->start_step(node.hash, EmbeddedStats::DOWNLOAD);
			if (err)
				return err;

			vcd_event(vcd_context, NPU_DOWNLOAD, 1);
			for (size_t b = 0; b < batchSize_; b++)
			{
				for (size_t i = 0; i < npu_get_nboutputs(snapshot); i++)
				{
					size_t sys_idx  = b / (snapshot->outputs[i].batch_size_per_core * nb_cores_per_system_);
					size_t core_idx = (b / snapshot->outputs[i].batch_size_per_core) % nb_cores_per_system_;

					if (b < outputs.size() && outputs[b][i].get_virtual_address()
					    && is_arm_ops_needed(outputs[b][i]))
					{
						struct addr ddr_addr;
						if (arch == FpgaArchitecture::AIEML_V1C || arch == FpgaArchitecture::AIEML_V2A)
							ddr_addr = node.output_ddr_addrs[tid][0][0][i][b];
						else
							ddr_addr = node.output_ddr_addrs[tid][sys_idx][core_idx][i]
							                                [b % snapshot->outputs[i].batch_size_per_core];

						err = execute_arm_ops_out(node,
						                          arm_ops_.at(outputs[b][i].get_info().name),
						                          outputs[b][i],
						                          i,
						                          tid,
						                          ddr_addr);
						if (err)
							return err;
					}
				}
			}
			vcd_event(vcd_context, NPU_DOWNLOAD, 0);
		}
	}

	if (!skip_download)
	{
		err = stats_->stop_step(node.hash, EmbeddedStats::DOWNLOAD);
		if (err)
			return err;
	}

	vcd_event(vcd_context, NPU_EXECUTE, 0);
	return stats_->stop_step(node.hash, EmbeddedStats::VART_FULL);
}

static bool uses_mapped_ddr(const NpuTensor& tensor)
{
	return NpuTensorPrivAccess::has_ddr_backing(tensor) && npu_is_embedded() && !npu_is_xrt_en();
}

static int copy_staged_input(const NpuTensor& tensor, uint8_t* dst, size_t size)
{
	const void* src = tensor.get_virtual_address();
	if (uses_mapped_ddr(tensor))
	{
		const size_t allocation = tensor.get_info().allocation_size_in_bytes;
		if (size > allocation || size > UINT32_MAX)
			return vart_ml_error::CONFIG_BAD_ARGUMENT;
		if (size == 0)
			return vart_ml_error::SUCCESS;

		struct addr address{};
		address.ddr_vaddr       = const_cast<void*>(src);
		address.allocation_size = allocation;
		return npu_read_ddr(address, dst, static_cast<uint32_t>(size));
	}
	memcpy(dst, src, size);
	return vart_ml_error::SUCCESS;
}

static int copy_staged_output(NpuTensor& tensor, const uint8_t* src, size_t size)
{
	const size_t allocation = tensor.get_info().allocation_size_in_bytes;
	if (size > allocation)
		return vart_ml_error::CONFIG_BAD_ARGUMENT;
	void* dst = tensor.get_virtual_address();
	if (uses_mapped_ddr(tensor))
	{
		if (size > UINT32_MAX)
			return vart_ml_error::CONFIG_BAD_ARGUMENT;
		if (size == 0)
			return vart_ml_error::SUCCESS;

		struct addr address{};
		address.ddr_vaddr       = dst;
		address.phy_addr        = tensor.get_physical_address();
		address.allocation_size = allocation;
		return npu_write_ddr(address, src, static_cast<uint32_t>(size));
	}
	memcpy(dst, src, size);
	return vart_ml_error::SUCCESS;
}

int VartMLRunner::execute_onnx(const struct node_desc&                    node,
                               const std::vector<std::vector<NpuTensor>>& inputs,
                               std::vector<std::vector<NpuTensor>>&       outputs,
                               size_t                                     tid)
{
	struct vcd_context vcd_context = { vcd_id_, tid };

	vcd_event(vcd_context, ONNX_RUN, 1);
	stats_->startSubGraph(node.hash);

	auto finish = [&](int err) {
		stats_->stopSubGraph(node.hash);
		vcd_event(vcd_context, ONNX_RUN, 0);
		return err;
	};

	// ONNX tensors are dense: a contiguous allocation is only usable as a
	// whole batch when there is no allocation padding between frames.
	auto packed_without_gap = [](const NpuTensorPriv* tensor) {
		const auto& info = tensor->info_;
		return tensor->is_packed_ && info.size_in_bytes == info.allocation_size_in_bytes;
	};

	// Check copy spans before ONNX runs or shape arrays are allocated. Staging
	// holds batchSize_ frames; each temporary buffer holds one frame sized for
	// the larger of its CPU and HW representations.
	auto valid_copy_sizes = [this, &packed_without_gap](const std::vector<std::vector<NpuTensor>>& tensors,
	                                                    const std::vector<onnx_buffer>&            staging,
	                                                    const std::vector<onnx_buffer>&            temporary,
	                                                    size_t                                     count) {
		if (tensors.empty() || tensors.size() > batchSize_)
			return false;

		for (size_t i = 0; i < count; i++)
		{
			const size_t frame_capacity = temporary[i].capacity;
			if (frame_capacity > staging[i].capacity / batchSize_)
				return false;

			const auto*  first_frame_tensor = NpuTensorPrivAccess::get_impl(tensors[0][i]);
			const size_t copy_bytes         = first_frame_tensor->info_.size_in_bytes;
			if (copy_bytes > frame_capacity)
				return false;
			if (packed_without_gap(first_frame_tensor))
				continue;
			if (get_data_type_size(first_frame_tensor->info_.data_type) == 0)
				return false;

			for (const auto& batch : tensors)
			{
				const auto& tensor = batch[i];
				// Every frame is copied using the first frame's logical byte size.
				if (tensor.get_info().allocation_size_in_bytes < copy_bytes)
					return false;
			}
		}
		return true;
	};

	if (!valid_copy_sizes(inputs, node.onnx_staging_inputs[tid], node.onnx_tmp_inputs[tid], node.input_count)
	    || !valid_copy_sizes(
	        outputs, node.onnx_staging_outputs[tid], node.onnx_tmp_outputs[tid], node.output_count))
		return vart_ml_error::CONFIG_BAD_ARGUMENT;

	std::vector<onnx_buffer> onnx_inputs(node.input_count);
	std::vector<onnx_buffer> onnx_outputs = node.onnx_staging_outputs[tid];

	// Outputs use the runner-owned staging capacity unless passed directly.
	// Input capacities below cover the data supplied by the caller; a larger
	// staging allocation must not hide an undersized native input.

	std::vector<const NpuTensorPriv*> input_tensor_priv(node.input_count);
	std::vector<const NpuTensorPriv*> output_tensor_priv(node.output_count);

	for (size_t i = 0; i < node.input_count; i++)
	{
		input_tensor_priv[i] = NpuTensorPrivAccess::get_impl(inputs[0][i]);

		// Packed DDR frames can still be registered as separate, bounded views.
		const bool packed = packed_without_gap(input_tensor_priv[i]);
		if (packed && !uses_mapped_ddr(inputs[0][i]))
		{
			size_t buf_size         = inputs[0][i].get_info().allocation_size_in_bytes * batchSize_;
			onnx_inputs[i].capacity = buf_size;

			// It is faster to copy the batch from DDR than letting OnnxRuntime access it.
			// XXX: This should be fixed when there will be cacheable area for IO.
			if (NpuTensorPrivAccess::has_ddr_backing(inputs[0][i]))
			{
				onnx_inputs[i].data = node.onnx_staging_inputs[tid][i].data;
				memcpy((uint8_t*)onnx_inputs[i].data, (uint8_t*)inputs[0][i].get_virtual_address(), buf_size);
			}
			else
			{
				onnx_inputs[i].data = (void*)inputs[0][i].get_virtual_address();
			}

			if (check_user_config("debug.dump_IOs"))
			{
				char in_out[] = "in";
				dump_data(node.name, in_out, i, onnx_inputs[i].data, buf_size);
			}
		}
		else
		{
			const size_t buf_size = inputs[0][i].get_info().size_in_bytes;

			onnx_inputs[i].data     = node.onnx_staging_inputs[tid][i].data;
			onnx_inputs[i].capacity = buf_size * batchSize_;

			auto* dst = static_cast<uint8_t*>(onnx_inputs[i].data);
			for (size_t b = 0; b < inputs.size(); b++)
			{
				const int err = copy_staged_input(inputs[b][i], dst + b * buf_size, buf_size);
				if (err)
					return finish(err);
			}

			if (check_user_config("debug.dump_IOs"))
			{
				char in_out[] = "in";
				dump_data(node.name, in_out, i, onnx_inputs[i].data, buf_size * batchSize_);
			}
		}
	}

	// If there are output buffers in DDR, use a staging buffer. This is done to avoid unaligned accesses in
	// DDR.
	// XXX: This should be fixed when there will be cacheable area for IO.
	for (size_t i = 0; i < node.output_count; i++)
	{
		output_tensor_priv[i] = NpuTensorPrivAccess::get_impl(outputs[0][i]);

		if (packed_without_gap(output_tensor_priv[i]))
		{
			// It is faster to copy the batch from DDR than letting OnnxRuntime access it.
			// XXX: This should be fixed when there will be cacheable area for IO.
			if (NpuTensorPrivAccess::has_ddr_backing(outputs[0][i]))
				onnx_outputs[i].data = node.onnx_staging_outputs[tid][i].data;
			else
			{
				onnx_outputs[i].data     = outputs[0][i].get_virtual_address();
				onnx_outputs[i].capacity = outputs[0][i].get_info().allocation_size_in_bytes * batchSize_;
			}
		}
		else
			onnx_outputs[i].data = node.onnx_staging_outputs[tid][i].data;
	}

	// Own the converted dimensions so partial construction is safe on exceptions.
	// The vectors keep every shape alive until ONNX inference returns.
	std::vector<std::vector<int64_t>> input_shapes;

	if (((struct onnx_context_node*)node.context_ptr)->variable_dim_in)
	{
		input_shapes.resize(node.input_count);
		for (size_t i = 0; i < node.input_count; i++)
		{
			const auto& shape = get_tensor_info_by_name(node.input_tensors_name[i], TensorType::CPU).shape;
			input_shapes[i].assign(shape.begin(), shape.end());
		}
	}

	std::vector<std::vector<int64_t>> output_shapes;

	if (((struct onnx_context_node*)node.context_ptr)->variable_dim_out)
	{
		output_shapes.resize(node.output_count);
		for (size_t i = 0; i < node.output_count; i++)
		{
			const auto& shape = get_tensor_info_by_name(node.output_tensors_name[i], TensorType::CPU).shape;
			output_shapes[i].assign(shape.begin(), shape.end());
		}
	}

	int err = onnx_run_inference(*(struct onnx_context_node*)node.context_ptr,
	                             ((struct onnx_context_global*)onnx_context_global_)->memory_info,
	                             nullptr,
	                             input_shapes,
	                             onnx_inputs,
	                             nullptr,
	                             output_shapes,
	                             onnx_outputs);

	// Failed inference may leave stale or incomplete data in staging.
	if (err == vart_ml_error::SUCCESS)
	{
		// Copy back data from staging buffers to output tensors.
		for (size_t i = 0; i < node.output_count; i++)
		{
			const bool packed     = packed_without_gap(output_tensor_priv[i]);
			const bool mapped_ddr = uses_mapped_ddr(outputs[0][i]);
			if (packed && !mapped_ddr && NpuTensorPrivAccess::has_ddr_backing(outputs[0][i]))
			{
				// It is faster to copy the batch from DDR than letting OnnxRuntime access it.
				// XXX: This should be fixed when there will be cacheable area for IO.
				size_t buf_size = outputs[0][i].get_info().allocation_size_in_bytes * batchSize_;

				memcpy(
				    (uint8_t*)outputs[0][i].get_virtual_address(), (uint8_t*)onnx_outputs[i].data, buf_size);

				if (check_user_config("debug.dump_IOs"))
				{
					char in_out[] = "out";
					dump_data(node.name, in_out, i, onnx_outputs[i].data, buf_size);
				}
			}
			else if (!packed || mapped_ddr)
			{
				const size_t buf_size = outputs[0][i].get_info().size_in_bytes;

				for (size_t b = 0; b < outputs.size(); b++)
				{
					const auto* src = static_cast<const uint8_t*>(onnx_outputs[i].data) + b * buf_size;
					err             = copy_staged_output(outputs[b][i], src, buf_size);
					if (err)
						return finish(err);
				}

				if (check_user_config("debug.dump_IOs"))
				{
					char in_out[] = "out";
					dump_data(node.name, in_out, i, onnx_outputs[i].data, buf_size * batchSize_);
				}
			}
			else if (check_user_config("debug.dump_IOs"))
			{
				size_t buf_size = outputs[0][i].get_info().allocation_size_in_bytes * batchSize_;

				char in_out[] = "out";
				dump_data(node.name, in_out, i, onnx_outputs[i].data, buf_size);
			}
		}
	}

	return finish(err);
}

int VartMLRunner::execute_cpu(const struct node_desc&                    node,
                              const std::vector<std::vector<NpuTensor>>& inputs,
                              std::vector<std::vector<NpuTensor>>&       outputs,
                              size_t                                     tid)
{
	stats_->startSubGraph(node.hash);

	auto* kernel_node = (struct kernel_context_node*)node.context_ptr;
	if (kernel_node == nullptr)
		return vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_INVALID_ARG,
		                           "CPU kernel node '%s': kernel_context_node points to null.\n",
		                           node.name.c_str());

	// A run can carry fewer images than batchSize_ (e.g. the last batch of a
	// sequence): only those are prepared, processed and copied back.
	if (inputs.empty())
		return vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_INVALID_ARG,
		                           "CPU kernel node '%s': no input image.\n",
		                           node.name.c_str());
	if (outputs.empty())
		return vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_INVALID_ARG,
		                           "CPU kernel node '%s': no output slot.\n",
		                           node.name.c_str());
	const size_t nb_images = inputs.size();

	const bool dump_ios = check_user_config("debug.dump_IOs");

	// The kernel's batch stride describes the tensor representation, so a
	// packed allocation is usable directly only without padding between images.
	auto packed_without_gap = [](const NpuTensorPriv* tensor) {
		const auto& info = tensor->info_;
		return tensor->is_packed_ && info.size_in_bytes == info.allocation_size_in_bytes;
	};

	// A kernel reading XRT_BO in place (KERNEL_FLAG_XRT_INPUTS_IN_PLACE) needs
	// each input as one contiguous buffer.  When a batch of several images is
	// not packed (its images are separate buffers, as NPU outputs are on most
	// boards), gathering it would cost the very copy the flag avoids: run the
	// kernel once per image on each image's own buffers instead.  Debug dumps
	// keep the gathered path, which dumps the whole batch at once.
	bool all_packed = true;
	for (size_t i = 0; i < node.input_count; i++)
		all_packed &= packed_without_gap(NpuTensorPrivAccess::get_impl(inputs[0][i]));
	const bool per_image = !kernel_node->stage_xrt_inputs && nb_images > 1 && !all_packed && !dump_ios;

	// CPU kernels may issue unaligned vector stores within an output row.
	// UIO/DEVMEM mappings require aligned accesses, so stage those outputs and
	// copy them back through the DDR API even for kernels that write in place.
	const bool mapped_ddr_outputs = std::any_of(outputs.begin(), outputs.end(), [](const auto& batch) {
		return std::any_of(batch.begin(), batch.end(), uses_mapped_ddr);
	});
	const bool stage_outputs =
	    kernel_node->stage_outputs || mapped_ddr_outputs || (!per_image && nb_images != 1);

	// The kernel iterates over batch elements internally using
	// base_ptr + b * per_image_size.  It therefore expects a single
	// contiguous buffer per tensor covering all batch elements, not
	// separate per-element pointers.  Inputs are prepared as in execute_onnx:
	// a packed batch is used as is (copied in one go from DDR), anything else
	// is gathered element by element into the staging buffer.  A kernel
	// registered with KERNEL_FLAG_XRT_INPUTS_IN_PLACE reads XRT_BO inputs in
	// place instead of from a copy, as long as they are contiguous: a packed
	// batch, or a single element.
	//
	// Outputs: use the pre-allocated staging output buffer as a single
	//          contiguous destination; copy results back per element after
	//          the kernel returns.  This mirrors execute_onnx.  A kernel
	//          registered with KERNEL_FLAG_OUTPUTS_IN_PLACE writes directly
	//          into the output tensors instead.
	std::vector<void*> kernel_inputs(node.input_count);
	std::vector<void*> kernel_outputs(node.output_count);

	int err = vart_ml_error::SUCCESS;

	if (per_image && kernel_node->images_apart && stage_outputs == false && outputs.size() >= nb_images)
	{
		// One call for the whole batch, each image read in place from its own
		// buffers and written to its own output slot: the kernel spreads the
		// images over its threads together instead of one after the other.
		std::vector<std::vector<void*>> in_images(node.input_count, std::vector<void*>(nb_images));
		std::vector<std::vector<void*>> out_images(node.output_count, std::vector<void*>(nb_images));
		std::vector<void* const*>       in_ptrs(node.input_count);
		std::vector<void* const*>       out_ptrs(node.output_count);
		bool                            images_xrt_bo = false;

		for (size_t i = 0; i < node.input_count; i++)
		{
			for (size_t b = 0; b < nb_images; b++)
			{
				in_images[i][b] = const_cast<void*>(inputs[b][i].get_virtual_address());
				images_xrt_bo |= NpuTensorPrivAccess::has_ddr_backing(inputs[b][i]);
			}
			in_ptrs[i] = in_images[i].data();
		}
		for (size_t i = 0; i < node.output_count; i++)
		{
			for (size_t b = 0; b < nb_images; b++)
				out_images[i][b] = outputs[b][i].get_virtual_address();
			out_ptrs[i] = out_images[i].data();
		}

		err = kernel_run_inference_images(
		    *kernel_node, nb_images, in_ptrs.data(), out_ptrs.data(), images_xrt_bo);
	}
	else if (per_image)
	{
		for (size_t b = 0; b < nb_images && err == vart_ml_error::SUCCESS; b++)
		{
			// One image is contiguous as is: every input is read in place.
			bool image_xrt_bo = false;
			for (size_t i = 0; i < node.input_count; i++)
			{
				kernel_inputs[i] = const_cast<void*>(inputs[b][i].get_virtual_address());
				image_xrt_bo |= NpuTensorPrivAccess::has_ddr_backing(inputs[b][i]);
			}

			// The image's slot in the output tensors, or in the staging buffer
			// (also used for images beyond the output slots, never copied back).
			for (size_t i = 0; i < node.output_count; i++)
				kernel_outputs[i] = (!stage_outputs && b < outputs.size())
				                        ? outputs[b][i].get_virtual_address()
				                        : static_cast<uint8_t*>(node.onnx_staging_outputs[tid][i].data)
				                              + b * outputs[0][i].get_info().size_in_bytes;

			err = kernel_run_inference(
			    *kernel_node, 1, kernel_inputs.data(), kernel_outputs.data(), image_xrt_bo);
		}
	}
	else
	{
		std::vector<const NpuTensorPriv*> input_tensor_priv(node.input_count);

		// Whether inputs are handed to the kernel in place from uncached XRT_BO
		// memory (rather than as a staging copy).
		bool inputs_xrt_bo = false;

		for (size_t i = 0; i < node.input_count; i++)
		{
			input_tensor_priv[i] = NpuTensorPrivAccess::get_impl(inputs[0][i]);

			const bool xrt_in_place =
			    !kernel_node->stage_xrt_inputs && NpuTensorPrivAccess::has_ddr_backing(inputs[0][i]);

			// A single element is contiguous as is: a kernel reading XRT_BO in
			// place can take it directly whether or not the batch is marked packed.
			const bool packed = packed_without_gap(input_tensor_priv[i]);
			if ((packed && (xrt_in_place || !uses_mapped_ddr(inputs[0][i])))
			    || (xrt_in_place && nb_images == 1))
			{
				// Packed elements are spaced by allocation_size_in_bytes; copy only the
				// images actually passed (the last batch of a run can be partial).
				size_t buf_size = inputs[0][i].get_info().allocation_size_in_bytes * inputs.size();

				// It is faster to copy the batch from DDR than letting the kernel access it,
				// unless the kernel streams XRT_BO memory itself (KERNEL_FLAG_XRT_INPUTS_IN_PLACE).
				// XXX: This should be fixed when there will be cacheable area for IO.
				if (NpuTensorPrivAccess::has_ddr_backing(inputs[0][i]) && !xrt_in_place)
				{
					kernel_inputs[i] = node.onnx_staging_inputs[tid][i].data;
					memcpy(
					    (uint8_t*)kernel_inputs[i], (uint8_t*)inputs[0][i].get_virtual_address(), buf_size);
				}
				else
				{
					kernel_inputs[i] = (void*)inputs[0][i].get_virtual_address();
					inputs_xrt_bo |= xrt_in_place;
				}

				if (dump_ios)
				{
					char in_out[] = "in";
					dump_data(node.name, in_out, i, kernel_inputs[i], buf_size);
				}
			}
			else
			{
				const size_t buf_size = inputs[0][i].get_info().size_in_bytes;

				kernel_inputs[i] = node.onnx_staging_inputs[tid][i].data;

				for (size_t b = 0; b < inputs.size(); b++)
				{
					auto* dst = static_cast<uint8_t*>(kernel_inputs[i]) + b * buf_size;
					err       = copy_staged_input(inputs[b][i], dst, buf_size);
					if (err)
					{
						stats_->stopSubGraph(node.hash);
						return err;
					}
				}

				if (dump_ios)
				{
					char in_out[] = "in";
					dump_data(node.name, in_out, i, kernel_inputs[i], buf_size * inputs.size());
				}
			}
		}

		for (size_t i = 0; i < node.output_count; i++)
			kernel_outputs[i] =
			    stage_outputs ? node.onnx_staging_outputs[tid][i].data : outputs[0][i].get_virtual_address();

		err = kernel_run_inference(
		    *kernel_node, nb_images, kernel_inputs.data(), kernel_outputs.data(), inputs_xrt_bo);
	}

	// Copy staged outputs back to the real output tensors, only for the images
	// actually processed: extra output slots are left untouched.
	if (err == vart_ml_error::SUCCESS && stage_outputs)
		for (size_t b = 0; b < std::min(outputs.size(), nb_images) && !err; b++)
			for (size_t i = 0; i < node.output_count && !err; i++)
			{
				const size_t   size = outputs[b][i].get_info().size_in_bytes;
				const uint8_t* src = static_cast<uint8_t*>(node.onnx_staging_outputs[tid][i].data) + b * size;

				err = copy_staged_output(outputs[b][i], src, size);
			}

	stats_->stopSubGraph(node.hash);
	return err;
}

uint32_t VartMLRunner::allocate_job_id(ExecuteAsyncCallback cb)
{
	std::lock_guard<std::mutex> lock(mtx_for_slots_);

	if (slots_.size() == std::numeric_limits<uint32_t>::max())
		return 0;

	// Wrap the unsigned counter, reserving zero and skipping IDs still in use.
	do
	{
		++last_job_id_;
		if (last_job_id_ == 0)
			++last_job_id_;
	} while (slots_.contains(last_job_id_));

	auto job_id = last_job_id_;
	auto slot   = std::make_unique<job_slot_t>();
	slot->cb    = std::move(cb);
	slots_.emplace(job_id, std::move(slot));
	return job_id;
}

VartMLRunner::job_slot_t* VartMLRunner::claim_job_slot(uint32_t jobid, StatusCode& status)
{
	std::lock_guard<std::mutex> lock(mtx_for_slots_);
	status = StatusCode::INVALID_JOB_ID;

	if (jobid == 0)
	{
		vart_ml_log_err_msg(vart_ml_error::SYSTEM_ERROR_JOB_NOT_FOUND,
		                    "Invalid job_id: 0 is not a valid job identifier");
		return nullptr;
	}

	auto job = slots_.find(jobid);
	if (job == slots_.end())
	{
		vart_ml_log_err_msg(
		    vart_ml_error::SYSTEM_ERROR_JOB_NOT_FOUND, "No job found for job_id = %u.\n", jobid);
		return nullptr;
	}

	// Callback jobs are consumed by notify_completion(), so wait must not retain their slots.
	if (job->second->cb)
		return nullptr;

	if (job->second->is_waiting)
	{
		status = StatusCode::RESOURCE_UNAVAILABLE;
		return nullptr;
	}

	job->second->is_waiting = true;
	status                  = StatusCode::SUCCESS;
	return job->second.get();
}

void VartMLRunner::release_job_waiter(uint32_t jobid)
{
	std::lock_guard<std::mutex> lock(mtx_for_slots_);
	auto                        job = slots_.find(jobid);
	if (job != slots_.end())
		job->second->is_waiting = false;
}

void VartMLRunner::delete_job_slot(uint32_t jobid)
{
	std::lock_guard<std::mutex> lock(mtx_for_slots_);
	slots_.erase(jobid);
}

void VartMLRunner::notify_completion(JobHandle job_handle)
{
	ExecuteAsyncCallback cb;
	{
		std::lock_guard<std::mutex> lock(mtx_for_slots_);

		auto job = slots_.find(job_handle.job_id);
		if (job == slots_.end())
			return;

		cb = std::move(job->second->cb);
		if (cb)
			slots_.erase(job);
		else
			job->second->promise.set_value(job_handle.status);
	}

	if (cb)
	{
		try
		{
			cb(job_handle);
		}
		catch (const std::exception& e)
		{
			vart_ml_log_err_msg(vart_ml_error::DEVICE_JOB_EXCEPTION,
			                    "Callback exception for job_id = %u: %s.\n",
			                    job_handle.job_id,
			                    e.what());
		}
		catch (...)
		{
			vart_ml_log_err_msg(vart_ml_error::DEVICE_JOB_EXCEPTION,
			                    "Unknown callback exception for job_id = %u.\n",
			                    job_handle.job_id);
		}
	}
}

} // namespace vart
