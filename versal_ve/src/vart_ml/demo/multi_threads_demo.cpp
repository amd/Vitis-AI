/**
 * @file multi_threads_demo.cpp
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

#include <chrono>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>

#include <opencv2/opencv.hpp>

#include "common.h"
#include "io/io.h"
#include "utils/log.h"
#include "vart_ml_runner/vart_runner_factory.hpp"

struct run_result
{
	int                                          status = EXIT_FAILURE;
	std::string                                  model_name;
	std::chrono::duration<double>                elapsed;
	std::vector<std::vector<std::vector<float>>> results;
};

/* Allocate @p size bytes with an upfront memory availability check. */
static void* safe_alloc(size_t size, std::string& err_msg)
{
	static std::mutex           alloc_mutex;
	std::lock_guard<std::mutex> lock(alloc_mutex);

	size_t avail = std::min(get_mem_available_bytes(), get_commit_headroom_bytes());
	if (size > avail)
	{
		err_msg = "not enough memory: need " + std::to_string(size >> 20) + " MB, only "
		          + std::to_string(avail >> 20) + " MB available";
		return nullptr;
	}

	void* buf = std::malloc(size);
	if (buf == nullptr)
	{
		err_msg = "malloc failed: " + std::string(std::strerror(errno));
		return nullptr;
	}

	return buf;
}

void run(struct options&                            options,
         std::unordered_map<std::string, std::any>& runner_options,
         size_t                                     runner_idx,
         bool                                       use_dummy_image,
         struct run_result&                         run_result)
{
	int              err;
	vart::StatusCode status = vart::StatusCode::SUCCESS;

	/* Create VART ML Runner. */
	std::shared_ptr<vart::Runner> runner = vart::RunnerFactory::create_runner(
	    vart::RunnerType::VAIML, options.snapshots[runner_idx], runner_options);

	run_result.model_name = std::any_cast<std::string>(runner->get_property("model_name"));

	err = read_images_options(options, runner->get_batch_size(vart::TensorDirection::INPUT));
	if (err)
	{
		run_result.status = err;
		return;
	}

	/* Number of batches needed. */
	size_t nbBatches = (options.nbImages + options.batchSize - 1) / options.batchSize;

	/* Configure ddr list for physical input and output buffers */
	std::vector<uint8_t> ddr_in_list  = options.ddr_in_list[runner_idx];
	std::vector<uint8_t> ddr_out_list = options.ddr_out_list[runner_idx];
	err                               = configure_ddr_lists(runner, ddr_in_list, ddr_out_list);
	if (err)
	{
		run_result.status = err;
		return;
	}

	/* Get in/out tensors info. */
	std::vector<vart::NpuTensorInfo> inputTensors = runner->get_tensors_info(
	    vart::TensorDirection::INPUT, options.in_isNative ? vart::TensorType::HW : vart::TensorType::CPU);
	std::vector<vart::NpuTensorInfo> outputTensors = runner->get_tensors_info(
	    vart::TensorDirection::OUTPUT, options.out_isNative ? vart::TensorType::HW : vart::TensorType::CPU);

	/* Get in/out tensor size */
	size_t inputCnt  = runner->get_num_input_tensors();
	size_t outputCnt = runner->get_num_output_tensors();

	/* Prepare the quantization parameters */
	std::vector<float> quant_coeff_in;
	for (size_t i = 0; i < inputCnt; i++)
		quant_coeff_in.push_back(runner->get_quant_parameters(inputTensors[i].name).scale);

	/* Keep CPU buffers alive until their tensors are destroyed, including on failure. */
	std::vector<std::unique_ptr<void, decltype(&std::free)>> cpu_buffers;

