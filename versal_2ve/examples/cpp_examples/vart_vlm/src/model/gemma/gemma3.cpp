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
#include "gemma3.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include "common/app_logger.hpp"
#include "prompt_builder.hpp"

namespace {

/* Gemma 3 replaces each image with this many soft tokens after the projector. */
constexpr int kImageTokens = 256;

/** @brief Square canvas side and layout read from the vision graph's pixel_values shape. */
struct Canvas {
  int size = 0;
  bool channelsLast = false;
};

/**
 * @brief Read the canvas from pixel_values. The shape is [H, W, 3] (NHWC) or [3, H, W] (NCHW),
 * with an optional leading batch of 1. NCHW is the planar layout: all R values, then all G, then all B.
 */
Canvas CanvasFromShape(const vart::NpuTensor& tensor) {
  const auto& shape = tensor.get_info().shape;
  const size_t offset = (shape.size() == 4 && shape[0] == 1) ? 1 : 0;
  if (shape.size() != offset + 3) {
    throw std::runtime_error("pixel_values must be [1, H, W, 3] or [1, 3, H, W]");
  }
  const bool nhwc = shape[offset + 2] == 3;
  const bool nchw = shape[offset] == 3;
  if (nhwc == nchw) {
    throw std::runtime_error("pixel_values must be [H, W, 3] or [3, H, W]");
  }
  const auto height = shape[nhwc ? offset : offset + 1];
  const auto width = shape[nhwc ? offset + 1 : offset + 2];
  if (height == 0 || height != width) {
    throw std::runtime_error("pixel_values must be a square canvas");
  }
  return Canvas{static_cast<int>(height), nhwc};
}

/** @brief Filter taps for one output index along one axis. */
struct Tap {
  int first = 0;               /* first source index the weights apply to */
  std::vector<float> weights;  /* normalized weights for source indices first, first + 1, ... */
};

/**
 * @brief PIL BILINEAR taps for one axis: a triangle filter centered on each output pixel.
 * Its support is one input pixel, widened by the shrink factor, so a shrink averages the full
 * footprint (antialiased). An enlarge keeps support 1, which is plain bilinear.
 */
std::vector<Tap> BilinearTaps(int inSize, int outSize) {
  const double scale = static_cast<double>(inSize) / outSize;
  const double filterScale = std::max(scale, 1.0);
  std::vector<Tap> taps(static_cast<size_t>(outSize));
  for (int i = 0; i < outSize; ++i) {
    const double center = (i + 0.5) * scale;
    const int lo = std::max(0, static_cast<int>(center - filterScale + 0.5));
    const int hi = std::min(inSize, static_cast<int>(center + filterScale + 0.5));
    Tap& tap = taps[static_cast<size_t>(i)];
    tap.first = lo;
    double total = 0.0;
    for (int x = lo; x < hi; ++x) {
      const double distance = std::fabs((x + 0.5 - center) / filterScale);
      const double weight = distance < 1.0 ? 1.0 - distance : 0.0;
      tap.weights.push_back(static_cast<float>(weight));
      total += weight;
    }
    for (float& weight : tap.weights) weight = static_cast<float>(weight / total);
  }
  return taps;
}

/** @brief Round a filtered 8-bit sum to the nearest byte, clamped to [0, 255]. */
uint8_t RoundToByte(double value) {
  return static_cast<uint8_t>(std::min(255.0, std::max(0.0, value + 0.5)));
}

/**
 * @brief Resize an 8-bit RGB image to outWidth x outHeight in two separable passes.
 * Pass 1 filters each source row horizontally into a temporary image. Pass 2 filters that image
 * vertically. Each pass rounds to 8 bits, as PIL does between passes.
 */
cv::Mat ResizeBilinear(const cv::Mat& src, int outWidth, int outHeight) {
  CV_Assert(!src.empty() && src.type() == CV_8UC3);
  const std::vector<Tap> xTaps = BilinearTaps(src.cols, outWidth);
  const std::vector<Tap> yTaps = BilinearTaps(src.rows, outHeight);

  /* Pass 1: horizontal. Every source row is kept, so the temporary image is src.rows x outWidth. */
  cv::Mat temp(src.rows, outWidth, CV_8UC3);
  for (int y = 0; y < src.rows; ++y) {
    const cv::Vec3b* in = src.ptr<cv::Vec3b>(y);
    cv::Vec3b* out = temp.ptr<cv::Vec3b>(y);
    for (int x = 0; x < outWidth; ++x) {
      const Tap& tap = xTaps[static_cast<size_t>(x)];
      double sum[3] = {0.0, 0.0, 0.0};
      for (size_t k = 0; k < tap.weights.size(); ++k) {
        const cv::Vec3b& p = in[tap.first + static_cast<int>(k)];
        for (int c = 0; c < 3; ++c) sum[c] += static_cast<double>(tap.weights[k]) * p[c];
      }
      out[x] = cv::Vec3b(RoundToByte(sum[0]), RoundToByte(sum[1]), RoundToByte(sum[2]));
    }
  }

  /* Pass 2: vertical. Each output row is a weighted sum of temporary rows. */
  cv::Mat dst(outHeight, outWidth, CV_8UC3);
  for (int y = 0; y < outHeight; ++y) {
    const Tap& tap = yTaps[static_cast<size_t>(y)];
    cv::Vec3b* out = dst.ptr<cv::Vec3b>(y);
    for (int x = 0; x < outWidth; ++x) {
      double sum[3] = {0.0, 0.0, 0.0};
      for (size_t k = 0; k < tap.weights.size(); ++k) {
        const cv::Vec3b& p = temp.ptr<cv::Vec3b>(tap.first + static_cast<int>(k))[x];
        for (int c = 0; c < 3; ++c) sum[c] += static_cast<double>(tap.weights[k]) * p[c];
      }
      out[x] = cv::Vec3b(RoundToByte(sum[0]), RoundToByte(sum[1]), RoundToByte(sum[2]));
    }
  }
  return dst;
}

}  // namespace

