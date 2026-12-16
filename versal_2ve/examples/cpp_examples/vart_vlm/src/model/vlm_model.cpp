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
#include "vlm_model.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <cstdint>
#include <fstream>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

#include "npu_tensor_util.hpp"
#include "opencv_includes.hpp"

namespace {

/** @brief What ClassifyImagePath decided for one path. */
enum class ImagePathKind { Image, Video, Unsupported };

/**
 * @brief Still image, video, or unsupported, from the extension of one path.
 * The image extensions are the ones OpenCV imread can decode. A missing
 * extension, or any extension outside both lists, is unsupported. The match
 * is case-insensitive and uses only the final path segment.
 */
ImagePathKind ClassifyImagePath(std::string_view path) {
  /* The kind comes from the final path segment, so a directory named ".png" is not an image. */
  const auto slash = path.find_last_of("/\\");
  const std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
  const auto dot = name.find_last_of('.');
  if (dot == std::string_view::npos || dot + 1 >= name.size()) return ImagePathKind::Unsupported;
  std::string extension(name.substr(dot));
  for (char& c : extension) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  /* OpenCV imgcodecs::imread. GIF is not in that list. */
  if (extension == ".bmp" || extension == ".dib" || extension == ".jpg" || extension == ".jpeg" ||
      extension == ".jpe" || extension == ".jp2" || extension == ".png" || extension == ".webp" ||
      extension == ".pbm" || extension == ".pgm" || extension == ".ppm" || extension == ".pxm" ||
      extension == ".pnm" || extension == ".pfm" || extension == ".sr" || extension == ".ras" ||
      extension == ".tif" || extension == ".tiff" || extension == ".exr" || extension == ".hdr" ||
      extension == ".pic") {
    return ImagePathKind::Image;
  }
  if (extension == ".mp4" || extension == ".mov" || extension == ".avi" || extension == ".mkv" ||
      extension == ".webm" || extension == ".m4v") {
    return ImagePathKind::Video;
  }
  return ImagePathKind::Unsupported;
}

/**
 * @brief Copy one graph's compiled names onto its runner settings.
 * GraphRunner::Load requires those names to match the loaded graph.
 */
RunnerSettings WithCompiledNames(const GraphConfig& graph) {
  RunnerSettings settings = graph.runner;
  settings.compiledInputNames.reserve(graph.inputs.size());
  for (const auto& [logical, compiled] : graph.inputs) {
    (void)logical;
    settings.compiledInputNames.push_back(compiled);
  }
  settings.compiledOutputNames.reserve(graph.outputs.size());
  for (const auto& [logical, compiled] : graph.outputs) {
    (void)logical;
    settings.compiledOutputNames.push_back(compiled);
  }
  return settings;
}

}  // namespace

/**
 * @brief Load vision, the embedder, the decoder, the tokenizer, and the sampler.
 * Assumes VlmConfig::Load already checked the common JSON shape. Does not run a graph
 * and does not call PreprocessAndRunVision, BuildPrefillInputs, or BuildDecodeInputs.
 */