	/* Prepare run tensors [nb runners][nb batches][batch size][nb inputs/outputs]. */
	std::vector<std::vector<std::vector<vart::NpuTensor>>> runInputTensors(nbBatches);
	std::vector<std::vector<std::vector<vart::NpuTensor>>> runOutputTensors(nbBatches);
	for (size_t n = 0; n < nbBatches; n++)
	{
		size_t batchSize_curr = options.batchSize;
		if ((n + 1) * options.batchSize > options.nbImages)
			batchSize_curr = options.nbImages - n * options.batchSize;

		runInputTensors[n].resize(batchSize_curr);
		runOutputTensors[n].resize(batchSize_curr);

		for (size_t b = 0; b < batchSize_curr; b++)
		{
			/* Initialize the input buffers. */
			for (size_t i = 0; i < inputCnt; i++)
			{
				if (options.in_isNative)
				{
					/* In ultrascale, sample buffers of a same batch must be contiguous in memory. */
					if (options.fpga_arch == "ultrascale")
					{
						/* This helper fills every sample in the batch. */
						if (b == 0)
						{
							err = allocate_ultrascale_batch_tensors(options,
							                                        runner,
							                                        inputTensors[i],
							                                        batchSize_curr,
							                                        runInputTensors[n],
							                                        "input");

							if (err)
							{
								run_result.status = err;
								return;
							}
						}
					}
					else
					{
						/* The performance are better when the load is shared between the DDRs */
						runInputTensors[n][b].push_back(runner->allocate_npu_tensor(
						    inputTensors[i], ddr_in_list[(b + i) % ddr_in_list.size()]));
					}
				}
				else
				{
					std::string err_msg;
					auto*       buf = safe_alloc(inputTensors[i].allocation_size_in_bytes, err_msg);
					if (buf == nullptr)
					{
						run_result.status = vart_ml_log_err_msg(vart_ml_error::DEVICE_DDR_MALLOC_FAILURE,
						                                        "Input tensor alloc failed: %s\n",
						                                        err_msg.c_str());
						return;
					}

					std::unique_ptr<void, decltype(&std::free)> buffer(buf, &std::free);
					cpu_buffers.push_back(std::move(buffer));

					runInputTensors[n][b].push_back(
					    vart::NpuTensor(inputTensors[i], buf, vart::MemoryType::USER_POINTER_CMA));
				}
			}

			/* Initialize the output buffers. */
			for (size_t i = 0; i < outputCnt; i++)
			{
				if (options.out_isNative)
				{
					/* In ultrascale, sample buffers of a same batch must be contiguous in memory. */
					if (options.fpga_arch == "ultrascale")
					{
						/* This helper fills every sample in the batch. */
						if (b == 0)
						{
							err = allocate_ultrascale_batch_tensors(options,
							                                        runner,
							                                        outputTensors[i],
							                                        batchSize_curr,
							                                        runOutputTensors[n],
							                                        "output");

							if (err)
							{
								run_result.status = err;
								return;
							}
						}
					}
					else
					{
						/* The performance are better when the load is shared between the DDRs */
						runOutputTensors[n][b].push_back(runner->allocate_npu_tensor(
						    outputTensors[i], ddr_out_list[(b + i) % ddr_out_list.size()]));
					}
				}
				else
				{
					std::string err_msg;
					auto*       buf = safe_alloc(outputTensors[i].allocation_size_in_bytes, err_msg);
					if (buf == nullptr)
					{
						run_result.status = vart_ml_log_err_msg(vart_ml_error::DEVICE_DDR_MALLOC_FAILURE,
						                                        "Output tensor alloc failed: %s\n",
						                                        err_msg.c_str());
						return;
					}

					std::unique_ptr<void, decltype(&std::free)> buffer(buf, &std::free);
					cpu_buffers.push_back(std::move(buffer));

					runOutputTensors[n][b].push_back(
					    vart::NpuTensor(outputTensors[i], buf, vart::MemoryType::USER_POINTER_CMA));
				}
			}
		}

		/* If no images were given, fill the input tensor with random data. */
		if (use_dummy_image)
			fill_dummy_buffers(runInputTensors[n]);
		else
		{
			err = preprocess_batch(options, runInputTensors[n], n * options.batchSize, quant_coeff_in);
			if (err)
			{
				run_result.status = err;
				return;
			}
		}
	}

	run_result.elapsed = std::chrono::duration<double>(0);
	const auto start   = std::chrono::high_resolution_clock::now();

	for (size_t n = 0; n < nbBatches; n++)
	{
		status = runner->execute(runInputTensors[n], runOutputTensors[n]);
		if (status != vart::StatusCode::SUCCESS)
		{
			std::cout << red << "[TEST_ERROR] " << run_result.model_name << " failed during execute." << reset
			          << std::endl;
			{
				run_result.status = static_cast<int>(status);
				return;
			}
		}
	}

	const auto curr    = std::chrono::high_resolution_clock::now();
	run_result.elapsed = std::chrono::duration<double>(curr - start);

	/* If needed, accumulate results in run_result. */
	bool check_accuracy = !use_dummy_image && !options.categories.empty() && !options.gold.empty();
	if (check_accuracy)
	{
		run_result.results.resize(nbBatches);
		for (size_t n = 0; n < nbBatches; n++)
		{
			err = unquantize_tensors_buffers(
			    runner, runOutputTensors[n], outputTensors, !options.useOnnxSubgraphs, run_result.results[n]);
			if (err)
			{
				run_result.status = err;
				return;
			}
		}
	}