/**
 * @brief Select Gemma constants and check them against the loaded graphs.
 * The base constructor has already loaded the graphs. This body runs before any execute.
 * The 256-token image is fixed by the Gemma 3 projector. The canvas comes from the vision graph; mean and std come from JSON.
 */
Gemma3::Gemma3(const VlmConfig& config) : VlmModel(config) {
  if (config_.modelType != "gemma3") {
    throw std::runtime_error("Gemma3 does not support model-type '" + config_.modelType + "'");
  }
  if (config_.tokenizer.promptFormat != "gemma") {
    throw std::runtime_error("tokenizer-config.prompt-format must be gemma");
  }
  if (!config_.preprocess.is_object()) {
    throw std::runtime_error("preprocess-config is missing");
  }
  /* Mean and std come from preprocess-config. The canvas size and layout come from the vision graph. */
  ReadChannelStats(config_.preprocess, "image-mean", "preprocess-config", spec_.mean);
  ReadChannelStats(config_.preprocess, "image-std", "preprocess-config", spec_.stdev);

  /* The canvas is the square side of pixel_values. The layout tells PackImage whether to write NCHW or NHWC. */
  pixelName_ = config_.vision.Input("pixel-values");
  const Canvas canvas = CanvasFromShape(vision_graph_.Input(pixelName_));
  spec_.height = canvas.size;
  spec_.width = canvas.size;
  channelsLast_ = canvas.channelsLast;

  /* hiddenSize_ is positive here: VlmModel rejects a zero width and checks that the vision output's last
   * dimension equals it, so this division gives whole rows. */
  const size_t featureRows = vision_graph_.Output(featureName_).get_info().size / static_cast<size_t>(hiddenSize_);
  if (featureRows != static_cast<size_t>(kImageTokens)) {
    throw std::runtime_error("Gemma 3 vision features must be " + std::to_string(kImageTokens) + " tokens; '" +
                             featureName_ + "' has " + std::to_string(featureRows));
  }

  imageToken_ = RequireToken("<image_soft_token>");
  RequireToken("<start_of_image>");
  RequireToken("<end_of_image>");
  RequireToken("<bos>");
  RequireToken("<start_of_turn>");
  APP_LOG(AppLogLevel::DEBUG, logLevel_,
          "Gemma3: canvas=%dx%d image_tokens=%d soft=%d channels_last=%d prefill_limit=%d", spec_.width, spec_.height,
          kImageTokens, imageToken_, channelsLast_ ? 1 : 0, DecoderMaxPrefillTokens());
}

/**
 * @brief Pack a normalized RGB image into the vision input order.
 * Expects rows and cols to be the canvas. Channel 0 is R.
 */
