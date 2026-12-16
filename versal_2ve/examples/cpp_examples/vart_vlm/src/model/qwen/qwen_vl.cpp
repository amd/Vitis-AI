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
#include "qwen_vl.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "common/app_logger.hpp"
#include "prompt_builder.hpp"

namespace {

/** @brief Built-in patch, merge, temporal, and normalization per model-type. Mean and std can be overridden in preprocess-config. */
struct QwenDefaults {
  float mean[3];
  float stdev[3];
  int patch;
  int merge;
  int temporal;
};

const QwenDefaults& DefaultsFor(const std::string& modelType) {
  static const QwenDefaults kQwen25 = {{0.48145466f, 0.4578275f, 0.40821073f},
                                       {0.26862954f, 0.26130258f, 0.27577711f}, 14, 2, 2};
  static const QwenDefaults kQwen3 = {{0.5f, 0.5f, 0.5f}, {0.5f, 0.5f, 0.5f}, 16, 2, 2};
  return modelType == "qwen3-vl" ? kQwen3 : kQwen25;
}

/**
 * @brief Compiled names for the keys "<prefix>0", "<prefix>1", ... in index order.
 * Throws when a key with the prefix is not part of that run, such as a gap in the numbers or a typo.
 */
std::vector<std::string> CollectIndexed(const std::map<std::string, std::string>& names, const std::string& prefix,
                                        const std::string& section) {
  std::vector<std::string> compiled;
  for (int i = 0;; ++i) {
    const auto it = names.find(prefix + std::to_string(i));
    if (it == names.end()) break;
    compiled.push_back(it->second);
  }
  size_t listed = 0;
  for (const auto& entry : names) {
    if (entry.first.rfind(prefix, 0) == 0) ++listed;
  }
  if (listed != compiled.size()) {
    throw std::runtime_error(section + " has '" + prefix + "*' keys that are not numbered 0, 1, 2, ... without a gap");
  }
  return compiled;
}

}  // namespace

/**
 * @brief Select Qwen constants and check them against the compiled graphs.
 * The base constructor has already loaded the graphs. This body runs before any execute.
 * Patch, merge, and temporal sizes are fixed per model. Mean and std come from preprocess-config,
 * and an omitted key keeps the model-type default. The canvas is the square the compiled vision encoder fills.
 */
