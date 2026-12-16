/*
 * Copyright (C) 2026 Advanced Micro Devices, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software
 * is furnished to do so, subject to the following conditions:
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY
 * KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO
 * EVENT SHALL AMD BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT
 * OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE. Except as contained in this notice, the name of the AMD shall
 * not be used in advertising or otherwise to promote the sale, use or other
 * dealings in this Software without prior written authorization from AMD.
 */

/**
 * @file vart_worker.hpp
 * @brief One VART worker and its job queue.
 */

#pragma once

#include "model_catalog.hpp"
#include "vart_session.hpp"

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <string>
#include <thread>

enum class VartWorkerState {
  LOADING,
  READY,
  RUNNING,
  FAILED,
};

struct VartJobResult {
  bool ok = true;
  std::string error;
  /* Set when the prompt does not fit. The HTTP body uses the llama.cpp fields. */
  bool exceed_context = false;
  int n_prompt_tokens = 0;
  int n_ctx = 0;
};

class VartWorker {
 public:
  using Job = std::function<VartJobResult(VartSession&)>;
  using StatusCallback = std::function<void(VartWorkerState, const std::string&, const std::string&)>;

  VartWorker(VartSession& session, const ModelCatalog& catalog, AppLogLevel log_level, size_t queue_size);
  ~VartWorker();

  void start(StatusCallback status_callback);
  /**
   * @brief Run @p job on the worker thread and wait for it.
   *
   * Worker layer. Called by ApiParser generate paths. The job calls
   * VartSession::complete(). One job runs at a time.
   */
  VartJobResult run(const std::string& model, Job job, bool& accepted);
  /**
   * @brief Queue a job and return without waiting.
   * @param on_done Called on the worker thread after the job, including when
   *        the job is skipped because the model failed to load.
   */
  bool submit(const std::string& model, Job job, std::string& error,
              std::function<void(const VartJobResult&)> on_done = {});

 private:
  struct QueuedJob {
    std::string model;
    Job job;
    std::promise<VartJobResult> promise;
    std::function<void(const VartJobResult&)> on_done;
  };

  std::string refuse_locked() const;
  void worker_main();
  void publish(VartWorkerState state, const std::string& model, const std::string& error = {});

  VartSession& session_;
  const ModelCatalog& catalog_;
  AppLogLevel log_level_;
  size_t queue_size_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<QueuedJob> jobs_;
  StatusCallback status_callback_;
  std::thread thread_;
  bool started_ = false;
  bool stopping_ = false;
  bool startup_loading_ = false;
  bool running_ = false;
};