std::vector<float> Gemma3::PackImage(const cv::Mat& image) const {
  const size_t height = static_cast<size_t>(image.rows);
  const size_t width = static_cast<size_t>(image.cols);
  const size_t plane = height * width;
  std::vector<float> packed(plane * 3);
  if (channelsLast_) {
    /* NHWC: interleave channels per pixel (R,G,B,R,G,B,...). OpenCV's CV_32FC3 is already in
     * this order, so each row is copied pixel by pixel. */
    for (size_t y = 0; y < height; ++y) {
      const cv::Vec3f* row = image.ptr<cv::Vec3f>(static_cast<int>(y));
      float* dst = packed.data() + y * width * 3;
      for (size_t x = 0; x < width; ++x) {
        dst[x * 3 + 0] = row[x][0];
        dst[x * 3 + 1] = row[x][1];
        dst[x * 3 + 2] = row[x][2];
      }
    }
    return packed;
  }
  /* NCHW (planar layout): de-interleave into three contiguous planes,
   * all of R first, then all of G, then all of B. */
  for (int c = 0; c < 3; ++c) {
    float* dst = packed.data() + static_cast<size_t>(c) * plane;
    for (size_t y = 0; y < height; ++y) {
      const cv::Vec3f* row = image.ptr<cv::Vec3f>(static_cast<int>(y));
      for (size_t x = 0; x < width; ++x) dst[y * width + x] = row[x][c];
    }
  }
  return packed;
}

/**
 * @brief Gemma's PreprocessAndRunVision contract.
 * 1. Stretch the RGB image to the canvas and normalize it.
 * 2. Pack pixel_values as NCHW, or NHWC when the graph's last channel is 3.
 * 3. Run the vision graph.
 * 4. Return image-features.
 * Expects RGB. Mean and std were checked at load, so std is non-zero.
 * The resize matches the reference processor's PIL BILINEAR filter: two passes, one per axis, with 8-bit
 * rounding between them. Weights are float, not PIL's fixed-point integers, so values can differ slightly.
 */
const vart::NpuTensor& Gemma3::PreprocessAndRunVision(const cv::Mat& rgb) {
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Gemma3 vision: input %dx%d canvas %dx%d", rgb.cols, rgb.rows, spec_.width,
          spec_.height);
  if (rgb.rows != rgb.cols) {
    APP_LOG(AppLogLevel::INFO, logLevel_,
            "image is %dx%d; aspect ratio is not 1:1, so it is stretched to %dx%d", rgb.cols, rgb.rows, spec_.width,
            spec_.height);
  }
  /* Step 1: resize to the square canvas from the vision graph's pixel_values shape (896x896 for Gemma 3 4B).
   * There is no center crop or padding, so non-square images are stretched. The resize runs as two
   * PIL-style bilinear passes, one per axis, so each axis is antialiased when it shrinks. */
  const cv::Mat resized = ResizeBilinear(rgb, spec_.width, spec_.height);
  /* Step 2: scale 8-bit pixels to float [0,1], then normalize each channel with
   * (pixel - mean) / std. Gemma 3 uses mean = std = 0.5, which maps the range to [-1,1]. */
  cv::Mat normalized;
  resized.convertTo(normalized, CV_32FC3, 1.0 / 255.0);
  for (int y = 0; y < normalized.rows; ++y) {
    for (int x = 0; x < normalized.cols; ++x) {
      cv::Vec3f& pixel = normalized.at<cv::Vec3f>(y, x);
      for (int c = 0; c < 3; ++c) pixel[c] = (pixel[c] - spec_.mean[c]) / spec_.stdev[c];
    }
  }
  /* Step 3: reorder to the layout the vision graph expects (NCHW or NHWC, detected at load)
   * and copy it into the graph's pixel_values input tensor. */
  const std::vector<float> packed = PackImage(normalized);
  vart::NpuTensor& pixels = vision_graph_.Input(pixelName_);
  WriteFloats(pixels, packed.data(), packed.size());
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Gemma3 vision: packed %zu floats into %s", packed.size(), pixelName_.c_str());
  /* Step 4: run SigLIP + projector. The output holds kImageTokens rows of hiddenSize_ floats
   * that are later copied over the <image_soft_token> embeddings in BuildPrefillInputs. */
  vision_graph_.Run();
  const vart::NpuTensor& features = vision_graph_.Output(featureName_);
  const size_t rows = features.get_info().size / static_cast<size_t>(hiddenSize_);
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Gemma3 vision: %s rows=%zu hidden=%d", featureName_.c_str(), rows,
          hiddenSize_);
  return features;
}

/**
 * @brief Build the Gemma prefill step for one question.
 * A non-null features pointer holds 256 rows of hiddenSize_ floats.
 * A null pointer is a text turn: the chat has no soft tokens and no feature rows are copied.
 * EmbedPrompt returns the decoder prefill inputs_embeds buffer. Image rows are written into it.
 */