VlmModel::VlmModel(const VlmConfig& config) : config_(config) {
  /* Load checks the JSON compiled names against the vision graph. image-features is what Generate passes on. */
  vision_graph_.Load(WithCompiledNames(config_.vision));
  featureName_ = config_.vision.Output("image-features");

  /* Every model has input-ids and inputs-embeds. Phi and Gemma also have image-features. */
  embedder_graph_.Load(WithCompiledNames(config_.embedder));
  idsName_ = config_.embedder.Input("input-ids");
  embedsName_ = config_.embedder.Output("inputs-embeds");

  const std::string embedsIn = config_.llm.Input("inputs-embeds");
  const std::string maskName = config_.llm.Input("attention-mask");
  const std::string logitsName = config_.llm.Output("logits-name");

  context_ = std::make_unique<VartLlmContext>();
  context_->SetLogLevel(logLevel_);
  LlmRunnerConfig runnerCfg;
  /* No input_ids on this decoder. compiledInputNames still requires every
   * llm-config name, including position_ids, on both graphs. */
  runnerCfg.inputsEmbedsName = embedsIn;
  runnerCfg.attentionMaskName = maskName;
  runnerCfg.logitsName = logitsName;
  for (const auto& [logical, compiled] : config_.llm.inputs) {
    (void)logical;
    runnerCfg.compiledInputNames.push_back(compiled);
  }
  for (const auto& [logical, compiled] : config_.llm.outputs) {
    (void)logical;
    runnerCfg.compiledOutputNames.push_back(compiled);
  }
  runnerCfg.inputTensorType = config_.llm.runner.inputType;
  runnerCfg.outputTensorType = config_.llm.runner.outputType;
  runnerCfg.aiAnalyzerProfiling = config_.llm.runner.aiAnalyzerProfiling;
  /* CreateLlmRunner rejects a missing file and passes it to the runner as config_json. */
  runnerCfg.configJson = config_.llm.runner.configFile;
  context_->SetRunnerConfig(runnerCfg);
  LlmMultiTurnConfig multiTurn = context_->GetMultiTurnConfig();
  /* Multi-turn is disabled because a VLM does not support it. */
  multiTurn.enabled = false;
  multiTurn.maxNewTokens = config_.decoder.maxNewTokens;
  context_->SetMultiTurnConfig(multiTurn);

  /* The tokenizer is required before the decoder, because stop ids come from it. */
  auto tokenizer = llm_tokenizer::Tokenizer::FromDirectory(config_.tokenizer.path);
  if (!SetDecoderTokenizer(std::move(tokenizer))) {
    throw std::runtime_error("failed to set tokenizer");
  }
  LoadDecoder();
  /* Hidden width is the last dimension of inputs_embeds. It is not a constant of the model family. */
  hiddenSize_ = DecoderHiddenSize();
  if (hiddenSize_ <= 0) {
    throw std::runtime_error("decoder '" + embedsIn + "' has no hidden width");
  }
  /* Vision features, embedder rows, and decoder rows must share one width or the host merge cannot copy them. */
  if (LastDim(vision_graph_.Output(featureName_)) != hiddenSize_ ||
      LastDim(embedder_graph_.Output(embedsName_)) != hiddenSize_) {
    throw std::runtime_error("decoder '" + embedsIn + "' width " + std::to_string(hiddenSize_) +
                             " does not match the vision features and the embedder output");
  }

  /* A short embedder is run once per chunk. The rows land in the prefill inputs_embeds buffer. */
  const size_t idsCapacity = embedder_graph_.Input(idsName_).get_info().size;
  if (idsCapacity == 0) {
    throw std::runtime_error("token embedder '" + idsName_ + "' holds no ids");
  }

  /* The context samples with its own copy of these params, so both the object and the params are set. */
  SamplerParams samplerParams;
  auto sampler = CreateSampler(config_.sampler, samplerParams);
  SetDecoderSampler(std::move(sampler), samplerParams);
}

/**
 * @brief Apply the level. Prints the pipeline summary, then forwards the level to both graphs and the
 * decoder, which print their tensor metadata. Construction ran at the default WARNING level, so
 * nothing from the constructor is repeated here.
 */
void VlmModel::SetLogLevel(AppLogLevel level) {
  logLevel_ = level;
  /* Construction finishes before --log-level is applied, so the pipeline is logged from here.
     The runner listings follow, because each SetLogLevel prints that runner's tensors. */
  std::string decoder = config_.llm.runner.modelFile;
  APP_LOG(AppLogLevel::DEBUG, logLevel_,
          "Pipeline: model=%s hidden=%d prefill_limit=%d embedder_ids=%zu sampler=%s",
          config_.modelType.c_str(), hiddenSize_, DecoderMaxPrefillTokens(),
          embedder_graph_.Input(idsName_).get_info().size, config_.sampler.sampler.c_str());
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Pipeline vision: %s", config_.vision.runner.modelFile.c_str());
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Pipeline embedder: %s", config_.embedder.runner.modelFile.c_str());
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Pipeline decoder: %s", decoder.c_str());
  vision_graph_.SetLogLevel(logLevel_);
  embedder_graph_.SetLogLevel(logLevel_);
  if (context_) context_->SetLogLevel(logLevel_);
}