QwenVl::QwenVl(const VlmConfig& config) : VlmModel(config) {
  /* Qwen2.5-VL and Qwen3-VL share this class. Patch, merge, and temporal sizes come from the model type. */
  if (config_.modelType != "qwen2.5-vl" && config_.modelType != "qwen3-vl") {
    throw std::runtime_error("QwenVl does not support model-type '" + config_.modelType + "'");
  }
  const QwenDefaults& defaults = DefaultsFor(config_.modelType);
  spec_.patch = defaults.patch;
  spec_.merge = defaults.merge;
  spec_.temporal = defaults.temporal;
  std::copy(defaults.mean, defaults.mean + 3, spec_.mean);
  std::copy(defaults.stdev, defaults.stdev + 3, spec_.stdev);
  /* Qwen chat is ChatML. The prompt-format key is kept because vart_llm uses the same key. */
  if (config_.tokenizer.promptFormat != "chatml") {
    throw std::runtime_error("tokenizer-config.prompt-format must be chatml");
  }
  if (!config_.preprocess.is_object()) {
    throw std::runtime_error("preprocess-config is missing");
  }
  /* Mean and std override the model-type defaults only when present. The canvas does not. */
  ReadChannelStats(config_.preprocess, "image-mean", "preprocess-config", spec_.mean);
  ReadChannelStats(config_.preprocess, "image-std", "preprocess-config", spec_.stdev);

  pixelName_ = config_.vision.Input("pixel-values");
  /* One pixel_values row is channel, then the temporal frames, then the patch.
   * It is 1176 for patch 14 and 1536 for patch 16. */
  const int patchWidth = 3 * spec_.temporal * spec_.patch * spec_.patch;
  if (LastDim(vision_graph_.Input(pixelName_)) != patchWidth) {
    throw std::runtime_error("pixel_values rows are " + std::to_string(LastDim(vision_graph_.Input(pixelName_))) +
                             " wide; " + config_.modelType + " packs " + std::to_string(patchWidth) +
                             ". The compiled vision encoder does not match this model-type");
  }
  const vart::NpuTensor& pixels = vision_graph_.Input(pixelName_);
  const size_t rowWidth = static_cast<size_t>(LastDim(pixels));
  /* Row count is elements divided by the last dimension, so a leading batch dimension is included. */
  const int compiledRows = rowWidth == 0 ? 0 : static_cast<int>(pixels.get_info().size / rowWidth);
  /* One row is one patch. This graph is square: the canvas is patch * sqrt(rows)
   * pixels on a side, and that side in patches must divide by the merge so the
   * merged grid has no leftover patches. A non-square encoder is rejected. */
  const int grid = static_cast<int>(std::llround(std::sqrt(static_cast<double>(compiledRows))));
  if (compiledRows <= 0 || grid <= 0 || static_cast<long long>(grid) * grid != compiledRows ||
      grid % spec_.merge != 0) {
    throw std::runtime_error("vision encoder expects " + std::to_string(compiledRows) +
                             " patches; this graph is square, and its side in patches must be a multiple of " +
                             std::to_string(spec_.merge));
  }
  spec_.height = grid * spec_.patch;
  spec_.width = spec_.height;
  const int gridH = grid;
  const int gridW = grid;
  /* Spatial merge 2 turns the patch grid into the image-token grid the prompt and M-RoPE share. */
  mergedWidth_ = gridW / spec_.merge;
  imageTokens_ = (gridH / spec_.merge) * mergedWidth_;
  if (imageTokens_ <= 0) {
    throw std::runtime_error("resized image produced no vision tokens");
  }
  const size_t featureRows = vision_graph_.Output(featureName_).get_info().size / static_cast<size_t>(hiddenSize_);
  if (featureRows < static_cast<size_t>(imageTokens_)) {
    throw std::runtime_error("vision encoder '" + featureName_ + "' has " + std::to_string(featureRows) +
                             " rows, image needs " + std::to_string(imageTokens_));
  }

  /* The pad id comes from this tokenizer. It is not a fixed vocab index. */
  imagePad_ = RequireToken("<|image_pad|>");

  positionName_ = config_.llm.Input("position-ids");
  /* Prefill holds 3 * prompt positions. Decode holds one token, still laid out as three planes.
   * These are the decoder inputs execute() submits, not a second allocation. */
  prefillPosition_ = InputTensor(positionName_, true);
  decodePosition_ = InputTensor(positionName_, false);
  if (prefillPosition_.get_info().size < 3u * static_cast<size_t>(DecoderMaxPrefillTokens()) ||
      decodePosition_.get_info().size < 3u) {
    throw std::runtime_error("decoder '" + positionName_ + "' must be [3, 1, seq]");
  }
  /* DeepStack names come from JSON. A model without them leaves both lists empty and runs the plain Qwen path. */
  deepstackOutputs_ = CollectIndexed(config_.vision.outputs, "deepstack-features-", config_.vision.section);
  deepstackInputs_ = CollectIndexed(config_.llm.inputs, "deepstack-embeds-", config_.llm.section);
  if (deepstackOutputs_.size() != deepstackInputs_.size()) {
    throw std::runtime_error("vision-encoder-config has " + std::to_string(deepstackOutputs_.size()) +
                             " deepstack-features entries; llm-config has " + std::to_string(deepstackInputs_.size()) +
                             " deepstack-embeds entries");
  }
  /* Decode never writes DeepStack rows, so its overlays stay zero from here on. Prefill zeroes its overlays on every
   * turn, before any image rows are written. */
  ZeroDeepstackInputs(false);  /* decode overlays */

  /* Runs inside the constructor, before --log-level is applied, and logLevel_ is still WARNING here.
   * So this line does not print from the command line. */
  APP_LOG(AppLogLevel::DEBUG, logLevel_,
          "Qwen: canvas=%dx%d patch=%d merge=%d image_tokens=%d pad=%d prefill_limit=%d", spec_.width, spec_.height,
          spec_.patch, spec_.merge, imageTokens_, imagePad_, DecoderMaxPrefillTokens());
}