LlmInput Gemma3::BuildPrefillInputs(const vart::NpuTensor* features, const std::string& question) {
  APP_LOG(AppLogLevel::DEBUG, logLevel_,
          "Gemma3 prefill: %s question_bytes=%zu canvas=%dx%d image_tokens=%d prefill_limit=%d",
          features != nullptr ? "image" : "text", question.size(), spec_.width, spec_.height,
          features != nullptr ? kImageTokens : 0, DecoderMaxPrefillTokens());
  /* Step 1: build the image block. One <image_soft_token> per projector output row sits between
   * <start_of_image> and <end_of_image>. PromptBuilder::Gemma adds the blank lines around the block,
   * as Gemma3Processor does. Text-only turns leave this empty. */
  std::string image;
  if (features != nullptr) {
    image = "<start_of_image>";
    image.reserve(image.size() + static_cast<size_t>(kImageTokens) * 18 + 32);
    for (int i = 0; i < kImageTokens; ++i) image += "<image_soft_token>";
    image += "<end_of_image>";
  }
  const std::string chat = PromptBuilder::Gemma(config_.tokenizer.systemPrompt, image, question);
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Gemma3 prefill: chat_bytes=%zu vision_placeholder=%zu", chat.size(),
          image.size());

  /* Step 2: tokenize the full chat string. The prompt must fit the decoder's fixed prefill
   * window because the prefill tensors are statically sized. */
  const std::vector<llm_tokenizer::TokenId> ids = Tokenize(chat);
  if (static_cast<int>(ids.size()) > DecoderMaxPrefillTokens()) {
    throw std::runtime_error("prompt has " + std::to_string(ids.size()) +
                             " tokens; the decoder prefill takes at most " +
                             std::to_string(DecoderMaxPrefillTokens()));
  }
  /* Sanity check: the tokenizer must produce exactly kImageTokens soft tokens for an image
   * turn (and none for text), so the feature rows below map one-to-one onto them. */
  int imageTokens = 0;
  for (llm_tokenizer::TokenId id : ids) {
    if (id == imageToken_) ++imageTokens;
  }
  const int expected = features != nullptr ? kImageTokens : 0;
  if (imageTokens != expected) {
    throw std::runtime_error("prompt has " + std::to_string(imageTokens) + " <image_soft_token> tokens, expected " +
                             std::to_string(expected));
  }
  const int totalTokens = static_cast<int>(ids.size());
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Gemma3 prefill: tokens image=%d text=%d total=%d", imageTokens,
          totalTokens - imageTokens, totalTokens);
  /* Step 3: run every token id (including soft tokens) through the embedder to fill the
   * decoder's inputs_embeds. Soft-token rows hold placeholder embeddings at this point. */
  const std::vector<int64_t> id64(ids.begin(), ids.end());
  vart::NpuTensor& embeds = EmbedPrompt(id64);
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Gemma3 prefill: text embeddings written, rows=%d hidden=%d", totalTokens,
          hiddenSize_);

  /* Step 4: overwrite the placeholder embeddings at each <image_soft_token> position with the
   * next vision-feature row, in order. This is how the image enters the decoder. */
  if (features != nullptr) {
    int copied = 0;
    for (size_t i = 0; i < ids.size(); ++i) {
      if (ids[i] == imageToken_) CopyFloatRow(*features, copied++, embeds, static_cast<int>(i), hiddenSize_);
    }
    APP_LOG(AppLogLevel::DEBUG, logLevel_, "Gemma3 prefill: copied %d vision rows into inputs_embeds", copied);
  }

  /* Hand the decoder its inputs: the embeddings and the prompt length. */
  LlmInput prefill;
  prefill.embeds = embeds;
  prefill.tokenCount = totalTokens;
  return prefill;
}

/**
 * @brief Embed one sampled token.
 * This reuses the embedder output, which is safe because the prefill rows already sit in the decoder input.
 */
LlmInput Gemma3::BuildDecodeInputs(int32_t token) {
  /* Embed the single sampled token id (a 1-element int64 input to the embedder). */
  const int64_t id = token;
  vart::NpuTensor& idTensor = embedder_graph_.Input(idsName_);
  WriteInts(idTensor, &id, 1);
  vart::NpuTensor& stepEmbeds = Embed({{"input-ids", &idTensor}});
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Gemma3 decode: token=%d", token);
  LlmInput decode;
  decode.embeds = stepEmbeds;
  decode.tokenCount = 1;
  return decode;
}