/**
 * @brief Copy every supplied embedder input, clear the rest, and run the graph.
 * The map is keyed by logical config name and must include input-ids. A source that
 * already is the compiled input is not copied over itself. The returned inputs-embeds
 * tensor is overwritten by the next Embed call.
 */
vart::NpuTensor& VlmModel::Embed(const std::map<std::string, const vart::NpuTensor*>& inputs) {
  if (!inputs.contains("input-ids")) {
    throw std::runtime_error("embedder step is missing input-ids");
  }
  std::set<std::string> filled;
  std::string bound;
  for (const auto& [logical, src] : inputs) {
    if (!src || src->get_virtual_address() == nullptr) {
      throw std::runtime_error("embedder input '" + logical + "' has no tensor");
    }
    const std::string& compiled = config_.embedder.Input(logical);
    vart::NpuTensor& dst = embedder_graph_.Input(compiled);
    void* ptr = dst.get_virtual_address();
    if (!ptr) {
      throw std::runtime_error("embedder input '" + compiled + "' has no host address");
    }
    /* The caller may have written this input in place, as Qwen does for token ids. */
    const bool inPlace = src->get_virtual_address() == ptr;
    if (!inPlace) {
      std::memset(ptr, 0, dst.get_info().size_in_bytes);
      const size_t count = std::min(src->get_info().size, dst.get_info().size);
      if (count > 0) CopyElements(*src, 0, dst, 0, count);
    }
    if (!bound.empty()) bound += ' ';
    bound += logical + (inPlace ? "=in-place" : "=copied");
    filled.insert(compiled);
  }
  std::string cleared;
  /* A decode step passes no image. Clear that input so prefill features are not embedded again. */
  for (const auto& [logical, name] : config_.embedder.inputs) {
    (void)logical;
    if (filled.contains(name)) continue;
    vart::NpuTensor& dst = embedder_graph_.Input(name);
    void* ptr = dst.get_virtual_address();
    if (!ptr) {
      throw std::runtime_error("embedder input '" + name + "' has no host address");
    }
    std::memset(ptr, 0, dst.get_info().size_in_bytes);
    if (!cleared.empty()) cleared += ' ';
    cleared += name;
  }
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Embed: bound %s cleared %s", bound.c_str(),
          cleared.empty() ? "none" : cleared.c_str());

  embedder_graph_.Run();
  vart::NpuTensor& embeds = embedder_graph_.Output(embedsName_);
  if (embeds.get_info().size == 0 || LastDim(embeds) == 0) {
    throw std::runtime_error("token embedder returned no embedding rows");
  }
  return embeds;
}

/**
 * @brief Embed ids in one run, or in chunks when input-ids is shorter than the prompt.
 * Rows land in the decoder prefill inputs_embeds buffer. Rows at and after ids.size() stay zero.
 */