/**
 * @brief Pack a normalized RGB image into pixel_values rows.
 * Expects rows and cols to be exact multiples of the patch size. A still image
 * repeats the same frame temporal times. Order inside a row is merge block,
 * channel, frame, patch row, patch column.
 */
std::vector<float> QwenVl::PackPatches(const cv::Mat& image) const {
  const int patch = spec_.patch;
  const int merge = spec_.merge;
  const int temporal = spec_.temporal;
  const int gridH = image.rows / patch;
  const int gridW = image.cols / patch;
  const int channels = 3;
  const int rowWidth = channels * temporal * patch * patch;
  const int blocksH = gridH / merge;
  const int blocksW = gridW / merge;
  std::vector<float> packed(static_cast<size_t>(gridH) * gridW * rowWidth);

  /* Walk merge blocks first so neighboring patches that merge into one token stay adjacent. */
  for (int blockH = 0; blockH < blocksH; ++blockH) {
    for (int blockW = 0; blockW < blocksW; ++blockW) {
      for (int mergeH = 0; mergeH < merge; ++mergeH) {
        for (int mergeW = 0; mergeW < merge; ++mergeW) {
          const int patchH = blockH * merge + mergeH;
          const int patchW = blockW * merge + mergeW;
          const int row = ((blockH * blocksW + blockW) * merge + mergeH) * merge + mergeW;
          float* dst = packed.data() + static_cast<size_t>(row) * rowWidth;
          for (int c = 0; c < channels; ++c) {
            for (int frame = 0; frame < temporal; ++frame) {
              for (int py = 0; py < patch; ++py) {
                for (int px = 0; px < patch; ++px) {
                  const int y = patchH * patch + py;
                  const int x = patchW * patch + px;
                  const int inner = ((c * temporal + frame) * patch + py) * patch + px;
                  dst[inner] = image.at<cv::Vec3f>(y, x)[c];
                }
              }
            }
          }
        }
      }
    }
  }
  return packed;
}

/**
 * @brief Pack time, height, and width into one position-ids tensor.
 * Expects the tensor size to be divisible by 3 and each plane to be at least as long as the sequence.
 * Positions past the sequence stay zero.
 */
void QwenVl::WriteMropePositions(vart::NpuTensor& dst, const std::vector<int64_t>& time,
                                 const std::vector<int64_t>& height, const std::vector<int64_t>& width) const {
  const size_t count = dst.get_info().size;
  if (count % 3 != 0) {
    throw std::runtime_error("position_ids size is not divisible by 3");
  }
  const size_t plane = count / 3;
  if (time.size() > plane || height.size() != time.size() || width.size() != time.size()) {
    throw std::runtime_error("position_ids plane is shorter than the sequence");
  }
  std::vector<int64_t> packed(count, 0);
  for (size_t i = 0; i < time.size(); ++i) {
    packed[i] = time[i];
    packed[plane + i] = height[i];
    packed[2 * plane + i] = width[i];
  }
  WriteInts(dst, packed.data(), packed.size());
}

/**
 * @brief M-RoPE for one prompt.
 * A text token stores one index on all three planes. An image token stores
 * (start, start + row, start + col) on the merged grid. The next text token
 * starts at max + 1. Expects the pad count to equal expectedPads.
 */
