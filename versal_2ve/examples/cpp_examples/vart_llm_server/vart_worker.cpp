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
 * @file vart_worker.cpp
 * @brief One VART worker and its job queue.
 */

#include "vart_worker.hpp"

#include <utility>

VartWorker::VartWorker(VartSession& session, const ModelCatalog& catalog, AppLogLevel log_level, size_t queue_size)
    : session_(session), catalog_(catalog), log_level_(log_level), queue_size_(queue_size) {}

VartWorker::~VartWorker() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
  }
  cv_.notify_one();
  if (thread_.joinable()) thread_.join();
}

void VartWorker::start(StatusCallback status_callback) {
  /* status_callback is the lambda registered by main.cpp through ApiParser::start. */
  {
    std::lock_guard<std::mutex> lock(mutex_);
    status_callback_ = std::move(status_callback);
    started_ = true;
    startup_loading_ = true;
  }
  thread_ = std::thread(&VartWorker::worker_main, this);
}

std::string VartWorker::refuse_locked() const {
  if (!started_) return "The VART worker has not started";
  if (startup_loading_) return "Model '" + catalog_.default_model() + "' is loading; retry shortly";
  if (stopping_) return "The VART worker is stopping";
  if (jobs_.size() + (running_ ? 1 : 0) >= queue_size_) return "The VART queue is full";
  return {};
}

VartJobResult VartWorker::run(const std::string& model, Job job, bool& accepted) {
  auto queued = std::make_unique<QueuedJob>();
  queued->model = model;
  queued->job = std::move(job);
  std::future<VartJobResult> future = queued->promise.get_future();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string refuse = refuse_locked();
    accepted = refuse.empty();
    if (!accepted) return {false, refuse};
    jobs_.push_back(std::move(*queued));
  }
  cv_.notify_one();
  return future.get();
}

bool VartWorker::submit(const std::string& model, Job job, std::string& error,
                        std::function<void(const VartJobResult&)> on_done) {
  auto queued = std::make_unique<QueuedJob>();
  queued->model = model;
  queued->job = std::move(job);
  queued->on_done = std::move(on_done);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    error = refuse_locked();
    if (!error.empty()) return false;
    jobs_.push_back(std::move(*queued));
  }
  cv_.notify_one();
  return true;
}

void VartWorker::publish(VartWorkerState state, const std::string& model, const std::string& error) {
  StatusCallback callback;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    callback = status_callback_;
  }
  if (callback) callback(state, model, error);
}

void VartWorker::worker_main() {
  /* An exception that leaves this thread would end the process. */
  const auto load = [this](const CatalogModel& model) {
    try {
      return session_.load(model.config_path, log_level_, model.id);
    } catch (const std::exception& ex) {
      APP_LOG(AppLogLevel::ERROR, log_level_, "Failed to load model '%s': %s", model.id.c_str(), ex.what());
      return false;
    }
  };

  const CatalogModel* default_model = catalog_.find(catalog_.default_model());
  publish(VartWorkerState::LOADING, catalog_.default_model());
  if (!default_model || !load(*default_model)) {
    const std::string error = "Failed to load default model '" + catalog_.default_model() + "'";
    {
      std::lock_guard<std::mutex> lock(mutex_);
      startup_loading_ = false;
    }
    publish(VartWorkerState::FAILED, catalog_.default_model(), error);
  } else {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      startup_loading_ = false;
    }
    publish(VartWorkerState::READY, session_.model_id());
  }
  cv_.notify_all();

  for (;;) {
    QueuedJob queued;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      cv_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
      if (stopping_ && jobs_.empty()) return;
      queued = std::move(jobs_.front());
      jobs_.pop_front();
      running_ = true;
    }

    VartJobResult result;
    const CatalogModel* model = catalog_.find(queued.model);
    if (!model) {
      result = {false, "The model '" + queued.model + "' does not exist"};
    } else if (!session_.loaded() || session_.model_id() != model->id) {
      publish(VartWorkerState::LOADING, model->id);
      if (!load(*model)) {
        result = {false, "Failed to load model '" + model->id + "'"};
        if (!session_.loaded()) publish(VartWorkerState::FAILED, model->id, result.error);
      }
    }

    if (result.ok) {
      publish(VartWorkerState::RUNNING, session_.model_id());
      try {
        result = queued.job(session_);
      } catch (const std::exception& ex) {
        result = {false, ex.what()};
      }
    }

    if (queued.on_done) {
      /* on_done is the callback registered by ApiParser::open_stream. */
      try {
        queued.on_done(result);
      } catch (const std::exception& ex) {
        APP_LOG(AppLogLevel::ERROR, log_level_, "VART job completion failed: %s", ex.what());
      }
    }

    queued.promise.set_value(std::move(result));
    {
      std::lock_guard<std::mutex> lock(mutex_);
      running_ = false;
    }
    if (session_.loaded()) publish(VartWorkerState::READY, session_.model_id());
    cv_.notify_all();
  }
}