vart::NpuTensor& VlmModel::EmbedPrompt(const std::vector<int64_t>& ids) {
  vart::NpuTensor& idTensor = embedder_graph_.Input(idsName_);
  const size_t capacity = idTensor.get_info().size;
  vart::NpuTensor& gathered = InputTensor(config_.llm.Input("inputs-embeds"), /*isPrefill=*/true);
  void* dst = gathered.get_virtual_address();
  const size_t width = static_cast<size_t>(hiddenSize_);
  const size_t rows = dst && width > 0 ? gathered.get_info().size / width : 0;
  if (!dst || ids.size() > rows) {
    throw std::runtime_error("prompt has " + std::to_string(ids.size()) +
                             " tokens; the prefill embeds buffer holds " + std::to_string(rows));
  }
  std::memset(dst, 0, gathered.get_info().size_in_bytes);
  auto copyRows = [&](const vart::NpuTensor& out, size_t count, size_t offset) {
    if (width == 0 || out.get_info().size / width < count) {
      throw std::runtime_error("token embedder returned fewer rows than the ids it was given");
    }
    for (size_t r = 0; r < count; ++r) {
      CopyFloatRow(out, static_cast<int>(r), gathered, static_cast<int>(offset + r), hiddenSize_);
    }
  };
  /* input-ids was compiled long enough for this prompt. One run fills the decoder buffer. */
  if (ids.size() <= capacity) {
    APP_LOG(AppLogLevel::DEBUG, logLevel_, "EmbedPrompt: single call, tokens=%zu input_ids=%zu", ids.size(), capacity);
    WriteInts(idTensor, ids.data(), ids.size());
    copyRows(Embed({{"input-ids", &idTensor}}), ids.size(), 0);
    return gathered;
  }
  /* input-ids holds one chunk. Each chunk's rows are copied into the decoder buffer. */
  const size_t chunks = capacity == 0 ? 0 : (ids.size() + capacity - 1) / capacity;
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "EmbedPrompt: chunked, tokens=%zu chunk_size=%zu chunks=%zu", ids.size(),
          capacity, chunks);
  size_t chunk = 0;
  for (size_t offset = 0; offset < ids.size(); offset += capacity) {
    const size_t count = std::min(capacity, ids.size() - offset);
    APP_LOG(AppLogLevel::DEBUG, logLevel_, "EmbedPrompt: chunk %zu/%zu offset=%zu count=%zu", ++chunk, chunks, offset,
            count);
    WriteInts(idTensor, ids.data() + offset, count);
    copyRows(Embed({{"input-ids", &idTensor}}), count, offset);
  }
  return gathered;
}

/**
 * @brief Encode text with special tokens off.
 * Assumes the chat builder already inserted the markers the model expects.
 */
std::vector<llm_tokenizer::TokenId> VlmModel::Tokenize(const std::string& text) {
  return context_->Encode(text, /*add_special_tokens=*/false);
}

/**
 * @brief Look up one special token.
 * Expects TokenToId to return a negative id when the piece is absent. A missing token is a load error.
 */
llm_tokenizer::TokenId VlmModel::RequireToken(const std::string& token) {
  const llm_tokenizer::TokenId id = context_->TokenToId(token);
  if (id < 0) {
    throw std::runtime_error("tokenizer is missing token '" + token + "'");
  }
  return id;
}

/**
 * @brief Keep this release to one OpenCV still image.
 * A video extension is its own error. Any other extension is rejected because
 * OpenCV imread cannot decode it. The question is left for the model hook.
 */
void VlmModel::FeatureCheck(const vart::VlmPrompt& prompt) const {
  switch (ClassifyImagePath(prompt.imagePath)) {
    case ImagePathKind::Image:
      return;
    case ImagePathKind::Video:
      throw std::runtime_error("video is not supported in this release");
    case ImagePathKind::Unsupported:
      throw std::runtime_error("image path must be a still image OpenCV can read, got '" + prompt.imagePath + "'");
  }
}

/**
 * @brief Run one turn: an optional image, then prefill and decode.
 * An empty image path skips the vision encoder. The hooks own the vision graph and the embedder.
 * This function only sequences those calls and runs the decoder. OpenCV reads BGR;
 * PreprocessAndRunVision expects RGB. Prefill inputs that come from InputTensor() are
 * submitted in place. BuildDecodeInputs then reuses the embedder output.
 */