	run_result.status = static_cast<int>(status);
}

int main(int argc, char* argv[])
{
	/* Use current time as seed for random generator. */
	std::srand(std::time({}));

	auto opts = base_opts();
	opts.push_back({ "nbThreads", required_argument, nullptr, OPT_NB_THREADS });
	opts.push_back({ "dataFormat", required_argument, nullptr, OPT_DATA_FORMAT });
	opts.push_back({ "forceInDdr", required_argument, nullptr, OPT_FORCE_IN_DDR });
	opts.push_back({ "forceInOutDdr", required_argument, nullptr, OPT_FORCE_IN_OUT_DDR });
	opts.push_back({ "forceOutDdr", required_argument, nullptr, OPT_FORCE_OUT_DDR });
	opts.push_back({ "fpgaArch", required_argument, nullptr, OPT_FPGA_ARCH });
	opts.push_back({ nullptr, 0, nullptr, 0 });

	struct options options;
	int            err = read_options(argc, argv, options, opts.data(), /*multi_snapshot=*/true);
	if (err)
		return err;

	/* Add all the needed run options. */
	std::unordered_map<std::string, std::any> runner_options;

	// Only async execution needs multiple threads. Each thread allocates its own IO buffers in DDR,
	// so defaulting to hardware_concurrency() wastes DDR on unused copies.
	runner_options["nb_threads"] = (size_t)1;

	/* Check if images are provided. Otherwise, random data will be used. */
	bool use_dummy_image = true;
	if (!options.imgPath.empty() || !options.images_paths.empty())
	{
		runner_options["in_shape_format"] = std::string("NHWC");
		use_dummy_image                   = false;
	}

	/* If only one snapshot path was provided, duplicate it so it runs in two threads. */
	if (options.snapshots.size() == 1)
	{
		options.snapshots.push_back(options.snapshots.front());
		options.ddr_in_list.resize(options.snapshots.size());
		options.ddr_out_list.resize(options.snapshots.size());
	}

	/* Some options needs runner information which differs depending on the snapshot. */
	std::vector<struct options> per_runner_options(options.snapshots.size(), options);

	std::vector<struct run_result> run_results(options.snapshots.size());

	/* Start threads; each worker records its outcome in run_results. */
	std::vector<std::thread> threads;
	threads.reserve(options.snapshots.size());
	try
	{
		for (size_t i = 0; i < options.snapshots.size(); i++)
			threads.emplace_back(run,
			                     std::ref(per_runner_options[i]),
			                     std::ref(runner_options),
			                     i,
			                     use_dummy_image,
			                     std::ref(run_results[i]));
	}
	catch (const std::exception& e)
	{
		for (auto& t : threads)
			t.join();
		std::cerr << "[TEST_ERROR] Failed to start worker threads: " << e.what() << std::endl;
		return EXIT_FAILURE;
	}

	for (auto& t : threads)
		t.join();

	int thread_error = 0;
	for (size_t i = 0; i < run_results.size(); i++)
	{
		if (run_results[i].status == 0)
			continue;

		std::cerr << "[TEST_ERROR] Snapshot " << i << " (" << options.snapshots[i] << ") failed with status "
		          << run_results[i].status;
		std::cerr << std::endl;
		if (thread_error == 0)
			thread_error = run_results[i].status;
	}
	if (thread_error != 0)
		return thread_error;

	/* If needed, compare gold and display accuracy. */
	bool check_accuracy = !use_dummy_image && !options.categories.empty() && !options.gold.empty();
	if (check_accuracy)
	{
		for (size_t i = 0; i < run_results.size(); i++)
		{
			size_t nbBatches = (per_runner_options[i].nbImages + per_runner_options[i].batchSize - 1)
			                   / per_runner_options[i].batchSize;

			size_t                  nbComparedImages = per_runner_options[i].nbImages;
			std::pair<float, float> accuracy{ 0, 0 };

			for (size_t n = 0; n < nbBatches; n++)
				compare_gold(per_runner_options[i],
				             n * per_runner_options[i].batchSize,
				             run_results[i].results[n],
				             nbComparedImages,
				             accuracy,
				             run_results[i].model_name);

			if (nbComparedImages > 0)
				print_accuracy_summary(run_results[i].model_name, accuracy, nbComparedImages);
		}
	}

	for (size_t i = 0; i < run_results.size(); i++)
		std::cout << "[AMD] [" << run_results[i].model_name << "] "
		          << per_runner_options[i].nbImages / run_results[i].elapsed.count() << " imgs/s ("
		          << per_runner_options[i].nbImages << " images)" << std::endl;

	return 0;
}