int QwenVl::BuildMropePositions(const std::vector<llm_tokenizer::TokenId>& ids, std::vector<int64_t>& time,
                      std::vector<int64_t>& height, std::vector<int64_t>& width, int expectedPads) const {
  const int seq = static_cast<int>(ids.size());
  time.assign(seq, 0);
  height.assign(seq, 0);
  width.assign(seq, 0);
  int textPos = 0;
  int maxPos = 0;
  int imageIndex = 0;
  bool afterImage = false;
  for (int i = 0; i < seq; ++i) {
    if (ids[i] == imagePad_) {
      const int row = imageIndex / mergedWidth_;
      const int col = imageIndex % mergedWidth_;
      time[i] = textPos;
      height[i] = textPos + row;
      width[i] = textPos + col;
      maxPos = std::max(maxPos, textPos + std::max(row, col));
      ++imageIndex;
      afterImage = true;
    } else {
      /* The first text token after the image continues past the larger of the image row and column. */
      if (afterImage) {
        textPos = maxPos + 1;
        afterImage = false;
      }
      time[i] = height[i] = width[i] = textPos;
      maxPos = textPos;
      ++textPos;
    }
  }
  if (imageIndex != expectedPads) {
    throw std::runtime_error("prompt has " + std::to_string(imageIndex) + " <|image_pad|> tokens, expected " +
                             std::to_string(expectedPads));
  }
  /* A prompt that ends on the image has not yet stepped the text cursor past it. */
  return afterImage ? maxPos + 1 : textPos;
}

/**
 * @brief Qwen's PreprocessAndRunVision contract.
 * 1. Stretch the RGB image to the compiled canvas and normalize it.
 * 2. Pack pixel_values.
 * 3. Run the vision graph.
 * 4. Return image-features.
 * Expects RGB. Mean and std were checked at load, so std is non-zero.
 */
const vart::NpuTensor& QwenVl::PreprocessAndRunVision(const cv::Mat& rgb) {
  const int expectedPatches = (spec_.height / spec_.patch) * (spec_.width / spec_.patch);
  APP_LOG(AppLogLevel::INFO, logLevel_, "Qwen vision: model expects %d patches, canvas %dx%d", expectedPatches,
          spec_.width, spec_.height);
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Qwen vision: input %dx%d canvas %dx%d", rgb.cols, rgb.rows, spec_.width,
          spec_.height);
  /* The stretch changes the aspect ratio, so the run warns and continues. */
  if (rgb.rows != rgb.cols) {
    APP_LOG(AppLogLevel::INFO, logLevel_,
            "image is %dx%d; aspect ratio is not 1:1, so it is stretched to %dx%d", rgb.cols, rgb.rows, spec_.width,
            spec_.height);
  }
  cv::Mat resized;
  /* INTER_CUBIC is close to the Hugging Face PIL bicubic resize, not bit-identical with it. */
  cv::resize(rgb, resized, cv::Size(spec_.width, spec_.height), 0, 0, cv::INTER_CUBIC);
  cv::Mat normalized;
  /* Rescale by 1/255, then (x - mean) / std per channel. OpenCV channel 0 is R after the BGR conversion. */
  resized.convertTo(normalized, CV_32FC3, 1.0 / 255.0);
  for (int y = 0; y < normalized.rows; ++y) {
    for (int x = 0; x < normalized.cols; ++x) {
      cv::Vec3f& pixel = normalized.at<cv::Vec3f>(y, x);
      for (int c = 0; c < 3; ++c) {
        pixel[c] = (pixel[c] - spec_.mean[c]) / spec_.stdev[c];
      }
    }
  }
  const std::vector<float> patches = PackPatches(normalized);
  vart::NpuTensor& pixels = vision_graph_.Input(pixelName_);
  WriteFloats(pixels, patches.data(), patches.size());
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Qwen vision: packed %zu floats into %s", patches.size(), pixelName_.c_str());
  /* Inputs are written. Next: run the vision graph and hand its output back to Generate. */
  vision_graph_.Run();
  const vart::NpuTensor& features = vision_graph_.Output(featureName_);
  const size_t rows = hiddenSize_ == 0 ? 0 : features.get_info().size / static_cast<size_t>(hiddenSize_);
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Qwen vision: %s rows=%zu hidden=%d", featureName_.c_str(), rows, hiddenSize_);
  return features;
}