GenerationResult VlmModel::Generate(const vart::VlmPrompt& prompt, TokenCallback on_token,
                                     CancelCallback cancel) {
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Generate: start question_bytes=%zu image='%s'", prompt.question.size(),
          prompt.imagePath.c_str());
  /* Null for a text turn. A vision run stores the runner output, which stays valid until the next one. */
  const vart::NpuTensor* features = nullptr;
  if (!prompt.imagePath.empty()) {
    /* Check the image path before any graph runs.
       When this returns, the path is a still image OpenCV can read. A video path or any other
       extension throws here and nothing else in this function runs. */
    FeatureCheck(prompt);
    APP_LOG(AppLogLevel::DEBUG, logLevel_, "Generate: image path accepted");

    /* Read the image file. IMREAD_COLOR returns BGR and drops any alpha channel.
       When this returns, bgr holds those pixels. An unreadable path is an empty matrix, so the
       empty check below is the failure path; OpenCV does not throw for a missing file. */
    cv::Mat bgr = cv::imread(prompt.imagePath, cv::IMREAD_COLOR);
    if (bgr.empty()) {
      throw std::runtime_error("could not read image '" + prompt.imagePath + "'");
    }
    APP_LOG(AppLogLevel::DEBUG, logLevel_, "Generate: read image %dx%d", bgr.cols, bgr.rows);

    /* Swap channel order from BGR to RGB. PreprocessAndRunVision expects RGB.
       When this returns, rgb is the image the vision hook consumes. */
    cv::Mat rgb;
    cv::cvtColor(bgr, rgb, cv::COLOR_BGR2RGB);

    /* Preprocess this model's image, write the vision inputs, and run that graph.
       When this returns, features points at the image-feature tensor. The tensor stays valid
       until the next vision run. Generate does not call vision_graph_.Run(). */
    features = &PreprocessAndRunVision(rgb);
    APP_LOG(AppLogLevel::DEBUG, logLevel_, "Generate: vision encoder done, features=%zu elements",
            features->get_info().size);
  }

  /* Build the one prefill step. A null features pointer is a text turn: no vision tokens.
     BuildPrefillInputs writes the chat string, tokenizes it, runs the token embedder, and fills any
     extra decoder inputs. When this returns, prefill is that step: prompt embeddings, the token
     count, and the extra inputs. The chat string and the embeddings from before an image merge are
     no longer available. */
  LlmInput prefill = BuildPrefillInputs(features, prompt.question);
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Generate: prefill ready, tokens=%d extraInputs=%zu", prefill.tokenCount,
          prefill.extraInputs.size());
  /* GenerateFromEmbeds starts a new KV cache, then runs that prefill as one execute.
     A prompt longer than DecoderMaxPrefillTokens() is rejected here instead of being split into chunks. */
  if (prefill.tokenCount > DecoderMaxPrefillTokens()) {
    throw std::runtime_error("prompt has " + std::to_string(prefill.tokenCount) +
                             " tokens; the decoder prefill takes at most " +
                             std::to_string(DecoderMaxPrefillTokens()));
  }
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Generate: prefill fits in %d", DecoderMaxPrefillTokens());
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Generate: decoding");

  /* Decode the answer from that prefill step. GenerateFromEmbeds runs the decoder with the same
     decode loop as the text LLM, then calls BuildDecodeInputs once for each sampled token so the hook
     can return the next one-row step. on_token receives each visible
     piece as it is produced, and cancel is polled before each decode step.
     When this returns, decoded.text is the full answer, decoded.finish_reason says why it ended,
     and decoded.stats is the decoder timing from this same run. A failed decode execute comes
     back as ok == false and is thrown here, so callers keep one error path. A cancel returns
     the text produced so far with finish reason Cancelled. */
  const GenerationResult decoded = RunDecoder(
      prefill,
      [this](int32_t token, LlmInput& out) { out = BuildDecodeInputs(token); },
      std::move(on_token), std::move(cancel));
  if (!decoded.ok) {
    throw std::runtime_error("decoder generation failed: " + decoded.error);
  }
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Generate: done text_bytes=%zu decode_tokens=%d", decoded.text.size(),
          decoded.stats.decodeTokens);
  return decoded;
}

/** @brief Give the tokenizer to whichever decoder was created. */
bool VlmModel::SetDecoderTokenizer(std::unique_ptr<llm_tokenizer::Tokenizer>&& tokenizer) {
  return context_->SetTokenizer(std::move(tokenizer));
}

/** @brief Open the .rai runner. */
void VlmModel::LoadDecoder() {
  if (!context_->CreateLlmRunner(config_.llm.runner.modelFile)) {
    throw std::runtime_error("failed to create the decoder runner from " + config_.llm.runner.modelFile);
  }
}

/**
 * @brief Create the sampler and the params the decoder context must be told about.
 * Assumes config was already type-checked by Load. A seed of 0 means "do not call SetSeed".
 */
