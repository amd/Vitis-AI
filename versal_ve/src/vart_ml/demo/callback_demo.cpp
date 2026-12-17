/**
 * @file callback_demo.cpp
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

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <unistd.h>

#include <opencv2/opencv.hpp>

#include "common.h"
#include <utils/log.h>
#include <vart_ml_runner/vart_runner_factory.hpp>

int main(int argc, char* argv[])
{
	vart::StatusCode status = vart::StatusCode::SUCCESS;
	struct options   options;

	/* use current time as seed for random generator */
	std::srand(std::time({}));

	auto opts = base_opts();
	opts.push_back({ "noFpsProgress", no_argument, nullptr, OPT_NO_FPS_PROGRESS });
	opts.push_back({ nullptr, 0, nullptr, 0 });

	int err = read_options(argc, argv, options, opts.data());
	if (err)
		return err;

	/* Add all the needed run options */
	std::unordered_map<std::string, std::any> runner_options;

	// Queue all batches on one worker and process their results in callbacks.
	runner_options["nb_threads"] = (size_t)1;

	/* Check if images are provided. Otherwise, random data will be used */
	bool use_dummy_image = true;
	if (!options.imgPath.empty() || !options.images_paths.empty())
	{
		runner_options["in_shape_format"] = std::string("NHWC");
		use_dummy_image                   = false;
	}

	/* Create VART ML Runner. */
	auto runner =
	    vart::RunnerFactory::create_runner(vart::RunnerType::VAIML, options.snapshots[0], runner_options);

	std::pair<float, float> accuracy{ 0, 0 };

	err = read_images_options(options, runner->get_batch_size(vart::TensorDirection::INPUT));
	if (err)
		return err;

	size_t nbImages  = options.nbImages;
	size_t batchSize = options.batchSize;

	bool check_accuracy = !use_dummy_image && !options.categories.empty() && !options.gold.empty();

	/* Number of images that got compared to a gold file. */
	size_t nbComparedImages = nbImages;
	if (!check_accuracy)
		nbComparedImages = 0;

	/* CPU buffers outlive all tensor views, including on early returns. */
	cpu_buffer_pool cpu_buffers;

	struct batch_run
	{
		std::vector<std::vector<vart::NpuTensor>> inputs;
		std::vector<std::vector<vart::NpuTensor>> outputs;
		vart::StatusCode                          status          = vart::StatusCode::JOB_PENDING;
		bool                                      done            = false;
		bool                                      callback_failed = false;
	};

	// Each job owns separate tensor views and completion state. Heap allocation
	// keeps their addresses stable while the vector grows during submission.
	std::vector<std::unique_ptr<batch_run>> batches;
	std::mutex                              completion_mutex;
	std::condition_variable                 completion_cv;

	// Stop the worker before destroying any batch state, tensors, or CPU buffers,
	// including if preprocessing or submission fails partway through the loop.
	runner_cleanup cleanup(runner);

	const auto start     = std::chrono::high_resolution_clock::now();
	auto       elapsed_s = std::chrono::duration<double>(0);

	// Submit every batch before waiting for callback completion.
	for (size_t n = 0; n < nbImages; n += batchSize)
	{
		const size_t current_batch_size = std::min(batchSize, nbImages - n);
		auto         batch              = std::make_unique<batch_run>();
		batch->inputs =
		    allocate_tensor_buffers(runner, vart::TensorDirection::INPUT, current_batch_size, cpu_buffers);
		batch->outputs =
		    allocate_tensor_buffers(runner, vart::TensorDirection::OUTPUT, current_batch_size, cpu_buffers);

		if (use_dummy_image)
			fill_dummy_buffers(batch->inputs);
		else
		{
			err = preprocess_batch(options, batch->inputs, n, {});
			if (err)
				return err;
		}

		auto* current = batch.get();
		batches.push_back(std::move(batch));
		auto job_handle = runner->execute_async(
		    current->inputs,
		    current->outputs,
		    [&, current, n, current_batch_size](const vart::JobHandle& completed) {
			    std::lock_guard<std::mutex> lock(completion_mutex);
			    current->status = completed.status;
			    try
			    {
				    if (completed.status == vart::StatusCode::SUCCESS && check_accuracy)
				    {
					    auto results = extract_float_results(runner, current->outputs, current_batch_size);
					    compare_gold(options,
					                 n,
					                 results,
					                 nbComparedImages,
					                 accuracy,
					                 std::any_cast<std::string>(runner->get_property("model_name")));
				    }
			    }
			    catch (...)
			    {
				    // Always notify main, including when result processing throws.
				    current->callback_failed = true;
			    }
			    current->done = true;
			    completion_cv.notify_one();
		    });
		if (job_handle.status != vart::StatusCode::SUCCESS)
		{
			std::cout << red << "[TEST_ERROR] "
			          << std::any_cast<std::string>(runner->get_property("model_name"))
			          << " failed during async submission." << reset << std::endl;
			return static_cast<int>(job_handle.status);
		}
	}

	// Join callback completion for each submitted batch. Callback jobs are
	// cleaned up automatically, so this does not call Runner::wait().
	size_t completed_images = 0;
	for (const auto& batch : batches)
	{
		{
			std::unique_lock<std::mutex> lock(completion_mutex);
			completion_cv.wait(lock, [&] { return batch->done; });
		}

		if (batch->callback_failed)
		{
			std::cout << red << "[TEST_ERROR] Callback result processing failed." << reset << std::endl;
			return static_cast<int>(vart::StatusCode::RUNTIME_ERROR);
		}
		status = batch->status;
		if (status != vart::StatusCode::SUCCESS)
		{
			std::cout << red << "[TEST_ERROR] "
			          << std::any_cast<std::string>(runner->get_property("model_name"))
			          << " failed during execute." << reset << std::endl;
			return static_cast<int>(status);
		}

		completed_images += batch->inputs.size();
		const auto curr = std::chrono::high_resolution_clock::now();
		elapsed_s       = std::chrono::duration<double>(curr - start);
		if (options.showFpsProgress)
			display_fps_progress(completed_images, nbImages, elapsed_s.count());
	}

	if (nbComparedImages > 0)
		print_accuracy_summary(
		    std::any_cast<std::string>(runner->get_property("model_name")), accuracy, nbComparedImages);

	std::cout << "[AMD] [" << std::any_cast<std::string>(runner->get_property("model_name")) << "] "
	          << nbImages / elapsed_s.count() << " imgs/s (" << nbImages << " images)" << std::endl;

	return static_cast<int>(status);
}