/**
 * @brief Build the ChatML prefill step for one question.
 * A non-null features pointer holds at least imageTokens_ rows of hiddenSize_ floats.
 * A null pointer is a text turn: the chat has no vision tokens and no feature rows are copied.
 * EmbedPrompt returns the decoder prefill inputs_embeds buffer. Image rows are written into it.
 */
LlmInput QwenVl::BuildPrefillInputs(const vart::NpuTensor* features, const std::string& question) {
  APP_LOG(AppLogLevel::DEBUG, logLevel_,
          "Qwen prefill: %s question_bytes=%zu canvas=%dx%d image_tokens=%d pad=%d prefill_limit=%d",
          features != nullptr ? "image" : "text", question.size(), spec_.width, spec_.height,
          features != nullptr ? imageTokens_ : 0, imagePad_, DecoderMaxPrefillTokens());
  /* One <|image_pad|> per merged vision token. A text turn leaves the placeholder empty. */
  std::string image;
  if (features != nullptr) {
    image = "<|vision_start|>";
    image.reserve(image.size() + static_cast<size_t>(imageTokens_) * 13 + 16);
    for (int i = 0; i < imageTokens_; ++i) image += "<|image_pad|>";
    image += "<|vision_end|>";
  }
  const std::string chat = PromptBuilder::ChatMl(config_.tokenizer.systemPrompt, image, question);
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Qwen prefill: chat_bytes=%zu vision_placeholder=%zu", chat.size(),
          image.size());

  /* Special tokens stay off. ChatML markers are already in the string. */
  const std::vector<llm_tokenizer::TokenId> ids = Tokenize(chat);
  if (static_cast<int>(ids.size()) > DecoderMaxPrefillTokens()) {
    throw std::runtime_error("prompt has " + std::to_string(ids.size()) +
                             " tokens; the decoder prefill takes at most " +
                             std::to_string(DecoderMaxPrefillTokens()));
  }
  int imageTokens = 0;
  if (features != nullptr) {
    for (llm_tokenizer::TokenId id : ids) {
      if (id == imagePad_) ++imageTokens;
    }
  }
  const int totalTokens = static_cast<int>(ids.size());
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Qwen prefill: tokens image=%d text=%d total=%d", imageTokens,
          totalTokens - imageTokens, totalTokens);
  const std::vector<int64_t> id64(ids.begin(), ids.end());
  /* EmbedPrompt writes every text row into the decoder prefill inputs_embeds buffer. */
  vart::NpuTensor& embeds = EmbedPrompt(id64);
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Qwen prefill: text embeddings written, rows=%d hidden=%d", totalTokens,
          hiddenSize_);

  std::vector<int64_t> time;
  std::vector<int64_t> heightPos;
  std::vector<int64_t> widthPos;
  nextPosition_ = BuildMropePositions(ids, time, heightPos, widthPos, features != nullptr ? imageTokens_ : 0);
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Qwen prefill: mrope next=%d", nextPosition_);

  /* Replace each pad row with the next vision feature. A text turn has no pads. */
  if (features != nullptr) {
    int copied = 0;
    for (size_t i = 0; i < ids.size(); ++i) {
      if (ids[i] == imagePad_) {
        CopyFloatRow(*features, copied++, embeds, static_cast<int>(i), hiddenSize_);
      }
    }
    APP_LOG(AppLogLevel::DEBUG, logLevel_, "Qwen prefill: copied %d vision rows into inputs_embeds", copied);
  }
  /* Every prefill starts from zero DeepStack overlays, so an earlier image turn leaves nothing behind. */
  if (!deepstackInputs_.empty()) {
    ZeroDeepstackInputs(true);
    if (features != nullptr) WriteDeepstackRows(ids);
  }
  WriteMropePositions(prefillPosition_, time, heightPos, widthPos);
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Qwen prefill: wrote %s sequence=%zu", positionName_.c_str(), time.size());

  LlmInput prefill;
  prefill.embeds = embeds;
  prefill.tokenCount = static_cast<int>(ids.size());
  /* The extra is addressed by the unprefixed compiled name. The NpuTensor copy is shallow. */
  prefill.extraInputs.emplace(positionName_, prefillPosition_);
  for (const std::string& name : deepstackInputs_) {
    prefill.extraInputs.emplace(name, InputTensor(name, true));
  }
  return prefill;
}