std::unique_ptr<ISampler> VlmModel::CreateSampler(const SamplerConfig& config, SamplerParams& params) {
  /* top-k and top-p stay off unless the strategy string sets them. */
  params.temperature = config.temperature;
  params.repetitionPenalty = config.repPenalty;
  params.noRepeatNgram = config.noRepeatNgram;
  params.topK = 0;
  params.topP = 0.0f;

  /* "top-k=40" splits into the strategy and its value. "greedy" has no value. */
  const auto eq = config.sampler.find('=');
  const std::string strategy = config.sampler.substr(0, eq);
  const std::string value = eq == std::string::npos ? std::string() : config.sampler.substr(eq + 1);

  std::unique_ptr<ISampler> created;
  try {
    if (strategy == "greedy") {
      created = llm_sampler::CreateSampler("greedy", params);
    } else if (strategy == "top-k") {
      params.topK = std::stoi(value);
      created = llm_sampler::CreateSampler("top-k", params);
    } else if (strategy == "top-p") {
      params.topP = std::stof(value);
      created = llm_sampler::CreateSampler("top-p", params);
    } else {
      throw std::runtime_error("valid samplers are greedy, top-k=<K>, top-p=<P>");
    }
  } catch (const std::exception& e) {
    throw std::runtime_error("sampler-config.sampler '" + config.sampler + "': " + e.what());
  }
  if (!created) {
    throw std::runtime_error("failed to create sampler '" + config.sampler + "'");
  }
  /* Seed 0 is the SamplerConfig default and means the sampler keeps its own seed. */
  if (config.seed != 0) created->SetSeed(config.seed);
  return created;
}

/** @brief Install the sampler on the active decoder. */
void VlmModel::SetDecoderSampler(std::unique_ptr<ISampler>&& sampler, const SamplerParams& params) {
  context_->SetSamplerParams(params);
  if (!context_->SetSampler(std::move(sampler))) {
    throw std::runtime_error("failed to set sampler");
  }
}

/** @brief Hidden width of the active decoder. The last dimension of the prefill embedding input. */
int VlmModel::DecoderHiddenSize() const {
  const std::vector<uint32_t> shape = context_->TensorShape(config_.llm.Input("inputs-embeds"), true);
  if (shape.empty()) return 0;
  return static_cast<int>(shape.back());
}

/**
 * @brief Maximum prompt tokens the active decoder accepts in one prefill.
 * The product of every inputs_embeds dimension except the last.
 */
int VlmModel::DecoderMaxPrefillTokens() const {
  const std::vector<uint32_t> shape = context_->TensorShape(config_.llm.Input("inputs-embeds"), true);
  if (shape.empty() || shape.back() == 0) return 0;
  uint64_t rows = 1;
  for (size_t i = 0; i + 1 < shape.size(); ++i) rows *= shape[i];
  return static_cast<int>(rows);
}

size_t VlmModel::InputBatch() const {
  return context_->InputBatch();
}

size_t VlmModel::OutputBatch() const {
  return context_->OutputBatch();
}

vart::NpuTensor& VlmModel::InputTensor(const std::string& baseName, bool isPrefill, size_t batch) {
  return context_->InputTensor(baseName, isPrefill, batch);
}

const vart::NpuTensor& VlmModel::InputTensor(const std::string& baseName, bool isPrefill, size_t batch) const {
  return context_->InputTensor(baseName, isPrefill, batch);
}

vart::NpuTensor& VlmModel::OutputTensor(const std::string& baseName, bool isPrefill, size_t batch) {
  return context_->OutputTensor(baseName, isPrefill, batch);
}

const vart::NpuTensor& VlmModel::OutputTensor(const std::string& baseName, bool isPrefill, size_t batch) const {
  return context_->OutputTensor(baseName, isPrefill, batch);
}

/** @brief Prefill, then decode. */
GenerationResult VlmModel::RunDecoder(const LlmInput& prefill, PrepareDecodePhaseFn prepare, TokenCallback on_token,
                                      CancelCallback cancel) {
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "RunDecoder: tokens=%d extraInputs=%zu", prefill.tokenCount,
          prefill.extraInputs.size());
  return context_->GenerateFromEmbeds(prefill, std::move(prepare), std::move(on_token), std::move(cancel));
}