/**
 * @brief Embed one sampled token and give it the next text position on all three planes.
 * Expects BuildPrefillInputs to have stored nextPosition_. This reuses the embedder output,
 * which is safe because the prefill rows already sit in the decoder input.
 */
LlmInput QwenVl::BuildDecodeInputs(int32_t token) {
  const int64_t id = token;
  vart::NpuTensor& idTensor = embedder_graph_.Input(idsName_);
  WriteInts(idTensor, &id, 1);
  vart::NpuTensor& stepEmbeds = Embed({{"input-ids", &idTensor}});
  /* Decode has no image tokens, so the same index is written on time, height, and width. */
  const int position = nextPosition_++;
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Qwen decode: token=%d position=%d", token, position);
  const std::vector<int64_t> positionIds{position};
  WriteMropePositions(decodePosition_, positionIds, positionIds, positionIds);
  LlmInput decode;
  decode.embeds = stepEmbeds;
  /* The embedder wrote this token at row 0. One token is consumed. */
  decode.tokenCount = 1;
  decode.extraInputs.emplace(positionName_, decodePosition_);
  /* Decode feeds no image rows, so the DeepStack buffers stay zero. */
  for (const std::string& name : deepstackInputs_) {
    decode.extraInputs.emplace(name, InputTensor(name, false));
  }
  return decode;
}

/**
 * @brief Write the DeepStack overlays for one image prompt.
 * Expects ids to hold imageTokens_ pads, and each vision DeepStack output to hold at least that many rows.
 * Overlay k is additive, so its j-th row goes at the j-th pad position. The caller zeroes the overlays first.
 */
void QwenVl::WriteDeepstackRows(const std::vector<llm_tokenizer::TokenId>& ids) {
  const int seq = static_cast<int>(ids.size());
  for (size_t level = 0; level < deepstackOutputs_.size(); ++level) {
    const vart::NpuTensor& features = vision_graph_.Output(deepstackOutputs_[level]);
    const size_t rows = features.get_info().size / static_cast<size_t>(hiddenSize_);
    if (rows < static_cast<size_t>(imageTokens_)) {
      throw std::runtime_error("DeepStack output '" + deepstackOutputs_[level] + "' has " + std::to_string(rows) +
                               " rows, image needs " + std::to_string(imageTokens_));
    }
    vart::NpuTensor& dst = InputTensor(deepstackInputs_[level], true);
    if (dst.get_info().size < static_cast<size_t>(seq) * static_cast<size_t>(hiddenSize_)) {
      throw std::runtime_error("'" + deepstackInputs_[level] + "' is shorter than the prompt");
    }
    int image = 0;
    for (int i = 0; i < seq; ++i) {
      if (ids[i] == imagePad_) CopyFloatRow(features, image++, dst, i, hiddenSize_);
    }
  }
}

/** @brief Zero the DeepStack overlays for one phase. A no-op for models without DeepStack. */
void QwenVl::ZeroDeepstackInputs(bool isPrefill) {
  if (deepstackInputs_.empty()) return;
  for (const std::string& name : deepstackInputs_) {
    vart::NpuTensor& dst = InputTensor(name, isPrefill);
    ZeroTensor(dst);
  }
}
